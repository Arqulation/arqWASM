/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 * Licensed under the GNU General Public License, version 2 or (at your option) any later version: see LICENSE. */

// The part of the recompiler that is the same for every processor: what a function's instructions take and
// give, which values are the same one (webs), how long each lives, and which get a register.
//
// Time runs in three steps an instruction: it takes its values, a call spoils the registers calls spoil,
// and it gives its results. So a result may have the register of a value taken for the last time.

#include "jit-internal.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

enum {
	MOST_BITS = 1 << 27,        // places by blocks, and
	MOST_NODES = 1 << 22,       // pieces of values: more is no real program's
};

struct Node {                   // a value's stay in one block
	uint32_t parent;            // in the web, while webs are joined
	uint32_t start, end;        // steps, both included
	uint32_t place;
};

struct Work {
	struct Jit j;
	struct Node* nodes;
	size_t nodeCount, nodeRoom;
	uint32_t* blockNodes;       // where each block's nodes for what is alive at its start begin
	uint64_t* in, * out, * takes, * makes;      // a set of places for each block
	uint32_t setWords;
	uint32_t* current;          // each place's node just now
	uint32_t* pieces;           // nodes by web
	uint32_t* calls;            // the instructions that spoil registers
	uint32_t callCount, crossingRoom;
	bool failed;
};

uint32_t jitWords(const union Word* pc) { return wasmWords(pc); }

static bool isBranch(int op) { return (op >= OP_BR && op <= OP_BR_IFNOT) || op >= OP_BR_CMP; }
static bool goesOn(int op) { return op != OP_BR && op != OP_BR_TABLE && !(op >= OP_RETURN && op <= OP_RETURN_N) && op != OP_UNREACHABLE; }

// --- What instructions take and give

static void operand(struct Work* k, uint32_t place, int kind, bool made) {
	struct Jit* const j = &k->j;
	if (j->operandCount == j->operandRoom) {
		size_t const room = j->operandRoom * 2 + 256;
		void* const more = realloc(j->operands, room * sizeof(*j->operands));
		if (!more) {
			k->failed = true;
			return;
		}
		j->operands = more;
		j->operandRoom = room;
	}
	j->operands[j->operandCount++] = (struct Operand) { .place = place, .kind = (uint8_t) kind, .made = made };
}

// The numeric instructions from 0x45 on: what each gives, and what it takes (one or two of a kind)
static const char numeric[] =
	"ii1" "ii2" "ii2" "ii2" "ii2" "ii2" "ii2" "ii2" "ii2" "ii2" "ii2"              // 45 i32 compares
	"il1" "il2" "il2" "il2" "il2" "il2" "il2" "il2" "il2" "il2" "il2"              // 50 i64
	"if2" "if2" "if2" "if2" "if2" "if2" "id2" "id2" "id2" "id2" "id2" "id2"        // 5b f32, 61 f64
	"ii1" "ii1" "ii1" "ii2" "ii2" "ii2" "ii2" "ii2" "ii2" "ii2" "ii2" "ii2" "ii2" "ii2" "ii2" "ii2" "ii2" "ii2"    // 67
	"ll1" "ll1" "ll1" "ll2" "ll2" "ll2" "ll2" "ll2" "ll2" "ll2" "ll2" "ll2" "ll2" "ll2" "ll2" "ll2" "ll2" "ll2"    // 79
	"ff1" "ff1" "ff1" "ff1" "ff1" "ff1" "ff1" "ff2" "ff2" "ff2" "ff2" "ff2" "ff2" "ff2"        // 8b
	"dd1" "dd1" "dd1" "dd1" "dd1" "dd1" "dd1" "dd2" "dd2" "dd2" "dd2" "dd2" "dd2" "dd2"        // 99
	"il1" "if1" "if1" "id1" "id1" "li1" "li1" "lf1" "lf1" "ld1" "ld1"              // a7
	"fi1" "fi1" "fl1" "fl1" "fd1" "di1" "di1" "dl1" "dl1" "df1"                    // b2
	"if1" "ld1" "fi1" "dl1" "ii1" "ii1" "ll1" "ll1" "ll1";                         // bc to c4
static const char saturating[] = "if1" "if1" "id1" "id1" "lf1" "lf1" "ld1" "ld1";
static const char loaded[] = "ilfdiiiillllll", stored[] = "ilfdiilll";

static int kindOf(char c) { return c == 'i' ? KIND_I : c == 'l' ? KIND_L : c == 'f' ? KIND_F : KIND_D; }

static void byTable(struct Work* k, const union Word* pc, const char* row) {
	operand(k, pc->a, kindOf(row[1]), false);
	if (row[2] == '2') {
		operand(k, pc->b, kindOf(row[1]), false);
	}
	operand(k, pc->d, kindOf(row[0]), true);
}

