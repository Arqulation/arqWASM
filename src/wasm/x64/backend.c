/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 * Licensed under the GNU General Public License, version 2 or (at your option) any later version: see LICENSE. */

// The recompiler's x86-64 backend.
//
// Registers in compiled code:
//   r13  fuel left                 r14  the memory
//   rbp  the function's frame      r15  struct Wasm
//   rsi, rdi, r8, r9, rbx, r12, r10, r11, xmm0-xmm13  webs (jit.c)
//   rax, rcx, rdx, xmm14, xmm15  scratch
//   rsp  where calls leave their return addresses and functions may save registers: a stack of its own,
//        with a fixed step for each call's depth, so that it is full where the interpreter's is
// A trap can leave from anywhere, however deep: the way out takes the processor's own stack back. C is called
// on that one too. Every NaN that arithmetic makes becomes the positive quiet one with nothing in it.

#include "../jit-internal.h"
#include "x64/emit.h"

#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>

enum { FUEL = R13, MEMORY = R14, FRAME = RBP, WASM = R15 };
enum { S0 = RAX, S1 = RDX, S2 = RCX, V0 = 14, V1 = 15 };
enum { SAVE_STEP = 80 };        // the return address, four registers and four floating ones
enum { SIGNAL_ROOM = 0x10000 }; // below the deepest, for what the system puts there at a signal

static const uint8_t general[] = { RSI, RDI, R8, R9, RBX, R12, R10, R11 };
static const uint8_t floating[] = { 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13 };
enum { KEPT = 4, KEPT_FLOATING = 10 };
const bool jitPointers = false;
const bool jitNarrow = false;
const uint32_t jitNear = 0xffffffff;
const struct JitRegisters jitGeneral = { sizeof(general), KEPT }, jitFloating = { sizeof(floating), KEPT_FLOATING };

// Conditions beside the processor's: equal and not, of floats, which take two of its flags
enum { FLOAT_E = 16, FLOAT_NE = 17, ALWAYS = 18 };

static struct Opnd field(size_t at) { return M(WASM, (int32_t) at); }
#define FIELD(name) field(offsetof(struct Wasm, name))
static struct Opnd inFrame(uint32_t place) { return M(FRAME, (int32_t) (place * 8)); }

struct Site {
	uint8_t* at;
	uint32_t to;                // a block, a trap or a function
};

struct Sites {
	struct Site* list;
	size_t count, room;
};

// A NaN to be made the right one, after the code
struct Late {
	uint8_t* at, * back;
	int reg;
	bool wide;
};

struct JitCode {
	struct Wasm* w;
	struct Emitter e;
	size_t size;
	uint8_t* room;              // rsp's
	uint8_t* leave;             // where a trap goes, its number in eax
	struct Sites calls;
	bool failed;

	// The function being written
	uint8_t* plain;             // and where it is without others in it
	const struct Jit* j;
	uint8_t** blocks;           // where each is
	uint32_t crossing;          // the first that may still come
	struct Sites branches, traps;
	struct Late* lates;
	size_t lateCount, lateRoom;
	uint64_t* checked;          // by web: how far past it memory was found to be there, and in which block
	uint32_t* checkedIn;
	uint32_t block;
	uint32_t flagsWeb;          // a compare's result that is in the flags alone, and the condition for it
	int flagsCondition;
};

enum { TRAP_GIVEN = WASM_TRAPS };   // the trap whose number is in eax already

static bool isShort(uint64_t v) { return (uint64_t) (int64_t) (int32_t) v == v; }

// Leaves the flags alone
static void number(struct JitCode* c, int d, uint64_t v) {
	if (v >> 32 == 0) {
		xMovIKeepFlags(&c->e, d, (uint32_t) v);
	} else if (isShort(v)) {
		emitOp1(&c->e, 8, 0xc7, 0, R(d));
		e32(&c->e, (uint32_t) v);
	} else {
		xMovI64(&c->e, d, v);
	}
}

static void moveFloat(struct JitCode* c, int d, int a) {
	if (d != a) {
		emitOp2(&c->e, 4, 0x0f, 0x28, d, R(a));
	}
}
static void loadFloat(struct JitCode* c, int d, struct Opnd from, bool wide) { xSse(&c->e, wide ? 0xf2 : 0xf3, 4, 0x10, d, from); }
static void storeFloat(struct JitCode* c, struct Opnd to, int from, bool wide) { xSse(&c->e, wide ? 0xf2 : 0xf3, 4, 0x11, from, to); }
static void withBits(struct JitCode* c, uint8_t op, int d, int a) { emitOp2(&c->e, 4, 0x0f, op, d, R(a)); }
enum { ANDPS = 0x54, ORPS = 0x56, XORPS = 0x57 };
// Flags for a against b: "above" is greater, and nothing else tells a NaN from less
static void compareFloats(struct JitCode* c, int a, struct Opnd b, bool wide) {
	if (wide) {
		e8(&c->e, 0x66);
	}
	emitOp2(&c->e, 4, 0x0f, 0x2e, a, b);
}
static void shiftFloat(struct JitCode* c, int d, bool left, int by, bool wide) {
	xSse(&c->e, 0x66, 4, wide ? 0x73 : 0x72, left ? 6 : 2, R(d));
	e8(&c->e, (uint8_t) by);
}

// S2 may be lost; the flags stay
static void floatNumber(struct JitCode* c, int d, uint64_t v) {
	if (!v) {
		withBits(c, XORPS, d, d);
	} else {
		number(c, S2, v);
		xMovToXmm(&c->e, v >> 32 ? 8 : 4, d, S2);
	}
}

// --- Places to fill in later

static void remember(struct JitCode* c, struct Sites* s, uint8_t* at, uint32_t to) {
	if (s->count == s->room) {
		size_t const room = s->room * 2 + 64;
		void* const more = realloc(s->list, room * sizeof(*s->list));
		if (!more) {
			c->failed = true;
			return;
		}
		s->list = more;
		s->room = room;
	}
	s->list[s->count++] = (struct Site) { at, to };
}

static void trapIf(struct JitCode* c, int condition, uint32_t why) { remember(c, &c->traps, xJcc(&c->e, condition, NULL), why); }
static void trap(struct JitCode* c, uint32_t why) { remember(c, &c->traps, xJmp(&c->e, NULL), why); }

static void takeFuel(struct JitCode* c) {
	xAluI(&c->e, X_SUB, 8, R(FUEL), 1);
	trapIf(c, CC_S, WASM_TOO_LONG);
}

// Jumps when a condition is met, to be filled in: a second one is there if it takes two
struct Jumps { uint8_t* first, * second; };
static struct Jumps jumpIf(struct JitCode* c, int condition) {
	struct Emitter* const e = &c->e;
	struct Jumps j = { NULL, NULL };
	if (condition == ALWAYS) {
		j.first = xJmp(e, NULL);
	} else if (condition == FLOAT_NE) {
		j.first = xJcc(e, CC_NE, NULL);
		j.second = xJcc(e, CC_P, NULL);
	} else if (condition == FLOAT_E) {
		uint8_t* const over = xJcc(e, CC_P, NULL);
		j.first = xJcc(e, CC_E, NULL);
		patchHere(e, over);
	} else {
		j.first = xJcc(e, condition, NULL);
	}
	return j;
}

static void landHere(struct JitCode* c, struct Jumps j) {
	patchHere(&c->e, j.first);
	if (j.second) {
		patchHere(&c->e, j.second);
	}
}

// A NaN that arithmetic made becomes the one it should be. S2 may be lost
static void rightNan(struct JitCode* c, int reg, bool wide) {
	if (c->lateCount == c->lateRoom) {
		size_t const room = c->lateRoom * 2 + 64;
		void* const more = realloc(c->lates, room * sizeof(*c->lates));
		if (!more) {
			c->failed = true;
			return;
		}
		c->lates = more;
		c->lateRoom = room;
	}
	compareFloats(c, reg, R(reg), wide);
	uint8_t* const at = xJcc(&c->e, CC_P, NULL);
	c->lates[c->lateCount++] = (struct Late) { at, c->e.p, reg, wide };
}

static void makeNan(struct JitCode* c, int reg, bool wide) { floatNumber(c, reg, wide ? 0x7ff8000000000000 : 0x7fc00000); }

static void lateNans(struct JitCode* c) {
	for (size_t i = 0; i < c->lateCount && !c->failed; i++) {
		const struct Late* const l = &c->lates[i];
		patchHere(&c->e, l->at);
		makeNan(c, l->reg, l->wide);
		xJmp(&c->e, l->back);
	}
}

// --- Webs to and from registers

static const struct Web* webOf(const struct JitCode* c, const struct Operand* p) { return &c->j->webs[p->web]; }
static int registerOf(const struct Web* web) { return web->reg < 0 ? -1 : web->floating ? floating[web->reg] : general[web->reg]; }
static int widthOf(const struct Operand* p) { return p->kind == KIND_I || p->kind == KIND_F ? 4 : 8; }
static bool isNumber(const struct Web* web) { return web->constant && web->reg < 0; }

