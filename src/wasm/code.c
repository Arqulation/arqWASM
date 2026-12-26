/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 * Licensed under the GNU General Public License, version 2 or (at your option) any later version: see LICENSE. */

// A function's body checked (the specification's validation algorithm, its appendix A.3) and translated,
// in one pass, into the interpreter's code.
//
// WebAssembly works on a stack; the interpreter's code names places in the function's frame instead. As
// every value's height on the stack is known here, each height has a place of its own, after the locals.
// A local or a constant that is pushed isn't copied there until something needs it there: until then the
// stack only notes what it is, and the instruction that takes it names the local, or holds the number.

#include "internal.h"

#include <stdlib.h>
#include <string.h>

enum Where { OWN, LOCAL, NUMBER };  // its own place, a local, a constant

struct Entry {
	uint8_t type;               // 0: any, after code that never goes on
	uint8_t where;
	uint32_t local;
	int64_t made;               // the instruction whose d is this value, or -1
	uint64_t number;
};

struct Fixup {                  // a branch whose target isn't known yet
	uint32_t word, from;
	int64_t next;
};

struct Block {
	uint8_t op;                 // block, loop, if, else, or 0 for the function
	const uint8_t* params, * results;
	uint32_t paramCount, resultCount;
	uint8_t single;             // the result's type, for a block with no type of its own
	uint32_t height;
	bool ended, dead;           // the rest of it can't be reached; nor could its start
	uint32_t loop;              // where a loop starts
	int64_t fixups, otherwise;  // the branches to its end; an if's to its else
};

struct Code {
	struct Wasm* w;
	struct Function* f;
	const struct Type* type;
	uint8_t* locals;
	struct Entry* stack;
	uint32_t height, room, highest;
	uint32_t settled;           // everything on the stack below this is in its own place
	struct Block* blocks;
	uint32_t depth, blockRoom;
	struct Fixup* fixups;
	size_t fixupCount, fixupRoom;
	int64_t last;               // the last instruction, if nothing can jump to after it; or -1
	uint32_t* localUses;        // how many entries on the stack are this local
};

static struct Block* block(struct Code* c) { return &c->blocks[c->depth - 1]; }
static bool live(struct Code* c) { return !block(c)->ended && !block(c)->dead; }

// --- Writing code

static uint32_t here(struct Code* c) { return (uint32_t) c->w->codeSize; }

static union Word* word(struct Code* c) {
	struct Wasm* const w = c->w;
	if (w->codeSize == w->codeRoom) {
		size_t const room = w->codeRoom ? w->codeRoom * 2 : 1024;
		union Word* const code = room > 0x10000000 ? NULL : realloc(w->code, room * sizeof(*code));
		if (!code) {
			wasmFail(w, "out of memory");
		}
		w->code = code;
		w->codeRoom = room;
	}
	union Word* const at = &w->code[w->codeSize++];
	at->whole = 0;
	return at;
}

static uint32_t emit(struct Code* c, unsigned op, uint32_t d, uint32_t a, uint32_t b) {
	union Word* const at = word(c);
	at->op = (uint16_t) op;
	at->d = (uint16_t) d;
	at->a = (uint16_t) a;
	at->b = (uint16_t) b;
	c->last = here(c) - 1;
	return here(c) - 1;
}

static void number(struct Code* c, int32_t lo, uint32_t hi) {
	union Word* const at = word(c);
	at->lo = lo;
	at->hi = hi;
}

// --- The stack

static uint32_t own(struct Code* c, uint32_t at) { return c->f->locals + at; }

// Where a value is, after putting a constant in its own place
static uint32_t place(struct Code* c, uint32_t at) {
	struct Entry* const e = &c->stack[at];
	if (!live(c)) {
		return 0;
	}
	if (e->where == NUMBER) {
		emit(c, OP_CONST, own(c, at), 0, 0);
		word(c)->whole = e->number;
		e->where = OWN;
		e->made = -1;
	}
	return e->where == LOCAL ? e->local : own(c, at);
}

static void settle(struct Code* c, uint32_t at) {
	struct Entry* const e = &c->stack[at];
	if (!live(c)) {
		return;
	}
	if (e->where == LOCAL) {
		emit(c, OP_MOVE, own(c, at), e->local, 0);
		c->localUses[e->local]--;
		e->where = OWN;
		e->made = -1;
	}
	place(c, at);
}

static void settleAll(struct Code* c) {
	for (uint32_t i = c->settled; i < c->height; i++) {
		settle(c, i);
	}
	c->settled = live(c) ? c->height : c->settled;
}

static struct Entry* push(struct Code* c, uint8_t type) {
	if (c->height == c->room) {
		uint32_t const room = c->room * 2;
		struct Entry* const stack = realloc(c->stack, room * sizeof(*stack));
		if (!stack) {
			wasmFail(c->w, "out of memory");
		}
		c->stack = stack;
		c->room = room;
	}
	struct Entry* const e = &c->stack[c->height++];
	*e = (struct Entry) { .type = type, .where = OWN, .made = -1 };
	if (c->height > c->highest) {
		c->highest = c->height;
		if (c->f->locals + c->highest > 0xfff0) {
			wasmFail(c->w, "unsupported: a function with so many locals and values");
		}
	}
	return e;
}

static void pushMany(struct Code* c, const uint8_t* types, uint32_t n) {
	for (uint32_t i = 0; i < n; i++) {
		push(c, types[i]);
	}
}

