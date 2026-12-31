/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 * Licensed under the GNU General Public License, version 2 or (at your option) any later version: see LICENSE. */

// The recompiler's 32-bit ARM backend, for ARMv7-A with NEON.
//
// Registers in compiled code:
//   r8   fuel left                 r9   the memory
//   r10  the function's frame      r11  struct Wasm
//   r1-r7, d0-d12  webs (jit.c)
//   r0, r12, lr, d13-d19  scratch
//   sp   where functions save registers: a stack of its own, with a fixed step for each call's depth, so
//        that it is full where the interpreter's is
// A web of 64 bits is always in a floating register. One of 32 has all it is in the low half: whatever
// takes 64 bits from it gets zeros above them.
// A trap can leave from anywhere, however deep: the way out takes the processor's own stack back. C is called
// on that one too. The arithmetic runs with FPSCR.DN set: every NaN it makes is then the positive quiet one
// with nothing in it, which is what the engine promises. NEON is only used for integers.

#include "../jit-internal.h"
#include "a32/emit.h"

#include <math.h>
#include <stddef.h>
#include <sys/auxv.h>
#include <sys/mman.h>

enum { FUEL = R8, MEMORY = R9, FRAME = R10, WASM = R11, FAR = R7 };
enum { S0 = R12, S1 = LR, S2 = R0, V0 = 13, V1 = 14, V2 = 15, N0 = 16, N1 = 17, N2 = 18 };
enum { SAVE_STEP = 64 };        // the return address, r4-r7 and d8-d12
enum { SIGNAL_ROOM = 0x10000 }; // below the deepest, for what the system puts there at a signal

static const uint8_t general[] = { R1, R2, R3, R4, R5, R6, R7 };
enum { FLOATS = 13, KEPT = 3, KEPT_FLOATING = 8 };
const bool jitPointers = false;
const struct JitRegisters jitGeneral = { sizeof(general), KEPT }, jitFloating = { FLOATS, KEPT_FLOATING };
const uint32_t jitNear = 127;           // the last place that a floating load reaches; past it FAR is needed
const bool jitNarrow = true;

#define FIELD(name) ((int32_t) offsetof(struct Wasm, name))

struct Site {
	uint8_t* at;
	uint32_t to;                // a block, a trap or a function
};

struct Sites {
	struct Site* list;
	size_t count, room;
};

struct Late {
	uint8_t* at, * back;
	uint32_t room;              // the highest address that will do
	int reg;
};

struct JitCode {
	struct Wasm* w;
	struct Emitter e;
	size_t size;
	uint8_t* room;              // sp's
	uint8_t* leave;             // where a trap goes, its number in r0
	bool divides;               // the processor has a division
	struct Sites calls;
	bool failed;

	// The function being written
	uint8_t* plain;             // and where it is without others in it
	const struct Jit* j;
	uint8_t** blocks;           // where each is
	uint32_t crossing;          // the first that may still come
	struct Sites branches, traps;
	struct Late* lates;         // checks that the quick one leaves to be done exactly, after the code
	size_t lateCount, lateRoom;
	uint64_t* checked;          // by web: how far past it memory was found to be there, and in which block
	uint32_t* checkedIn;
	uint32_t block;
	uint32_t s1Web;             // the one whose address in the computer's memory is in S1 just now, or NO_WEB
	uint32_t flagsWeb;          // a compare's result that is in the flags alone, and the condition for it
	int flagsCondition;
};

enum { TRAP_GIVEN = WASM_TRAPS };   // the trap whose number is in r0 already

// --- Instructions a32/emit.h hasn't got

enum {
	ON_DOUBLES = 0x100,
	VADD = 0x0e300a00, VSUB = 0x0e300a40, VMUL = 0x0e200a00, VDIV = 0x0e800a00,
	VMOV = 0x0eb00a40, VABS = 0x0eb00ac0, VNEG = 0x0eb10a40, VSQRT = 0x0eb10ac0, VCMP = 0x0eb40a40,
	VCVT_S32 = 0x0ebd0ac0, VCVT_U32 = 0x0ebc0ac0, VCVT_FROM_S32 = 0x0eb80ac0, VCVT_FROM_U32 = 0x0eb80a40,
};
#define NEON_ADD 0xf2300800u
#define NEON_SUB 0xf3300800u
#define NEON_AND 0xf2000110u
#define NEON_ORR 0xf2200110u
#define NEON_EOR 0xf3000110u
#define NEON_SHL 0xf3300400u        // the third by the second, whose low byte is how far to the left; zeros come in
#define NEON_SHL_SIGNED 0xf2300400u
#define NEON_ZERO 0xf2800010u

// A floating instruction for d = n op m
static void vfp(struct JitCode* c, int condition, uint32_t op, int d, int n, int m) {
	emit32(&c->e, cond(condition) | op | (uint32_t) n << 16 | (uint32_t) d << 12 | (uint32_t) m);
}
static void neon(struct JitCode* c, uint32_t op, int d, int n, int m) {
	emit32(&c->e, op | (uint32_t) (d & 15) << 12 | (uint32_t) (d >> 4) << 22 | (uint32_t) (n & 15) << 16 | (uint32_t) (n >> 4) << 7 | (uint32_t) (m & 15) | (uint32_t) (m >> 4) << 5);
}
static void copyFloat(struct JitCode* c, int condition, int d, int m) {
	if (d != m) {
		vfp(c, condition, VMOV | ON_DOUBLES, d, 0, m);
	}
}
static void takeFlags(struct JitCode* c) { emit32(&c->e, 0xeef1fa10); }
static void compareFloats(struct JitCode* c, int a, int b, uint32_t wide) {
	vfp(c, C_AL, VCMP | wide, a, 0, b);
	takeFlags(c);
}
// Half of a floating register from a general one, and back
static void toHalf(struct JitCode* c, int d, int half, int r) { emit32(&c->e, 0xee000b10 | (uint32_t) half << 21 | (uint32_t) (d & 15) << 16 | (uint32_t) (d >> 4) << 7 | (uint32_t) r << 12); }
static void fromHalf(struct JitCode* c, int r, int d, int half) { emit32(&c->e, 0xee100b10 | (uint32_t) half << 21 | (uint32_t) (d & 15) << 16 | (uint32_t) (d >> 4) << 7 | (uint32_t) r << 12); }
static void toBoth(struct JitCode* c, int d, int low, int high) { emit32(&c->e, 0xec400b10 | (uint32_t) high << 16 | (uint32_t) low << 12 | (uint32_t) (d >> 4) << 5 | (uint32_t) (d & 15)); }
static void fromBoth(struct JitCode* c, int low, int high, int d) { emit32(&c->e, 0xec500b10 | (uint32_t) high << 16 | (uint32_t) low << 12 | (uint32_t) (d >> 4) << 5 | (uint32_t) (d & 15)); }

static void number(struct JitCode* c, int d, uint32_t v) { aMovI(&c->e, d, v); }

// Something is put into S1, so what was known of it is no longer so
static int useS1(struct JitCode* c) {
	c->s1Web = NO_WEB;
	return S1;
}

// Compares with a number, S2 lost if it is an awkward one
static void compareWith(struct JitCode* c, int n, uint32_t v) {
	if (immEncode(v) >= 0) {
		aDpI(&c->e, C_AL, D_CMP, true, 0, n, v);
	} else if (immEncode(-v) >= 0) {
		aDpI(&c->e, C_AL, D_CMN, true, 0, n, -v);
	} else {
		number(c, S2, v);
		aDpR(&c->e, C_AL, D_CMP, true, 0, n, S2, S_LSL, 0);
	}
}

static void op3(struct JitCode* c, int op, int d, int n, int m) { aDpR(&c->e, C_AL, op, false, d, n, m, S_LSL, 0); }

// Eight bits for a number that a floating instruction can hold, or -1
static int shortFloat(uint64_t v, int exponent, int fraction) {
	int const repeated = exponent - 3;
	uint64_t const b = v >> (fraction + 2) & 1, ones = (1u << repeated) - 1;
	bool const fits = !(v & ((1ull << (fraction - 4)) - 1)) && (v >> (fraction + 2) & ones) == (b ? ones : 0) && (v >> (fraction + exponent - 1) & 1) == !b;
	return fits ? (int) ((v >> (fraction + exponent) & 1) << 7 | b << 6 | (v >> (fraction - 4) & 0x3f)) : -1;
}

// All 64 bits. S2 may be lost; the flags stay
static void floatNumber(struct JitCode* c, int d, uint64_t v) {
	int const eight = shortFloat(v, 11, 52);
	uint32_t const low = (uint32_t) v, high = (uint32_t) (v >> 32);
	if (!v) {
		neon(c, NEON_ZERO, d, 0, 0);
	} else if (eight >= 0) {
		vfp(c, C_AL, 0x0eb00b00, d, eight >> 4, eight & 15);
	} else {
		if (!high || !low) {
			neon(c, NEON_ZERO, d, 0, 0);
		}
		if (low) {
			number(c, S2, low);
			toHalf(c, d, 0, S2);
		}
		if (high) {
			if (high != low) {
				number(c, S2, high);
			}
			toHalf(c, d, 1, S2);
		}
	}
}

// Where the frame has a place, for an instruction that reaches so far
struct At { int base; int32_t offset; };
static struct At inFrame(struct JitCode* c, uint32_t place, int32_t reach) {
	int32_t const at = (int32_t) (place * 8);
	if (at + 4 <= reach) {
		return (struct At) { FRAME, at };
	}
	aDpI(&c->e, C_AL, D_ADD, false, FAR, FRAME, (uint32_t) at & ~0x3ffu);
	return (struct At) { FAR, at & 0x3ff };
}
static void loadWord(struct JitCode* c, int r, uint32_t place, int half) {
	struct At const a = inFrame(c, place, 4095);
	aLdr(&c->e, r, a.base, a.offset + half * 4);
}
static void storeWord(struct JitCode* c, int r, uint32_t place, int half) {
	struct At const a = inFrame(c, place, 4095);
	aStr(&c->e, r, a.base, a.offset + half * 4);
}
static void vMem(struct JitCode* c, bool load, uint32_t wide, int d, struct At at) {
	emit32(&c->e, (load ? 0xed900a00 : 0xed800a00) | wide | (uint32_t) at.base << 16 | (uint32_t) d << 12 | (uint32_t) at.offset / 4);
}
static void loadFloat(struct JitCode* c, int d, uint32_t place, uint32_t wide) { vMem(c, true, wide, d, inFrame(c, place, 1024)); }
static void storeFloat(struct JitCode* c, int d, uint32_t place, uint32_t wide) { vMem(c, false, wide, d, inFrame(c, place, 1024)); }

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