// The value in a general register, perhaps the one it lives in: scratch is where it goes otherwise. The flags stay
static int take(struct JitCode* c, const struct Operand* p, int scratch) {
	const struct Web* const web = webOf(c, p);
	int const reg = registerOf(web);
	if (reg >= 0 && !web->floating) {
		return reg;
	}
	if (reg >= 0) {
		xMovFromXmm(&c->e, widthOf(p), scratch, reg);
	} else if (web->constant) {
		number(c, scratch, p->kind == KIND_I ? (uint32_t) web->number : web->number);
	} else {
		xLoad(&c->e, widthOf(p), scratch, inFrame(p->place));
	}
	return scratch;
}

// The same, in this register
static void takeTo(struct JitCode* c, const struct Operand* p, int d, int width) {
	int const a = take(c, p, d);
	if (a != d) {
		xMovRR(&c->e, width, d, a);
	}
}

// The value for an instruction that can have it from the frame
static struct Opnd source(struct JitCode* c, const struct Operand* p, int scratch) {
	const struct Web* const web = webOf(c, p);
	return web->reg < 0 && !web->constant ? inFrame(p->place) : R(take(c, p, scratch));
}

static int takeFloat(struct JitCode* c, const struct Operand* p, int scratch) {
	const struct Web* const web = webOf(c, p);
	int const reg = registerOf(web);
	if (reg >= 0 && web->floating) {
		return reg;
	}
	if (reg >= 0) {
		xMovToXmm(&c->e, p->kind == KIND_F ? 4 : 8, scratch, reg);
	} else if (web->constant) {
		floatNumber(c, scratch, web->number);
	} else {
		loadFloat(c, scratch, inFrame(p->place), p->kind != KIND_F);
	}
	return scratch;
}

static struct Opnd sourceFloat(struct JitCode* c, const struct Operand* p, int scratch) {
	const struct Web* const web = webOf(c, p);
	return web->reg < 0 && !web->constant ? inFrame(p->place) : R(takeFloat(c, p, scratch));
}

// Where a result can be made, and then put it where it belongs
static int place(const struct JitCode* c, const struct Operand* p, int scratch) {
	const struct Web* const web = webOf(c, p);
	return web->reg >= 0 && !web->floating ? general[web->reg] : scratch;
}

static int placeFloat(const struct JitCode* c, const struct Operand* p, int scratch) {
	const struct Web* const web = webOf(c, p);
	return web->reg >= 0 && web->floating ? floating[web->reg] : scratch;
}

static void give(struct JitCode* c, const struct Operand* p, int from) {
	const struct Web* const web = webOf(c, p);
	int const reg = registerOf(web);
	if (reg < 0) {
		if (web->uses) {
			xStore(&c->e, 8, inFrame(p->place), from);
		}
	} else if (web->floating) {
		xMovToXmm(&c->e, 8, reg, from);
	} else {
		xMovRR(&c->e, 8, reg, from);
	}
}

static void giveFloat(struct JitCode* c, const struct Operand* p, int from) {
	const struct Web* const web = webOf(c, p);
	int const reg = registerOf(web);
	if (reg < 0) {
		if (web->uses) {
			storeFloat(c, inFrame(p->place), from, true);
		}
	} else if (!web->floating) {
		xMovFromXmm(&c->e, p->kind == KIND_F || p->kind == KIND_I ? 4 : 8, reg, from);
	} else {
		moveFloat(c, reg, from);
	}
}

// What an instruction done elsewhere takes, to its places in the frame; and what it left there
static void toFrame(struct JitCode* c, const struct Operand* p) {
	const struct Web* const web = webOf(c, p);
	int const reg = registerOf(web);
	if (reg >= 0 && web->floating) {
		storeFloat(c, inFrame(p->place), reg, true);
	} else if (reg >= 0) {
		xStore(&c->e, 8, inFrame(p->place), reg);
	} else if (web->constant && isShort(web->number)) {
		xStoreI(&c->e, 8, inFrame(p->place), (uint32_t) web->number);
	} else if (web->constant) {
		number(c, S0, web->number);
		xStore(&c->e, 8, inFrame(p->place), S0);
	}
}

static void fromFrame(struct JitCode* c, const struct Operand* p) {
	const struct Web* const web = webOf(c, p);
	int const reg = registerOf(web);
	if (reg >= 0 && web->floating) {
		loadFloat(c, reg, inFrame(p->place), true);
	} else if (reg >= 0) {
		xLoad(&c->e, 8, reg, inFrame(p->place));
	}
}

// --- Branches

// To a block when the condition is met; one back takes fuel, as in the interpreter
static void branch(struct JitCode* c, int condition, uint32_t from, int32_t offset) {
	uint32_t const block = c->j->blockAt[from + (uint32_t) offset];
	if (offset > 0) {
		struct Jumps const jumps = jumpIf(c, condition);
		remember(c, &c->branches, jumps.first, block);
		if (jumps.second) {
			remember(c, &c->branches, jumps.second, block);
		}
		return;
	}
	struct Jumps over = { NULL, NULL };
	if (condition != ALWAYS) {
		over = jumpIf(c, condition ^ 1);
	}
	xAluI(&c->e, X_SUB, 8, R(FUEL), 1);
	remember(c, &c->branches, xJcc(&c->e, CC_NS, NULL), block);
	trap(c, WASM_TOO_LONG);
	if (over.first) {
		landHere(c, over);
	}
}

// The conditions for WebAssembly's compares in their order: eq, ne, lt, lt_u, gt, gt_u, le, le_u, ge, ge_u
static const uint8_t integers[10] = { CC_E, CC_NE, CC_L, CC_B, CC_G, CC_A, CC_LE, CC_BE, CC_GE, CC_AE };

static bool isCompare(int op) { return (op >= 0x45 && op <= 0x66) || (op >= OP_I32_CMP_IMM && op < OP_I32_CMP_IMM + 10); }

static void compareWith(struct JitCode* c, const struct Operand* p, uint64_t v, int width) {
	struct Opnd const a = source(c, p, S0);
	if (!v && !a.mem) {
		xTest(&c->e, width, a, a.reg);
	} else {
		xAluI(&c->e, X_CMP, width, a, (int32_t) (uint32_t) v);
	}
}

static void compareTwo(struct JitCode* c, const struct Operand* p, int width) {
	const struct Web* const b = webOf(c, p + 1);
	if (isNumber(b) && (width == 4 || isShort(b->number))) {
		compareWith(c, p, b->number, width);
	} else {
		int const a = take(c, p, S0);
		xAluRM(&c->e, X_CMP, width, a, source(c, p + 1, S1));
	}
}

// Sets the flags for a compare, and returns the condition that means yes
static int compare(struct JitCode* c, const union Word* pc, const struct Operand* p) {
	int const op = pc->op;
	if (op >= OP_I32_CMP_IMM) {
		compareWith(c, p, (uint32_t) (int16_t) pc->b, 4);
		return integers[op - OP_I32_CMP_IMM];
	}
	if (op == 0x45 || op == 0x50) {
		compareWith(c, p, 0, op == 0x45 ? 4 : 8);
		return CC_E;
	}
	if (op < 0x5b) {
		compareTwo(c, p, op < 0x50 ? 4 : 8);
		return integers[op < 0x50 ? op - 0x46 : op - 0x51];
	}
	// eq, ne, lt, gt, le, ge. The less of two is found by asking whether the other is greater
	bool const wide = op >= 0x61;
	int const which = op - (wide ? 0x61 : 0x5b);
	bool const swapped = which == 2 || which == 4;
	int const a = takeFloat(c, p + swapped, V0);
	compareFloats(c, a, sourceFloat(c, p + !swapped, V1), wide);
	static const uint8_t floats[6] = { FLOAT_E, FLOAT_NE, CC_A, CC_A, CC_AE, CC_AE };
	return floats[which];
}

// 1 or 0 for a condition
static void yesOrNo(struct JitCode* c, const struct Operand* p, int condition) {
	int const d = place(c, p, S0);
	if (condition >= FLOAT_E) {
		xSetcc(&c->e, condition == FLOAT_E ? CC_E : CC_NE, R(S0));
		xSetcc(&c->e, condition == FLOAT_E ? CC_NP : CC_P, R(S1));
		xAluRR(&c->e, condition == FLOAT_E ? X_AND : X_OR, 1, R(S0), S1);
	} else {
		xSetcc(&c->e, condition, R(S0));
	}
	xMovzx(&c->e, d, 1, R(S0));
	give(c, p, d);
}

// --- Memory

