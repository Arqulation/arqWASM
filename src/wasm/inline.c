/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 * Licensed under the GNU General Public License, version 2 or (at your option) any later version: see LICENSE. */

// Puts small functions where they are called, before a function is compiled.
//
// A called function's frame starts at its arguments, which are in the caller's frame. So its instructions
// become the caller's by adding where that is to each of their places, and nothing has to be passed.
// What a call does besides stays: it takes fuel (OP_ENTER), and its locals start as 0.

#include "jit-internal.h"

#include <stdlib.h>
#include <string.h>

enum {
	DEEPEST = 4,                // calls in calls
	MOST_WORDS = 16000,          // of a function with others in it
	SMALL = 30, IN_A_LOOP = 250,        // words of a function worth it; and in one of the caller's own loops
	MOST_FRAME = 1024,          // places
};

struct Fix {                    // a branch's offset to fill in
	uint32_t from, slot, to;    // its instruction and the word, in the new code; and the target in the old
};

struct Inliner {
	struct Wasm* w;
	struct JitCopy* copy;
	uint32_t room, most;
	struct Fix* fixes;
	uint32_t fixCount, fixRoom;
	const struct Function* chain[DEEPEST + 1];
	bool failed;
};

uint32_t jitCopyRoom(const struct Wasm* w) { return w->codeSize < 200000 ? (uint32_t) w->codeSize * 4 + 20000 : 0; }

static union Word* add(struct Inliner* n, uint32_t words, uint32_t origin) {
	struct JitCopy* const c = n->copy;
	if (c->words + words > n->room) {
		uint32_t const room = (c->words + words) * 2 + 256;
		void* const code = realloc(c->code, room * sizeof(*c->code));
		c->code = code ? code : c->code;
		void* const origins = realloc(c->origin, room * sizeof(*c->origin));
		c->origin = origins ? origins : c->origin;
		if (!code || !origins) {
			n->failed = true;
			return NULL;
		}
		n->room = room;
	}
	union Word* const at = c->code + c->words;
	memset(at, 0, words * sizeof(*at));
	for (uint32_t i = 0; i < words; i++) {
		c->origin[c->words + i] = origin;
	}
	c->words += words;
	return at;
}

static void fix(struct Inliner* n, uint32_t from, uint32_t slot, uint32_t to) {
	if (n->fixCount == n->fixRoom) {
		uint32_t const room = n->fixRoom * 2 + 64;
		void* const more = realloc(n->fixes, room * sizeof(*n->fixes));
		if (!more) {
			n->failed = true;
			return;
		}
		n->fixes = more;
		n->fixRoom = room;
	}
	n->fixes[n->fixCount++] = (struct Fix) { from, slot, to };
}

static bool isBulk(int op) { return op >= OP_MEMORY_GROW && op <= OP_ELEM_DROP; }

static bool worthIt(const struct Inliner* n, const struct Function* f, uint32_t by, uint32_t level, bool inLoop) {
	if (!f->code || level > DEEPEST || f->words > (uint32_t) (inLoop ? IN_A_LOOP : SMALL) || by + f->frame > MOST_FRAME ||
		n->copy->words + f->words * 2 > n->most) {
		return false;
	}
	for (uint32_t i = 0; i < level; i++) {
		if (n->chain[i] == f) {
			return false;
		}
	}
	for (uint32_t at = 0; at < f->words; at += jitWords(f->code + at)) {
		if (isBulk(f->code[at].op)) {
			return false;       // (done in C, from the function's own code and frame)
		}
	}
	return true;
}

// Adds to an instruction's places in the frame
static void shift(union Word* pc, uint32_t by) {
	int const op = pc->op;
	int const nearer = op >= 0x28 + OP_FAR && op <= 0x3e + OP_FAR ? op - OP_FAR : op;
	bool d = true, a = true, b = false;
	if (nearer <= 0x35) {
	} else if (nearer <= 0x3e) {
		d = false, b = true;
	} else if (op <= 0xc4) {
		b = true;
	} else if (op >= OP_BR_CMP) {
		d = false, b = op < OP_BR_CMP_IMM;
	} else if (op < OP_SATURATE) {
		switch (op) {
		case OP_CONST: case OP_GLOBAL_GET: case OP_CALL: case OP_MEMORY_SIZE:
			a = false;
			break;
		case OP_BR_IF: case OP_BR_IFNOT: case OP_BR_TABLE: case OP_GLOBAL_SET32: case OP_GLOBAL_SET64:
			d = false;
			break;
		case OP_BR: case OP_UNREACHABLE:
			d = a = false;
			break;
		case OP_SELECT:
			b = true;
			pc[1].lo += (int32_t) by;
			break;
		default:
			break;              // OP_MOVE, OP_CALL_INDIRECT, OP_REF_NULL
		}
	}
	pc->d = (uint16_t) (pc->d + (d ? by : 0));
	pc->a = (uint16_t) (pc->a + (a ? by : 0));
	pc->b = (uint16_t) (pc->b + (b ? by : 0));
}