static void trapIf(struct JitCode* c, int condition, uint32_t why) { remember(c, &c->traps, aB(&c->e, condition, NULL), why); }

static void takeFuel(struct JitCode* c) {
	aDpI(&c->e, C_AL, D_SUB, true, FUEL, FUEL, 1);
	trapIf(c, C_MI, WASM_TOO_LONG);
}

// Traps if the address in a register is above room, which is 0xf000 or more: nearly all are below that, and
// it takes one instruction less to see that. S2 may be lost
static void checkQuick(struct JitCode* c, int reg, uint32_t room) {
	if (c->lateCount == c->lateRoom) {
		size_t const more = c->lateRoom * 2 + 64;
		void* const list = realloc(c->lates, more * sizeof(*c->lates));
		if (!list) {
			c->failed = true;
			return;
		}
		c->lates = list;
		c->lateRoom = more;
	}
	aDpI(&c->e, C_AL, D_CMP, true, 0, reg, 0xf000);
	uint8_t* const at = aB(&c->e, C_HS, NULL);
	c->lates[c->lateCount++] = (struct Late) { at, c->e.p, room, reg };
}

static void lateChecks(struct JitCode* c) {
	for (size_t i = 0; i < c->lateCount && !c->failed; i++) {
		const struct Late* const l = &c->lates[i];
		patchHere(&c->e, l->at);
		number(c, S2, l->room);
		aDpR(&c->e, C_AL, D_CMP, true, 0, l->reg, S2, S_LSL, 0);
		trapIf(c, C_HI, WASM_MEMORY_BOUNDS);
		aB(&c->e, C_AL, l->back);
	}
}

// --- Webs to and from registers

static const struct Web* webOf(const struct JitCode* c, const struct Operand* p) { return &c->j->webs[p->web]; }
static int registerOf(const struct Web* web) { return web->reg < 0 ? -1 : web->floating ? web->reg : general[web->reg]; }
static bool isNumber(const struct Web* web) { return web->constant && web->reg < 0; }

// The low 32 bits in a general register, perhaps the one they live in: scratch is where they go otherwise. The flags stay
static int take(struct JitCode* c, const struct Operand* p, int scratch) {
	const struct Web* const web = webOf(c, p);
	int const reg = registerOf(web);
	if (reg >= 0 && !web->floating) {
		return reg;
	}
	if (reg >= 0) {
		fromHalf(c, scratch, reg, 0);
	} else if (web->constant) {
		number(c, scratch, (uint32_t) web->number);
	} else {
		loadWord(c, scratch, p->place, 0);
	}
	return scratch;
}

static void takeTo(struct JitCode* c, const struct Operand* p, int d) { aMov(&c->e, d, take(c, p, d)); }

static void zeroAbove(struct JitCode* c, int d) {
	number(c, S2, 0);
	toHalf(c, d, 1, S2);
}

// The low 32 bits in a floating register, whatever is above them
static int takeSingle(struct JitCode* c, const struct Operand* p, int scratch) {
	const struct Web* const web = webOf(c, p);
	int const reg = registerOf(web);
	if (reg >= 0 && web->floating) {
		return reg;
	}
	if (reg >= 0) {
		toHalf(c, scratch, 0, reg);
	} else if (web->constant) {
		uint32_t const v = (uint32_t) web->number;
		int const eight = shortFloat(v, 8, 23);
		if (eight >= 0) {
			vfp(c, C_AL, 0x0eb00a00, scratch, eight >> 4, eight & 15);
		} else {
			floatNumber(c, scratch, v);
		}
	} else {
		loadFloat(c, scratch, p->place, 0);
	}
	return scratch;
}

// All 64 bits in a floating register
static int takeWide(struct JitCode* c, const struct Operand* p, int scratch) {
	const struct Web* const web = webOf(c, p);
	int const reg = registerOf(web);
	if (reg >= 0 && web->wide) {
		return reg;
	}
	if (reg >= 0 && web->floating) {
		copyFloat(c, C_AL, scratch, reg);
		zeroAbove(c, scratch);
	} else if (reg >= 0) {
		number(c, S2, 0);
		toBoth(c, scratch, reg, S2);
	} else if (web->constant) {
		floatNumber(c, scratch, web->number);
	} else {
		loadFloat(c, scratch, p->place, ON_DOUBLES);
	}
	return scratch;
}

static int takeFloat(struct JitCode* c, const struct Operand* p, int scratch) {
	return p->kind == KIND_F ? takeSingle(c, p, scratch) : takeWide(c, p, scratch);
}

// Where a result can be made, and then put it where it belongs
static int place(const struct JitCode* c, const struct Operand* p, int scratch) {
	const struct Web* const web = webOf(c, p);
	return web->reg >= 0 && !web->floating ? general[web->reg] : scratch;
}

static int placeFloat(const struct JitCode* c, const struct Operand* p, int scratch) {
	const struct Web* const web = webOf(c, p);
	return web->reg >= 0 && web->floating ? web->reg : scratch;
}

// 32 bits from a general register. The flags stay
static void give(struct JitCode* c, const struct Operand* p, int from) {
	const struct Web* const web = webOf(c, p);
	int const reg = registerOf(web);
	if (reg >= 0 && !web->floating) {
		aMov(&c->e, reg, from);
	} else if (reg >= 0) {
		toHalf(c, reg, 0, from);
		if (web->wide) {
			zeroAbove(c, reg);
		}
	} else if (web->uses) {
		storeWord(c, from, p->place, 0);
		if (web->whole) {
			number(c, S2, 0);
			storeWord(c, S2, p->place, 1);
		}
	}
}

static void giveSingle(struct JitCode* c, const struct Operand* p, int from) {
	const struct Web* const web = webOf(c, p);
	int const reg = registerOf(web);
	if (reg >= 0 && !web->floating) {
		fromHalf(c, reg, from, 0);
	} else if (reg >= 0) {
		copyFloat(c, C_AL, reg, from);
		if (web->wide) {
			zeroAbove(c, reg);
		}
	} else if (web->uses) {
		storeFloat(c, from, p->place, 0);
		if (web->whole) {
			number(c, S2, 0);
			storeWord(c, S2, p->place, 1);
		}
	}
}

static void giveWide(struct JitCode* c, const struct Operand* p, int from) {
	const struct Web* const web = webOf(c, p);
	int const reg = registerOf(web);
	if (reg >= 0 && !web->floating) {
		fromHalf(c, reg, from, 0);
	} else if (reg >= 0) {
		copyFloat(c, C_AL, reg, from);
	} else if (web->uses) {
		storeFloat(c, from, p->place, ON_DOUBLES);
	}
}

static void giveFloat(struct JitCode* c, const struct Operand* p, int from) {
	if (p->kind == KIND_F) {
		giveSingle(c, p, from);
	} else {
		giveWide(c, p, from);
	}
}

// All 64 bits of a value to a place in the frame. S0 and S2 may be lost
static void storeWhole(struct JitCode* c, const struct Operand* p, uint32_t to) {
	const struct Web* const web = webOf(c, p);
	int const reg = registerOf(web);
	if (reg >= 0 && web->wide) {
		storeFloat(c, reg, to, ON_DOUBLES);
	} else if (reg < 0 && !web->constant) {
		if (p->place != to) {
			loadFloat(c, V0, p->place, ON_DOUBLES);
			storeFloat(c, V0, to, ON_DOUBLES);
		}
	} else {
		if (reg >= 0 && web->floating) {
			storeFloat(c, reg, to, 0);
		} else {
			storeWord(c, take(c, p, S0), to, 0);
		}
		number(c, S2, reg < 0 ? (uint32_t) (web->number >> 32) : 0);
		storeWord(c, S2, to, 1);
	}
}

// What an instruction done elsewhere takes, to its places in the frame; and what it left there
static void toFrame(struct JitCode* c, const struct Operand* p) { storeWhole(c, p, p->place); }

static void fromPlace(struct JitCode* c, const struct Web* web, uint32_t place) {
	int const reg = registerOf(web);
	if (reg >= 0 && web->floating) {
		loadFloat(c, reg, place, web->wide ? ON_DOUBLES : 0);
	} else if (reg >= 0) {
		loadWord(c, reg, place, 0);
	}
}

// --- Branches

// To a block when the condition is met; one back takes fuel, as in the interpreter
static void branch(struct JitCode* c, int condition, uint32_t from, int32_t offset) {
	uint32_t const block = c->j->blockAt[from + (uint32_t) offset];
	if (offset > 0) {
		remember(c, &c->branches, aB(&c->e, condition, NULL), block);
		return;
	}
	uint8_t* const over = condition == C_AL ? NULL : aB(&c->e, condition ^ 1, NULL);
	aDpI(&c->e, C_AL, D_SUB, true, FUEL, FUEL, 1);
	remember(c, &c->branches, aB(&c->e, C_PL, NULL), block);
	trapIf(c, C_AL, WASM_TOO_LONG);
	if (over) {
		patchHere(&c->e, over);
	}
}

// The conditions for WebAssembly's compares in their order: eq, ne, lt, lt_u, gt, gt_u, le, le_u, ge, ge_u
static const uint8_t integers[10] = { C_EQ, C_NE, C_LT, C_LO, C_GT, C_HI, C_LE, C_LS, C_GE, C_HS };
// Of floats, where none but ne is met by a NaN: eq, ne, lt, gt, le, ge
static const uint8_t floats[6] = { C_EQ, C_NE, C_MI, C_GT, C_LS, C_GE };