// How far past an address memory is known to be there. What was found in a block holds in it until the
// address changes; and where every way comes through that block, if the address is only ever made in one place.
static uint64_t known(const struct JitCode* c, uint32_t web) {
	uint32_t const in = c->checkedIn[web];
	if (!c->checked[web] || in == c->block) {
		return c->checked[web];
	}
	uint32_t b = c->block;
	for (int i = 0; i < 100 && b > in && c->j->webs[web].makers == 1; i++) {
		b = c->j->blocks[b].before;
	}
	return b == in ? c->checked[web] : 0;
}

// Finds that size bytes at the address are there, or traps. S0, S1 and S2 may be lost, but not an address
// that is in S0 until it is used.
static struct Opnd address(struct JitCode* c, const struct Operand* p, uint32_t offset, uint32_t size) {
	struct Wasm* const w = c->w;
	struct Emitter* const e = &c->e;
	const struct Web* const web = webOf(c, p);
	uint64_t const most = w->memoryMin == w->memoryMax ? (uint64_t) w->memoryMin * WASM_PAGE : 0;   // (0: it may grow)
	uint64_t const reach = (uint64_t) offset + size;
	if (most && web->constant) {
		uint64_t const at = (uint32_t) web->number + (uint64_t) offset;
		if (at + size > most) {
			trap(c, WASM_MEMORY_BOUNDS);
			return M(MEMORY, 0);
		}
		if (at < 0x80000000) {
			return M(MEMORY, (int32_t) at);
		}
	}
	int a = S0;
	if (web->reg >= 0 && !web->floating && web->clean) {
		a = general[web->reg];
	} else {
		takeTo(c, p, S0, 4);
	}
	if (known(c, p->web) < reach) {
		c->checked[p->web] = reach;
		c->checkedIn[p->web] = c->block;
		if (most && reach > most) {
			trap(c, WASM_MEMORY_BOUNDS);
		} else if (most) {
			uint64_t const room = most - reach;     // the highest address that will do
			if (room < 0xffffffff) {
				xAluI(e, X_CMP, 4, R(a), (int32_t) (uint32_t) room);
				trapIf(c, CC_A, WASM_MEMORY_BOUNDS);
			}
		} else {
			number(c, S2, reach);
			xAluRR(e, X_ADD, 8, R(S2), a);
			xLoad(e, 4, S1, FIELD(pages));
			xShiftI(e, X_SHL, 8, R(S1), 16);
			xAluRR(e, X_CMP, 8, R(S2), S1);
			trapIf(c, CC_A, WASM_MEMORY_BOUNDS);
		}
	}
	if (offset < 0x80000000) {
		return MI(MEMORY, a, 1, (int32_t) offset);
	}
	number(c, S1, offset);
	xAluRR(e, X_ADD, 8, R(S1), a);
	return MI(MEMORY, S1, 1, 0);
}

static void load(struct JitCode* c, const union Word* pc, int which, const struct Operand* p) {
	static const uint8_t sizes[14] = { 4, 8, 4, 8, 1, 1, 2, 2, 1, 1, 2, 2, 4, 4 };
	bool const distant = pc->op >= 0x28 + OP_FAR;
	struct Opnd const at = address(c, p, distant ? (uint32_t) pc[1].lo : pc->b, sizes[which]);
	const struct Web* const to = webOf(c, p + 1);
	// (A float that isn't wanted in a floating register is loaded as a number, and the other way round)
	if (which < 4 && to->reg >= 0 && to->floating) {
		loadFloat(c, floating[to->reg], at, sizes[which] == 8);
		return;
	}
	int const d = place(c, p + 1, S0);
	switch (which) {
	case 4: xMovsx(&c->e, d, 1, at); break;
	case 5: case 9: xMovzx(&c->e, d, 1, at); break;
	case 6: xMovsx(&c->e, d, 2, at); break;
	case 7: case 11: xMovzx(&c->e, d, 2, at); break;
	case 8: emitOp2(&c->e, 8, 0x0f, 0xbe, d, at); break;
	case 10: emitOp2(&c->e, 8, 0x0f, 0xbf, d, at); break;
	case 12: xMovsxd(&c->e, d, at); break;
	default: xLoad(&c->e, sizes[which], d, at); break;
	}
	give(c, p + 1, d);
}

static void put(struct JitCode* c, struct Opnd at, const struct Operand* p, int size) {
	const struct Web* const from = webOf(c, p);
	if (from->reg >= 0 && from->floating && size >= 4) {
		storeFloat(c, at, floating[from->reg], size == 8);
	} else if (isNumber(from) && (size < 8 || isShort(from->number))) {
		xStoreI(&c->e, size, at, (uint32_t) from->number);
	} else {
		xStore(&c->e, size, at, take(c, p, S2));
	}
}

static void store(struct JitCode* c, const union Word* pc, const struct Operand* p) {
	static const uint8_t sizes[9] = { 4, 8, 4, 8, 1, 2, 1, 2, 4 };
	bool const distant = pc->op >= 0x28 + OP_FAR;
	int const size = sizes[pc->op - (distant ? OP_FAR : 0) - 0x36];
	put(c, address(c, p, distant ? (uint32_t) pc[1].lo : pc->d, (uint32_t) size), p + 1, size);
}

// Two numbers of 32 bits, one after the other
static void storePair(struct JitCode* c, const union Word* pc, const struct Operand* p) {
	struct Opnd at = address(c, p, (uint32_t) pc[1].lo, 8);
	if (at.disp > 0x7ffffff0) {
		xLea(&c->e, 8, S1, at);
		at = M(S1, 0);
	}
	put(c, at, p + 1, 4);
	at.disp += 4;
	put(c, at, p + 2, 4);
}

// --- Numbers

static void divide(struct JitCode* c, const struct Operand* p, int which, int width) {
	struct Emitter* const e = &c->e;
	const struct Web* const by = webOf(c, p + 1);
	uint64_t const v = by->constant ? width == 8 ? by->number : (uint32_t) by->number : 0;
	if (width == 4 && v > 1 && v < 0x80000000 && !(v & (v - 1))) {
		// By a power of 2. A signed one rounds towards 0: v - 1 is added to a first if it is negative
		int const bits = __builtin_ctzll(v);
		if (which & 1) {
			int const d = place(c, p + 2, S0);
			takeTo(c, p, d, 4);
			if (which == 1) {
				xShiftI(e, X_SHR, 4, R(d), bits);
			} else {
				xAluI(e, X_AND, 4, R(d), (int32_t) v - 1);
			}
			give(c, p + 2, d);
			return;
		}
		takeTo(c, p, S0, 4);
		if (which == 2) {
			xMovRR(e, 4, S2, S0);
		}
		xMovRR(e, 4, S1, S0);
		xShiftI(e, X_SAR, 4, R(S1), 31);
		xShiftI(e, X_SHR, 4, R(S1), 32 - bits);
		xAluRR(e, X_ADD, 4, R(S0), S1);
		if (which == 0) {
			xShiftI(e, X_SAR, 4, R(S0), bits);
			give(c, p + 2, S0);
		} else {
			xAluI(e, X_AND, 4, R(S0), -(int32_t) v);
			xAluRR(e, X_SUB, 4, R(S2), S0);
			give(c, p + 2, S2);
		}
		return;
	}
	int const b = take(c, p + 1, S2);
	if (!v) {
		xTest(e, width, R(b), b);
		trapIf(c, CC_E, WASM_DIVIDE_BY_ZERO);
	}
	takeTo(c, p, S0, width);
	uint8_t* done = NULL;
	if (!(which & 1) && (!v || v == (width == 8 ? ~0ull : 0xffffffff))) {
		// By -1, which the processor's own division fails at for the lowest number
		xAluI(e, X_CMP, width, R(b), -1);
		uint8_t* const other = xJcc(e, CC_NE, NULL);
		if (which == 0) {
			xNeg(e, width, R(S0));
			trapIf(c, CC_O, WASM_OVERFLOW);
		} else {
			xMovI(e, S1, 0);
		}
		done = xJmp(e, NULL);
		patchHere(e, other);
	}
	if (which & 1) {
		xMovI(e, S1, 0);
		xDiv(e, width, R(b));
	} else {
		if (width == 8) {
			e8(e, 0x48);
		}
		e8(e, 0x99);                            // the sign into edx
		emitOp1(e, width, 0xf7, 7, R(b));       // idiv
	}
	if (done) {
		patchHere(e, done);
	}
	give(c, p + 2, which < 2 ? S0 : S1);
}