static void describe(struct Work* k, const union Word* pc) {
	struct Jit* const j = &k->j;
	int op = pc->op;
	if (op >= 0x28 + OP_FAR && op <= 0x3e + OP_FAR) {
		op -= OP_FAR;
	}
	if (op == OP_STORE_PAIR) {
		operand(k, pc->a, KIND_I, false);
		operand(k, pc->b, KIND_ANY, false);
		operand(k, pc->d, KIND_ANY, false);
		return;
	}
	if (op <= 0x35) {
		operand(k, pc->a, KIND_I, false);
		operand(k, pc->d, kindOf(loaded[op - 0x28]), true);
		return;
	}
	if (op <= 0x3e) {
		operand(k, pc->a, KIND_I, false);
		operand(k, pc->b, kindOf(stored[op - 0x36]), false);
		return;
	}
	if (op <= 0xc4) {
		byTable(k, pc, numeric + (op - 0x45) * 3);
		return;
	}
	if (op >= OP_SATURATE && op < OP_SATURATE + 8) {
		byTable(k, pc, saturating + (op - OP_SATURATE) * 3);
		return;
	}
	if (op >= OP_BR_CMP) {
		operand(k, pc->a, KIND_I, false);
		if (op < OP_BR_CMP_IMM) {
			operand(k, pc->b, KIND_I, false);
		}
		return;
	}
	if (op >= OP_I32_IMM) {
		operand(k, pc->a, KIND_I, false);
		operand(k, pc->d, KIND_I, true);
		return;
	}
	switch (op) {
	case OP_MOVE:
		operand(k, pc->a, KIND_ANY, false);
		operand(k, pc->d, KIND_ANY, true);
		break;
	case OP_CONST: case OP_GLOBAL_GET:
		operand(k, pc->d, KIND_ANY, true);
		break;
	case OP_BR_IF: case OP_BR_IFNOT: case OP_BR_TABLE:
		operand(k, pc->a, KIND_I, false);
		break;
	case OP_RETURN_1: case OP_GLOBAL_SET64:
		operand(k, pc->a, KIND_ANY, false);
		break;
	case OP_GLOBAL_SET32:
		operand(k, pc->a, KIND_ANY, false);
		break;
	case OP_RETURN_N:
		for (uint32_t i = 0; i < pc->b; i++) {
			operand(k, pc->a + i, KIND_HOME, false);
		}
		break;
	case OP_CALL: case OP_CALL_INDIRECT: {
		uint32_t params, results;
		if (op == OP_CALL) {
			params = j->w->functions[pc[1].lo].params;
			results = j->w->functions[pc[1].lo].results;
		} else {
			params = j->w->types[pc[1].lo].paramCount;
			results = j->w->types[pc[1].lo].resultCount;
			operand(k, pc->a, KIND_I, false);
		}
		for (uint32_t i = 0; i < params; i++) {
			operand(k, pc->d + i, KIND_HOME, false);
		}
		for (uint32_t i = 0; i < results; i++) {
			operand(k, pc->d + i, KIND_HOME, true);
		}
		j->calls = true;
		break;
	}
	case OP_SELECT:
		operand(k, pc->a, KIND_ANY, false);
		operand(k, pc->b, KIND_ANY, false);
		operand(k, (uint32_t) pc[1].lo, KIND_I, false);
		operand(k, pc->d, KIND_ANY, true);
		break;
	case OP_REF_NULL:
		operand(k, pc->a, KIND_L, false);
		operand(k, pc->d, KIND_I, true);
		break;
	case OP_MEMORY_SIZE:
		operand(k, pc->d, KIND_I, true);
		break;
	// The rest are done in C (wasmBulk), on the frame
	case OP_MEMORY_GROW: case OP_TABLE_GET:
		operand(k, pc->a, KIND_HOME, false);
		operand(k, pc->d, KIND_HOME, true);
		j->calls = true;
		break;
	case OP_TABLE_SIZE:
		operand(k, pc->d, KIND_HOME, true);
		j->calls = true;
		break;
	case OP_TABLE_GROW:
		operand(k, pc->a, KIND_HOME, false);
		operand(k, pc->b, KIND_HOME, false);
		operand(k, pc->d, KIND_HOME, true);
		j->calls = true;
		break;
	case OP_TABLE_SET:
		operand(k, pc->a, KIND_HOME, false);
		operand(k, pc->d, KIND_HOME, false);
		j->calls = true;
		break;
	case OP_MEMORY_INIT: case OP_MEMORY_COPY: case OP_MEMORY_FILL: case OP_TABLE_FILL: case OP_TABLE_COPY: case OP_TABLE_INIT:
		operand(k, pc->a, KIND_HOME, false);
		operand(k, pc->b, KIND_HOME, false);
		operand(k, pc->d, KIND_HOME, false);
		j->calls = true;
		break;
	case OP_DATA_DROP: case OP_ELEM_DROP:
		j->calls = true;
		break;
	default:
		break;                  // OP_BR, OP_RETURN, OP_UNREACHABLE
	}
}

// Whether registers that calls spoil are spoilt
static bool spoils(const union Word* pc) {
	return pc->op == OP_CALL || pc->op == OP_CALL_INDIRECT || (pc->op >= OP_MEMORY_GROW && pc->op <= OP_ELEM_DROP);
}

// --- Blocks

uint32_t jitBranchCount(const union Word* pc) { return pc->op == OP_BR_TABLE ? (uint32_t) pc[1].lo + 1 : isBranch(pc->op) ? 1 : 0; }
uint32_t jitBranchTarget(const union Word* pc, uint32_t at, uint32_t which) {
	return at + (uint32_t) (pc->op == OP_BR_TABLE ? pc[2 + which].lo : pc[1].lo);
}