static bool isCompare(int op) { return (op >= 0x45 && op <= 0x66) || (op >= OP_I32_CMP_IMM && op < OP_I32_CMP_IMM + 10); }

static void compareTwo(struct JitCode* c, const struct Operand* p) {
	int const a = take(c, p, S0);
	if (isNumber(webOf(c, p + 1))) {
		compareWith(c, a, (uint32_t) webOf(c, p + 1)->number);
	} else {
		aDpR(&c->e, C_AL, D_CMP, true, 0, a, take(c, p + 1, S2), S_LSL, 0);
	}
}

// Whether 64 bits are 0
static void testWide(struct JitCode* c, int a) {
	fromBoth(c, S0, S2, a);
	aDpR(&c->e, C_AL, D_ORR, true, S0, S0, S2, S_LSL, 0);
}

// Sets the flags for a compare, and returns the condition that means yes
static int compare(struct JitCode* c, const union Word* pc, const struct Operand* p) {
	int const op = pc->op;
	if (op >= OP_I32_CMP_IMM) {
		compareWith(c, take(c, p, S0), (uint32_t) (int16_t) pc->b);
		return integers[op - OP_I32_CMP_IMM];
	}
	if (op == 0x45) {
		compareWith(c, take(c, p, S0), 0);
		return C_EQ;
	}
	if (op == 0x50) {
		testWide(c, takeWide(c, p, V0));
		return C_EQ;
	}
	if (op < 0x50) {
		compareTwo(c, p);
		return integers[op - 0x46];
	}
	if (op < 0x5b) {
		int a = takeWide(c, p, V0), b = takeWide(c, p + 1, V1);
		int const which = op - 0x51;
		if (which < 2) {
			neon(c, NEON_EOR, N0, a, b);
			testWide(c, N0);
			return integers[which];
		}
		// The lower halves' difference, and with what it borrows the upper ones'. That tells less from not less
		bool const swapped = which >= 4 && which < 8;
		if (swapped) {
			int const other = a;
			a = b, b = other;
		}
		fromBoth(c, S0, useS1(c), a);
		fromHalf(c, S2, b, 0);
		aDpR(&c->e, C_AL, D_CMP, true, 0, S0, S2, S_LSL, 0);
		fromHalf(c, S2, b, 1);
		aDpR(&c->e, C_AL, D_SBC, true, S0, S1, S2, S_LSL, 0);
		bool const isLess = which < 6;
		return which & 1 ? isLess ? C_LO : C_HS : isLess ? C_LT : C_GE;
	}
	int const a = takeFloat(c, p, V0), b = takeFloat(c, p + 1, V1);
	compareFloats(c, a, b, op < 0x61 ? 0 : ON_DOUBLES);
	return floats[op < 0x61 ? op - 0x5b : op - 0x61];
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

struct Address {
	int base, index;            // index is -1 when there is only an offset
	int32_t offset;
};

// Finds that size bytes at the address are there, or traps. S0, S1 and S2 may be lost, but not an address
// that is in S0 or S1 until it is used. Reach is the most that the offset may be, a power of 2 less 1
static struct Address address(struct JitCode* c, const struct Operand* p, uint32_t offset, uint32_t size, uint32_t far) {
	struct Wasm* const w = c->w;
	struct Emitter* const e = &c->e;
	const struct Web* const web = webOf(c, p);
	uint64_t const most = w->memoryMin == w->memoryMax ? (uint64_t) w->memoryMin * WASM_PAGE : 0;   // (0: it may grow)
	uint64_t const reach = (uint64_t) offset + size;
	if (most && web->constant) {
		uint64_t const at = (uint32_t) web->number + (uint64_t) offset;
		if (at + size > most) {
			trapIf(c, C_AL, WASM_MEMORY_BOUNDS);
			return (struct Address) { MEMORY, -1, 0 };
		}
		uint32_t const low = (uint32_t) at & far, high = (uint32_t) at - low;
		if (!high) {
			return (struct Address) { MEMORY, -1, (int32_t) low };
		}
		aAddI(e, useS1(c), MEMORY, (int32_t) high, S1);
		return (struct Address) { S1, -1, (int32_t) low };
	}
	int const a = take(c, p, S0);
	if (known(c, p->web) < reach) {
		c->checked[p->web] = reach;
		c->checkedIn[p->web] = c->block;
		if (most && reach > most) {
			trapIf(c, C_AL, WASM_MEMORY_BOUNDS);
		} else if (most) {
			uint64_t const room = most - reach;     // the highest address that will do
			if (room >= 0xffffffff) {
				// (Any does)
			} else if (immEncode((uint32_t) room + 1) >= 0) {
				compareWith(c, a, (uint32_t) room + 1);
				trapIf(c, C_HS, WASM_MEMORY_BOUNDS);
			} else if (room >= 0xf000 && room < 0x10000) {
				checkQuick(c, a, (uint32_t) room);
			} else {
				compareWith(c, a, (uint32_t) room);
				trapIf(c, C_HI, WASM_MEMORY_BOUNDS);
			}
		} else if (reach - 1 > 0xffffffff) {
			trapIf(c, C_AL, WASM_MEMORY_BOUNDS);
		} else {
			// The page of the last byte
			number(c, S2, (uint32_t) (reach - 1));
			aDpR(e, C_AL, D_ADD, true, S2, S2, a, S_LSL, 0);
			trapIf(c, C_HS, WASM_MEMORY_BOUNDS);
			aLdr(e, useS1(c), WASM, FIELD(pages));
			aDpR(e, C_AL, D_CMP, true, 0, S1, S2, S_LSR, 16);
			trapIf(c, C_LS, WASM_MEMORY_BOUNDS);
		}
	}
	if (!offset) {
		return (struct Address) { MEMORY, a, 0 };
	}
	if (c->s1Web != p->web) {
		op3(c, D_ADD, S1, MEMORY, a);
		c->s1Web = p->web;
	}
	uint32_t const low = offset & far, high = offset - low;
	if (!high) {
		return (struct Address) { S1, -1, (int32_t) low };
	}
	if (immEncode(high) >= 0) {
		aDpI(e, C_AL, D_ADD, false, S0, S1, high);
	} else {
		number(c, S0, high);
		op3(c, D_ADD, S0, S0, S1);
	}
	return (struct Address) { S0, -1, (int32_t) low };
}

// Bytes and words, or halves and what has a sign
static void access(struct JitCode* c, bool load, int size, bool isSigned, int r, struct Address at) {
	struct Emitter* const e = &c->e;
	bool const plain = size == 4 || (size == 1 && !isSigned);
	int const kind = size == 1 ? H_SBYTE : isSigned ? H_SHALF : H_HALF;
	if (plain && at.index >= 0) {
		aMemR(e, load, size == 1, r, at.base, at.index, 0);
	} else if (plain) {
		aMem(e, C_AL, load, size == 1, r, at.base, at.offset);
	} else if (at.index >= 0) {
		aMemHR(e, load, kind, r, at.base, at.index);
	} else {
		aMemH(e, load, kind, r, at.base, at.offset);
	}
}

// 64 bits at any address. S0 may be lost
static void accessWide(struct JitCode* c, bool load, int d, struct Address at) {
	int base = at.base;
	if (at.index >= 0) {
		op3(c, D_ADD, S0, at.base, at.index);
		base = S0;
	} else if (at.offset) {
		aDpI(&c->e, C_AL, D_ADD, false, S0, at.base, (uint32_t) at.offset);
		base = S0;
	}
	emit32(&c->e, (load ? 0xf420070f : 0xf400070f) | (uint32_t) base << 16 | (uint32_t) (d & 15) << 12 | (uint32_t) (d >> 4) << 22);
}

static uint32_t farFor(int size, bool isSigned) { return size == 8 || size == 2 || (size == 1 && isSigned) ? 0xff : 0xfff; }

static void load(struct JitCode* c, const union Word* pc, int which, const struct Operand* p) {
	static const uint8_t sizes[14] = { 4, 8, 4, 8, 1, 1, 2, 2, 1, 1, 2, 2, 4, 4 };
	int const size = sizes[which];
	bool const isSigned = which >= 4 && !(which & 1), extends = which == 8 || which == 10 || which == 12;
	struct Address const at = address(c, p, pc->op >= 0x28 + OP_FAR ? (uint32_t) pc[1].lo : pc->b, (uint32_t) size, farFor(size, isSigned));
	if (size == 8) {
		int const d = placeFloat(c, p + 1, V0);
		accessWide(c, true, d, at);
		giveWide(c, p + 1, d);
		return;
	}
	int const d = place(c, p + 1, S0);
	access(c, true, size, isSigned && size < 4, d, at);
	if (extends) {
		aDpR(&c->e, C_AL, D_MOV, false, S2, 0, d, S_ASR, 31);
		int const to = placeFloat(c, p + 1, V0);
		toBoth(c, to, d, S2);
		giveWide(c, p + 1, to);
	} else {
		give(c, p + 1, d);
	}
}

static void store(struct JitCode* c, const union Word* pc, int which, const struct Operand* p) {
	static const uint8_t sizes[9] = { 4, 8, 4, 8, 1, 2, 1, 2, 4 };
	int const size = sizes[which];
	struct Address const at = address(c, p, pc->op >= 0x28 + OP_FAR ? (uint32_t) pc[1].lo : pc->d, (uint32_t) size, farFor(size, false));
	if (size == 8) {
		accessWide(c, false, takeWide(c, p + 1, V0), at);
	} else {
		access(c, false, size, false, take(c, p + 1, S2), at);
	}
}

// Two numbers of 32 bits, one after the other
static void storePair(struct JitCode* c, const union Word* pc, const struct Operand* p) {
	struct Address at = address(c, p, (uint32_t) pc[1].lo, 8, 0x7ff);
	if (at.index >= 0) {
		op3(c, D_ADD, S0, at.base, at.index);
		at = (struct Address) { S0, -1, 0 };
	}
	aStr(&c->e, take(c, p + 1, S2), at.base, at.offset);
	aStr(&c->e, take(c, p + 2, S2), at.base, at.offset + 4);
}

// --- What is done in C, on two numbers

typedef uint64_t (*Rare)(uint64_t a, uint64_t b, struct Wasm* w);

static double asDouble(uint64_t v) { return (union WasmValue) { .l = v }.d; }
static double asSingle(uint64_t v) { return (union WasmValue) { .l = v }.f; }
static uint64_t bitsOfDouble(double v) { return (union WasmValue) { .d = v }.l; }
static uint64_t bitsOfSingle(float v) {
	union WasmValue bits = { .l = 0 };
	bits.f = v;
	return bits.l;
}

static bool canDivide(uint64_t a, uint64_t b, uint64_t least, bool isSigned, struct Wasm* w) {
	w->rareTrap = !b ? WASM_DIVIDE_BY_ZERO : isSigned && a == least && b == ~0ull ? WASM_OVERFLOW : WASM_OK;
	return !w->rareTrap;
}
static uint64_t div64s(uint64_t a, uint64_t b, struct Wasm* w) { return canDivide(a, b, 1ull << 63, true, w) ? (uint64_t) ((int64_t) a / (int64_t) b) : 0; }
static uint64_t div64u(uint64_t a, uint64_t b, struct Wasm* w) { return canDivide(a, b, 0, false, w) ? a / b : 0; }
static uint64_t rem64s(uint64_t a, uint64_t b, struct Wasm* w) { return canDivide(a, b, 0, false, w) && b != ~0ull ? (uint64_t) ((int64_t) a % (int64_t) b) : 0; }
static uint64_t rem64u(uint64_t a, uint64_t b, struct Wasm* w) { return canDivide(a, b, 0, false, w) ? a % b : 0; }
static uint64_t extended(uint64_t v) { return (uint64_t) (int64_t) (int32_t) v; }
static uint64_t div32s(uint64_t a, uint64_t b, struct Wasm* w) { return canDivide(extended(a), extended(b), extended(0x80000000), true, w) ? (uint32_t) ((int32_t) a / (int32_t) b) : 0; }
static uint64_t div32u(uint64_t a, uint64_t b, struct Wasm* w) { return canDivide(a, b, 0, false, w) ? (uint32_t) a / (uint32_t) b : 0; }
static uint64_t rem32s(uint64_t a, uint64_t b, struct Wasm* w) { return canDivide(a, b, 0, false, w) && (uint32_t) b != 0xffffffff ? (uint32_t) ((int32_t) a % (int32_t) b) : 0; }
static uint64_t rem32u(uint64_t a, uint64_t b, struct Wasm* w) { return canDivide(a, b, 0, false, w) ? (uint32_t) a % (uint32_t) b : 0; }

// (Every float is the same as a double, so what fits is asked of that)
static uint64_t cut(double v, bool isUnsigned, struct Wasm* w) {
	bool const fits = isUnsigned ? v > -1.0 && v < 18446744073709551616.0 : v >= -9223372036854775808.0 && v < 9223372036854775808.0;
	w->rareTrap = isnan(v) ? WASM_BAD_CONVERSION : !fits ? WASM_OVERFLOW : WASM_OK;
	return !fits ? 0 : isUnsigned ? (uint64_t) v : (uint64_t) (int64_t) v;
}
static uint64_t cutHeld(double v, bool isUnsigned, struct Wasm* w) {
	uint64_t const inside = cut(v, isUnsigned, w);
	bool const beyond = w->rareTrap == WASM_OVERFLOW;
	w->rareTrap = WASM_OK;
	return !beyond ? inside : isUnsigned ? v < 0 ? 0 : ~0ull : v < 0 ? 1ull << 63 : ~0ull >> 1;
}
#define RARE(name, value) static uint64_t name(uint64_t a, uint64_t b, struct Wasm* w) { (void) b; w->rareTrap = WASM_OK; return value; }
RARE(cutSs, cut(asSingle(a), false, w))
RARE(cutSu, cut(asSingle(a), true, w))
RARE(cutDs, cut(asDouble(a), false, w))
RARE(cutDu, cut(asDouble(a), true, w))
RARE(heldSs, cutHeld(asSingle(a), false, w))
RARE(heldSu, cutHeld(asSingle(a), true, w))
RARE(heldDs, cutHeld(asDouble(a), false, w))
RARE(heldDu, cutHeld(asDouble(a), true, w))
RARE(singleS, bitsOfSingle((float) (int64_t) a))
RARE(singleU, bitsOfSingle((float) a))
RARE(doubleS, bitsOfDouble((double) (int64_t) a))
RARE(doubleU, bitsOfDouble((double) a))

// To C on the processor's own stack: the function's address in S0, and what it is to have in r0 to r3
static void callOnHost(struct JitCode* c) {
	struct Emitter* const e = &c->e;
	useS1(c);
	aStr(e, SP, WASM, FIELD(codeStack));
	aLdr(e, SP, WASM, FIELD(hostStack));
	aStr(e, WASM, SP, 0);               // (the fifth thing it is given, for those that take so many)
	aBlx(e, S0);
	aLdr(e, SP, WASM, FIELD(codeStack));
}

// What C may spoil and webs are in waits on our own stack
static void rare(struct JitCode* c, Rare function, const struct Operand* p, uint32_t count, bool mayTrap) {
	struct Emitter* const e = &c->e;
	bool const small = p->kind == KIND_I;
	int const a = small ? -1 : p->kind == KIND_F ? takeSingle(c, p, V0) : takeWide(c, p, V0), b = small || count < 2 ? -1 : takeWide(c, p + 1, V1);
	int const from = small ? take(c, p, S0) : -1, by = small ? take(c, p + 1, S2) : -1;
	aDpI(e, C_AL, D_SUB, false, SP, SP, 80);
	aLdmStm(e, false, SP, 1u << R1 | 1u << R2 | 1u << R3);
	for (int i = 0; i < KEPT_FLOATING; i++) {
		vMem(c, false, ON_DOUBLES, i, (struct At) { SP, 16 + i * 8 });
	}
	if (small) {
		aMov(e, S1, by);
		aMov(e, R0, from);
		aMov(e, R2, S1);
		number(c, R1, 0);
		number(c, R3, 0);
	} else {
		if (b >= 0) {
			fromBoth(c, R2, R3, b);
		}
		fromBoth(c, R0, R1, a);
	}
	number(c, S0, (uint32_t) (uintptr_t) function);
	callOnHost(c);
	toBoth(c, V0, R0, R1);
	aLdmStm(e, true, SP, 1u << R1 | 1u << R2 | 1u << R3);
	for (int i = 0; i < KEPT_FLOATING; i++) {
		vMem(c, true, ON_DOUBLES, i, (struct At) { SP, 16 + i * 8 });
	}
	aDpI(e, C_AL, D_ADD, false, SP, SP, 80);
	if (mayTrap) {
		aLdr(e, R0, WASM, FIELD(rareTrap));
		compareWith(c, R0, 0);
		trapIf(c, C_NE, TRAP_GIVEN);
	}
	const struct Operand* const to = p + count;
	if (to->kind == KIND_I) {
		fromHalf(c, S0, V0, 0);
		give(c, to, S0);
	} else {
		giveFloat(c, to, V0);
	}
}

// --- Numbers

static void shift(struct JitCode* c, int type, int d, int a, int by) {
	if (by) {
		aDpR(&c->e, C_AL, D_MOV, false, d, 0, a, type, by);
	} else {
		aMov(&c->e, d, a);
	}
}

static void divide(struct JitCode* c, const struct Operand* p, int which) {
	static const Rare functions[4] = { div32s, div32u, rem32s, rem32u };
	struct Emitter* const e = &c->e;
	const struct Web* const by = webOf(c, p + 1);
	uint32_t const v = by->constant ? (uint32_t) by->number : 0;
	if (v > 1 && v < 0x80000000 && !(v & (v - 1))) {
		// By a power of 2. A signed one rounds towards 0: v - 1 is added to a first if it is negative
		int const a = take(c, p, S0), d = place(c, p + 2, S0), bits = __builtin_ctz(v);
		if (which == 1) {
			shift(c, S_LSR, d, a, bits);
		} else if (which == 3 && immEncode(v - 1) >= 0) {
			aDpI(e, C_AL, D_AND, false, d, a, v - 1);
		} else if (which == 3) {
			aUbfx(e, d, a, 0, bits);
		} else {
			aDpR(e, C_AL, D_MOV, false, S2, 0, a, S_ASR, 31);
			aDpR(e, C_AL, D_ADD, false, S2, a, S2, S_LSR, 32 - bits);
			if (which == 0) {
				shift(c, S_ASR, d, S2, bits);
			} else {
				aDpR(e, C_AL, D_MOV, false, S2, 0, S2, S_LSR, bits);
				aDpR(e, C_AL, D_SUB, false, d, a, S2, S_LSL, bits);
			}
		}
		give(c, p + 2, d);
		return;
	}
	if (!c->divides) {
		rare(c, functions[which], p, 2, true);
		return;
	}
	int const a = take(c, p, S0), b = take(c, p + 1, S2), d = place(c, p + 2, S0);
	if (!v) {
		compareWith(c, b, 0);
		trapIf(c, C_EQ, WASM_DIVIDE_BY_ZERO);
	}
	if (which == 0 && (!v || v == 0xffffffff)) {
		aDpI(e, C_AL, D_CMN, true, 0, b, 1);
		aDpI(e, C_EQ, D_CMP, true, 0, a, 0x80000000);
		trapIf(c, C_EQ, WASM_OVERFLOW);
	}
	int const to = which < 2 ? d : useS1(c);
	emit32(e, (which & 1 ? 0xe730f010u : 0xe710f010u) | (uint32_t) to << 16 | (uint32_t) b << 8 | (uint32_t) a);
	if (which >= 2) {
		emit32(e, 0xe0600090u | (uint32_t) d << 16 | (uint32_t) a << 12 | (uint32_t) b << 8 | S1);      // d = a - S1 * b
	}
	give(c, p + 2, d);
}

// With a number for the second. Which is in the order of the integer instructions from add on: add, sub, mul,
// four divisions, and, or, xor, shl, shr_s, shr_u, rotl, rotr
static void withNumber(struct JitCode* c, int which, uint32_t v, const struct Operand* p, const struct Operand* to) {
	struct Emitter* const e = &c->e;
	int const a = take(c, p, S0), d = place(c, to, S0);
	int const op = which == 7 ? D_AND : which == 8 ? D_ORR : D_EOR;
	if (which < 2) {
		uint32_t const by = which ? -v : v;
		if (immEncode(by) >= 0 || immEncode(-by) >= 0) {
			aAddI(e, d, a, (int32_t) by, S2);
		} else if (by >> 16 == 0) {
			aDpI(e, C_AL, D_ADD, false, d, a, by & 0xff00);
			aDpI(e, C_AL, D_ADD, false, d, d, by & 0xff);
		} else {
			aAddI(e, d, a, (int32_t) by, S2);
		}
	} else if (which == 2) {
		uint32_t const less = v - 1, more = v + 1;
		if (v && !(v & less)) {
			shift(c, S_LSL, d, a, __builtin_ctz(v));
		} else if (v > 1 && !(less & (less - 1))) {
			aDpR(e, C_AL, D_ADD, false, d, a, a, S_LSL, __builtin_ctz(less));
		} else if (v > 1 && more && !(more & (more - 1))) {
			aDpR(e, C_AL, D_RSB, false, d, a, a, S_LSL, __builtin_ctz(more));
		} else {
			number(c, S2, v);
			aMul(e, false, d, a, S2);
		}
	} else if (which == 7 && v == 0xffff) {
		aExtend(e, X_UXTH, d, a);
	} else if (which == 7 && immEncode(v) < 0 && immEncode(~v) >= 0) {
		aDpI(e, C_AL, D_BIC, false, d, a, ~v);
	} else if (which == 9 && v == 0xffffffff) {
		aDpR(e, C_AL, D_MVN, false, d, 0, a, S_LSL, 0);
	} else if (which < 10 && immEncode(v) >= 0) {
		aDpI(e, C_AL, op, false, d, a, v);
	} else if (which < 10) {
		number(c, S2, v);
		op3(c, op, d, a, S2);
	} else {
		static const uint8_t types[5] = { S_LSL, S_ASR, S_LSR, S_ROR, S_ROR };
		shift(c, types[which - 10], d, a, (int) ((which == 13 ? -v : v) & 31));
	}
	give(c, to, d);
}

// The number of zeros above the highest bit of S0 (the lower half) and S1, or below the lowest
static void countZeros(struct JitCode* c, bool below) {
	struct Emitter* const e = &c->e;
	int high = S1, low = S0;
	if (below) {
		emit32(e, 0xe6ff0f30u | S0 << 12 | S0);         // rbit
		emit32(e, 0xe6ff0f30u | (uint32_t) S1 << 12 | S1);
		high = S0, low = S1;
	}
	compareWith(c, high, 0);
	emit32(e, cond(C_NE) | 0x016f0f10 | S2 << 12 | (uint32_t) high);
	emit32(e, cond(C_EQ) | 0x016f0f10 | S2 << 12 | (uint32_t) low);
	aDpI(e, C_EQ, D_ADD, false, S2, S2, 32);
}

// How many bits of a floating register are set, left in N0
static void countOnes(struct JitCode* c, int a, bool wide) {
	neon(c, 0xf3b00500, N0, 0, a);
	neon(c, 0xf3b00280, N0, 0, N0);
	neon(c, 0xf3b40280, N0, 0, N0);
	if (wide) {
		neon(c, 0xf3b80280, N0, 0, N0);
	}
}

// The 32-bit integer instructions from clz on
static void integer(struct JitCode* c, int which, const struct Operand* p) {
	static const uint8_t ops[13] = { 0, 0, 0, D_ADD, D_SUB, 0, 0, 0, 0, 0, D_AND, D_ORR, D_EOR };
	struct Emitter* const e = &c->e;
	if (which >= 6 && which < 10) {
		divide(c, p, which - 6);
		return;
	}
	if (which < 3) {
		int const a = take(c, p, S0), d = place(c, p + 1, S0);
		if (which == 2) {
			toHalf(c, V0, 0, a);
			countOnes(c, V0, false);
			fromHalf(c, d, N0, 0);
		} else {
			if (which == 1) {
				emit32(e, 0xe6ff0f30u | (uint32_t) d << 12 | (uint32_t) a);
			}
			aClz(e, d, which ? d : a);
		}
		give(c, p + 1, d);
		return;
	}
	if (isNumber(webOf(c, p + 1))) {
		withNumber(c, which - 3, (uint32_t) webOf(c, p + 1)->number, p, p + 2);
		return;
	}
	bool const eitherWay = which == 3 || which == 5 || (which >= 10 && which <= 12);
	if (isNumber(webOf(c, p)) && eitherWay) {
		withNumber(c, which - 3, (uint32_t) webOf(c, p)->number, p + 1, p + 2);
		return;
	}
	int const d = place(c, p + 2, S0);
	if (which == 4 && isNumber(webOf(c, p)) && immEncode((uint32_t) webOf(c, p)->number) >= 0) {
		aDpI(e, C_AL, D_RSB, false, d, take(c, p + 1, S0), (uint32_t) webOf(c, p)->number);
		give(c, p + 2, d);
		return;
	}
	int const a = take(c, p, S0), b = take(c, p + 1, S2);
	if (which == 5) {
		aMul(e, false, d, a, b);
	} else if (which < 13) {
		op3(c, ops[which], d, a, b);
	} else {
		static const uint8_t types[5] = { S_LSL, S_ASR, S_LSR, S_ROR, S_ROR };
		if (which == 16) {
			aDpI(e, C_AL, D_RSB, false, S2, b, 0);
		}
		aDpI(e, C_AL, D_AND, false, S2, which == 16 ? S2 : b, 31);
		aDpRR(e, C_AL, D_MOV, false, d, 0, a, types[which - 13], S2);
	}
	give(c, p + 2, d);
}

static void shiftWide(struct JitCode* c, int which, int d, int a, int by) {
	uint32_t const left = 0xf2800590, right = which == 1 ? 0xf2800090 : 0xf3800090;
	if (!by) {
		neon(c, NEON_ORR, d, a, a);
	} else if (which == 0) {
		neon(c, left | (uint32_t) by << 16, d, 0, a);
	} else if (which < 3) {
		neon(c, right | (uint32_t) (64 - by) << 16, d, 0, a);
	} else {
		int const up = which == 3 ? by : 64 - by;
		neon(c, left | (uint32_t) up << 16, N0, 0, a);
		neon(c, right | (uint32_t) up << 16, N1, 0, a);
		neon(c, NEON_ORR, d, N0, N1);
	}
}

// The same of 64 bits
static void integerWide(struct JitCode* c, int which, const struct Operand* p) {
	static const Rare functions[4] = { div64s, div64u, rem64s, rem64u };
	static const uint32_t ops[13] = { 0, 0, 0, NEON_ADD, NEON_SUB, 0, 0, 0, 0, 0, NEON_AND, NEON_ORR, NEON_EOR };
	struct Emitter* const e = &c->e;
	if (which >= 6 && which < 10) {
		rare(c, functions[which - 6], p, 2, true);
		return;
	}
	int const a = takeWide(c, p, V0);
	if (which < 3) {
		if (which == 2) {
			countOnes(c, a, true);
			giveWide(c, p + 1, N0);
			return;
		}
		fromBoth(c, S0, useS1(c), a);
		countZeros(c, which == 1);
		number(c, S0, 0);
		int const d = placeFloat(c, p + 1, V0);
		toBoth(c, d, S2, S0);
		giveWide(c, p + 1, d);
		return;
	}
	int const d = placeFloat(c, p + 2, V0);
	const struct Web* const by = webOf(c, p + 1);
	if (which >= 13 && by->constant) {
		shiftWide(c, which - 13, d, a, (int) (by->number & 63));
		giveWide(c, p + 2, d);
		return;
	}
	if (which >= 13) {
		aDpI(e, C_AL, D_AND, false, S0, take(c, p + 1, S0), 63);
		if (which == 14 || which == 15) {
			aDpI(e, C_AL, D_RSB, false, S0, S0, 0);
		} else if (which == 17) {
			aDpI(e, C_AL, D_RSB, false, S0, S0, 64);
		}
		toHalf(c, N0, 0, S0);
		if (which >= 16) {
			aDpI(e, C_AL, D_SUB, false, S0, S0, 64);
			toHalf(c, N1, 0, S0);
			neon(c, NEON_SHL, N1, N1, a);
			neon(c, NEON_SHL, N0, N0, a);
			neon(c, NEON_ORR, d, N0, N1);
		} else {
			neon(c, which == 14 ? NEON_SHL_SIGNED : NEON_SHL, d, N0, a);
		}
		giveWide(c, p + 2, d);
		return;
	}
	int const b = takeWide(c, p + 1, V1);
	if (which == 5) {
		neon(c, 0xf3b80000, N0, 0, b);          // b's halves the other way round
		neon(c, 0xf2200910, N0, N0, a);         // each by one of a's
		neon(c, 0xf3b80280, N0, 0, N0);         // their sum
		neon(c, 0xf2a00590, N0, 0, N0);         // to the upper half
		neon(c, 0xf3a00c00, N2, a, b);          // the lower halves' product, in 64 bits
		neon(c, NEON_ADD, d, N0, N2);
	} else {
		neon(c, ops[which], d, a, b);
	}
	giveWide(c, p + 2, d);
}

// The sign of a float, for the flags: minus or plus
static void signOf(struct JitCode* c, int a, uint32_t wide) {
	fromHalf(c, S0, a, wide ? 1 : 0);
	compareWith(c, S0, 0);
}

static uint64_t floatBits(double v, uint32_t wide) { return wide ? bitsOfDouble(v) : bitsOfSingle((float) v); }

// To a whole number: up, down, towards 0, or to the nearest (the even one of two)
static void roundFloat(struct JitCode* c, int which, uint32_t wide, int a, int d) {
	struct Emitter* const e = &c->e;
	uint64_t const one = floatBits(1, wide);
	// From this on all are whole. Added to a smaller one and taken off again, it leaves the nearest
	vfp(c, C_AL, VABS | wide, V1, 0, a);
	floatNumber(c, V2, floatBits(wide ? 4503599627370496.0 : 8388608.0, wide));
	compareFloats(c, V1, V2, wide);
	uint8_t* const large = aB(e, C_PL, NULL);
	vfp(c, C_AL, VADD | wide, V1, V1, V2);
	vfp(c, C_AL, VSUB | wide, V1, V1, V2);
	if (which == 2) {
		vfp(c, C_AL, VABS | wide, V2, 0, a);
		compareFloats(c, V1, V2, wide);
		floatNumber(c, V2, one);
		vfp(c, C_GT, VSUB | wide, V1, V1, V2);
	} else if (which < 2) {
		signOf(c, a, wide);
		vfp(c, C_MI, VNEG | wide, V1, 0, V1);
		compareFloats(c, V1, a, wide);
		floatNumber(c, V2, one);
		vfp(c, which ? C_GT : C_MI, which ? VSUB | wide : VADD | wide, V1, V1, V2);
		vfp(c, C_AL, VABS | wide, V1, 0, V1);
	}
	signOf(c, a, wide);
	vfp(c, C_MI, VNEG | wide, V1, 0, V1);
	uint8_t* const done = aB(e, C_AL, NULL);
	patchHere(e, large);
	floatNumber(c, V2, one);
	vfp(c, C_AL, VMUL | wide, V1, a, V2);       // (which only changes a NaN)
	patchHere(e, done);
	copyFloat(c, C_AL, d, V1);
}

// The floating instructions from abs on, in one order for both widths
static void arithmetic(struct JitCode* c, int which, uint32_t wide, const struct Operand* p) {
	static const uint32_t twos[4] = { VADD, VSUB, VMUL, VDIV };
	int const a = takeFloat(c, p, V0);
	if (which < 7) {
		int const d = placeFloat(c, p + 1, V0);
		if (which < 2 || which == 6) {
			vfp(c, C_AL, (which == 0 ? VABS : which == 1 ? VNEG : VSQRT) | wide, d, 0, a);
		} else {
			roundFloat(c, which - 2, wide, a, d);
		}
		giveFloat(c, p + 1, d);
		return;
	}
	int const b = takeFloat(c, p + 1, V1), d = placeFloat(c, p + 2, V0);
	if (which < 11) {
		vfp(c, C_AL, twos[which - 7] | wide, d, a, b);
		giveFloat(c, p + 2, d);
	} else if (which < 13) {
		// -0 is less than 0, and a NaN wins
		compareFloats(c, a, b, wide);
		copyFloat(c, C_AL, V2, b);
		copyFloat(c, which == 11 ? C_MI : C_GT, V2, a);
		vfp(c, C_VS, VADD | wide, V2, a, b);
		uint8_t* const over = aB(&c->e, C_NE, NULL);
		neon(c, which == 11 ? NEON_ORR : NEON_AND, V2, a, b);
		patchHere(&c->e, over);
		giveFloat(c, p + 2, V2);
	} else {
		signOf(c, b, wide);
		vfp(c, C_AL, VABS | wide, d, 0, a);
		vfp(c, C_MI, VNEG | wide, d, 0, d);
		giveFloat(c, p + 2, d);
	}
}

// To an integer of 32 bits, trapping when it doesn't fit
static void truncate(struct JitCode* c, uint32_t wide, bool isUnsigned, const struct Operand* p) {
	int const a = takeFloat(c, p, V0), d = place(c, p + 1, S0);
	compareFloats(c, a, a, wide);
	trapIf(c, C_VS, WASM_BAD_CONVERSION);
	floatNumber(c, V1, floatBits(isUnsigned ? -1.0 : wide ? -2147483649.0 : -2147483904.0, wide));
	compareFloats(c, a, V1, wide);
	trapIf(c, C_LE, WASM_OVERFLOW);
	floatNumber(c, V1, floatBits(isUnsigned ? 4294967296.0 : 2147483648.0, wide));
	compareFloats(c, a, V1, wide);
	trapIf(c, C_GE, WASM_OVERFLOW);
	vfp(c, C_AL, (isUnsigned ? VCVT_U32 : VCVT_S32) | wide, V1, 0, a);
	fromHalf(c, d, V1, 0);
	give(c, p + 1, d);
}

static void saturate(struct JitCode* c, int which, const struct Operand* p) {
	static const Rare functions[4] = { heldSs, heldSu, heldDs, heldDu };
	if (which >= 4) {
		rare(c, functions[which - 4], p, 1, false);
		return;
	}
	int const a = takeFloat(c, p, V0), d = place(c, p + 1, S0);
	vfp(c, C_AL, (which & 1 ? VCVT_U32 : VCVT_S32) | (which & 2 ? ON_DOUBLES : 0), V1, 0, a);
	fromHalf(c, d, V1, 0);
	give(c, p + 1, d);
}

static void convert(struct JitCode* c, int op, const struct Operand* p) {
	struct Emitter* const e = &c->e;
	if (op >= 0xa8 && op <= 0xab) {
		truncate(c, op >= 0xaa ? ON_DOUBLES : 0, op & 1, p);
		return;
	}
	if (op >= 0xae && op <= 0xb1) {
		static const Rare functions[4] = { cutSs, cutSu, cutDs, cutDu };
		rare(c, functions[op - 0xae], p, 1, true);
		return;
	}
	if (op == 0xb4 || op == 0xb5 || op == 0xb9 || op == 0xba) {
		rare(c, op == 0xb4 ? singleS : op == 0xb5 ? singleU : op == 0xb9 ? doubleS : doubleU, p, 1, false);
		return;
	}
	if (op == 0xb6 || op == 0xbb) {
		int const a = takeFloat(c, p, V0), d = placeFloat(c, p + 1, V0);
		vfp(c, C_AL, op == 0xb6 ? 0x0eb70bc0 : 0x0eb70ac0, d, 0, a);
		giveFloat(c, p + 1, d);
		return;
	}
	if (op >= 0xb2 && op <= 0xb8) {
		int const a = takeSingle(c, p, V0), d = placeFloat(c, p + 1, V0);
		bool const isUnsigned = op == 0xb3 || op == 0xb8;
		vfp(c, C_AL, (isUnsigned ? VCVT_FROM_U32 : VCVT_FROM_S32) | (op >= 0xb7 ? ON_DOUBLES : 0), d, 0, a);
		giveFloat(c, p + 1, d);
		return;
	}
	if (op == 0xbd || op == 0xbf) {
		giveWide(c, p + 1, takeWide(c, p, placeFloat(c, p + 1, V0)));
		return;
	}
	if (op == 0xbe) {
		giveSingle(c, p + 1, takeSingle(c, p, placeFloat(c, p + 1, V0)));
		return;
	}
	if (op == 0xac || op == 0xad || op >= 0xc2) {
		// 64 bits from the lower ones
		int low = take(c, p, S0);
		int const d = placeFloat(c, p + 1, V0);
		if (op == 0xc2 || op == 0xc3) {
			aExtend(e, op == 0xc2 ? X_SXTB : X_SXTH, S0, low);
			low = S0;
		}
		if (op == 0xad) {
			number(c, S2, 0);
		} else {
			aDpR(e, C_AL, D_MOV, false, S2, 0, low, S_ASR, 31);
		}
		toBoth(c, d, low, S2);
		giveWide(c, p + 1, d);
		return;
	}
	int const d = place(c, p + 1, S0);
	int const a = take(c, p, d);
	if (op == 0xc0 || op == 0xc1) {
		aExtend(e, op == 0xc0 ? X_SXTB : X_SXTH, d, a);
		give(c, p + 1, d);
	} else {
		give(c, p + 1, a);
	}
}

// --- Moves and calls

static void move(struct JitCode* c, const struct Operand* p) {
	const struct Web* const from = webOf(c, p), * const to = webOf(c, p + 1);
	if (to->wide || (to->reg < 0 && to->whole)) {
		giveWide(c, p + 1, takeWide(c, p, placeFloat(c, p + 1, V0)));
	} else if ((from->reg >= 0 && from->floating) || (to->reg >= 0 && to->floating)) {
		giveSingle(c, p + 1, takeSingle(c, p, placeFloat(c, p + 1, V0)));
	} else {
		give(c, p + 1, take(c, p, place(c, p + 1, S0)));
	}
}

static void choose(struct JitCode* c, const struct Operand* p, int condition) {
	const struct Web* const to = webOf(c, p + 3);
	if (to->reg >= 0 && !to->floating) {
		int const d = general[to->reg], a = take(c, p, S0), b = take(c, p + 1, S2);
		if (d == a) {
			aDpR(&c->e, condition ^ 1, D_MOV, false, d, 0, b, S_LSL, 0);
		} else {
			aMov(&c->e, d, b);
			aDpR(&c->e, condition, D_MOV, false, d, 0, a, S_LSL, 0);
		}
		return;
	}
	int const a = takeWide(c, p, V0), b = takeWide(c, p + 1, V1), d = placeFloat(c, p + 3, V0);
	if (d == a) {
		copyFloat(c, condition ^ 1, d, b);
	} else {
		copyFloat(c, C_AL, d, b);
		copyFloat(c, condition, d, a);
	}
	giveWide(c, p + 3, d);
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
		if (web->constant && back && web->floating) {
			floatNumber(c, reg, web->number);
		} else if (web->constant && back) {
			number(c, reg, (uint32_t) web->number);
		} else if (web->constant) {
			continue;
		} else if (back) {
			fromPlace(c, web, web->place);
		} else if (web->floating) {
			storeFloat(c, reg, web->place, web->wide ? ON_DOUBLES : 0);
		} else {
			storeWord(c, reg, web->place, 0);
		}
	}
}