// d = a op b, for the operations that have the same form. D is a register of its own or a's
static void combine(struct JitCode* c, int alu, int width, const struct Operand* p, bool eitherWay) {
	struct Emitter* const e = &c->e;
	const struct Operand* a = p, * b = p + 1;
	int d = place(c, p + 2, S0);
	if (isNumber(webOf(c, a)) && eitherWay) {
		a = p + 1, b = p;
	}
	const struct Web* const wb = webOf(c, b);
	if (isNumber(wb) && (width == 4 || isShort(wb->number))) {
		int32_t const v = (int32_t) (uint32_t) wb->number;
		int const from = take(c, a, d);
		if (from != d && (alu == X_ADD || (alu == X_SUB && v != INT32_MIN))) {
			xLea(e, width, d, M(from, alu == X_ADD ? v : -v));
		} else {
			xMovRR(e, 8, d, from);
			xAluI(e, alu, width, R(d), v);
		}
		give(c, p + 2, d);
		return;
	}
	if (registerOf(wb) == d && !wb->floating) {
		if (eitherWay) {
			const struct Operand* const other = a;
			a = b, b = other;
		} else {
			d = S0;
		}
	}
	if (alu == X_ADD) {
		int const x = registerOf(webOf(c, a)), y = registerOf(webOf(c, b));
		if (x >= 0 && y >= 0 && x != d && !webOf(c, a)->floating && !webOf(c, b)->floating) {
			xLea(e, width, d, MI(x, y, 1, 0));
			give(c, p + 2, d);
			return;
		}
	}
	takeTo(c, a, d, 8);
	xAluRM(e, alu, width, d, source(c, b, S1));
	give(c, p + 2, d);
}

static void multiplyBy(struct JitCode* c, const struct Operand* p, const struct Operand* to, int width, int32_t v) {
	int const d = place(c, to, S0);
	struct Opnd const a = source(c, p, S0);
	if (v > 0 && !(v & (v - 1))) {
		if (a.mem) {
			xLoad(&c->e, width, d, a);
		} else {
			xMovRR(&c->e, 8, d, a.reg);
		}
		xShiftI(&c->e, X_SHL, width, R(d), __builtin_ctz((uint32_t) v));
	} else {
		emitOp1(&c->e, width, 0x69, d, a);
		e32(&c->e, (uint32_t) v);
	}
	give(c, to, d);
}

// The integer instructions from clz on, which are in one order for both widths
static void integer(struct JitCode* c, int which, int width, const struct Operand* p) {
	struct Emitter* const e = &c->e;
	if (which >= 6 && which < 10) {
		divide(c, p, which - 6, width);
		return;
	}
	switch (which) {
	case 0: case 1: {
		struct Opnd const a = source(c, p, S1);
		emitOp2(e, width, 0x0f, which ? 0xbc : 0xbd, S0, a);        // the lowest or the highest bit's number; for 0 none
		number(c, S2, which ? (uint32_t) width * 8 : (uint32_t) width * 16 - 1);
		xCmov(e, CC_E, width, S0, R(S2));
		if (!which) {
			xAluI(e, X_XOR, width, R(S0), width * 8 - 1);
		}
		give(c, p + 1, S0);
		return;
	}
	case 2: {
		int const d = place(c, p + 1, S0);
		xSse(e, 0xf3, width, 0xb8, d, source(c, p, S0));
		give(c, p + 1, d);
		return;
	}
	case 3: combine(c, X_ADD, width, p, true); return;
	case 4: combine(c, X_SUB, width, p, false); return;
	case 10: combine(c, X_AND, width, p, true); return;
	case 11: combine(c, X_OR, width, p, true); return;
	case 12: combine(c, X_XOR, width, p, true); return;
	case 5: {
		for (int i = 0; i < 2; i++) {
			const struct Web* const by = webOf(c, p + 1 - i);
			if (isNumber(by) && (width == 4 || isShort(by->number))) {
				multiplyBy(c, p + i, p + 2, width, (int32_t) (uint32_t) by->number);
				return;
			}
		}
		int const d = place(c, p + 2, S0), second = registerOf(webOf(c, p + 1)) == d && !webOf(c, p + 1)->floating;
		takeTo(c, p + second, d, 8);
		xImul(e, width, d, source(c, p + !second, S1));
		give(c, p + 2, d);
		return;
	}
	default: {
		static const uint8_t shifts[5] = { X_SHL, X_SAR, X_SHR, X_ROL, X_ROR };
		const struct Web* const by = webOf(c, p + 1);
		int const d = place(c, p + 2, S0);
		if (by->constant) {
			takeTo(c, p, d, width);
			xShiftI(e, shifts[which - 13], width, R(d), (int) (by->number & (uint32_t) (width * 8 - 1)));
		} else {
			takeTo(c, p + 1, S2, 4);
			takeTo(c, p, d, width);
			xShiftCl(e, shifts[which - 13], width, R(d));
		}
		give(c, p + 2, d);
	}
	}
}

static void withNumber(struct JitCode* c, int which, uint32_t number, const struct Operand* p) {
	struct Emitter* const e = &c->e;
	int32_t const v = (int32_t) number;
	if (which == 2) {
		multiplyBy(c, p, p + 1, 4, v);
		return;
	}
	int const d = place(c, p + 1, S0), a = take(c, p, d);
	if (which < 2 && a != d) {
		xLea(e, 4, d, M(a, which ? -v : v));
	} else {
		if (a != d) {
			xMovRR(e, 4, d, a);
		}
		if (which < 2 || (which >= 7 && which < 10)) {
			xAluI(e, which == 0 ? X_ADD : which == 1 ? X_SUB : which == 7 ? X_AND : which == 8 ? X_OR : X_XOR, 4, R(d), v);
		} else {
			static const uint8_t shifts[5] = { X_SHL, X_SAR, X_SHR, X_ROL, X_ROR };
			xShiftI(e, shifts[which - 10], 4, R(d), v & 31);
		}
	}
	give(c, p + 1, d);
}

// The lesser or the greater: -0 is less than 0, and a NaN wins
static void lesser(struct JitCode* c, const struct Operand* p, bool greater, bool wide) {
	struct Emitter* const e = &c->e;
	moveFloat(c, V0, takeFloat(c, p, V0));
	int const b = takeFloat(c, p + 1, V1);
	compareFloats(c, V0, R(b), wide);
	uint8_t* const none = xJcc(e, CC_P, NULL);
	uint8_t* const alike = xJcc(e, CC_E, NULL);
	xSse(e, wide ? 0xf2 : 0xf3, 4, greater ? 0x5f : 0x5d, V0, R(b));
	uint8_t* const done = xJmp(e, NULL);
	patchHere(e, none);
	makeNan(c, V0, wide);
	uint8_t* const also = xJmp(e, NULL);
	patchHere(e, alike);
	withBits(c, greater ? ANDPS : ORPS, V0, b);
	patchHere(e, done);
	patchHere(e, also);
	giveFloat(c, p + 2, V0);
}

// The floating instructions from abs on, in one order for both widths
static void arithmetic(struct JitCode* c, int which, bool wide, const struct Operand* p) {
	struct Emitter* const e = &c->e;
	int const sign = wide ? 63 : 31;
	uint8_t const prefix = wide ? 0xf2 : 0xf3;
	if (which < 2) {
		int const d = placeFloat(c, p + 1, V0);
		moveFloat(c, d, takeFloat(c, p, d));
		if (which == 0) {
			shiftFloat(c, d, true, 1, wide);
			shiftFloat(c, d, false, 1, wide);
		} else {
			xSse(e, 0x66, 4, 0x76, V1, R(V1));      // all ones
			shiftFloat(c, V1, true, sign, wide);
			withBits(c, XORPS, d, V1);
		}
		giveFloat(c, p + 1, d);
	} else if (which < 7) {
		int const d = placeFloat(c, p + 1, V0);
		struct Opnd const a = sourceFloat(c, p, V0);
		if (which == 6) {
			xSse(e, prefix, 4, 0x51, d, a);
		} else {
			static const uint8_t ways[4] = { 10, 9, 11, 8 };
			e8(e, 0x66);
			emitRex(e, 4, d, a, false);
			e8(e, 0x0f), e8(e, 0x3a), e8(e, wide ? 0x0b : 0x0a);
			emitModrm(e, d, a);
			e8(e, ways[which - 2]);
		}
		rightNan(c, d, wide);
		giveFloat(c, p + 1, d);
	} else if (which < 11) {
		static const uint8_t ops[4] = { X_ADDSD, X_SUBSD, X_MULSD, X_DIVSD };
		int d = placeFloat(c, p + 2, V0);
		const struct Operand* a = p, * b = p + 1;
		if (d != V0 && registerOf(webOf(c, b)) == d && webOf(c, b)->floating) {
			if (which & 1) {
				a = p + 1, b = p;       // (add and multiply go either way)
			} else {
				d = V0;
			}
		}
		moveFloat(c, d, takeFloat(c, a, d));
		xSse(e, prefix, 4, ops[which - 7], d, sourceFloat(c, b, V1));
		rightNan(c, d, wide);
		giveFloat(c, p + 2, d);
	} else if (which < 13) {
		lesser(c, p, which == 12, wide);
	} else {
		// All of a but the sign, and b's
		moveFloat(c, V0, takeFloat(c, p, V0));
		moveFloat(c, V1, takeFloat(c, p + 1, V1));
		shiftFloat(c, V0, true, 1, wide);
		shiftFloat(c, V0, false, 1, wide);
		shiftFloat(c, V1, false, sign, wide);
		shiftFloat(c, V1, true, sign, wide);
		withBits(c, ORPS, V0, V1);
		giveFloat(c, p + 2, V0);
	}
}