// Takes the top value, which must be of this type (0: any), and gives its height. In code that can't be
// reached there may be none: then the height is only one that is safe to ask about.
static uint32_t pop(struct Code* c, uint8_t type) {
	struct Block* const b = block(c);
	if (c->height == b->height) {
		if (b->ended) {
			push(c, type);
			return --c->height;
		}
		wasmFail(c->w, "type mismatch: nothing on the stack");
	}
	struct Entry* const e = &c->stack[--c->height];
	c->settled = c->settled < c->height ? c->settled : c->height;
	if (type && e->type && e->type != type) {
		wasmFail(c->w, "type mismatch");
	}
	if (e->where == LOCAL) {
		c->localUses[e->local]--;
	}
	return c->height;
}

static void popMany(struct Code* c, const uint8_t* types, uint32_t n) {
	while (n) {
		pop(c, types[--n]);
	}
}

// Puts back values just taken, as they were, for code that needs them where they are
static void putBack(struct Code* c, uint32_t n) {
	for (; n; n--) {
		const struct Entry* const e = &c->stack[c->height++];
		if (e->where == LOCAL) {
			c->localUses[e->local]++;
		}
	}
}

static void popAny(struct Code* c, uint32_t n) {
	for (; n; n--) {
		pop(c, 0);
	}
}

// The result of the instruction just written, in its own place
static void made(struct Code* c, uint8_t type) {
	struct Entry* const e = push(c, type);
	e->made = live(c) ? c->last : -1;
}

// Whether the value at a height was made by the last instruction, so that one can still be changed
static bool fresh(struct Code* c, uint32_t at) {
	const struct Entry* const e = &c->stack[at];
	return e->where == OWN && e->made >= 0 && e->made == c->last;
}

static void unreachable(struct Code* c) {
	struct Block* const b = block(c);
	while (c->height > b->height) {
		pop(c, 0);
	}
	b->ended = true;
	c->last = -1;
}

// --- Blocks and branches

static void enter(struct Code* c, uint8_t op, const uint8_t* params, uint32_t paramCount, const uint8_t* results, uint32_t resultCount, uint8_t single) {
	bool const dead = c->depth && !live(c);
	if (c->depth == c->blockRoom) {
		uint32_t const room = c->blockRoom * 2;
		struct Block* const blocks = realloc(c->blocks, room * sizeof(*blocks));
		if (!blocks) {
			wasmFail(c->w, "out of memory");
		}
		c->blocks = blocks;
		c->blockRoom = room;
	}
	c->blocks[c->depth++] = (struct Block) { .op = op, .params = params, .paramCount = paramCount, .results = results, .resultCount = resultCount,
		.single = single, .height = c->height, .dead = dead, .loop = here(c), .fixups = -1, .otherwise = -1 };
}

static const uint8_t* resultsOf(const struct Block* b) { return b->single ? &b->single : b->results; }

// What a branch to a block takes along: a loop's parameters, since it goes to its start, or the results
static const uint8_t* labelTypes(const struct Block* b, uint32_t* n) {
	*n = b->op == 0x03 ? b->paramCount : b->resultCount;
	return b->op == 0x03 ? b->params : resultsOf(b);
}

static void target(struct Code* c, struct Block* b, uint32_t word, uint32_t from) {
	if (b->op == 0x03) {
		c->w->code[word].lo = (int32_t) (b->loop - from);
		return;
	}
	if (c->fixupCount == c->fixupRoom) {
		size_t const room = c->fixupRoom * 2;
		struct Fixup* const fixups = realloc(c->fixups, room * sizeof(*fixups));
		if (!fixups) {
			wasmFail(c->w, "out of memory");
		}
		c->fixups = fixups;
		c->fixupRoom = room;
	}
	c->fixups[c->fixupCount] = (struct Fixup) { word, from, b->fixups };
	b->fixups = (int64_t) c->fixupCount++;
}

static void landHere(struct Code* c, int64_t fixup) {
	for (; fixup >= 0; fixup = c->fixups[fixup].next) {
		c->w->code[c->fixups[fixup].word].lo = (int32_t) (here(c) - c->fixups[fixup].from);
	}
	c->last = -1;
}

static void giveBack(struct Code* c, uint32_t n) {
	uint32_t const first = c->height - n;
	if (n == 1) {
		emit(c, OP_RETURN_1, 0, place(c, first), 0);
	} else if (n) {
		for (uint32_t i = first; i < c->height; i++) {
			settle(c, i);
		}
		emit(c, OP_RETURN_N, 0, own(c, first), n);
	} else {
		emit(c, OP_RETURN, 0, 0, 0);
	}
}

// The top n values to where a block has them. One can come from where it is; more are first put in their
// own places, which are never below where they go, so that none is written over before it is read.
static void carry(struct Code* c, uint32_t to, uint32_t n) {
	uint32_t const first = c->height - n;
	for (uint32_t i = 0; n > 1 && i < n; i++) {
		settle(c, first + i);
	}
	for (uint32_t i = 0; i < n; i++) {
		const struct Entry* const e = &c->stack[first + i];
		if (e->where == NUMBER) {
			emit(c, OP_CONST, own(c, to + i), 0, 0);
			word(c)->whole = e->number;
		} else if (e->where == LOCAL || first != to) {
			emit(c, OP_MOVE, own(c, to + i), e->where == LOCAL ? e->local : own(c, first + i), 0);
		}
	}
}

static bool inPlace(struct Code* c, uint32_t to, uint32_t n) {
	uint32_t const first = c->height - n;
	bool good = !n || first == to;
	for (uint32_t i = 0; good && i < n; i++) {
		good = c->stack[first + i].where == OWN;
	}
	return good;
}