// How often each block runs: eight times as often for each loop it is in, by half for each branch that may
// jump over it, and far less if what is jumped over calls something. Lasts has the end of each block's loop.
static bool guess(struct Jit* j, const uint32_t* lasts) {
	uint32_t* const calls = calloc(j->blockCount + 1, sizeof(*calls));     // how many blocks before each call
	double* const change = calloc(j->blockCount + 1, sizeof(*change));     // of the power of 2, from each block on
	uint32_t* const loops = malloc((j->blockCount + 1) * sizeof(*loops));  // the ends of those a block is in
	bool const good = calls && change && loops;
	for (uint32_t b = 0; good && b < j->blockCount; b++) {
		bool found = false;
		for (uint32_t i = j->blocks[b].first; i < j->blocks[b].end; i++) {
			found |= spoils(j->insts[i].pc);
		}
		calls[b + 1] = calls[b] + found;
	}
	uint32_t depth = 0;
	for (uint32_t b = 0; good && b < j->blockCount; b++) {
		while (depth && loops[depth - 1] <= b) {
			depth--;
		}
		if (lasts[b]) {
			// (One that ends after the loop it is in ends with it)
			loops[depth] = depth && loops[depth - 1] < lasts[b] ? loops[depth - 1] : lasts[b];
			change[b] += 3;
			change[loops[depth++]] -= 3;
		}
		uint32_t const at = j->insts[j->blocks[b].end - 1].at;
		const union Word* const pc = j->code + at;
		if (!j->blocks[b].reached || pc->op == OP_BR_TABLE || !jitBranchCount(pc)) {
			continue;
		}
		uint32_t const to = j->blockAt[jitBranchTarget(pc, at, 0)];
		// (A way out of a loop is seldom taken)
		if (to > b + 1 && (!depth || to <= loops[depth - 1])) {
			double const less = calls[to] > calls[b + 1] ? 5 : 1;
			change[b + 1] -= less;
			change[to] += less;
		}
	}
	double power = 0;
	for (uint32_t b = 0; good && b < j->blockCount; b++) {
		power += change[b];
		j->blocks[b].weight = ldexp(1, (int) (power < -20 ? -20 : power > 24 ? 24 : power));
	}
	free(calls);
	free(change);
	free(loops);
	return good;
}

// WebAssembly's branches back only go to the start of a loop they are in, so the blocks before one in the
// code are all that need looking at
static void findBefore(struct Jit* j) {
	for (uint32_t b = 1; b < j->blockCount; b++) {
		j->blocks[b].before = NO_WEB;
	}
	for (uint32_t b = 0; b < j->blockCount; b++) {
		uint32_t const at = j->insts[j->blocks[b].end - 1].at, ways = jitBranchCount(j->insts[j->blocks[b].end - 1].pc);
		for (uint32_t i = 0; j->blocks[b].reached && i <= ways; i++) {
			if (i == ways && !goesOn(j->code[at].op)) {
				break;
			}
			uint32_t const to = i == ways ? b + 1 : j->blockAt[jitBranchTarget(j->code + at, at, i)];
			if (to <= b) {
				continue;
			}
			uint32_t a = j->blocks[to].before, c = b;
			while (a != NO_WEB && a != c) {
				if (a > c) {
					a = j->blocks[a].before;
				} else {
					c = j->blocks[c].before;
				}
			}
			j->blocks[to].before = c;
		}
	}
}

static bool findBlocks(struct Work* k) {
	struct Jit* const j = &k->j;
	bool* const starts = calloc(j->words + 1, 1);
	j->blockAt = malloc((j->words + 1) * sizeof(*j->blockAt));
	if (!starts || !j->blockAt) {
		free(starts);
		return false;
	}
	starts[0] = true;
	for (uint32_t at = 0; at < j->words; at += jitWords(j->code + at)) {
		const union Word* const pc = j->code + at;
		j->instCount++;
		for (uint32_t i = 0; i < jitBranchCount(pc); i++) {
			starts[jitBranchTarget(pc, at, i)] = true;
		}
		if (jitBranchCount(pc) || !goesOn(pc->op)) {
			starts[at + jitWords(pc)] = true;
		}
	}
	for (uint32_t at = 0; at < j->words; at++) {
		j->blockAt[at] = starts[at] ? j->blockCount++ : NO_WEB;
	}
	free(starts);
	j->insts = calloc(j->instCount + 1, sizeof(*j->insts));
	j->blocks = calloc(j->blockCount + 1, sizeof(*j->blocks));
	uint32_t* const todo = malloc((j->blockCount + 1) * sizeof(*todo));
	if (!j->insts || !j->blocks || !todo) {
		free(todo);
		return false;
	}
	uint32_t n = 0, block = 0;
	for (uint32_t at = 0; at < j->words; at += jitWords(j->code + at), n++) {
		if (j->blockAt[at] != NO_WEB) {
			block = j->blockAt[at];
			j->blocks[block].first = n;
		}
		j->insts[n].at = at;
		j->insts[n].pc = j->code + at;
		j->insts[n].block = block;
		j->blocks[block].end = n + 1;
	}
	// Which can be reached
	uint32_t count = 1;
	todo[0] = 0;
	j->blocks[0].reached = true;
	while (count) {
		uint32_t const b = todo[--count], last = j->blocks[b].end - 1, at = j->insts[last].at;
		const union Word* const pc = j->code + at;
		uint32_t const ways = jitBranchCount(pc);
		for (uint32_t i = 0; i <= ways; i++) {
			if (i == ways && !goesOn(pc->op)) {
				break;
			}
			uint32_t const to = i == ways ? b + 1 : j->blockAt[jitBranchTarget(pc, at, i)];
			if (!j->blocks[to].reached) {
				j->blocks[to].reached = true;
				todo[count++] = to;
			}
		}
	}
	free(todo);
	// A loop is from where a branch back goes to the last one that goes there
	uint32_t* const lasts = calloc(j->blockCount, sizeof(*lasts));
	if (!lasts) {
		return false;
	}
	for (uint32_t b = 0; b < j->blockCount; b++) {
		uint32_t const at = j->insts[j->blocks[b].end - 1].at;
		for (uint32_t i = 0; j->blocks[b].reached && i < jitBranchCount(j->code + at); i++) {
			uint32_t const to = jitBranchTarget(j->code + at, at, i);
			if (to <= at) {
				lasts[j->blockAt[to]] = b + 1;
			}
		}
	}
	for (uint32_t b = 0; b < j->blockCount; b++) {
		j->blocks[b].loopEnd = lasts[b];
	}
	bool const good = guess(j, lasts);
	findBefore(j);
	free(lasts);
	return good;
}