static uint64_t floatBits(double v, bool wide) {
	union WasmValue bits = { .l = 0 };
	if (wide) {
		bits.d = v;
	} else {
		bits.f = (float) v;
	}
	return bits.l;
}

// Cuts a float that fits off to an integer in S0. V0 and V1 may be lost
static void cut(struct JitCode* c, int a, bool wideFrom, bool wideTo, bool isUnsigned) {
	struct Emitter* const e = &c->e;
	uint8_t const prefix = wideFrom ? 0xf2 : 0xf3;
	if (!wideTo || !isUnsigned) {
		xSse(e, prefix, 8, 0x2c, S0, R(a));
		return;
	}
	floatNumber(c, V1, floatBits(9223372036854775808.0, wideFrom));
	compareFloats(c, a, R(V1), wideFrom);
	uint8_t* const large = xJcc(e, CC_AE, NULL);
	xSse(e, prefix, 8, 0x2c, S0, R(a));
	uint8_t* const done = xJmp(e, NULL);
	patchHere(e, large);
	moveFloat(c, V0, a);
	xSse(e, prefix, 4, X_SUBSD, V0, R(V1));
	xSse(e, prefix, 8, 0x2c, S0, R(V0));
	number(c, S1, 0x8000000000000000);
	xAluRR(e, X_XOR, 8, R(S0), S1);
	patchHere(e, done);
}

// To an integer, trapping when it doesn't fit
static void truncate(struct JitCode* c, bool wideFrom, bool wideTo, bool isUnsigned, const struct Operand* p) {
	struct Emitter* const e = &c->e;
	int const a = takeFloat(c, p, V0);
	compareFloats(c, a, R(a), wideFrom);
	trapIf(c, CC_P, WASM_BAD_CONVERSION);
	if (wideTo) {
		double const low = isUnsigned ? -1.0 : wideFrom ? -9223372036854777856.0 : -9223373136366403584.0;
		floatNumber(c, V1, floatBits(low, wideFrom));
		compareFloats(c, a, R(V1), wideFrom);
		trapIf(c, CC_BE, WASM_OVERFLOW);
		floatNumber(c, V1, floatBits(isUnsigned ? 18446744073709551616.0 : 9223372036854775808.0, wideFrom));
		compareFloats(c, a, R(V1), wideFrom);
		trapIf(c, CC_AE, WASM_OVERFLOW);
		cut(c, a, wideFrom, true, isUnsigned);
	} else {
		// In 64 bits, where all that could fit does and the rest gives something else: is it the same as its low 32?
		cut(c, a, wideFrom, false, isUnsigned);
		if (isUnsigned) {
			xMovRR(e, 4, S1, S0);
		} else {
			xMovsxd(e, S1, R(S0));
		}
		xAluRR(e, X_CMP, 8, R(S1), S0);
		trapIf(c, CC_NE, WASM_OVERFLOW);
		xMovRR(e, 4, S0, S0);
	}
	give(c, p + 1, S0);
}

static void saturate(struct JitCode* c, int which, const struct Operand* p) {
	struct Emitter* const e = &c->e;
	bool const isUnsigned = which & 1, wideFrom = which & 2, wideTo = which & 4;
	int const a = takeFloat(c, p, V0);
	double const low = isUnsigned ? 0 : wideTo ? -9223372036854775808.0 : -2147483648.0;
	double const high = wideTo ? isUnsigned ? 18446744073709551616.0 : 9223372036854775808.0 : isUnsigned ? 4294967296.0 : 2147483648.0;
	number(c, S0, 0);
	compareFloats(c, a, R(a), wideFrom);
	uint8_t* const none = xJcc(e, CC_P, NULL);
	floatNumber(c, V1, floatBits(low, wideFrom));
	compareFloats(c, a, R(V1), wideFrom);
	number(c, S0, isUnsigned ? 0 : wideTo ? 0x8000000000000000 : 0x80000000);
	uint8_t* const least = xJcc(e, CC_BE, NULL);
	floatNumber(c, V1, floatBits(high, wideFrom));
	compareFloats(c, a, R(V1), wideFrom);
	number(c, S0, (wideTo ? ~0ull : 0xffffffff) >> !isUnsigned);
	uint8_t* const most = xJcc(e, CC_AE, NULL);
	cut(c, a, wideFrom, wideTo, isUnsigned);
	if (!wideTo) {
		xMovRR(e, 4, S0, S0);
	}
	patchHere(e, none);
	patchHere(e, least);
	patchHere(e, most);
	give(c, p + 1, S0);
}

static void convert(struct JitCode* c, int op, const struct Operand* p) {
	struct Emitter* const e = &c->e;
	int const which = op - 0xa7;
	if ((which >= 1 && which <= 4) || (which >= 7 && which <= 10)) {
		int const n = which <= 4 ? which - 1 : which - 7;
		truncate(c, n >= 2, which >= 7, n & 1, p);
		return;
	}
	if (op == 0xb6 || op == 0xbb) {
		int const d = placeFloat(c, p + 1, V0);
		xSse(e, op == 0xb6 ? 0xf2 : 0xf3, 4, 0x5a, d, sourceFloat(c, p, V0));
		rightNan(c, d, op == 0xbb);
		giveFloat(c, p + 1, d);
		return;
	}
	if (op >= 0xb2 && op <= 0xba) {
		int const from = (op - 0xb2) % 5, d = placeFloat(c, p + 1, V0);
		uint8_t const prefix = op >= 0xb7 ? 0xf2 : 0xf3;
		if (from == 0) {
			struct Opnd const a = source(c, p, S0);
			withBits(c, XORPS, d, d);
			xSse(e, prefix, 4, 0x2a, d, a);
		} else {
			takeTo(c, p, S0, from == 1 ? 4 : 8);
			withBits(c, XORPS, d, d);
			uint8_t* large = NULL;
			if (from == 3) {
				xTest(e, 8, R(S0), S0);
				large = xJcc(e, CC_S, NULL);
			}
			xSse(e, prefix, 8, 0x2a, d, R(S0));
			if (large) {
				// Half of it, with a bit for what is lost, and then twice that
				uint8_t* const done = xJmp(e, NULL);
				patchHere(e, large);
				xMovRR(e, 8, S1, S0);
				xShiftI(e, X_SHR, 8, R(S0), 1);
				xAluI(e, X_AND, 4, R(S1), 1);
				xAluRR(e, X_OR, 8, R(S0), S1);
				xSse(e, prefix, 8, 0x2a, d, R(S0));
				xSse(e, prefix, 4, X_ADDSD, d, R(d));
				patchHere(e, done);
			}
		}
		giveFloat(c, p + 1, d);
		return;
	}
	if (op == 0xbe || op == 0xbf) {
		int const d = placeFloat(c, p + 1, V0);
		xMovToXmm(e, op == 0xbe ? 4 : 8, d, take(c, p, S0));
		giveFloat(c, p + 1, d);
		return;
	}
	int const d = place(c, p + 1, S0);
	if (op == 0xbc || op == 0xbd) {
		xMovFromXmm(e, op == 0xbc ? 4 : 8, d, takeFloat(c, p, V0));
		give(c, p + 1, d);
		return;
	}
	int const a = take(c, p, S0);
	switch (op) {
	case 0xa7: case 0xad: xMovRR(e, 4, d, a); break;
	case 0xac: case 0xc4: xMovsxd(e, d, R(a)); break;
	case 0xc0: xMovsx(e, d, 1, R(a)); break;
	case 0xc1: xMovsx(e, d, 2, R(a)); break;
	case 0xc2: emitOp2(e, 8, 0x0f, 0xbe, d, R(a)); break;
	default: emitOp2(e, 8, 0x0f, 0xbf, d, R(a)); break;
	}
	give(c, p + 1, d);
}

// --- Moves and calls

static void move(struct JitCode* c, const struct Operand* p) {
	const struct Web* const from = webOf(c, p), * const to = webOf(c, p + 1);
	if ((from->reg >= 0 && from->floating) || (from->reg < 0 && !from->constant && to->reg >= 0 && to->floating)) {
		giveFloat(c, p + 1, takeFloat(c, p, placeFloat(c, p + 1, V0)));
	} else if (isNumber(from) && to->reg >= 0 && to->floating) {
		floatNumber(c, floating[to->reg], from->number);
	} else {
		give(c, p + 1, take(c, p, place(c, p + 1, S0)));
	}
}