// A branch out to the block so many out, its values on the stack and left there
static void branch(struct Code* c, uint32_t out) {
	struct Block* const b = &c->blocks[c->depth - 1 - out];
	uint32_t n;
	labelTypes(b, &n);
	if (!b->op) {
		giveBack(c, n);
		return;
	}
	carry(c, b->height, n);
	uint32_t const at = emit(c, OP_BR, 0, 0, 0);
	number(c, 0, 0);
	target(c, b, at + 1, at);
}

// eq ne lt_s lt_u gt_s gt_u le_s le_u ge_s ge_u, and each one's opposite
static const uint8_t opposite[10] = { 1, 0, 8, 9, 6, 7, 4, 5, 2, 3 };

// A branch on the value at a height (just taken off the stack), its target still to be given: the word is
// the one after the instruction returned
static uint32_t branchIf(struct Code* c, uint32_t at, bool when) {
	union Word* const code = c->w->code;
	if (fresh(c, at) && code[c->last].op == 0x45) {
		// (i32.eqz only turns the condition round)
		uint32_t const a = code[c->last].a;
		c->w->codeSize--;
		uint32_t const from = emit(c, when ? OP_BR_IFNOT : OP_BR_IF, 0, a, 0);
		number(c, 0, 0);
		return from;
	}
	if (fresh(c, at)) {
		union Word* const made = &code[c->last];
		int const compare = made->op >= 0x46 && made->op <= 0x4f ? made->op - 0x46 : -1;
		int const immediate = made->op >= OP_I32_CMP_IMM && made->op < OP_I32_CMP_IMM + 10 ? made->op - OP_I32_CMP_IMM : -1;
		if (compare >= 0 || immediate >= 0) {
			int const kind = compare >= 0 ? compare : immediate;
			made->op = (uint16_t) ((compare >= 0 ? OP_BR_CMP : OP_BR_CMP_IMM) + (when ? kind : opposite[kind]));
			uint32_t const from = (uint32_t) c->last;
			number(c, 0, 0);
			return from;
		}
	}
	uint32_t const from = emit(c, when ? OP_BR_IF : OP_BR_IFNOT, 0, place(c, at), 0);
	number(c, 0, 0);
	return from;
}

static uint32_t labelIndex(struct Code* c) {
	uint32_t const out = (uint32_t) wasmUnsigned(c->w, 32);
	if (out >= c->depth) {
		wasmFail(c->w, "unknown label %u", out);
	}
	return out;
}

static void brIf(struct Code* c) {
	uint32_t const out = labelIndex(c);
	uint32_t const condition = pop(c, WASM_I32);
	struct Block* const b = &c->blocks[c->depth - 1 - out];
	uint32_t n;
	const uint8_t* const types = labelTypes(b, &n);
	popMany(c, types, n);
	if (!live(c)) {
		pushMany(c, types, n);
		return;
	}
	putBack(c, n);
	if (b->op && inPlace(c, b->height, n)) {
		uint32_t const from = branchIf(c, condition, true);
		target(c, b, from + 1, from);
	} else {
		// Round the moves and the branch when it isn't taken. Several values are settled first, for both
		// ways; one is only read, and the stack's note of where it is put back as it was.
		for (uint32_t i = 0; n > 1 && i < n; i++) {
			settle(c, c->height - n + i);
		}
		uint32_t const from = branchIf(c, condition, false);
		struct Entry const kept = c->stack[c->height ? c->height - 1 : 0];
		branch(c, out);
		if (n == 1) {
			c->stack[c->height - 1] = kept;
		}
		c->w->code[from + 1].lo = (int32_t) (here(c) - from);
	}
	c->last = -1;
}

static void brTable(struct Code* c) {
	struct Wasm* const w = c->w;
	uint32_t const n = (uint32_t) wasmUnsigned(w, 32);
	if (n > (size_t) (w->end - w->p)) {
		wasmFail(w, "unexpected end");
	}
	uint32_t const index = pop(c, WASM_I32);
	bool const alive = live(c);
	uint32_t from = 0, arity = 0;
	if (alive) {
		from = place(c, index);
	}
	// (The last label is the default, and says how many values go along; the others must take as many)
	const uint8_t* const labels = w->p;
	for (uint32_t i = 0; i < n; i++) {
		wasmUnsigned(w, 32);
	}
	labelTypes(&c->blocks[c->depth - 1 - labelIndex(c)], &arity);
	const uint8_t* const after = w->p;
	if (alive) {
		if (c->height - block(c)->height < arity) {
			wasmFail(w, "type mismatch: nothing on the stack");
		}
		for (uint32_t i = 0; i < arity; i++) {
			settle(c, c->height - arity + i);
		}
		uint32_t const at = emit(c, OP_BR_TABLE, 0, from, 0);
		number(c, (int32_t) n, 0);
		for (uint32_t i = 0; i <= n; i++) {
			number(c, 0, 0);
		}
		from = at;
	}
	w->p = labels;
	for (uint32_t i = 0; i <= n; i++) {
		uint32_t const out = labelIndex(c);
		struct Block* const b = &c->blocks[c->depth - 1 - out];
		uint32_t m;
		const uint8_t* const types = labelTypes(b, &m);
		if (m != arity) {
			wasmFail(w, "type mismatch: a table of branches that take different values");
		}
		// Each label's types against the stack's, which stays as it is
		struct Block* const now = block(c);
		for (uint32_t k = 0; k < m; k++) {
			if (c->height - now->height > k) {
				uint8_t const have = c->stack[c->height - 1 - k].type;
				if (have && have != types[m - 1 - k]) {
					wasmFail(w, "type mismatch");
				}
			} else if (!now->ended) {
				wasmFail(w, "type mismatch: nothing on the stack");
			}
		}
		if (!alive) {
			continue;
		}
		if (b->op && inPlace(c, b->height, m)) {
			target(c, b, from + 2 + i, from);
		} else {
			c->w->code[from + 2 + i].lo = (int32_t) (here(c) - from);
			branch(c, out);
		}
	}
	w->p = after;
	unreachable(c);
}