static void moveTo(struct Inliner* n, uint32_t d, uint32_t a) {
	union Word* const pc = d == a ? NULL : add(n, 1, 0);
	if (pc) {
		pc->op = OP_MOVE, pc->d = (uint16_t) d, pc->a = (uint16_t) a;
	}
}

// The function's code, its frame starting at the place by of the outermost one's
static void body(struct Inliner* n, const struct Function* f, uint32_t by, uint32_t level) {
	struct JitCopy* const c = n->copy;
	n->chain[level] = f;
	c->frame = by + f->frame > c->frame ? by + f->frame : c->frame;
	c->levels = level > c->levels ? level : c->levels;
	uint32_t* const now = malloc((f->words + 1) * sizeof(*now));
	int32_t* const loops = calloc(f->words + 1, sizeof(*loops));    // how many more loops from each word on
	if (!now || !loops) {
		n->failed = true;
		free(now);
		free(loops);
		return;
	}
	for (uint32_t at = 0; at < f->words; at += jitWords(f->code + at)) {
		for (uint32_t i = 0; i < jitBranchCount(f->code + at); i++) {
			uint32_t const to = jitBranchTarget(f->code + at, at, i);
			if (to <= at) {
				loops[to]++, loops[at + 1]--;
			}
		}
	}
	if (level) {
		union Word* const enter = add(n, 1, 0);
		if (enter) {
			enter->op = OP_ENTER;
		}
		for (uint32_t i = f->params; i < f->locals; i++) {
			union Word* const zero = add(n, 2, 0);
			if (zero) {
				zero->op = OP_CONST, zero->d = (uint16_t) (by + i);
			}
		}
	}
	uint32_t const mark = n->fixCount;
	int32_t depth = 0;
	for (uint32_t at = 0; at < f->words && !n->failed;) {
		const union Word* const pc = f->code + at;
		uint32_t const words = jitWords(pc), here = c->words;
		for (uint32_t i = 0; i < words; i++) {
			depth += loops[at + i];
			now[at + i] = here;
		}
		bool const returns = pc->op >= OP_RETURN && pc->op <= OP_RETURN_N;
		if (pc->op == OP_CALL && worthIt(n, &n->w->functions[pc[1].lo], by + pc->d, level + 1, depth > 0)) {
			body(n, &n->w->functions[pc[1].lo], by + pc->d, level + 1);
		} else if (level && returns) {
			uint32_t const results = pc->op == OP_RETURN ? 0 : pc->op == OP_RETURN_1 ? 1 : pc->b;
			for (uint32_t i = 0; i < results; i++) {
				moveTo(n, by + i, by + pc->a + i);
			}
			if (at + words < f->words) {
				uint32_t const from = c->words;
				union Word* const out = add(n, 2, 0);
				if (out) {
					out->op = OP_BR;
					fix(n, from, from + 1, f->words);
				}
			}
		} else {
			union Word* const to = add(n, words, at);
			if (to) {
				memcpy(to, pc, words * sizeof(*to));
				if (pc->op == OP_CALL || pc->op == OP_CALL_INDIRECT) {
					to[1].hi = level;
				}
				if (level) {
					shift(to, by);
				}
				for (uint32_t i = 0; i < jitBranchCount(pc); i++) {
					fix(n, here, here + (pc->op == OP_BR_TABLE ? 2 + i : 1), jitBranchTarget(pc, at, i));
				}
			}
		}
		at += words;
	}
	now[f->words] = c->words;
	for (uint32_t i = mark; i < n->fixCount && !n->failed; i++) {
		c->code[n->fixes[i].slot].lo = (int32_t) (now[n->fixes[i].to] - n->fixes[i].from);
	}
	n->fixCount = mark;
	free(now);
	free(loops);
}

bool jitInline(struct Wasm* w, const struct Function* f, struct JitCopy* copy) {
	*copy = (struct JitCopy) { 0 };
	uint32_t const most = f->words * 8 + 1000;
	struct Inliner n = { .w = w, .copy = copy, .most = most < MOST_WORDS ? most : MOST_WORDS };
	bool calls = false;
	for (uint32_t at = 0; at < f->words && !calls; at += jitWords(f->code + at)) {
		calls = f->code[at].op == OP_CALL;
	}
	if (calls && f->words < MOST_WORDS / 2 && f->frame <= MOST_FRAME) {
		body(&n, f, 0, 0);
	}
	free(n.fixes);
	if (n.failed || !copy->levels) {
		jitCopyFree(copy);
		return false;
	}
	return true;
}

void jitCopyFree(struct JitCopy* copy) {
	free(copy->code);
	free(copy->origin);
	*copy = (struct JitCopy) { 0 };
}