static void choose(struct JitCode* c, const struct Operand* p, int condition) {
	const struct Web* const to = webOf(c, p + 3);
	if (to->reg >= 0 && to->floating) {
		int const d = floating[to->reg];
		const struct Web* const b = webOf(c, p + 1);
		bool const second = b->reg == to->reg && b->floating;
		if (!second) {
			moveFloat(c, d, takeFloat(c, p, d));
		}
		struct Jumps const over = jumpIf(c, second ? condition ^ 1 : condition);
		moveFloat(c, d, takeFloat(c, p + (second ? 0 : 1), d));
		landHere(c, over);
		return;
	}
	// The one that is there unless the other is wanted. (A move takes one condition, or either of two)
	int const d = place(c, p + 3, S0);
	const struct Web* const a = webOf(c, p), * const b = webOf(c, p + 1);
	bool const inA = a->reg >= 0 && !a->floating && general[a->reg] == d, inB = b->reg >= 0 && !b->floating && general[b->reg] == d;
	bool const first = condition == FLOAT_E || (condition != FLOAT_NE && inA);
	int const wanted = first ? condition ^ 1 : condition, to_ = (first ? inB : inA) ? S0 : d;
	takeTo(c, p + (first ? 0 : 1), to_, 8);
	struct Opnd const other = source(c, p + (first ? 1 : 0), S1);
	if (wanted == FLOAT_NE) {
		xCmov(&c->e, CC_NE, 8, to_, other);
		xCmov(&c->e, CC_P, 8, to_, other);
	} else {
		xCmov(&c->e, wanted, 8, to_, other);
	}
	give(c, p + 3, to_);
}

// The registers in use that a call spoils, to the frame before it and back after
static void aside(struct JitCode* c, const struct Inst* in, bool back) {
	const struct Jit* const j = c->j;
	uint32_t const inst = (uint32_t) (in - j->insts);
	while (c->crossing < j->crossingCount && j->crossings[c->crossing].inst < inst) {
		c->crossing++;
	}
	for (uint32_t i = c->crossing; i < j->crossingCount && j->crossings[i].inst == inst; i++) {
		const struct Web* const web = &j->webs[j->crossings[i].web];
		int const reg = registerOf(web);
		if (web->constant) {
			if (back && web->floating) {
				floatNumber(c, reg, web->number);
			} else if (back) {
				number(c, reg, web->number);
			}
		} else if (web->floating && back) {
			loadFloat(c, reg, inFrame(web->place), true);
		} else if (web->floating) {
			storeFloat(c, inFrame(web->place), reg, true);
		} else if (back) {
			xLoad(&c->e, 8, reg, inFrame(web->place));
		} else {
			xStore(&c->e, 8, inFrame(web->place), reg);
		}
	}
}

// Calls C on the processor's own stack. What is kept over a call here but not there waits below rsp
static void callC(struct JitCode* c, uint64_t function) {
	struct Emitter* const e = &c->e;
	xStore(e, 8, M(RSP, -8), R10);
	xStore(e, 8, M(RSP, -16), R11);
	for (int i = 0; i < 4; i++) {
		storeFloat(c, M(RSP, -24 - i * 8), floating[KEPT_FLOATING + i], true);
	}
	xStore(e, 8, FIELD(fuel), FUEL);
	xStore(e, 8, FIELD(codeStack), RSP);
	xLoad(e, 8, RSP, FIELD(hostStack));
	xMovI64(e, S0, function);
	xCallR(e, S0);
	xLoad(e, 8, RSP, FIELD(codeStack));
	xLoad(e, 8, FUEL, FIELD(fuel));
	xLoad(e, 8, MEMORY, FIELD(memory));
	xLoad(e, 8, R10, M(RSP, -8));
	xLoad(e, 8, R11, M(RSP, -16));
	for (int i = 0; i < 4; i++) {
		loadFloat(c, floating[KEPT_FLOATING + i], M(RSP, -24 - i * 8), true);
	}
}

static void call(struct JitCode* c, const union Word* pc, const struct Inst* in) {
	struct Emitter* const e = &c->e;
	const struct Operand* const p = &c->j->operands[in->operands];
	for (uint32_t i = 0; i < in->operandCount; i++) {
		if (!p[i].made && p[i].kind == KIND_HOME) {
			toFrame(c, &p[i]);
		}
	}
	aside(c, in, false);
	if (pc->op == OP_CALL_INDIRECT) {
		int32_t const table = (int32_t) (pc->b * sizeof(struct Table));
		takeTo(c, p, S0, 4);
		xLoad(e, 8, S1, FIELD(tables));
		xAluRM(e, X_CMP, 4, S0, M(S1, table + (int32_t) offsetof(struct Table, size)));
		trapIf(c, CC_AE, WASM_UNDEFINED_ELEMENT);
		xLoad(e, 8, S1, M(S1, table + (int32_t) offsetof(struct Table, elements)));
		xLoad(e, 4, S0, MI(S1, S0, 4, 0));
		xTest(e, 4, R(S0), S0);
		trapIf(c, CC_E, WASM_NULL_ELEMENT);
		emitOp1(e, 8, 0x69, S1, R(S0));
		e32(e, sizeof(struct Function));
		xAluRM(e, X_ADD, 8, S1, FIELD(functions));
		xAluI(e, X_SUB, 8, R(S1), sizeof(struct Function));
		xAluI(e, X_CMP, 4, M(S1, offsetof(struct Function, type)), pc[1].lo);
		trapIf(c, CC_NE, WASM_WRONG_TYPE);
	}
	takeFuel(c);
	int32_t const deeper = c->j->copy ? pc[1].hi * SAVE_STEP : 0;
	xAluI(e, X_ADD, 8, R(FRAME), pc->d * 8);
	if (deeper) {
		xAluI(e, X_SUB, 8, R(RSP), deeper);
	}
	if (pc->op == OP_CALL_INDIRECT) {
		emitOp1(e, 4, 0xff, 2, M(S1, offsetof(struct Function, native)));
	} else {
		remember(c, &c->calls, xCall(e, e->p), (uint32_t) pc[1].lo);
	}
	if (deeper) {
		xAluI(e, X_ADD, 8, R(RSP), deeper);
	}
	xAluI(e, X_SUB, 8, R(FRAME), pc->d * 8);
	aside(c, in, true);
	for (uint32_t i = 0; i < in->operandCount; i++) {
		if (p[i].made) {
			fromFrame(c, &p[i]);
		}
	}
}

// One of the instructions that are done in C
static void bulk(struct JitCode* c, const union Word* pc, const struct Inst* in) {
	struct Emitter* const e = &c->e;
	const struct Operand* const p = &c->j->operands[in->operands];
	for (uint32_t i = 0; i < in->operandCount; i++) {
		if (!p[i].made) {
			toFrame(c, &p[i]);
		}
	}
	aside(c, in, false);
	xMovRR(e, 8, RDI, WASM);
	xMovRR(e, 8, RSI, FRAME);
	xMovI64(e, RDX, (uint64_t) (uintptr_t) (c->j->copy ? c->j->f->code + c->j->copy->origin[in->at] : pc));
	callC(c, (uint64_t) (uintptr_t) wasmBulk);
	xTest(e, 4, R(RAX), RAX);
	trapIf(c, CC_NE, TRAP_GIVEN);
	aside(c, in, true);
	for (uint32_t i = 0; i < in->operandCount; i++) {
		if (p[i].made) {
			fromFrame(c, &p[i]);
		}
	}
}

static void table(struct JitCode* c, const union Word* pc, uint32_t at, const struct Operand* p) {
	struct Emitter* const e = &c->e;
	uint32_t const ways = (uint32_t) pc[1].lo;
	takeTo(c, p, S0, 4);
	number(c, S2, ways);
	xAluRR(e, X_CMP, 4, R(S0), S2);
	xCmov(e, CC_A, 4, S0, R(S2));
	e8(e, 0x48), e8(e, 0x8d), e8(e, 0x15);      // lea rdx, [rip + what comes]
	uint8_t* const here = e->p;
	e32(e, 0);
	xLea(e, 8, S1, MI(S1, S0, 8, 0));
	xJmpR(e, S1);
	patchHere(e, here);
	// A jump for each, 8 bytes apart. Those that go back take fuel on the way
	uint8_t* const first = e->p;
	for (uint32_t k = 0; k <= ways; k++) {
		int32_t const offset = pc[2 + k].lo;
		uint8_t* const site = xJmp(e, NULL);
		e8(e, 0xcc), e8(e, 0xcc), e8(e, 0xcc);
		if (offset > 0) {
			remember(c, &c->branches, site, c->j->blockAt[at + (uint32_t) offset]);
		}
	}
	for (uint32_t k = 0; k <= ways; k++) {
		if (pc[2 + k].lo <= 0) {
			patchHere(e, first + k * 8 + 1);
			branch(c, ALWAYS, at, pc[2 + k].lo);
		}
	}
}

// --- Functions

struct Kept { bool general[4], floating[4]; };