static void blockType(struct Code* c, const uint8_t** params, uint32_t* paramCount, const uint8_t** results, uint32_t* resultCount, uint8_t* single) {
	struct Wasm* const w = c->w;
	*params = *results = NULL;
	*paramCount = *resultCount = 0;
	*single = 0;
	if (w->p < w->end && *w->p == 0x40) {
		w->p++;
	} else if (w->p < w->end && (*w->p & 0xc0) == 0x40) {
		*single = wasmValueType(w);
		*resultCount = 1;
	} else {
		int64_t const type = wasmSigned(w, 33);
		if (type < 0 || type >= w->typeCount) {
			wasmFail(w, "unknown type");
		}
		const struct Type* const t = &w->types[type];
		*params = t->params;
		*paramCount = t->paramCount;
		*results = t->results;
		*resultCount = t->resultCount;
	}
}

static void startBlock(struct Code* c, uint8_t op) {
	const uint8_t* params, * results;
	uint32_t paramCount, resultCount, condition = 0;
	uint8_t single;
	blockType(c, &params, &paramCount, &results, &resultCount, &single);
	if (op == 0x04) {
		condition = pop(c, WASM_I32);
	}
	popMany(c, params, paramCount);
	bool const alive = live(c);
	if (alive) {
		// Everything in its own place, as what is in the block may run or not, or again and again
		putBack(c, paramCount);
		settleAll(c);
		popAny(c, paramCount);
	}
	int64_t skip = -1;
	if (op == 0x04 && alive) {
		uint32_t const from = branchIf(c, condition, false);
		skip = from;
	}
	enter(c, op, params, paramCount, results, resultCount, single);
	pushMany(c, params, paramCount);
	if (skip >= 0) {
		struct Block no = { .op = 0x02, .fixups = -1 };
		target(c, &no, (uint32_t) skip + 1, (uint32_t) skip);
		block(c)->otherwise = no.fixups;
	}
	c->last = -1;
}

// The end of a block's code, or of an if's first half: its results on the stack, and nothing else
static void finish(struct Code* c) {
	struct Block* const b = block(c);
	const uint8_t* const types = resultsOf(b);
	bool const alive = live(c);
	popMany(c, types, b->resultCount);
	if (c->height != b->height) {
		wasmFail(c->w, "type mismatch: values left on the stack");
	}
	if (alive) {
		putBack(c, b->resultCount);
		if (b->op) {
			carry(c, b->height, b->resultCount);
		} else {
			giveBack(c, b->resultCount);
		}
		popAny(c, b->resultCount);
	}
}

static void otherwise(struct Code* c) {
	struct Block* const b = block(c);
	if (b->op != 0x04) {
		wasmFail(c->w, "else without an if");
	}
	bool const alive = live(c);
	finish(c);
	if (alive) {
		uint32_t const at = emit(c, OP_BR, 0, 0, 0);
		number(c, 0, 0);
		b->op = 0x05;
		target(c, b, at + 1, at);
	}
	b->op = 0x05;
	landHere(c, b->otherwise);
	b->otherwise = -1;
	b->ended = false;
	pushMany(c, b->params, b->paramCount);
}

static void endBlock(struct Code* c) {
	struct Block* const b = block(c);
	if (b->op == 0x04) {
		// Without an else, the parameters go on as the results
		if (b->paramCount != b->resultCount || (b->paramCount && memcmp(b->params, resultsOf(b), b->paramCount))) {
			wasmFail(c->w, "type mismatch: an if with results and no else");
		}
	}
	finish(c);
	if (b->op == 0x04) {
		landHere(c, b->otherwise);
	}
	landHere(c, b->fixups);
	struct Block const was = *b;
	c->depth--;
	if (c->depth) {
		pushMany(c, resultsOf(&was), was.resultCount);
	}
}

// --- The rest of the instructions

// What each numeric instruction from i32.eqz (0x45) to i64.extend32_s (0xc4) takes and gives
static const char numeric[] =
	/* 45 i32 */ "I1" "I2" "I2" "I2" "I2" "I2" "I2" "I2" "I2" "I2" "I2"
	/* 50 i64 */ "l1" "l2" "l2" "l2" "l2" "l2" "l2" "l2" "l2" "l2" "l2"
	/* 5b f32 */ "f2" "f2" "f2" "f2" "f2" "f2"
	/* 61 f64 */ "d2" "d2" "d2" "d2" "d2" "d2";

static uint8_t typeOf(char letter) {
	return letter == 'i' || letter == 'I' ? WASM_I32 : letter == 'l' ? WASM_I64 : letter == 'f' ? WASM_F32 : WASM_F64;
}

static void numericType(uint8_t op, uint8_t* takes, int* count, uint8_t* gives) {
	*gives = WASM_I32;
	if (op < 0x67) {
		*takes = typeOf(numeric[(op - 0x45) * 2]);
		*count = numeric[(op - 0x45) * 2 + 1] - '0';
	} else if (op < 0xa7) {
		uint8_t const t = op < 0x79 ? WASM_I32 : op < 0x8b ? WASM_I64 : op < 0x99 ? WASM_F32 : WASM_F64;
		uint8_t const first = t == WASM_I32 ? 0x67 : t == WASM_I64 ? 0x79 : t == WASM_F32 ? 0x8b : 0x99;
		*takes = *gives = t;
		*count = op - first < (t >= WASM_I64 ? 3 : 7) ? 1 : 2;
	} else {
		static const char from[] = "l" "ffdd" "ii" "ffdd" "iill" "d" "iill" "f" "fdil" "ii" "lll";
		static const char to[] = "i" "iiii" "ll" "llll" "ffff" "f" "dddd" "d" "ilfd" "ii" "lll";
		*takes = typeOf(from[op - 0xa7]);
		*gives = typeOf(to[op - 0xa7]);
		*count = 1;
	}
}