// --- Webs

static bool has(const uint64_t* set, uint32_t place) { return set[place >> 6] >> (place & 63) & 1; }
// (The places past the function's own are only used inside a block)
static void put(uint64_t* set, uint32_t place) { set[place >> 6] |= 1ull << (place & 63); }

static void findAlive(struct Work* k) {
	struct Jit* const j = &k->j;
	uint32_t const n = k->setWords;
	for (uint32_t b = 0; b < j->blockCount; b++) {
		for (uint32_t i = j->blocks[b].first; j->blocks[b].reached && i < j->blocks[b].end; i++) {
			const struct Inst* const in = &j->insts[i];
			for (uint32_t o = 0; o < in->operandCount; o++) {
				const struct Operand* const p = &j->operands[in->operands + o];
				if (p->place >= j->ownFrame) {
					continue;
				}
				if (p->made) {
					put(k->makes + b * n, p->place);
				} else if (!has(k->makes + b * n, p->place)) {
					put(k->takes + b * n, p->place);
				}
			}
		}
	}
	for (bool changed = true; changed;) {
		changed = false;
		for (uint32_t b = j->blockCount; b--;) {
			if (!j->blocks[b].reached) {
				continue;
			}
			uint32_t const at = j->insts[j->blocks[b].end - 1].at;
			const union Word* const pc = j->code + at;
			uint64_t* const out = k->out + (size_t) b * n, * const in = k->in + (size_t) b * n;
			uint32_t const ways = jitBranchCount(pc);
			for (uint32_t i = 0; i <= ways; i++) {
				if (i == ways && !goesOn(pc->op)) {
					break;
				}
				const uint64_t* const next = k->in + (size_t) (i == ways ? b + 1 : j->blockAt[jitBranchTarget(pc, at, i)]) * n;
				for (uint32_t s = 0; s < n; s++) {
					out[s] |= next[s];
				}
			}
			for (uint32_t s = 0; s < n; s++) {
				uint64_t const now = k->takes[(size_t) b * n + s] | (out[s] & ~k->makes[(size_t) b * n + s]);
				changed |= now != in[s];
				in[s] = now;
			}
		}
	}
}

static uint32_t newNode(struct Work* k, uint32_t place, uint32_t start) {
	if (k->nodeCount == k->nodeRoom) {
		size_t const room = k->nodeRoom * 2 + 1024;
		void* const more = room <= MOST_NODES * 2 ? realloc(k->nodes, room * sizeof(*k->nodes)) : NULL;
		if (!more) {
			k->failed = true;
			return 0;
		}
		k->nodes = more;
		k->nodeRoom = room;
	}
	k->nodes[k->nodeCount] = (struct Node) { (uint32_t) k->nodeCount, start, start, place };
	return (uint32_t) k->nodeCount++;
}

static uint32_t rootOf(struct Node* nodes, uint32_t n) {
	while (nodes[n].parent != n) {
		n = nodes[n].parent = nodes[nodes[n].parent].parent;
	}
	return n;
}

static void join(struct Work* k, uint32_t a, uint32_t b) {
	a = rootOf(k->nodes, a);
	b = rootOf(k->nodes, b);
	k->nodes[a > b ? a : b].parent = a < b ? a : b;
}

static bool findWebs(struct Work* k) {
	struct Jit* const j = &k->j;
	uint32_t const n = k->setWords;
	newNode(k, 0, 0);           // (so that 0 is none's)
	for (uint32_t b = 0; b < j->blockCount && !k->failed; b++) {
		k->blockNodes[b] = (uint32_t) k->nodeCount;
		for (uint32_t s = 0; s < n; s++) {
			for (uint64_t left = k->in[(size_t) b * n + s]; left; left &= left - 1) {
				newNode(k, s * 64 + (uint32_t) __builtin_ctzll(left), j->blocks[b].first * 3);
			}
		}
	}
	k->blockNodes[j->blockCount] = (uint32_t) k->nodeCount;
	for (uint32_t b = 0; b < j->blockCount && !k->failed; b++) {
		if (!j->blocks[b].reached) {
			continue;
		}
		for (uint32_t i = k->blockNodes[b]; i < k->blockNodes[b + 1]; i++) {
			k->current[k->nodes[i].place] = i;
		}
		for (uint32_t i = j->blocks[b].first; i < j->blocks[b].end; i++) {
			const struct Inst* const in = &j->insts[i];
			for (uint32_t o = 0; o < in->operandCount; o++) {
				struct Operand* const p = &j->operands[in->operands + o];
				if (p->made) {
					k->current[p->place] = newNode(k, p->place, i * 3 + 2);
				} else {
					k->nodes[k->current[p->place]].end = i * 3;
				}
				p->web = k->current[p->place];
			}
		}
		uint32_t const at = j->insts[j->blocks[b].end - 1].at, ways = jitBranchCount(j->insts[j->blocks[b].end - 1].pc);
		for (uint32_t i = 0; i <= ways && !k->failed; i++) {
			if (i == ways && !goesOn(j->code[at].op)) {
				break;
			}
			uint32_t const next = i == ways ? b + 1 : j->blockAt[jitBranchTarget(j->code + at, at, i)];
			for (uint32_t m = k->blockNodes[next]; m < k->blockNodes[next + 1]; m++) {
				uint32_t const from = k->current[k->nodes[m].place];
				k->nodes[from].end = (j->blocks[b].end - 1) * 3 + 2;
				join(k, from, m);
			}
		}
	}
	if (k->failed) {
		return false;
	}
	// Webs, numbered in the order of their first nodes, and their nodes together
	uint32_t* const number = calloc(k->nodeCount, sizeof(*number));
	for (uint32_t i = 1; number && i < k->nodeCount; i++) {
		uint32_t const root = rootOf(k->nodes, i);
		number[i] = root == i ? j->webCount++ : number[root];
	}
	j->webs = calloc(j->webCount * 2 + 1, sizeof(*j->webs));       // (with room for pointers)
	k->pieces = malloc(k->nodeCount * sizeof(*k->pieces));
	if (!number || !j->webs || !k->pieces) {
		free(number);
		return false;
	}
	for (uint32_t i = 1; i < k->nodeCount; i++) {
		j->webs[number[i]].pieceCount++;
	}
	uint32_t at = 0;
	for (uint32_t i = 0; i < j->webCount; i++) {
		j->webs[i].pieces = at;
		j->webs[i].reg = -1;
		j->webs[i].alike = NO_WEB;
		j->webs[i].pointer = NO_WEB;
		j->webs[i].clean = true;
		at += j->webs[i].pieceCount;
		j->webs[i].pieceCount = 0;
	}
	for (uint32_t i = 1; i < k->nodeCount; i++) {
		struct Web* const web = &j->webs[number[i]];
		k->pieces[web->pieces + web->pieceCount++] = i;
		web->length += k->nodes[i].end - k->nodes[i].start + 1;
		web->place = k->nodes[i].place;
	}
	for (uint32_t i = 0; i < j->instCount; i++) {
		for (uint32_t o = 0; j->blocks[j->insts[i].block].reached && o < j->insts[i].operandCount; o++) {
			struct Operand* const p = &j->operands[j->insts[i].operands + o];
			p->web = number[p->web];
		}
	}
	for (uint32_t i = k->blockNodes[0]; i < k->blockNodes[1]; i++) {
		j->entry[k->nodes[i].place] = number[i];
		j->webs[number[i]].makers++;
		j->webs[number[i]].clean = false;
	}
	free(number);
	return true;
}