static void keep(struct JitCode* c, const struct Kept* kept, bool back) {
	for (int i = 0; i < 4; i++) {
		struct Opnd const at = M(RSP, -8 - i * 8), atFloat = M(RSP, -40 - i * 8);
		if (kept->general[i] && back) {
			xLoad(&c->e, 8, general[KEPT + i], at);
		} else if (kept->general[i]) {
			xStore(&c->e, 8, at, general[KEPT + i]);
		}
		if (kept->floating[i] && back) {
			loadFloat(c, floating[KEPT_FLOATING + i], atFloat, true);
		} else if (kept->floating[i]) {
			storeFloat(c, atFloat, floating[KEPT_FLOATING + i], true);
		}
	}
}

static void leave(struct JitCode* c, const struct Kept* kept) {
	if (c->j->calls) {
		xAluI(&c->e, X_ADD, 8, R(RSP), SAVE_STEP - 8);
	}
	keep(c, kept, true);
	xRet(&c->e);
}

static void noRoom(struct JitCode* c, int condition) {
	if (c->j->copy) {
		xJcc(&c->e, condition, c->plain);
	} else {
		trapIf(c, condition, WASM_STACK_FULL);
	}
}

static void begin(struct JitCode* c, struct Kept* kept) {
	struct Emitter* const e = &c->e;
	const struct Jit* const j = c->j;
	memset(kept, 0, sizeof(*kept));
	for (uint32_t i = 0; i < j->webCount; i++) {
		int const reg = j->webs[i].reg;
		if (reg >= 0 && reg >= (j->webs[i].floating ? KEPT_FLOATING : KEPT)) {
			*(j->webs[i].floating ? &kept->floating[reg - KEPT_FLOATING] : &kept->general[reg - KEPT]) = true;
		}
	}
	int from = RSP;
	if (j->copy) {
		xLea(e, 8, S1, M(RSP, -(int32_t) (j->copy->levels * SAVE_STEP)));
		from = S1;
	}
	xAluRM(e, X_CMP, 8, from, FIELD(savesEnd));
	noRoom(c, CC_BE);
	xLea(e, 8, S0, inFrame(j->ownFrame));
	xAluRM(e, X_CMP, 8, S0, FIELD(stackEnd));
	noRoom(c, CC_A);
	keep(c, kept, false);
	if (j->calls) {
		xAluI(e, X_SUB, 8, R(RSP), SAVE_STEP - 8);
	}
	// Parameters are in the frame; the other locals start as 0
	for (uint32_t i = 0; i < j->frame; i++) {
		if (j->entry[i] == NO_WEB) {
			continue;
		}
		struct Operand const p = { .place = i, .web = j->entry[i], .kind = KIND_HOME, .made = true };
		const struct Web* const web = webOf(c, &p);
		if (i < j->f->params || i >= j->f->locals) {
			fromFrame(c, &p);
		} else if (web->reg >= 0 && web->floating) {
			floatNumber(c, floating[web->reg], 0);
		} else if (web->reg >= 0) {
			xMovI(e, general[web->reg], 0);
		} else if (web->uses) {
			xStoreI(e, 8, inFrame(i), 0);
		}
	}
}

// Where a global's value is; S1 may be lost
static struct Opnd global(struct JitCode* c, uint32_t i) {
	if (c->w->globalCount <= WASM_NEAR) {
		return field(offsetof(struct Wasm, nearGlobals) + i * 8);
	}
	xLoad(&c->e, 8, S1, FIELD(globalValues));
	return M(S1, (int32_t) (i * 8));
}

// Whether a compare's result is only wanted by instructions that can take it from the flags, before the
// flags change
static bool staysInFlags(const struct Jit* j, const struct Inst* in, uint32_t web) {
	uint32_t left = j->webs[web].uses;
	const struct Inst* const end = j->insts + j->blocks[in->block].end;
	for (const struct Inst* next = in + 1; left && next < end; next++) {
		const struct Operand* const q = &j->operands[next->operands];
		int const op = next->pc->op;
		if (op == OP_BR_IF || op == OP_BR_IFNOT || op == OP_SELECT) {
			if (q[op == OP_SELECT ? 2 : 0].web != web || (op == OP_SELECT && (q[0].web == web || q[1].web == web))) {
				return false;
			}
			left--;
			continue;
		}
		if (op != OP_NOTHING && op != OP_MOVE && op != OP_CONST && op != OP_GLOBAL_GET && op != OP_GLOBAL_SET32 && op != OP_GLOBAL_SET64) {
			return false;
		}
		for (uint32_t o = 0; o < next->operandCount; o++) {
			if (q[o].web == web) {
				return false;
			}
		}
	}
	return !left && j->webs[web].uses && j->webs[web].makers == 1;
}

static void instruction(struct JitCode* c, const struct Inst* in, const struct Kept* kept) {
	struct Emitter* const e = &c->e;
	const struct Jit* const j = c->j;
	const union Word* const pc = in->pc;
	const struct Operand* const p = &j->operands[in->operands];
	int const op = pc->op;
	int const nearer = op >= 0x28 + OP_FAR && op <= 0x3e + OP_FAR ? op - OP_FAR : op;
	if (nearer <= 0x35) {
		load(c, pc, nearer - 0x28, p);
	} else if (nearer <= 0x3e) {
		store(c, pc, p);
	} else if (isCompare(op)) {
		int const condition = compare(c, pc, p);
		const struct Operand* const result = p + in->operandCount - 1;
		if (staysInFlags(j, in, result->web)) {
			c->flagsWeb = result->web;
			c->flagsCondition = condition;
			return;
		}
		yesOrNo(c, result, condition);
	} else if (op <= 0x78) {
		integer(c, op - 0x67, 4, p);
	} else if (op <= 0x8a) {
		integer(c, op - 0x79, 8, p);
	} else if (op <= 0x98) {
		arithmetic(c, op - 0x8b, false, p);
	} else if (op <= 0xa6) {
		arithmetic(c, op - 0x99, true, p);
	} else if (op <= 0xc4) {
		convert(c, op, p);
	} else if (op >= OP_SATURATE && op < OP_SATURATE + 8) {
		saturate(c, op - OP_SATURATE, p);
	} else if (op >= OP_BR_CMP_IMM) {
		compareWith(c, p, (uint32_t) (int16_t) pc->b, 4);
		branch(c, integers[op - OP_BR_CMP_IMM], in->at, pc[1].lo);
	} else if (op >= OP_BR_CMP) {
		compareTwo(c, p, 4);
		branch(c, integers[op - OP_BR_CMP], in->at, pc[1].lo);
	} else if (op >= OP_I32_IMM) {
		withNumber(c, op - OP_I32_IMM, (uint32_t) (int16_t) pc->b, p);
	} else {
		switch (op) {
		case OP_MOVE:
			move(c, p);
			break;
		case OP_CONST: {
			const struct Web* const web = webOf(c, p);
			if (web->reg < 0 && web->constant) {
				break;          // (made where it is wanted)
			}
			if (web->reg >= 0 && web->floating) {
				floatNumber(c, floating[web->reg], pc[1].whole);
				break;
			}
			if (web->reg < 0 && isShort(pc[1].whole)) {
				xStoreI(e, 8, inFrame(p->place), (uint32_t) pc[1].whole);
				break;
			}
			int const d = place(c, p, S0);
			number(c, d, pc[1].whole);
			give(c, p, d);
			break;
		}
		case OP_BR:
			branch(c, ALWAYS, in->at, pc[1].lo);
			break;
		case OP_BR_IF: case OP_BR_IFNOT: {
			int condition = c->flagsCondition;
			if (p->web != c->flagsWeb) {
				compareWith(c, p, 0, 4);
				condition = CC_NE;
			}
			branch(c, op == OP_BR_IF ? condition : condition ^ 1, in->at, pc[1].lo);
			break;
		}
		case OP_BR_TABLE:
			table(c, pc, in->at, p);
			break;
		case OP_RETURN_1: {
			const struct Web* const web = webOf(c, p);
			if (web->reg >= 0 && web->floating) {
				storeFloat(c, inFrame(0), floating[web->reg], true);
			} else {
				xStore(e, 8, inFrame(0), take(c, p, S0));
			}
			leave(c, kept);
			break;
		}
		case OP_RETURN_N:
			for (uint32_t i = 0; i < in->operandCount; i++) {
				toFrame(c, &p[i]);
			}
			for (uint32_t i = 0; pc->a && i < in->operandCount; i++) {
				xLoad(e, 8, S0, inFrame(p[i].place));
				xStore(e, 8, inFrame(i), S0);
			}
			leave(c, kept);
			break;
		case OP_RETURN:
			leave(c, kept);
			break;
		case OP_CALL: case OP_CALL_INDIRECT:
			call(c, pc, in);
			break;
		case OP_SELECT:
			if (p[2].web != c->flagsWeb) {
				compareWith(c, p + 2, 0, 4);
			}
			choose(c, p, p[2].web == c->flagsWeb ? c->flagsCondition : CC_NE);
			break;
		case OP_GLOBAL_GET: {
			const struct Web* const web = webOf(c, p);
			struct Opnd const g = global(c, pc->a);
			if (web->reg >= 0 && web->floating) {
				loadFloat(c, floating[web->reg], g, true);
			} else {
				int const d = place(c, p, S0);
				xLoad(e, 8, d, g);
				give(c, p, d);
			}
			break;
		}
		case OP_GLOBAL_SET32: case OP_GLOBAL_SET64: {
			struct Opnd const g = global(c, pc->d);
			const struct Web* const web = webOf(c, p);
			uint64_t const v = op == OP_GLOBAL_SET32 ? (uint32_t) web->number : web->number;
			if (isNumber(web) && isShort(v)) {
				xStoreI(e, 8, g, (uint32_t) v);
				break;
			}
			int a = take(c, p, S0);
			// (Its upper half is part of a state, and what was a float or in the frame may have anything there)
			if (op == OP_GLOBAL_SET32 && !(web->clean && web->reg >= 0 && !web->floating)) {
				xMovRR(e, 4, S0, a);
				a = S0;
			}
			xStore(e, 8, g, a);
			break;
		}
		case OP_REF_NULL:
			compareWith(c, p, 0, 8);
			yesOrNo(c, p + 1, CC_E);
			break;
		case OP_NOTHING:
			break;
		case OP_STORE_PAIR:
			storePair(c, pc, p);
			break;
		case OP_ENTER:
			takeFuel(c);
			break;
		case OP_UNREACHABLE:
			trap(c, WASM_UNREACHABLE);
			break;
		case OP_MEMORY_SIZE: {
			int const d = place(c, p, S0);
			xLoad(e, 4, d, FIELD(pages));
			give(c, p, d);
			break;
		}
		default:
			bulk(c, pc, in);
		}
	}
}