static bool small(const struct Entry* e) {
	return e->where == NUMBER && (int32_t) (uint32_t) e->number >= -0x8000 && (int32_t) (uint32_t) e->number <= 0x7fff;
}

static void numericOp(struct Code* c, uint8_t op) {
	uint8_t takes, gives;
	int n;
	numericType(op, &takes, &n, &gives);
	uint32_t b = n == 2 ? pop(c, takes) : 0;
	uint32_t a = pop(c, takes);
	if (op == 0x45 && live(c) && fresh(c, a)) {
		// i32.eqz of a comparison is the opposite one
		union Word* const made = &c->w->code[c->last];
		int const first = made->op >= 0x46 && made->op <= 0x4f ? 0x46 : made->op >= OP_I32_CMP_IMM && made->op < OP_I32_CMP_IMM + 10 ? OP_I32_CMP_IMM : 0;
		if (first) {
			made->op = (uint16_t) (first + opposite[made->op - first]);
			push(c, WASM_I32)->made = c->last;
			return;
		}
	}
	if (live(c)) {
		uint32_t const d = own(c, c->height);
		bool const compare = op >= 0x46 && op <= 0x4f, arithmetic = op >= 0x6a && op <= 0x78 && !(op >= 0x6d && op <= 0x70);
		if (compare || arithmetic) {
			// (a constant on the left goes to the right where that is the same)
			bool const same = op == 0x46 || op == 0x47 || op == 0x6a || op == 0x6c || (op >= 0x71 && op <= 0x73);
			if (same && small(&c->stack[a]) && !small(&c->stack[b])) {
				uint32_t const swap = a;
				a = b;
				b = swap;
			}
			if (small(&c->stack[b])) {
				unsigned const number = (uint16_t) c->stack[b].number;
				emit(c, compare ? OP_I32_CMP_IMM + op - 0x46 : OP_I32_IMM + op - 0x6a, d, place(c, a), number);
				made(c, gives);
				return;
			}
		}
		uint32_t const left = place(c, a);
		emit(c, op, d, left, n == 2 ? place(c, b) : 0);
	}
	made(c, gives);
}

static void memoryNeeded(struct Code* c) {
	if (!c->w->hasMemory) {
		wasmFail(c->w, "unknown memory 0");
	}
}

static void memoryOp(struct Code* c, uint8_t op) {
	static const char types[] = "ilfd" "iiii" "llllll" "ilfd" "ii" "lll";
	static const uint8_t sizes[] = { 2, 3, 2, 3, 0, 0, 1, 1, 0, 0, 1, 1, 2, 2, 2, 3, 2, 3, 0, 1, 0, 1, 2 };
	struct Wasm* const w = c->w;
	memoryNeeded(c);
	uint32_t const align = (uint32_t) wasmUnsigned(w, 32);
	if (align & 0x40) {
		wasmFail(w, "unsupported: multiple memories");
	}
	uint32_t const offset = (uint32_t) wasmUnsigned(w, 32);
	if (align > sizes[op - 0x28]) {
		wasmFail(w, align >= 32 ? "malformed memop flags" : "alignment must not be larger than natural");
	}
	uint8_t const type = typeOf(types[op - 0x28]);
	bool const store = op >= 0x36, far = offset > 0xffff;
	uint32_t const value = store ? pop(c, type) : 0;
	uint32_t const address = pop(c, WASM_I32);
	if (live(c)) {
		uint32_t const a = place(c, address), v = store ? place(c, value) : 0;
		uint32_t const near = far ? 0 : offset;
		emit(c, op + (far ? OP_FAR : 0), store ? near : own(c, c->height), a, store ? v : near);
		if (far) {
			number(c, (int32_t) offset, 0);
		}
	}
	if (!store) {
		made(c, type);
	}
}

static uint32_t localIndex(struct Code* c) {
	uint32_t const n = (uint32_t) wasmUnsigned(c->w, 32);
	if (n >= c->f->locals) {
		wasmFail(c->w, "unknown local %u", n);
	}
	return n;
}

static void localGet(struct Code* c) {
	uint32_t const n = localIndex(c);
	struct Entry* const e = push(c, c->locals[n]);
	if (live(c)) {
		e->where = LOCAL;
		e->local = n;
		c->localUses[n]++;
	}
}

static void localSet(struct Code* c, bool keep) {
	uint32_t const n = localIndex(c);
	uint32_t const at = pop(c, c->locals[n]);
	if (live(c)) {
		// What the stack still has as this local is its old value: copied before it goes
		bool copied = false;
		for (uint32_t i = c->height; c->localUses[n]; i--) {
			if (c->stack[i - 1].where == LOCAL && c->stack[i - 1].local == n) {
				settle(c, i - 1);
				copied = true;
			}
		}
		struct Entry* const e = &c->stack[at];
		if (!copied && fresh(c, at)) {
			c->w->code[c->last].d = (uint16_t) n;   // (made straight into the local)
			c->last = -1;
			if (keep) {
				e->where = LOCAL;
				e->local = n;
			}
		} else if (e->where == NUMBER) {
			emit(c, OP_CONST, n, 0, 0);
			word(c)->whole = e->number;
			c->last = -1;
		} else if (e->where != LOCAL || e->local != n) {
			emit(c, OP_MOVE, n, place(c, at), 0);
			c->last = -1;
		}
		if (keep) {
			c->height++;
			e->type = c->locals[n];
			e->made = -1;
			if (e->where == LOCAL) {
				c->localUses[e->local]++;
			}
		}
	} else if (keep) {
		push(c, c->locals[n]);
	}
}