// --- Registers

static bool isMemory(int op) { return op <= 0x3e || op == OP_STORE_PAIR || (op >= 0x28 + OP_FAR && op <= 0x3e + OP_FAR); }

// Which webs have 64 bits. One whose kind nothing tells is as what it is moved to or from is; and if that
// doesn't tell either and it comes from elsewhere, it may have them
static void findWide(struct Jit* j) {
	enum { UNKNOWN, NARROW, WIDE };
	uint8_t* const kinds = calloc(j->webCount + 1, 1);
	for (uint32_t i = 0; i < j->webCount; i++) {
		j->webs[i].wide = true;         // (for want of memory too)
	}
	for (int pass = 0; kinds && pass < 2; pass++) {
		for (uint32_t i = 0; i < j->instCount; i++) {
			const struct Inst* const in = &j->insts[i];
			for (uint32_t o = 0; j->blocks[in->block].reached && o < in->operandCount; o++) {
				const struct Operand* const p = &j->operands[in->operands + o];
				uint8_t* const kind = &kinds[p->web];
				if (pass == 0) {
					*kind = p->kind == KIND_L || p->kind == KIND_D ? WIDE : *kind == UNKNOWN && (p->kind == KIND_I || p->kind == KIND_F) ? NARROW : *kind;
					j->webs[p->web].whole |= !p->made && p->kind != KIND_I && p->kind != KIND_F;
				} else if (pass == 1 && p->made && *kind == UNKNOWN && in->pc->op != OP_MOVE && in->pc->op != OP_SELECT && (in->pc->op != OP_CONST || in->pc[1].whole >> 32)) {
					*kind = WIDE;
				}
			}
		}
		for (uint32_t i = 0; pass == 1 && i < j->frame; i++) {
			if (j->entry[i] != NO_WEB && kinds[j->entry[i]] == UNKNOWN) {
				kinds[j->entry[i]] = WIDE;
			}
		}
	}
	for (bool more = kinds != NULL; more;) {
		more = false;
		for (uint32_t i = 0; i < j->instCount; i++) {
			const struct Inst* const in = &j->insts[i];
			if (!j->blocks[in->block].reached || (in->pc->op != OP_MOVE && in->pc->op != OP_SELECT)) {
				continue;
			}
			const struct Operand* const p = &j->operands[in->operands];
			uint8_t* const d = &kinds[p[in->operandCount - 1].web];
			for (uint32_t o = 0; o < (in->pc->op == OP_MOVE ? 1u : 2u); o++) {
				uint8_t* const a = &kinds[p[o].web];
				if ((*a == WIDE && *d == UNKNOWN) || (*d == WIDE && *a == UNKNOWN)) {
					*a = *d = WIDE;
					more = true;
				}
			}
		}
	}
	for (uint32_t i = 0; kinds && i < j->webCount; i++) {
		j->webs[i].wide = kinds[i] == WIDE;
	}
	free(kinds);
}