bool backendFunction(struct JitCode* c, const struct Jit* j) {
	struct Emitter* const e = &c->e;
	struct Kept kept;
	uint8_t* const start = e->p;
	c->j = j;
	c->branches.count = c->traps.count = c->lateCount = 0;
	c->crossing = 0;
	c->flagsWeb = NO_WEB;
	size_t const calls = c->calls.count;
	c->blocks = calloc(j->blockCount + 1, sizeof(*c->blocks));
	c->checked = calloc(j->webCount + 1, sizeof(*c->checked));
	c->checkedIn = calloc(j->webCount + 1, sizeof(*c->checkedIn));
	bool good = c->blocks && c->checked && c->checkedIn;
	if (good) {
		if (!j->copy) {
			c->plain = start;
		}
		c->w->functions[j->f - c->w->functions].native = start;
		begin(c, &kept);
	}
	for (uint32_t b = 0; good && b < j->blockCount; b++) {
		if (!j->blocks[b].reached) {
			continue;
		}
		c->blocks[b] = e->p;
		c->block = b;
		for (uint32_t i = j->blocks[b].first; i < j->blocks[b].end; i++) {
			const struct Inst* const in = &j->insts[i];
			instruction(c, in, &kept);
			for (uint32_t o = 0; o < in->operandCount; o++) {
				if (j->operands[in->operands + o].made) {
					c->checked[j->operands[in->operands + o].web] = 0;
				}
			}
		}
	}
	if (good) {
		lateNans(c);
	}
	for (uint32_t why = 1; good && why <= TRAP_GIVEN; why++) {
		const uint8_t* stub = NULL;
		for (size_t i = 0; i < c->traps.count; i++) {
			if (c->traps.list[i].to != why) {
				continue;
			}
			if (!stub) {
				stub = e->p;
				if (why != TRAP_GIVEN) {
					xMovI(e, RAX, why);
				}
				xJmp(e, c->leave);
			}
			if (e->p <= e->end) {
				patchRel32(c->traps.list[i].at, stub);
			}
		}
	}
	good = good && !c->failed && e->p <= e->end;
	for (size_t i = 0; good && i < c->branches.count; i++) {
		patchRel32(c->branches.list[i].at, c->blocks[c->branches.list[i].to]);
	}
	free(c->blocks);
	free(c->checked);
	free(c->checkedIn);
	if (!good && j->copy) {
		// As if it had never been tried
		e->p = start;
		c->failed = false;
		c->calls.count = calls;
		c->w->functions[j->f - c->w->functions].native = c->plain;
	}
	return good;
}

// --- The module

enum { ROOM = (WASM_CALLS + 2) * SAVE_STEP + SIGNAL_ROOM };

struct JitCode* backendBegin(struct Wasm* w) {
	__builtin_cpu_init();
	struct JitCode* const c = calloc(1, sizeof(*c));
	if (!c || w->globalCount > 4000 || w->tableCount > 100 || !__builtin_cpu_supports("sse4.1") || !__builtin_cpu_supports("popcnt")) {
		free(c);
		return NULL;
	}
	c->w = w;
	c->size = ((w->codeSize + jitCopyRoom(w)) * 96 + (size_t) w->functionCount * 512 + 0x10000 + 0xffff) & ~(size_t) 0xffff;
	void* const code = c->size < 1 << 28 ? mmap(NULL, c->size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0) : MAP_FAILED;
	// (Only what is used of this is ever there)
	void* const room = mmap(NULL, ROOM, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	c->room = room == MAP_FAILED ? NULL : room;
	struct Emitter* const e = &c->e;
	e->start = code == MAP_FAILED ? NULL : code;
	if (!e->start || !c->room) {
		backendFree(c);
		return NULL;
	}
	w->saves = c->room + ROOM;
	w->savesEnd = w->saves - 8 - (WASM_CALLS + 1) * SAVE_STEP;
	w->stackEnd = w->stack + WASM_STACK;
	e->p = e->start;
	e->end = e->start + c->size;

	// The way in, with struct Wasm and the function; and out, with the trap
	static const uint8_t saved[6] = { RBX, RBP, R12, R13, R14, R15 };
	for (int i = 0; i < 6; i++) {
		xPush(e, saved[i]);
	}
	xAluI(e, X_SUB, 8, R(RSP), 24);
	emitOp2(e, 4, 0x0f, 0xae, 3, M(RSP, 0));    // stmxcsr
	xStoreI(e, 4, M(RSP, 4), 0x1f80);           // (to the nearest, small numbers kept, nothing raised)
	emitOp2(e, 4, 0x0f, 0xae, 2, M(RSP, 4));    // ldmxcsr
	xMovRR(e, 8, WASM, RDI);
	xStore(e, 8, FIELD(hostStack), RSP);
	xLoad(e, 8, MEMORY, FIELD(memory));
	xLoad(e, 8, FRAME, FIELD(stack));
	xLoad(e, 8, FUEL, FIELD(fuel));
	xLoad(e, 8, RSP, FIELD(saves));
	xCallR(e, RSI);
	xMovI(e, RAX, WASM_OK);
	c->leave = e->p;
	xStore(e, 8, FIELD(fuel), FUEL);
	xLoad(e, 8, RSP, FIELD(hostStack));
	emitOp2(e, 4, 0x0f, 0xae, 2, M(RSP, 0));
	xAluI(e, X_ADD, 8, R(RSP), 24);
	for (int i = 6; i-- > 0;) {
		xPop(e, saved[i]);
	}
	xRet(e);

	// The host's functions, to be called as compiled ones are
	for (uint32_t i = 0; i < w->importedFunctions; i++) {
		w->functions[i].native = e->p;
		xMovRR(e, 8, RDI, WASM);
		xMovRR(e, 8, RSI, FRAME);
		callC(c, (uint64_t) (uintptr_t) w->functions[i].host->call);
		xTest(e, 4, R(RAX), RAX);
		xJcc(e, CC_NE, c->leave);
		xRet(e);
	}
	if (e->p > e->end) {
		backendFree(c);
		return NULL;
	}
	return c;
}

bool backendEnd(struct JitCode* c) {
	for (size_t i = 0; i < c->calls.count; i++) {
		patchRel32(c->calls.list[i].at, c->w->functions[c->calls.list[i].to].native);
	}
	free(c->calls.list);
	free(c->branches.list);
	free(c->traps.list);
	free(c->lates);
	c->calls.list = c->branches.list = c->traps.list = NULL;
	c->lates = NULL;
	return !mprotect(c->e.start, c->size, PROT_READ | PROT_EXEC);
}

void backendFree(struct JitCode* c) {
	if (!c) {
		return;
	}
	if (c->e.start) {
		munmap(c->e.start, c->size);
	}
	if (c->room) {
		munmap(c->room, ROOM);
	}
	c->w->saves = NULL;
	free(c->calls.list);
	free(c->branches.list);
	free(c->traps.list);
	free(c->lates);
	free(c);
}

enum WasmTrap backendRun(struct JitCode* c, const struct Function* f) {
	uint32_t (*enter)(struct Wasm*, const void*);
	void* const start = c->e.start;
	memcpy(&enter, &start, sizeof(enter));
	return (enum WasmTrap) enter(c->w, f->native);
}