static void call(struct Code* c, const struct Type* t, unsigned op, uint32_t a, uint32_t b, uint32_t which) {
	popMany(c, t->params, t->paramCount);
	if (live(c)) {
		putBack(c, t->paramCount);
		for (uint32_t i = 0; i < t->paramCount; i++) {
			settle(c, c->height - t->paramCount + i);
		}
		popAny(c, t->paramCount);
		emit(c, op, own(c, c->height), a, b);
		number(c, (int32_t) which, 0);
	}
	pushMany(c, t->results, t->resultCount);
	c->last = -1;
}

static uint32_t tableIndex(struct Code* c) {
	uint32_t const n = (uint32_t) wasmUnsigned(c->w, 32);
	if (n >= c->w->tableCount) {
		wasmFail(c->w, "unknown table %u", n);
	}
	return n;
}

static uint32_t dataIndex(struct Code* c) {
	uint32_t const n = (uint32_t) wasmUnsigned(c->w, 32);
	if (!c->w->dataCounted) {
		wasmFail(c->w, "data count section required");
	}
	if (n >= c->w->dataCount) {
		wasmFail(c->w, "unknown data segment %u", n);
	}
	return n;
}

static uint32_t elementsIndex(struct Code* c) {
	uint32_t const n = (uint32_t) wasmUnsigned(c->w, 32);
	if (n >= c->w->elementCount) {
		wasmFail(c->w, "unknown elem segment %u", n);
	}
	return n;
}

static void zeroByte(struct Code* c) {
	if (wasmByte(c->w)) {
		wasmFail(c->w, "unsupported: multiple memories");
	}
}

// One that takes three numbers and gives nothing
static void three(struct Code* c, unsigned op, uint32_t lo, uint32_t hi) {
	uint32_t const n = pop(c, WASM_I32), b = pop(c, WASM_I32), a = pop(c, WASM_I32);
	if (live(c)) {
		uint32_t const pa = place(c, a), pb = place(c, b), pn = place(c, n);
		emit(c, op, pa, pb, pn);
		number(c, (int32_t) lo, hi);
		c->last = -1;
	}
}

static void moreOps(struct Code* c) {
	struct Wasm* const w = c->w;
	uint32_t const op = (uint32_t) wasmUnsigned(w, 32);
	if (op < 8) {
		uint32_t const a = pop(c, op & 2 ? WASM_F64 : WASM_F32);
		if (live(c)) {
			emit(c, OP_SATURATE + op, own(c, c->height), place(c, a), 0);
		}
		made(c, op < 4 ? WASM_I32 : WASM_I64);
		return;
	}
	switch (op) {
	case 8: {
		uint32_t const segment = dataIndex(c);
		zeroByte(c);
		memoryNeeded(c);
		three(c, OP_MEMORY_INIT, segment, 0);
		break;
	}
	case 9: case 13: {
		uint32_t const segment = op == 9 ? dataIndex(c) : elementsIndex(c);
		if (live(c)) {
			emit(c, op == 9 ? OP_DATA_DROP : OP_ELEM_DROP, 0, 0, 0);
			number(c, (int32_t) segment, 0);
			c->last = -1;
		}
		break;
	}
	case 10: zeroByte(c); zeroByte(c); memoryNeeded(c); three(c, OP_MEMORY_COPY, 0, 0); break;
	case 11: zeroByte(c); memoryNeeded(c); three(c, OP_MEMORY_FILL, 0, 0); break;
	case 12: {
		uint32_t const segment = elementsIndex(c), table = tableIndex(c);
		if (w->elements[segment].type != w->tables[table].type) {
			wasmFail(w, "type mismatch");
		}
		w->tablesChange = true;
		three(c, OP_TABLE_INIT, table, segment);
		break;
	}
	case 14: {
		uint32_t const to = tableIndex(c), from = tableIndex(c);
		if (w->tables[to].type != w->tables[from].type) {
			wasmFail(w, "type mismatch");
		}
		w->tablesChange = true;
		three(c, OP_TABLE_COPY, to, from);
		break;
	}
	case 15: {
		uint32_t const table = tableIndex(c);
		w->tablesChange = true;
		uint32_t const by = pop(c, WASM_I32), value = pop(c, w->tables[table].type);
		if (live(c)) {
			uint32_t const pv = place(c, value), pb = place(c, by);
			uint32_t const at = emit(c, OP_TABLE_GROW, own(c, c->height), pv, pb);
			number(c, (int32_t) table, 0);
			c->last = at;
		}
		made(c, WASM_I32);
		break;
	}
	case 16: {
		uint32_t const table = tableIndex(c);
		if (live(c)) {
			emit(c, OP_TABLE_SIZE, own(c, c->height), 0, table);
		}
		made(c, WASM_I32);
		break;
	}
	case 17: {
		uint32_t const table = tableIndex(c);
		w->tablesChange = true;
		uint32_t const n = pop(c, WASM_I32), value = pop(c, w->tables[table].type), at = pop(c, WASM_I32);
		if (live(c)) {
			uint32_t const pa = place(c, at), pv = place(c, value), pn = place(c, n);
			emit(c, OP_TABLE_FILL, pa, pv, pn);
			number(c, (int32_t) table, 0);
			c->last = -1;
		}
		break;
	}
	default: wasmFail(w, "illegal opcode fc %02x", op);
	}
}