// What each web would gain by a register, and of which kind
static void weigh(struct Work* k) {
	struct Jit* const j = &k->j;
	double* const floats = calloc(j->webCount + 1, sizeof(*floats));
	if (!floats) {
		k->failed = true;
		return;
	}
	for (uint32_t i = 0; i < j->instCount; i++) {
		const struct Inst* const in = &j->insts[i];
		const union Word* const pc = in->pc;
		if (!j->blocks[in->block].reached) {
			continue;
		}
		for (uint32_t o = 0; o < in->operandCount; o++) {
			const struct Operand* const p = &j->operands[in->operands + o];
			struct Web* const web = &j->webs[p->web];
			if (p->made) {
				web->makers++;
				web->constant = pc->op == OP_CONST;
				web->number = pc[1].whole;
				web->clean &= p->kind == KIND_I;
			} else {
				web->uses++;
			}
		}
		if (pc->op == OP_MOVE || pc->op == OP_SELECT) {
			uint32_t const a = j->operands[in->operands].web, d = j->operands[in->operands + in->operandCount - 1].web;
			j->webs[a].alike = d;
			j->webs[d].alike = a;
		}
	}
	for (uint32_t i = 0; i < j->instCount; i++) {
		const struct Inst* const in = &j->insts[i];
		if (!j->blocks[in->block].reached) {
			continue;
		}
		double const weight = j->blocks[in->block].weight;
		for (uint32_t o = 0; o < in->operandCount; o++) {
			const struct Operand* const p = &j->operands[in->operands + o];
			struct Web* const web = &j->webs[p->web];
			web->constant &= web->makers == 1;
			// (A constant address goes into the load itself, and making a constant is no gain)
			// (Nor is it for a zero that is stored)
			bool const free = p->kind == KIND_HOME || (web->constant && !web->number && o >= 1 && isMemory(in->pc->op)) || (web->constant && (p->made || (o == 0 && isMemory(in->pc->op))));
			web->weight += free ? 0 : weight;
			floats[p->web] += p->kind == KIND_F || p->kind == KIND_D ? weight : p->kind == KIND_I || p->kind == KIND_L ? -weight : 0;
		}
	}
	// One that is only moved about goes with what it is moved to or from
	for (int pass = 0; pass < 2; pass++) {
		for (uint32_t i = 0; i < j->webCount; i++) {
			struct Web* const web = &j->webs[pass ? j->webCount - 1 - i : i];
			double* const mine = &floats[web - j->webs];
			if (*mine == 0 && web->alike != NO_WEB) {
				*mine = floats[web->alike];
			}
			web->floating = *mine > 0;
		}
	}
	free(floats);
	if (jitNarrow) {
		findWide(j);
		for (uint32_t i = 0; i < j->webCount; i++) {
			j->webs[i].floating |= j->webs[i].wide;
		}
	}
}

// Gives webs that are often addresses with a number to add a second one, which is where they point to in the
// computer's memory: the loads and stores then need no instruction to add. It lives where the first does.
static void addPointers(struct Work* k) {
	struct Jit* const j = &k->j;
	if (!jitPointers || j->w->memoryMin != j->w->memoryMax) {
		return;
	}
	double* const gains = calloc(j->webCount + 1, sizeof(*gains));
	for (uint32_t i = 0; gains && i < j->instCount; i++) {
		const struct Inst* const in = &j->insts[i];
		const union Word* const pc = in->pc;
		if (!j->blocks[in->block].reached) {
			continue;
		}
		double const weight = j->blocks[in->block].weight;
		int const op = pc->op, near = op >= 0x28 + OP_FAR && op <= 0x3e + OP_FAR ? op - OP_FAR : op;
		if (op == OP_STORE_PAIR || (near <= 0x3e && (near != op || (near <= 0x35 ? pc->b : pc->d)))) {
			gains[j->operands[in->operands].web] += weight;
		}
		for (uint32_t o = 0; o < in->operandCount; o++) {
			gains[j->operands[in->operands + o].web] -= j->operands[in->operands + o].made ? weight : 0;
		}
	}
	uint32_t const count = j->webCount;
	for (uint32_t i = 0; gains && i < j->frame; i++) {
		if (j->entry[i] != NO_WEB) {
			gains[j->entry[i]] -= j->blocks[0].weight;
		}
	}
	for (uint32_t i = 0; gains && i < count; i++) {
		if (gains[i] <= 0 || j->webs[i].floating || j->webs[i].constant) {
			continue;
		}
		struct Web* const web = &j->webs[j->webCount];
		*web = j->webs[i];
		web->weight = gains[i];
		web->alike = web->pointer = NO_WEB;
		web->isPointer = true;
		web->number = i;
		web->uses = 1;
		j->webs[i].pointer = j->webCount++;
	}
	free(gains);
}

struct Choice {
	double gain;
	uint32_t web;
};

static int byGain(const void* a, const void* b) {
	const struct Choice* const x = a, * const y = b;
	return x->gain > y->gain ? -1 : x->gain < y->gain ? 1 : x->web < y->web ? -1 : x->web > y->web;
}

// Over the steps from start to end: whether any is taken, or takes them
static bool taken(const uint64_t* steps, uint32_t start, uint32_t end) {
	for (uint32_t i = start >> 6; i <= end >> 6; i++) {
		uint64_t const mask = (i == start >> 6 ? ~0ull << (start & 63) : ~0ull) & (i == end >> 6 ? ~0ull >> (63 - (end & 63)) : ~0ull);
		if (steps[i] & mask) {
			return true;
		}
	}
	return false;
}

static void take(uint64_t* steps, uint32_t start, uint32_t end) {
	for (uint32_t i = start >> 6; i <= end >> 6; i++) {
		steps[i] |= (i == start >> 6 ? ~0ull << (start & 63) : ~0ull) & (i == end >> 6 ? ~0ull >> (63 - (end & 63)) : ~0ull);
	}
}

static bool fits(const struct Work* k, const struct Web* web, const uint64_t* steps) {
	for (uint32_t i = 0; i < web->pieceCount; i++) {
		const struct Node* const n = &k->nodes[k->pieces[web->pieces + i]];
		if (taken(steps, n->start, n->end)) {
			return false;
		}
	}
	return true;
}

// The first call from an instruction on, by its number among them
static uint32_t callFrom(const struct Work* k, uint32_t inst) {
	uint32_t low = 0, high = k->callCount;
	while (low < high) {
		uint32_t const middle = (low + high) / 2;
		if (k->calls[middle] < inst) {
			low = middle + 1;
		} else {
			high = middle;
		}
	}
	return low;
}