static void putFuel(struct JitCode* c) {
	aStr(&c->e, FUEL, WASM, FIELD(fuel));
	aDpR(&c->e, C_AL, D_MOV, false, S0, 0, FUEL, S_ASR, 31);
	aStr(&c->e, S0, WASM, FIELD(fuel) + 4);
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
	useS1(c);
	if (pc->op == OP_CALL_INDIRECT) {
		int32_t const table = (int32_t) (pc->b * sizeof(struct Table));
		takeTo(c, p, S0);
		aLdr(e, S1, WASM, FIELD(tables));
		aLdr(e, S2, S1, table + (int32_t) offsetof(struct Table, size));
		aDpR(e, C_AL, D_CMP, true, 0, S0, S2, S_LSL, 0);
		trapIf(c, C_HS, WASM_UNDEFINED_ELEMENT);
		aLdr(e, S1, S1, table + (int32_t) offsetof(struct Table, elements));
		aMemR(e, true, false, S0, S1, S0, 2);
		compareWith(c, S0, 0);
		remember(c, &c->traps, aB(e, C_EQ, NULL), WASM_NULL_ELEMENT);
		aLdr(e, S1, WASM, FIELD(functions));
		number(c, S2, sizeof(struct Function));
		aDpI(e, C_AL, D_SUB, false, S0, S0, 1);
		aMla(e, false, S1, S0, S2, S1);
		aLdr(e, S0, S1, offsetof(struct Function, type));
		compareWith(c, S0, (uint32_t) pc[1].lo);
		trapIf(c, C_NE, WASM_WRONG_TYPE);
	}
	takeFuel(c);
	int32_t const deeper = c->j->copy ? pc[1].hi * SAVE_STEP : 0;
	aAddI(e, FRAME, FRAME, pc->d * 8, S0);
	if (deeper) {
		aAddI(e, SP, SP, -deeper, S0);
	}
	if (pc->op == OP_CALL_INDIRECT) {
		aLdr(e, S0, S1, offsetof(struct Function, native));
		aBlx(e, S0);
	} else {
		remember(c, &c->calls, aBl(e, NULL), (uint32_t) pc[1].lo);
	}
	if (deeper) {
		aAddI(e, SP, SP, deeper, S0);
	}
	aAddI(e, FRAME, FRAME, -(pc->d * 8), S0);
	aside(c, in, true);
	for (uint32_t i = 0; i < in->operandCount; i++) {
		if (p[i].made) {
			fromPlace(c, webOf(c, &p[i]), p[i].place);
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
	putFuel(c);
	aMov(e, R0, WASM);
	aMov(e, R1, FRAME);
	number(c, R2, (uint32_t) (uintptr_t) (c->j->copy ? c->j->f->code + c->j->copy->origin[in->at] : pc));
	number(c, S0, (uint32_t) (uintptr_t) wasmBulk);
	callOnHost(c);
	aLdr(e, FUEL, WASM, FIELD(fuel));
	aLdr(e, MEMORY, WASM, FIELD(memory));
	compareWith(c, R0, 0);
	trapIf(c, C_NE, TRAP_GIVEN);
	aside(c, in, true);
	for (uint32_t i = 0; i < in->operandCount; i++) {
		if (p[i].made) {
			fromPlace(c, webOf(c, &p[i]), p[i].place);
		}
	}
}

static void table(struct JitCode* c, const union Word* pc, uint32_t at, const struct Operand* p) {
	struct Emitter* const e = &c->e;
	uint32_t const ways = (uint32_t) pc[1].lo;
	int const i = take(c, p, S0);
	number(c, S2, ways);
	aDpR(e, C_AL, D_CMP, true, 0, i, S2, S_LSL, 0);
	aDpR(e, C_LO, D_MOV, false, S2, 0, i, S_LSL, 0);
	aDpR(e, C_AL, D_ADD, false, PC, PC, S2, S_LSL, 2);      // (from two instructions on)
	aMov(e, S0, S2);
	uint8_t* const first = e->p;
	for (uint32_t k = 0; k <= ways; k++) {
		int32_t const offset = pc[2 + k].lo;
		uint8_t* const site = aB(e, C_AL, NULL);
		if (offset > 0) {
			remember(c, &c->branches, site, c->j->blockAt[at + (uint32_t) offset]);
		}
	}
	// Those that go back take fuel on the way
	for (uint32_t k = 0; k <= ways; k++) {
		if (pc[2 + k].lo <= 0) {
			patchHere(e, first + k * 4);
			branch(c, C_AL, at, pc[2 + k].lo);
		}
	}
}

// --- Functions

struct Kept { bool general[4], floating[FLOATS - KEPT_FLOATING]; };

static void keep(struct JitCode* c, const struct Kept* kept, bool back) {
	for (int i = 0; i < 4; i++) {
		if (kept->general[i]) {
			aMem(&c->e, C_AL, back, false, general[KEPT + i], SP, 8 + i * 4);
		}
	}
	for (int i = 0; i < FLOATS - KEPT_FLOATING; i++) {
		if (kept->floating[i]) {
			vMem(c, back, ON_DOUBLES, KEPT_FLOATING + i, (struct At) { SP, 24 + i * 8 });
		}
	}
}

static void leave(struct JitCode* c, const struct Kept* kept) {
	aLdr(&c->e, LR, SP, 0);
	keep(c, kept, true);
	aDpI(&c->e, C_AL, D_ADD, false, SP, SP, SAVE_STEP);
	aBx(&c->e, LR);
	c->s1Web = NO_WEB;
}

static void noRoom(struct JitCode* c, int condition) {
	if (c->j->copy) {
		aB(&c->e, condition, c->plain);
	} else {
		trapIf(c, condition, WASM_STACK_FULL);
	}
}

static void begin(struct JitCode* c, struct Kept* kept) {
	struct Emitter* const e = &c->e;
	const struct Jit* const j = c->j;
	memset(kept, 0, sizeof(*kept));
	kept->general[FAR - R4] = j->frame > jitNear;
	for (uint32_t i = 0; i < j->webCount; i++) {
		int const reg = j->webs[i].reg;
		if (reg >= 0 && reg >= (j->webs[i].floating ? KEPT_FLOATING : KEPT)) {
			*(j->webs[i].floating ? &kept->floating[reg - KEPT_FLOATING] : &kept->general[reg - KEPT]) = true;
		}
	}
	aAddI(e, S0, SP, j->copy ? -(int32_t) (j->copy->levels * SAVE_STEP) : 0, S0);
	aLdr(e, S2, WASM, FIELD(savesEnd));
	aDpR(e, C_AL, D_CMP, true, 0, S0, S2, S_LSL, 0);
	noRoom(c, C_LS);
	aAddI(e, S0, FRAME, (int32_t) (j->ownFrame * 8), S0);
	aLdr(e, S2, WASM, FIELD(stackEnd));
	aDpR(e, C_AL, D_CMP, true, 0, S0, S2, S_LSL, 0);
	noRoom(c, C_HI);
	aDpI(e, C_AL, D_SUB, false, SP, SP, SAVE_STEP);
	aStr(e, LR, SP, 0);
	keep(c, kept, false);
	// Parameters are in the frame; the other locals start as 0
	for (uint32_t i = 0; i < j->frame; i++) {
		if (j->entry[i] == NO_WEB) {
			continue;
		}
		const struct Web* const web = &j->webs[j->entry[i]];
		if (i < j->f->params || i >= j->f->locals) {
			fromPlace(c, web, i);
		} else if (web->reg >= 0 && web->floating) {
			floatNumber(c, web->reg, 0);
		} else if (web->reg >= 0) {
			number(c, general[web->reg], 0);
		} else if (web->uses) {
			number(c, S2, 0);
			storeWord(c, S2, i, 0);
			storeWord(c, S2, i, 1);
		}
	}
}

// Where a global's value is; S1 may be lost
static struct At global(struct JitCode* c, uint32_t i) {
	int32_t at = (int32_t) i * 8;
	if (c->w->globalCount <= WASM_NEAR) {
		at += FIELD(nearGlobals);
		if (at + 4 < 1024) {
			return (struct At) { WASM, at };
		}
		number(c, useS1(c), (uint32_t) at);
		op3(c, D_ADD, S1, S1, WASM);
		return (struct At) { S1, 0 };
	}
	aLdr(&c->e, useS1(c), WASM, FIELD(globalValues));
	if (at + 4 >= 1024) {
		aDpI(&c->e, C_AL, D_ADD, false, S1, S1, (uint32_t) at & ~0x3ffu);
	}
	return (struct At) { S1, at & 0x3ff };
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
		int const which = op >= 0x67 && op <= 0x78 ? op - 0x67 : -1, floating = op >= 0x8b && op <= 0x98 ? op - 0x8b : op >= 0x99 && op <= 0xa6 ? op - 0x99 : -1;
		bool const keeps = op == OP_NOTHING || op == OP_MOVE || op == OP_CONST || op == OP_GLOBAL_GET || op == OP_GLOBAL_SET32 || op == OP_GLOBAL_SET64 ||
			(which >= 0 && (which < 6 || which > 9)) || (floating >= 0 && (floating < 2 || (floating >= 6 && floating < 11))) || (op >= OP_I32_IMM && op < OP_I32_CMP_IMM);
		for (uint32_t o = 0; o < next->operandCount; o++) {
			if (q[o].web == web) {
				return false;
			}
		}
		if (!keeps) {
			return false;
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
		store(c, pc, nearer - 0x36, p);
	} else if (isCompare(op)) {
		int const condition = compare(c, pc, p);
		const struct Operand* const result = p + in->operandCount - 1;
		if (staysInFlags(j, in, result->web)) {
			c->flagsWeb = result->web;
			c->flagsCondition = condition;
			return;
		}
		int const d = place(c, result, S0);
		aDpI(e, C_AL, D_MOV, false, d, 0, 0);
		aDpI(e, condition, D_MOV, false, d, 0, 1);
		give(c, result, d);
	} else if (op <= 0x78) {
		integer(c, op - 0x67, p);
	} else if (op <= 0x8a) {
		integerWide(c, op - 0x79, p);
	} else if (op <= 0x98) {
		arithmetic(c, op - 0x8b, 0, p);
	} else if (op <= 0xa6) {
		arithmetic(c, op - 0x99, ON_DOUBLES, p);
	} else if (op <= 0xc4) {
		convert(c, op, p);
	} else if (op >= OP_SATURATE && op < OP_SATURATE + 8) {
		saturate(c, op - OP_SATURATE, p);
	} else if (op >= OP_BR_CMP_IMM) {
		compareWith(c, take(c, p, S0), (uint32_t) (int16_t) pc->b);
		branch(c, integers[op - OP_BR_CMP_IMM], in->at, pc[1].lo);
	} else if (op >= OP_BR_CMP) {
		compareTwo(c, p);
		branch(c, integers[op - OP_BR_CMP], in->at, pc[1].lo);
	} else if (op >= OP_I32_IMM) {
		withNumber(c, op - OP_I32_IMM, (uint32_t) (int16_t) pc->b, p, p + 1);
	} else {
		switch (op) {
		case OP_MOVE:
			move(c, p);
			break;
		case OP_CONST: {
			const struct Web* const web = webOf(c, p);
			uint64_t const v = pc[1].whole;
			if (web->reg < 0 && web->constant) {
				break;          // (made where it is wanted)
			}
			if (web->reg >= 0 && web->floating) {
				floatNumber(c, web->reg, v);
			} else if (web->reg >= 0) {
				number(c, general[web->reg], (uint32_t) v);
			} else {
				number(c, S0, (uint32_t) v);
				storeWord(c, S0, p->place, 0);
				number(c, S0, (uint32_t) (v >> 32));
				storeWord(c, S0, p->place, 1);
			}
			break;
		}
		case OP_BR:
			branch(c, C_AL, in->at, pc[1].lo);
			break;
		case OP_BR_IF: case OP_BR_IFNOT: {
			int condition = c->flagsCondition;
			if (p->web != c->flagsWeb) {
				compareWith(c, take(c, p, S0), 0);
				condition = C_NE;
			}
			branch(c, op == OP_BR_IF ? condition : condition ^ 1, in->at, pc[1].lo);
			break;
		}
		case OP_BR_TABLE:
			table(c, pc, in->at, p);
			break;
		case OP_RETURN_1:
			storeWhole(c, p, 0);
			leave(c, kept);
			break;
		case OP_RETURN_N:
			for (uint32_t i = 0; i < in->operandCount; i++) {
				toFrame(c, &p[i]);
			}
			for (uint32_t i = 0; pc->a && i < in->operandCount; i++) {
				loadFloat(c, V0, p[i].place, ON_DOUBLES);
				storeFloat(c, V0, i, ON_DOUBLES);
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
				compareWith(c, take(c, p + 2, S0), 0);
			}
			choose(c, p, p[2].web == c->flagsWeb ? c->flagsCondition : C_NE);
			break;
		case OP_GLOBAL_GET: {
			const struct Web* const web = webOf(c, p);
			struct At const g = global(c, pc->a);
			if (web->reg >= 0 && !web->floating) {
				aLdr(e, general[web->reg], g.base, g.offset);
			} else {
				int const d = placeFloat(c, p, V0);
				vMem(c, true, ON_DOUBLES, d, g);
				giveWide(c, p, d);
			}
			break;
		}
		case OP_GLOBAL_SET32: {
			struct At const g = global(c, pc->d);
			aStr(e, take(c, p, S0), g.base, g.offset);
			number(c, S2, 0);
			aStr(e, S2, g.base, g.offset + 4);
			break;
		}
		case OP_GLOBAL_SET64: {
			struct At const g = global(c, pc->d);
			vMem(c, false, ON_DOUBLES, takeWide(c, p, V0), g);
			break;
		}
		case OP_REF_NULL: {
			testWide(c, takeWide(c, p, V0));
			int const d = place(c, p + 1, S0);
			aDpI(e, C_AL, D_MOV, false, d, 0, 0);
			aDpI(e, C_EQ, D_MOV, false, d, 0, 1);
			give(c, p + 1, d);
			break;
		}
		case OP_NOTHING:
			break;
		case OP_STORE_PAIR:
			storePair(c, pc, p);
			break;
		case OP_ENTER:
			takeFuel(c);
			break;
		case OP_UNREACHABLE:
			trapIf(c, C_AL, WASM_UNREACHABLE);
			break;
		case OP_MEMORY_SIZE: {
			int const d = place(c, p, S0);
			aLdr(e, d, WASM, FIELD(pages));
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
		c->s1Web = NO_WEB;
		for (uint32_t i = j->blocks[b].first; i < j->blocks[b].end; i++) {
			const struct Inst* const in = &j->insts[i];
			instruction(c, in, &kept);
			for (uint32_t o = 0; o < in->operandCount; o++) {
				uint32_t const web = j->operands[in->operands + o].web;
				if (j->operands[in->operands + o].made) {
					c->checked[web] = 0;
					c->s1Web = c->s1Web == web ? NO_WEB : c->s1Web;
				}
			}
		}
	}
	if (good) {
		lateChecks(c);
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
					number(c, R0, why);
				}
				aB(e, C_AL, c->leave);
			}
			if (e->p <= e->end) {
				patchBranch(c->traps.list[i].at, stub);
			}
		}
	}
	good = good && !c->failed && e->p <= e->end;
	for (size_t i = 0; good && i < c->branches.count; i++) {
		patchBranch(c->branches.list[i].at, c->blocks[c->branches.list[i].to]);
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

enum { ROOM = (WASM_CALLS + 2) * SAVE_STEP + SIGNAL_ROOM, MOST_CODE = 0x1f00000 };       // that a branch reaches

struct JitCode* backendBegin(struct Wasm* w) {
	enum { HAS_NEON = 1 << 12, HAS_DIVISION = 1 << 17 };
	unsigned long const has = getauxval(AT_HWCAP);
	struct JitCode* const c = calloc(1, sizeof(*c));
	if (!c || w->globalCount > 4000 || w->tableCount > 100 || !(has & HAS_NEON)) {
		free(c);
		return NULL;
	}
	c->w = w;
	c->divides = has & HAS_DIVISION;
	c->size = ((w->codeSize + jitCopyRoom(w)) * 96 + (size_t) w->functionCount * 512 + 0x10000 + 0xffff) & ~(size_t) 0xffff;
	void* const code = c->size < MOST_CODE ? mmap(NULL, c->size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0) : MAP_FAILED;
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
	w->savesEnd = w->saves - (WASM_CALLS + 1) * SAVE_STEP;
	w->stackEnd = w->stack + WASM_STACK;
	e->p = e->start;
	e->end = e->start + c->size;

	// The way in, with struct Wasm and the function; and out, with the trap
	aPush(e, 0x4ff0);                           // r4-r11, lr
	aDpI(e, C_AL, D_SUB, false, SP, SP, 84);
	for (int i = 0; i < 8; i++) {
		vMem(c, false, ON_DOUBLES, 8 + i, (struct At) { SP, 8 + i * 8 });
	}
	emit32(e, 0xeef10a10 | S0 << 12);           // FPSCR
	aStr(e, S0, SP, 72);
	number(c, S0, 1 << 25);
	emit32(e, 0xeee10a10 | S0 << 12);
	aMov(e, WASM, R0);
	aStr(e, SP, WASM, FIELD(hostStack));
	aLdr(e, MEMORY, WASM, FIELD(memory));
	aLdr(e, FRAME, WASM, FIELD(stack));
	aLdr(e, FUEL, WASM, FIELD(fuel));
	aLdr(e, SP, WASM, FIELD(saves));
	aBlx(e, R1);
	number(c, R0, WASM_OK);
	c->leave = e->p;
	putFuel(c);
	aLdr(e, SP, WASM, FIELD(hostStack));
	aLdr(e, S0, SP, 72);
	emit32(e, 0xeee10a10 | S0 << 12);
	for (int i = 0; i < 8; i++) {
		vMem(c, true, ON_DOUBLES, 8 + i, (struct At) { SP, 8 + i * 8 });
	}
	aDpI(e, C_AL, D_ADD, false, SP, SP, 84);
	aPop(e, 0x8ff0);

	// The host's functions, to be called as compiled ones are
	for (uint32_t i = 0; i < w->importedFunctions; i++) {
		w->functions[i].native = e->p;
		aPush(e, 1u << LR | 1u << R12);
		putFuel(c);
		aMov(e, R0, WASM);
		aMov(e, R1, FRAME);
		number(c, S0, (uint32_t) (uintptr_t) w->functions[i].host->call);
		callOnHost(c);
		aLdr(e, FUEL, WASM, FIELD(fuel));
		aLdr(e, MEMORY, WASM, FIELD(memory));
		compareWith(c, R0, 0);
		aB(e, C_NE, c->leave);
		aPop(e, 1u << PC | 1u << R12);
	}
	if (e->p > e->end) {
		backendFree(c);
		return NULL;
	}
	return c;
}

bool backendEnd(struct JitCode* c) {
	for (size_t i = 0; i < c->calls.count; i++) {
		patchBranch(c->calls.list[i].at, c->w->functions[c->calls.list[i].to].native);
	}
	free(c->calls.list);
	free(c->branches.list);
	free(c->traps.list);
	free(c->lates);
	c->calls.list = c->branches.list = c->traps.list = NULL;
	c->lates = NULL;
	if (mprotect(c->e.start, c->size, PROT_READ | PROT_EXEC)) {
		return false;
	}
	__builtin___clear_cache((char*) c->e.start, (char*) c->e.p);
	return true;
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
	// The fuel left is counted in 32 bits. (No console gives a call so much; what is above comes back after)
	int64_t const above = c->w->fuel > INT32_MAX ? c->w->fuel - INT32_MAX : 0;
	c->w->fuel -= above;
	enum WasmTrap const trap = (enum WasmTrap) enter(c->w, f->native);
	c->w->fuel += trap == WASM_TOO_LONG ? 0 : above;
	return trap;
}