static void constant(struct Code* c, uint8_t type, uint64_t v) {
	struct Entry* const e = push(c, type);
	if (live(c)) {
		e->where = NUMBER;
		e->number = v;
	}
}

static void selectOp(struct Code* c, uint8_t type) {
	uint32_t const condition = pop(c, WASM_I32), b = pop(c, type);
	uint8_t const tb = c->stack[b].type;
	uint32_t const a = pop(c, type);
	uint8_t const ta = c->stack[a].type;
	if (!type && ((ta && tb && ta != tb) || wasmIsReference(ta) || wasmIsReference(tb))) {
		wasmFail(c->w, "type mismatch");
	}
	if (live(c)) {
		uint32_t const pa = place(c, a), pb = place(c, b), pc = place(c, condition);
		uint32_t const at = emit(c, OP_SELECT, own(c, c->height), pa, pb);
		number(c, (int32_t) pc, 0);
		c->last = at;
	}
	made(c, type ? type : ta ? ta : tb);
}

static void instruction(struct Code* c, uint8_t op) {
	struct Wasm* const w = c->w;
	if (op >= 0x45 && op <= 0xc4) {
		numericOp(c, op);
		return;
	}
	if (op >= 0x28 && op <= 0x3e) {
		memoryOp(c, op);
		return;
	}
	switch (op) {
	case 0x00:
		if (live(c)) {
			emit(c, OP_UNREACHABLE, 0, 0, 0);
		}
		unreachable(c);
		break;
	case 0x01: break;
	case 0x02: case 0x03: case 0x04: startBlock(c, op); break;
	case 0x05: otherwise(c); break;
	case 0x0b: endBlock(c); break;
	case 0x0c: {
		uint32_t const out = labelIndex(c);
		uint32_t n;
		const uint8_t* const types = labelTypes(&c->blocks[c->depth - 1 - out], &n);
		bool const alive = live(c);
		popMany(c, types, n);
		if (alive) {
			putBack(c, n);
			branch(c, out);
		}
		unreachable(c);
		break;
	}
	case 0x0d: brIf(c); break;
	case 0x0e: brTable(c); break;
	case 0x0f: {
		bool const alive = live(c);
		popMany(c, c->type->results, c->type->resultCount);
		if (alive) {
			putBack(c, c->type->resultCount);
			giveBack(c, c->type->resultCount);
		}
		unreachable(c);
		break;
	}
	case 0x10: {
		uint32_t const f = (uint32_t) wasmUnsigned(w, 32);
		if (f >= w->functionCount) {
			wasmFail(w, "unknown function %u", f);
		}
		call(c, &w->types[w->functions[f].type], OP_CALL, 0, 0, f);
		break;
	}
	case 0x11: {
		uint32_t const type = (uint32_t) wasmUnsigned(w, 32), table = tableIndex(c);
		if (type >= w->typeCount) {
			wasmFail(w, "unknown type %u", type);
		}
		if (w->tables[table].type != WASM_FUNCREF) {
			wasmFail(w, "type mismatch");
		}
		// (The index's place is above the arguments' and is read before anything else is written)
		uint32_t const index = pop(c, WASM_I32);
		call(c, &w->types[type], OP_CALL_INDIRECT, place(c, index), table, w->types[type].same);
		break;
	}
	case 0x1a: pop(c, 0); break;
	case 0x1b: selectOp(c, 0); break;
	case 0x1c:
		if (wasmUnsigned(w, 32) != 1) {
			wasmFail(w, "invalid result arity");
		}
		selectOp(c, wasmValueType(w));
		break;
	case 0x20: localGet(c); break;
	case 0x21: localSet(c, false); break;
	case 0x22: localSet(c, true); break;
	case 0x23: case 0x24: {
		uint32_t const g = (uint32_t) wasmUnsigned(w, 32);
		if (g >= w->globalCount) {
			wasmFail(w, "unknown global %u", g);
		}
		uint8_t const type = w->globals[g].type;
		if (op == 0x23) {
			if (live(c)) {
				emit(c, OP_GLOBAL_GET, own(c, c->height), g, 0);
			}
			made(c, type);
			break;
		}
		if (!w->globals[g].changes) {
			wasmFail(w, "immutable global");
		}
		uint32_t const v = pop(c, type);
		if (live(c)) {
			uint32_t const from = place(c, v);
			emit(c, type == WASM_I32 || type == WASM_F32 ? OP_GLOBAL_SET32 : OP_GLOBAL_SET64, g, from, 0);
			c->last = -1;
		}
		break;
	}
	case 0x25: {
		uint32_t const table = tableIndex(c), at = pop(c, WASM_I32);
		if (live(c)) {
			emit(c, OP_TABLE_GET, own(c, c->height), place(c, at), table);
		}
		made(c, w->tables[table].type);
		break;
	}
	case 0x26: {
		uint32_t const table = tableIndex(c), v = pop(c, w->tables[table].type), at = pop(c, WASM_I32);
		w->tablesChange = true;
		if (live(c)) {
			uint32_t const pa = place(c, at), pv = place(c, v);
			emit(c, OP_TABLE_SET, pv, pa, table);
			c->last = -1;
		}
		break;
	}
	case 0x3f:
		zeroByte(c);
		memoryNeeded(c);
		if (live(c)) {
			emit(c, OP_MEMORY_SIZE, own(c, c->height), 0, 0);
		}
		made(c, WASM_I32);
		break;
	case 0x40: {
		zeroByte(c);
		memoryNeeded(c);
		uint32_t const by = pop(c, WASM_I32);
		if (live(c)) {
			emit(c, OP_MEMORY_GROW, own(c, c->height), place(c, by), 0);
		}
		made(c, WASM_I32);
		break;
	}
	case 0x41: constant(c, WASM_I32, (uint32_t) wasmSigned(w, 32)); break;
	case 0x42: constant(c, WASM_I64, (uint64_t) wasmSigned(w, 64)); break;
	case 0x43: case 0x44: {
		int const size = op == 0x43 ? 4 : 8;
		uint64_t v = 0;
		for (int i = 0; i < size; i++) {
			v |= (uint64_t) wasmByte(w) << i * 8;
		}
		constant(c, op == 0x43 ? WASM_F32 : WASM_F64, v);
		break;
	}
	case 0xd0: {
		uint8_t const type = wasmValueType(w);
		if (!wasmIsReference(type)) {
			wasmFail(w, "malformed reference type");
		}
		constant(c, type, 0);
		break;
	}
	case 0xd1: {
		uint32_t const a = pop(c, 0);
		uint8_t const type = c->stack[a].type;
		if (type && !wasmIsReference(type)) {
			wasmFail(w, "type mismatch");
		}
		if (live(c)) {
			emit(c, OP_REF_NULL, own(c, c->height), place(c, a), 0);
		}
		made(c, WASM_I32);
		break;
	}
	case 0xd2: {
		uint32_t const f = (uint32_t) wasmUnsigned(w, 32);
		if (f >= w->functionCount) {
			wasmFail(w, "unknown function %u", f);
		}
		if (!w->functions[f].declared) {
			wasmFail(w, "undeclared function reference");
		}
		constant(c, WASM_FUNCREF, (uint64_t) f + 1);
		break;
	}
	case 0xfc: moreOps(c); break;
	case 0x06: case 0x07: case 0x08: case 0x09: case 0x0a: case 0x18: case 0x19: case 0x1f: wasmFail(w, "unsupported: exceptions");
	case 0x12: case 0x13: case 0x14: case 0x15: wasmFail(w, "unsupported: tail calls or typed references");
	case 0xd3: case 0xd4: case 0xd5: case 0xd6: case 0xfb: wasmFail(w, "unsupported: typed references");
	case 0xfd: wasmFail(w, "unsupported: vectors");
	case 0xfe: wasmFail(w, "unsupported: threads");
	default: wasmFail(w, "illegal opcode %02x", op);
	}
}