// What it takes to put a web away and back for the calls it is alive over
static double crossingCost(const struct Work* k, const struct Web* web) {
	double cost = 0;
	for (uint32_t i = 0; i < web->pieceCount; i++) {
		const struct Node* const n = &k->nodes[k->pieces[web->pieces + i]];
		for (uint32_t c = callFrom(k, (n->start + 1) / 3); c < k->callCount && k->calls[c] * 3 + 1 <= n->end; c++) {
			cost += 2 * k->j.blocks[k->j.insts[k->calls[c]].block].weight;
		}
	}
	return cost;
}

static void addCrossings(struct Work* k, const struct Web* web) {
	struct Jit* const j = &k->j;
	for (uint32_t i = 0; i < web->pieceCount; i++) {
		const struct Node* const n = &k->nodes[k->pieces[web->pieces + i]];
		for (uint32_t c = callFrom(k, (n->start + 1) / 3); c < k->callCount && k->calls[c] * 3 + 1 <= n->end; c++) {
			if (j->crossingCount == k->crossingRoom) {
				uint32_t const room = k->crossingRoom * 2 + 256;
				void* const more = realloc(j->crossings, room * sizeof(*j->crossings));
				if (!more) {
					k->failed = true;
					return;
				}
				j->crossings = more;
				k->crossingRoom = room;
			}
			j->crossings[j->crossingCount++] = (struct Crossing) { k->calls[c], (uint32_t) (web - j->webs) };
		}
	}
}

static int byInst(const void* a, const void* b) {
	const struct Crossing* const x = a, * const y = b;
	return x->inst != y->inst ? x->inst < y->inst ? -1 : 1 : x->web < y->web ? -1 : x->web > y->web;
}

// The webs that gain most for the time they take choose first
static void giveRegisters(struct Work* k) {
	struct Jit* const j = &k->j;
	size_t const each = j->instCount * 3 / 64 + 1;
	uint64_t* const steps = calloc(each * JIT_REGISTERS * 2, sizeof(*steps));
	struct Choice* const order = malloc((j->webCount + 1) * sizeof(*order));
	k->calls = malloc((j->instCount + 1) * sizeof(*k->calls));
	if (!steps || !order || !k->calls) {
		k->failed = true;
		free(steps);
		free(order);
		return;
	}
	for (uint32_t i = 0; i < j->instCount; i++) {
		if (j->blocks[j->insts[i].block].reached && spoils(j->insts[i].pc)) {
			k->calls[k->callCount++] = i;
		}
	}
	uint32_t count = 0;
	for (uint32_t i = 0; i < j->webCount; i++) {
		if (j->webs[i].weight > 0) {
			order[count++] = (struct Choice) { j->webs[i].weight / (j->webs[i].length + 2), i };
		}
	}
	qsort(order, count, sizeof(*order), byGain);
	for (uint32_t i = 0; i < count; i++) {
		struct Web* const web = &j->webs[order[i].web];
		uint64_t* const mine = steps + (web->floating ? each * JIT_REGISTERS : 0);
		int const registers = web->floating ? jitFloating.count : jitGeneral.count - (j->frame > jitNear);
		// Alive over calls, it had better have a register that stays; or else, if that is still a gain, one
		// that is put away for each
		int const kept = web->floating ? jitFloating.kept : jitGeneral.kept;
		double const cost = crossingCost(k, web) * (web->isPointer ? 0.5 : 1);
		int const first = cost > 0 ? kept : 0, last = cost > 0 && cost < web->weight ? registers + kept : registers;
		if (web->alike != NO_WEB && j->webs[web->alike].reg >= first && j->webs[web->alike].floating == web->floating && fits(k, web, mine + each * (size_t) j->webs[web->alike].reg)) {
			web->reg = j->webs[web->alike].reg;
		}
		for (int n = first; n < last && web->reg < 0; n++) {
			int const r = n % registers;
			web->reg = (int8_t) (fits(k, web, mine + each * (size_t) r) ? r : -1);
		}
		for (uint32_t p = 0; web->reg >= 0 && p < web->pieceCount; p++) {
			const struct Node* const n = &k->nodes[k->pieces[web->pieces + p]];
			take(mine + each * (size_t) web->reg, n->start, n->end);
		}
		if (web->reg >= 0 && web->reg < kept && cost > 0) {
			addCrossings(k, web);
		}
	}
	free(steps);
	free(order);
	if (j->crossingCount) {
		qsort(j->crossings, j->crossingCount, sizeof(*j->crossings), byInst);
	}
}

// --- All of it

static bool describeAll(struct Work* k) {
	struct Jit* const j = &k->j;
	j->operandCount = 0;
	for (uint32_t i = 0; i < j->instCount && !k->failed; i++) {
		j->insts[i].operands = (uint32_t) j->operandCount;
		describe(k, j->insts[i].pc);
		j->insts[i].operandCount = (uint32_t) j->operandCount - j->insts[i].operands;
	}
	return !k->failed;
}

// Whether it does nothing but make its result
static bool onlyMakes(int op) {
	bool const mayTrap = (op >= 0x6d && op <= 0x70) || (op >= 0x7f && op <= 0x82) || (op >= 0xa8 && op <= 0xab) || (op >= 0xae && op <= 0xb1);
	return (op >= 0x45 && op <= 0xc4 && !mayTrap) || op == OP_MOVE || op == OP_CONST || op == OP_SELECT || op == OP_GLOBAL_GET || op == OP_MEMORY_SIZE ||
		op == OP_REF_NULL || (op >= OP_SATURATE && op < OP_BR_CMP);
}

// Takes out what makes something nothing takes
static void leaveOut(struct Work* k) {
	static const union Word nothing = { .op = OP_NOTHING };
	struct Jit* const j = &k->j;
	bool* const passing = malloc(j->frame - j->ownFrame + 1);
	for (uint32_t b = 0; passing && b < j->blockCount; b++) {
		if (!j->blocks[b].reached) {
			continue;
		}
		uint64_t* const alive = k->out + (size_t) b * k->setWords;
		memset(passing, 0, j->frame - j->ownFrame);
		for (uint32_t i = j->blocks[b].end; i-- > j->blocks[b].first;) {
			struct Inst* const in = &j->insts[i];
			const struct Operand* const p = &j->operands[in->operands];
			uint32_t const to = in->operandCount ? p[in->operandCount - 1].place : 0;
			if ((onlyMakes(in->pc->op) || in->safe) && !(to < j->ownFrame ? has(alive, to) : passing[to - j->ownFrame])) {
				in->pc = &nothing;
				continue;
			}
			for (uint32_t o = 0; o < in->operandCount; o++) {
				if (p[o].place >= j->ownFrame) {
					passing[p[o].place - j->ownFrame] = !p[o].made;     // (never both made and taken)
				} else if (p[o].made) {
					alive[p[o].place >> 6] &= ~(1ull << (p[o].place & 63));
				}
			}
			for (uint32_t o = 0; o < in->operandCount; o++) {
				if (!p[o].made && p[o].place < j->ownFrame) {
					put(alive, p[o].place);
				}
			}
		}
	}
	free(passing);
}

static bool compile(struct JitCode* c, struct Wasm* w, const struct Function* f, const struct JitCopy* copy, bool better) {
	struct Work k = { .j = { .w = w, .f = f, .copy = copy, .code = f->code, .words = f->words, .frame = f->frame } };
	struct Jit* const j = &k.j;
	if (copy) {
		j->code = copy->code;
		j->words = copy->words;
		j->frame = copy->frame;
	}
	bool good = j->frame <= JIT_PLACES && j->words && findBlocks(&k);
	k.setWords = j->frame / 64 + 1;
	good = good && (uint64_t) j->blockCount * k.setWords * 64 <= MOST_BITS && j->instCount < 1 << 28;
	if (good) {
		size_t const sets = (size_t) j->blockCount * k.setWords;
		k.in = calloc(sets * 4, sizeof(*k.in));
		k.current = calloc(j->frame + 1, sizeof(*k.current));
		k.blockNodes = calloc(j->blockCount + 1, sizeof(*k.blockNodes));
		j->entry = malloc((j->frame + 1) * sizeof(*j->entry));
		good = k.in && k.current && k.blockNodes && j->entry;
		if (good) {
			k.out = k.in + sets;
			k.takes = k.out + sets;
			k.makes = k.takes + sets;
			memset(j->entry, 0xff, (j->frame + 1) * sizeof(*j->entry));
		}
	}
	good = good && describeAll(&k);
	j->ownFrame = j->frame;
	if (good && better) {
		findAlive(&k);
		good = jitBetter(j, k.out, k.setWords);
		uint32_t* const more = good ? realloc(k.current, (j->frame + 1) * sizeof(*k.current)) : NULL;
		k.current = more ? more : k.current;
		uint32_t* const entry = good ? realloc(j->entry, (j->frame + 1) * sizeof(*j->entry)) : NULL;
		j->entry = entry ? entry : j->entry;
		if (entry) {
			memset(j->entry, 0xff, (j->frame + 1) * sizeof(*j->entry));
		}
		good = more && entry && describeAll(&k);
		memset(k.in, 0, (size_t) j->blockCount * k.setWords * 4 * sizeof(*k.in));
		if (good) {
			findAlive(&k);
			leaveOut(&k);
			memset(k.in, 0, (size_t) j->blockCount * k.setWords * 4 * sizeof(*k.in));
			good = describeAll(&k);
		}
	}
	if (good) {
		findAlive(&k);
		good = findWebs(&k);
	}
	if (good) {
		weigh(&k);
		addPointers(&k);
		giveRegisters(&k);
		good = !k.failed && backendFunction(c, j);
	}
	free(k.nodes);
	free(k.blockNodes);
	free(k.in);
	free(k.current);
	free(k.pieces);
	free(k.calls);
	free(j->crossings);
	free(j->insts);
	free(j->blockAt);
	free(j->blocks);
	free(j->operands);
	free(j->webs);
	free(j->entry);
	return good;
}

bool wasmJitCompile(struct Wasm* w) {
	struct JitCode* const c = backendBegin(w);
	bool good = c != NULL;
	uint32_t room = jitCopyRoom(w);
	for (uint32_t i = w->importedFunctions; good && i < w->functionCount; i++) {
		const struct Function* const f = &w->functions[i];
		struct JitCopy copy;
		bool const copied = room && jitInline(w, f, &copy);
		bool const fits = copied && copy.words <= room;
		// (With others in it, it is seldom run as it is)
		good = compile(c, w, f, NULL, !fits);
		if (good && fits) {
			room -= copy.words;
			compile(c, w, f, &copy, true);      // (or it stays as it is)
		}
		if (copied) {
			jitCopyFree(&copy);
		}
	}
	if (!good || !backendEnd(c)) {
		backendFree(c);
		return false;
	}
	w->jit = c;
	return true;
}

void wasmJitFree(struct Wasm* w) {
	backendFree(w->jit);
	w->jit = NULL;
}

enum WasmTrap wasmJitRun(struct Wasm* w, const struct Function* f) { return backendRun(w->jit, f); }