static void readLocals(struct Code* c) {
	struct Wasm* const w = c->w;
	struct Function* const f = c->f;
	uint32_t const groups = (uint32_t) wasmUnsigned(w, 32);
	uint64_t total = f->params;
	const uint8_t* const at = w->p;
	for (int keep = 0; keep < 2; keep++) {
		w->p = at;
		uint64_t n = f->params;
		for (uint32_t i = 0; i < groups; i++) {
			uint32_t const some = (uint32_t) wasmUnsigned(w, 32);
			uint8_t const type = wasmValueType(w);
			if (keep) {
				memset(c->locals + n, type, some);
			}
			n += some;
			if (n > 0xffffffff) {
				wasmFail(w, "too many locals");
			}
		}
		total = n;
		if (!keep) {
			if (total > 0xf000) {
				wasmFail(w, "unsupported: over %d locals", 0xf000);
			}
			c->locals = realloc(c->locals, total + 1);
			c->localUses = realloc(c->localUses, (total + 1) * sizeof(*c->localUses));
			if (!c->locals || !c->localUses) {
				wasmFail(w, "out of memory");
			}
			memset(c->localUses, 0, (total + 1) * sizeof(*c->localUses));
			if (f->params) {
				memcpy(c->locals, c->type->params, f->params);
			}
		}
	}
	f->locals = (uint32_t) total;
}

static void translate(struct Code* c, const uint8_t* end) {
	struct Wasm* const w = c->w;
	struct Function* const f = c->f;
	readLocals(c);
	f->codeAt = here(c);
	enter(c, 0, NULL, 0, c->type->results, c->type->resultCount, 0);
	while (c->depth) {
		instruction(c, wasmByte(w));
	}
	if (w->p != end) {
		wasmFail(w, "section size mismatch");
	}
	// (Results come back in the frame's first places, and a host's function's where its arguments were)
	f->frame = f->locals + c->highest;
	f->frame = f->frame < f->results ? f->results : f->frame;
}

void wasmTranslate(struct Wasm* w, struct Function* f, const uint8_t* end) {
	struct Code c = { .w = w, .f = f, .type = &w->types[f->type], .room = 64, .blockRoom = 16, .fixupRoom = 64, .last = -1 };
	// A failure passes through here, to free what is only needed meanwhile
	jmp_buf outer;
	memcpy(&outer, &w->failed, sizeof(outer));
	struct Code* const kept = malloc(sizeof(*kept));
	if (!kept) {
		wasmFail(w, "out of memory");
	}
	*kept = c;
	bool good = false;
	if (!setjmp(w->failed)) {
		kept->stack = wasmRoom(w, kept->room, sizeof(*kept->stack));
		kept->blocks = wasmRoom(w, kept->blockRoom, sizeof(*kept->blocks));
		kept->fixups = wasmRoom(w, kept->fixupRoom, sizeof(*kept->fixups));
		translate(kept, end);
		f->words = (uint32_t) w->codeSize - f->codeAt;
		good = true;
	}
	memcpy(&w->failed, &outer, sizeof(outer));
	free(kept->locals);
	free(kept->stack);
	free(kept->blocks);
	free(kept->fixups);
	free(kept->localUses);
	free(kept);
	if (!good) {
		longjmp(w->failed, 1);
	}
}
