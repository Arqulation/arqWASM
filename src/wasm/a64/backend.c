/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 * Licensed under the GNU General Public License, version 2 or (at your option) any later version: see LICENSE. */

// The recompiler's AArch64 backend.
//
// Registers in compiled code:
//   x25  fuel left                 x26  the memory
//   x27  the function's frame      x28  struct Wasm
//   x29  where this function may save registers (a fixed step for each call's depth)
//   x0-x14, x19-x24, v0-v28  webs (jit.c)
//   x15-x17, v29-v31  scratch
// The processor's stack isn't used but for what backendBegin's entry puts there, so a trap can leave from
// anywhere, however deep. The arithmetic runs with FPCR.DN set: every NaN it makes is then the positive
// quiet one with nothing in it, which is what the engine promises.

#include "../jit-internal.h"
#include "a64emit.h"

#include <stddef.h>
#include <stdlib.h>
#include <string.h>

enum { FUEL = 25, MEMORY = 26, FRAME = 27, WASM = 28, SAVES = 29, LR = 30 };
enum { S0 = 16, S1 = 17, S2 = 15, V0 = 30, V1 = 31 };
enum { SAVE_STEP = 128 };       // the return address, x19-x24 and d8-d15, a pair to every 16
enum { MOST_CODE = 1 << 20 };   // that a conditional branch reaches

static const uint8_t general[] = { 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 19, 20, 21, 22, 23, 24 };
static const uint8_t floating[] = { 0, 1, 2, 3, 4, 5, 6, 7, 16, 17, 18, 19, 20, 21, 22, 23, 24, 25, 26, 27, 28, 8, 9, 10, 11, 12, 13, 14, 15 };
const bool jitPointers = true;
const bool jitNarrow = false;
const uint32_t jitNear = 0xffffffff;
const struct JitRegisters jitGeneral = { sizeof(general), 15 }, jitFloating = { sizeof(floating), 21 };

#define FIELD(name) ((uint32_t) offsetof(struct Wasm, name))

struct Site {
	uint32_t* at;
	uint32_t to;                // a block, a trap or a function
};

struct Late {
	uint32_t* at, * back;
	uint32_t room;              // the highest address that will do
	uint8_t reg;
};

struct Sites {
	struct Site* list;
	size_t count, room;
};

struct JitCode {
	struct Wasm* w;
	struct A64 e;
	uint32_t* start;
	size_t size;
	uint32_t* leave;            // where a trap goes, its number in w0
	struct Sites calls;
	bool failed;

	// The function being written
	const uint32_t* plain;      // and where it is without others in it
	const struct Jit* j;
	const uint32_t** blocks;    // where each is
	uint32_t crossing;          // the first that may still come
	struct Sites branches, traps;
	struct Late* lates;         // checks that the quick one leaves to be done exactly, after the code
	size_t lateCount, lateRoom;
	uint64_t* checked;          // by web: how far past it memory was found to be there, and in which block
	uint32_t* checkedIn;
	uint32_t block;
	const uint32_t* s1Made;     // and the end of what put it there
	uint32_t s1Web;             // the one whose pointer is in S1 just now
	uint32_t flagsWeb;          // a compare's result that is in the flags alone, and the condition for it
	int flagsCondition;
};

enum { TRAP_GIVEN = WASM_TRAPS };   // the trap whose number is in w0 already

// --- Instructions a64emit.h hasn't got

static void three(struct JitCode* c, uint32_t op, int d, int n, int m) { a64(&c->e, op | (uint32_t) m << 16 | (uint32_t) n << 5 | (uint32_t) d); }
static void two(struct JitCode* c, uint32_t op, int d, int n) { a64(&c->e, op | (uint32_t) n << 5 | (uint32_t) d); }

enum {
	X = (int) 0x80000000,       // the 64-bit form of an integer instruction
	D = 0x400000,               // the double form of a floating one
	ADD = 0x0b000000, SUB = 0x4b000000, SUBS = 0x6b000000, AND = 0x0a000000, ORR = 0x2a000000, EOR = 0x4a000000,
	MUL = 0x1b007c00, SDIV = 0x1ac00c00, UDIV = 0x1ac00800, LSL = 0x1ac02000, LSR = 0x1ac02400, ASR = 0x1ac02800, ROR = 0x1ac02c00,
	CLZ = 0x5ac01000, RBIT = 0x5ac00000,
	FADD = 0x1e202800, FSUB = 0x1e203800, FMUL = 0x1e200800, FDIV = 0x1e201800, FMIN = 0x1e205800, FMAX = 0x1e204800, FCMP = 0x1e202000,
	FMOV_XD = (int) 0x9e660000, FMOV_DX = (int) 0x9e670000, FMOV_WS = 0x1e260000, FMOV_SW = 0x1e270000, FMOV_DD = 0x1e604000,
	LDR_S = (int) 0xbd400000, LDR_D = (int) 0xfd400000, STR_S = (int) 0xbd000000, STR_D = (int) 0xfd000000,
};

static void addTo(struct JitCode* c, int d, int n, uint32_t by) {
	if (by >> 12) {
		a64(&c->e, 0x91400000 | (by >> 12) << 10 | (uint32_t) n << 5 | (uint32_t) d);
		n = d;
	}
	if (by & 0xfff || !by) {
		a64_add_x_imm(&c->e, d, n, by & 0xfff);
	}
}

static void takeFrom(struct JitCode* c, int d, int n, uint32_t by) {
	if (by >> 12) {
		a64(&c->e, 0xd1400000 | (by >> 12) << 10 | (uint32_t) n << 5 | (uint32_t) d);
		n = d;
	}
	if (by & 0xfff) {
		a64_sub_x_imm(&c->e, d, n, by & 0xfff);
	}
}

static void number(struct JitCode* c, int d, uint64_t v) {
	if (v >> 32 == 0) {
		a64_mov_w_imm(&c->e, d, (uint32_t) v);
	} else if (~v >> 16 == 0) {
		a64(&c->e, 0x92800000 | (uint32_t) (~v & 0xffff) << 5 | (uint32_t) d);
	} else {
		a64_mov_x_imm(&c->e, d, v);
	}
}

// Compares with a number, S2 lost if it is an awkward one
static void compareWith(struct JitCode* c, int n, uint32_t v) {
	if (v < 4096) {
		a64_cmp_w_imm(&c->e, n, v);
	} else if (-v < 4096) {
		a64_cmn_w_imm(&c->e, n, -v);
	} else if (!(v & 0xfff) && v < 1 << 24) {
		a64(&c->e, 0x7140001f | (v >> 12) << 10 | (uint32_t) n << 5);
	} else {
		a64_mov_w_imm(&c->e, S2, v);
		a64_cmp_w(&c->e, n, S2);
	}
}

// --- Places to fill in later

static void remember(struct JitCode* c, struct Sites* s, uint32_t* at, uint32_t to) {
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

static void trapIf(struct JitCode* c, int condition, uint32_t why) { remember(c, &c->traps, a64_bcond(&c->e, condition), why); }
static void trap(struct JitCode* c, uint32_t why) { remember(c, &c->traps, a64_b(&c->e), why); }

static void takeFuel(struct JitCode* c) {
	a64(&c->e, 0xf1000400 | FUEL << 5 | FUEL);
	trapIf(c, A64_MI, WASM_TOO_LONG);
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
	a64(&c->e, 0x71403c1f | (uint32_t) reg << 5);       // cmp reg, #0xf000
	uint32_t* const at = a64_bcond(&c->e, A64_HS);
	c->lates[c->lateCount++] = (struct Late) { at, c->e.p, room, (uint8_t) reg };
}

static void lateChecks(struct JitCode* c) {
	for (size_t i = 0; i < c->lateCount && !c->failed; i++) {
		const struct Late* const l = &c->lates[i];
		a64_patch(l->at, c->e.p);
		a64_mov_w_imm(&c->e, S2, l->room);
		a64_cmp_w(&c->e, l->reg, S2);
		trapIf(c, A64_HI, WASM_MEMORY_BOUNDS);
		a64_patch(a64_b(&c->e), l->back);
	}
}

// --- Webs to and from registers

static const struct Web* webOf(const struct JitCode* c, const struct Operand* p) { return &c->j->webs[p->web]; }
static int registerOf(const struct Web* web) { return web->reg < 0 ? -1 : web->floating ? floating[web->reg] : general[web->reg]; }

// The value in a general register, perhaps the one it lives in: scratch is where it goes otherwise
static int take(struct JitCode* c, const struct Operand* p, int scratch) {
	const struct Web* const web = webOf(c, p);
	int const reg = registerOf(web);
	if (reg >= 0 && !web->floating) {
		return reg;
	}
	if (reg >= 0) {
		two(c, (uint32_t) FMOV_XD, scratch, reg);
	} else if (web->constant) {
		number(c, scratch, p->kind == KIND_I ? (uint32_t) web->number : web->number);
	} else if (p->kind == KIND_I) {
		a64_ldr_w(&c->e, scratch, FRAME, p->place * 8);
	} else {
		a64_ldr_x(&c->e, scratch, FRAME, p->place * 8);
	}
	return scratch;
}

// A constant without a register, which an instruction may hold itself
static bool isNumber(const struct Web* web) { return web->constant && web->reg < 0; }

static int takeOrZero(struct JitCode* c, const struct Operand* p, int scratch) {
	const struct Web* const web = webOf(c, p);
	return web->constant && web->reg < 0 && !web->number ? XZR : take(c, p, scratch);
}

// Eight bits for a number that a floating instruction can hold, or -1
static int shortFloat(uint64_t v, int exponent, int fraction) {
	int const repeated = exponent - 3;
	uint64_t const b = v >> (fraction + 2) & 1, ones = (1u << repeated) - 1;
	bool const fits = !(v & ((1ull << (fraction - 4)) - 1)) && (v >> (fraction + 2) & ones) == (b ? ones : 0) && (v >> (fraction + exponent - 1) & 1) == !b;
	return fits ? (int) ((v >> (fraction + exponent) & 1) << 7 | b << 6 | (v >> (fraction - 4) & 0x3f)) : -1;
}

// S2 may be lost
static void floatNumber(struct JitCode* c, int d, uint64_t v) {
	bool const single = v >> 32 == 0;
	int const eight = single ? shortFloat(v, 8, 23) : shortFloat(v, 11, 52);
	if (!v) {
		a64(&c->e, 0x2f00e400 | (uint32_t) d);
	} else if (eight >= 0) {
		a64(&c->e, (single ? 0x1e201000u : 0x1e601000u) | (uint32_t) eight << 13 | (uint32_t) d);
	} else {
		number(c, S2, v);
		two(c, single ? (uint32_t) FMOV_SW : (uint32_t) FMOV_DX, d, S2);
	}
}

static int takeFloat(struct JitCode* c, const struct Operand* p, int scratch) {
	const struct Web* const web = webOf(c, p);
	int const reg = registerOf(web);
	if (reg >= 0 && web->floating) {
		return reg;
	}
	if (reg < 0 && !web->constant) {
		bool const single = p->kind == KIND_F;
		a64(&c->e, (uint32_t) (single ? LDR_S : LDR_D) | (single ? p->place * 2 : p->place) << 10 | FRAME << 5 | (uint32_t) scratch);
		return scratch;
	}
	if (reg < 0) {
		floatNumber(c, scratch, web->number);
	} else {
		two(c, (uint32_t) FMOV_DX, scratch, reg);
	}
	return scratch;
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
			a64_str_x(&c->e, from, FRAME, p->place * 8);
		}
	} else if (web->floating) {
		two(c, (uint32_t) FMOV_DX, reg, from);
	} else if (reg != from) {
		a64_mov_x(&c->e, reg, from);
	}
}

static void giveFloat(struct JitCode* c, const struct Operand* p, int from) {
	const struct Web* const web = webOf(c, p);
	int const reg = registerOf(web);
	if (reg < 0) {
		if (web->uses) {
			a64(&c->e, (uint32_t) STR_D | p->place << 10 | FRAME << 5 | (uint32_t) from);
		}
	} else if (!web->floating) {
		two(c, (uint32_t) FMOV_XD, reg, from);
	} else if (reg != from) {
		two(c, FMOV_DD, reg, from);
	}
}

// What an instruction done elsewhere takes, to its places in the frame; and what it left there
static void toFrame(struct JitCode* c, const struct Operand* p) {
	const struct Web* const web = webOf(c, p);
	int const reg = registerOf(web);
	if (reg >= 0 && web->floating) {
		a64(&c->e, (uint32_t) STR_D | p->place << 10 | FRAME << 5 | (uint32_t) reg);
	} else if (reg >= 0 || web->constant) {
		struct Operand any = *p;
		any.kind = KIND_ANY;
		a64_str_x(&c->e, reg < 0 && !web->number ? XZR : take(c, &any, S0), FRAME, p->place * 8);
	}
}

static void fromFrame(struct JitCode* c, const struct Operand* p) {
	const struct Web* const web = webOf(c, p);
	int const reg = registerOf(web);
	if (reg >= 0 && web->floating) {
		a64(&c->e, (uint32_t) LDR_D | p->place << 10 | FRAME << 5 | (uint32_t) reg);
	} else if (reg >= 0) {
		a64_ldr_x(&c->e, reg, FRAME, p->place * 8);
	}
}

// A web's pointer, once the web has a new value
static void point(struct JitCode* c, uint32_t web) {
	const struct Web* const w = &c->j->webs[web];
	if (w->pointer == NO_WEB || c->j->webs[w->pointer].reg < 0) {
		return;
	}
	struct Operand const p = { .place = w->place, .web = web, .kind = KIND_I };
	three(c, 0x8b204000, general[c->j->webs[w->pointer].reg], MEMORY, take(c, &p, S0));
}

// --- Branches

// To a block when the condition (A64_AL: always) is met; one back takes fuel, as in the interpreter
static void branch(struct JitCode* c, int condition, uint32_t from, int32_t offset) {
	uint32_t const block = c->j->blockAt[from + (uint32_t) offset];
	if (offset > 0) {
		remember(c, &c->branches, condition == A64_AL ? a64_b(&c->e) : a64_bcond(&c->e, condition), block);
		return;
	}
	uint32_t* const over = condition == A64_AL ? NULL : a64_bcond(&c->e, condition ^ 1);
	a64(&c->e, 0xf1000400 | FUEL << 5 | FUEL);
	remember(c, &c->branches, a64_bcond(&c->e, A64_PL), block);
	trap(c, WASM_TOO_LONG);
	a64_patch(over, c->e.p);
}

static void branchOnZero(struct JitCode* c, bool zero, int reg, uint32_t from, int32_t offset) {
	if (offset > 0) {
		remember(c, &c->branches, zero ? a64_cbz_w(&c->e, reg) : a64_cbnz_w(&c->e, reg), c->j->blockAt[from + (uint32_t) offset]);
		return;
	}
	uint32_t* const over = zero ? a64_cbnz_w(&c->e, reg) : a64_cbz_w(&c->e, reg);
	branch(c, A64_AL, from, offset);
	a64_patch(over, c->e.p);
}

// The conditions for WebAssembly's compares in their order: eq, ne, lt, lt_u, gt, gt_u, le, le_u, ge, ge_u
static const uint8_t integers[10] = { A64_EQ, A64_NE, A64_LT, A64_LO, A64_GT, A64_HI, A64_LE, A64_LS, A64_GE, A64_HS };
// Of floats, where none but ne is met by a NaN: eq, ne, lt, gt, le, ge
static const uint8_t floats[6] = { A64_EQ, A64_NE, A64_MI, A64_GT, A64_LS, A64_GE };

static bool isCompare(int op) { return (op >= 0x45 && op <= 0x66) || (op >= OP_I32_CMP_IMM && op < OP_I32_CMP_IMM + 10); }

// Sets the flags for a compare, and returns the condition that means yes
static int compare(struct JitCode* c, const union Word* pc, const struct Operand* p) {
	int const op = pc->op;
	if (op >= OP_I32_CMP_IMM) {
		compareWith(c, take(c, p, S0), (uint32_t) (int16_t) pc->b);
		return integers[op - OP_I32_CMP_IMM];
	}
	if (op == 0x45) {
		a64_cmp_w_imm(&c->e, take(c, p, S0), 0);
		return A64_EQ;
	}
	if (op == 0x50) {
		a64(&c->e, 0xf100001f | (uint32_t) take(c, p, S0) << 5);
		return A64_EQ;
	}
	if (op < 0x5b) {
		int const a = take(c, p, S0), b = take(c, p + 1, S1);
		three(c, op < 0x50 ? SUBS : SUBS | (uint32_t) X, XZR, a, b);
		return integers[op < 0x50 ? op - 0x46 : op - 0x51];
	}
	int const a = takeFloat(c, p, V0), b = takeFloat(c, p + 1, V1);
	three(c, op < 0x61 ? FCMP : FCMP | D, 0, a, b);
	return floats[op < 0x61 ? op - 0x5b : op - 0x61];
}

// --- Memory

struct Address {
	int base, index;            // index is -1 when there is only an offset
	uint32_t offset;
};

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
static struct Address address(struct JitCode* c, const struct Operand* p, uint32_t offset, uint32_t size) {
	struct Wasm* const w = c->w;
	const struct Web* const web = webOf(c, p);
	uint64_t const most = w->memoryMin == w->memoryMax ? (uint64_t) w->memoryMin * WASM_PAGE : 0;   // (0: it may grow)
	uint64_t const reach = (uint64_t) offset + size;
	if (most && web->constant) {
		uint64_t const at = (uint32_t) web->number + (uint64_t) offset;
		if (at + size > most) {
			trap(c, WASM_MEMORY_BOUNDS);
			return (struct Address) { MEMORY, -1, 0 };
		}
		return (struct Address) { MEMORY, -1, (uint32_t) at };
	}
	bool const pointer = offset && web->pointer != NO_WEB && c->j->webs[web->pointer].reg >= 0, check = known(c, p->web) < reach;
	int const a = pointer && !check ? -1 : take(c, p, S0);
	if (check) {
		c->checked[p->web] = reach;
		c->checkedIn[p->web] = c->block;
		if (most && reach > most) {
			trap(c, WASM_MEMORY_BOUNDS);
		} else if (most) {
			uint64_t const room = most - reach;     // the highest address that will do
			if (room >= 0xffffffff) {
				// (Any does)
			} else if (((room + 1) & 0xfff) == 0 && room + 1 < 1 << 24) {
				compareWith(c, a, (uint32_t) room + 1);
				trapIf(c, A64_HS, WASM_MEMORY_BOUNDS);
			} else {
				if (room >= 0xf000 && room < 0x10000) {
					checkQuick(c, a, (uint32_t) room);
				} else {
					compareWith(c, a, (uint32_t) room);
					trapIf(c, A64_HI, WASM_MEMORY_BOUNDS);
				}
			}
		} else {
			number(c, S2, reach);
			three(c, 0x8b204000, S2, S2, a);        // S2 + a, a's 32 bits
			c->s1Web = NO_WEB;
			a64_ldr_w(&c->e, S1, WASM, FIELD(pages));
			a64_lsl_x_imm(&c->e, S1, S1, 16);
			a64_cmp_x(&c->e, S2, S1);
			trapIf(c, A64_HI, WASM_MEMORY_BOUNDS);
		}
	}
	if (!offset) {
		return (struct Address) { MEMORY, a, 0 };
	}
	if (pointer) {
		return (struct Address) { general[c->j->webs[web->pointer].reg], -1, offset };
	}
	if (offset % size == 0 && offset < 4096) {
		if (c->s1Web != p->web) {
			three(c, 0x8b204000, S1, MEMORY, a);
			c->s1Web = p->web;
			c->s1Made = c->e.p;
		}
		return (struct Address) { S1, -1, offset };
	}
	if (offset < 1 << 24) {
		addTo(c, S1, MEMORY, offset);
	} else {
		number(c, S1, offset);
		a64_add_x(&c->e, S1, S1, MEMORY);
	}
	return (struct Address) { S1, a, 0 };
}

// Op is the instruction with a register for an offset; its other form is made from it
static void access(struct JitCode* c, uint32_t op, int reg, struct Address at, uint32_t size) {
	if (at.index >= 0) {
		three(c, op | 0x4800, reg, at.base, at.index);
	} else if (at.offset % size == 0 && at.offset / size < 4096) {
		a64(&c->e, (op & ~0x00200000u) | 0x01000000 | at.offset / size << 10 | (uint32_t) at.base << 5 | (uint32_t) reg);
	} else {
		number(c, S1, at.offset);
		three(c, op | 0x4800, reg, at.base, S1);
	}
}

struct Access { uint32_t op, size; };
static const struct Access loads[] = {
	{ 0xb8600000, 4 }, { 0xf8600000, 8 }, { 0xbc600000, 4 }, { 0xfc600000, 8 }, { 0x38e00000, 1 }, { 0x38600000, 1 }, { 0x78e00000, 2 }, { 0x78600000, 2 },
	{ 0x38a00000, 1 }, { 0x38600000, 1 }, { 0x78a00000, 2 }, { 0x78600000, 2 }, { 0xb8a00000, 4 }, { 0xb8600000, 4 },
}, stores[] = {
	{ 0xb8200000, 4 }, { 0xf8200000, 8 }, { 0xbc200000, 4 }, { 0xfc200000, 8 }, { 0x38200000, 1 }, { 0x78200000, 2 }, { 0x38200000, 1 }, { 0x78200000, 2 }, { 0xb8200000, 4 },
};

static void load(struct JitCode* c, const union Word* pc, const struct Operand* p) {
	bool const distant = pc->op >= 0x28 + OP_FAR;
	int const which = pc->op - (distant ? OP_FAR : 0) - 0x28;
	const struct Access* const l = &loads[which];
	struct Address const at = address(c, p, distant ? (uint32_t) pc[1].lo : pc->b, l->size);
	const struct Web* const to = webOf(c, p + 1);
	// (A float that isn't wanted in a floating register is loaded as a number, and the other way round)
	bool const plain = which < 4;
	if (plain && to->reg >= 0 && to->floating) {
		int const reg = floating[to->reg];
		access(c, l->size == 4 ? 0xbc600000 : 0xfc600000, reg, at, l->size);
	} else {
		int const reg = place(c, p + 1, S0);
		access(c, plain ? l->size == 4 ? 0xb8600000 : 0xf8600000 : l->op, reg, at, l->size);
		give(c, p + 1, reg);
	}
}

static void store(struct JitCode* c, const union Word* pc, const struct Operand* p) {
	bool const distant = pc->op >= 0x28 + OP_FAR;
	int const which = pc->op - (distant ? OP_FAR : 0) - 0x36;
	const struct Access* const s = &stores[which];
	struct Address const at = address(c, p, distant ? (uint32_t) pc[1].lo : pc->d, s->size);
	const struct Web* const from = webOf(c, p + 1);
	if (from->reg >= 0 && from->floating && which < 4) {
		access(c, s->size == 4 ? 0xbc200000 : 0xfc200000, floating[from->reg], at, s->size);
	} else {
		uint32_t const op = which == 2 ? 0xb8200000 : which == 3 ? 0xf8200000 : s->op;
		int const reg = from->constant && from->reg < 0 && !from->number ? XZR : take(c, p + 1, S2);
		access(c, op, reg, at, s->size);
	}
}

// Two numbers of 32 bits, one after the other
static void storePair(struct JitCode* c, const union Word* pc, const struct Operand* p) {
	struct Address const at = address(c, p, (uint32_t) pc[1].lo, 8);
	int from[2], base = at.base;
	uint32_t offset = at.offset;
	bool isFloat[2];
	if (at.index >= 0) {
		three(c, 0x8b204000, S1, base, at.index);
		base = S1;
	} else if (offset & 3 || offset > 252) {
		addTo(c, S1, base, offset);
		base = S1;
		offset = 0;
	}
	for (int i = 0; i < 2; i++) {
		const struct Web* const web = webOf(c, p + 1 + i);
		isFloat[i] = web->reg >= 0 && web->floating;
		from[i] = isFloat[i] ? floating[web->reg] : takeOrZero(c, p + 1 + i, i ? S2 : S0);
	}
	if (isFloat[0] == isFloat[1]) {
		a64(&c->e, (isFloat[0] ? 0x2d000000 : 0x29000000) | offset / 4 << 15 | (uint32_t) from[1] << 10 | (uint32_t) base << 5 | (uint32_t) from[0]);
		return;
	}
	for (uint32_t i = 0; i < 2; i++) {
		a64(&c->e, (isFloat[i] ? (uint32_t) STR_S : 0xb9000000) | (offset / 4 + i) << 10 | (uint32_t) base << 5 | (uint32_t) from[i]);
	}
}

// --- Numbers

static void divide(struct JitCode* c, const struct Operand* p, int which, uint32_t wide) {
	int const a = take(c, p, S0);
	const struct Web* const by = webOf(c, p + 1);
	uint64_t const v = by->constant ? wide ? by->number : (uint32_t) by->number : 0;
	if (!wide && v > 1 && v < 0x80000000 && !(v & (v - 1))) {
		// By a power of 2. A signed one rounds towards 0: v - 1 is added to a first if it is negative
		int const d = place(c, p + 2, S0), bits = __builtin_ctzll(v);
		if (which == 1) {
			a64_lsr_w_imm(&c->e, d, a, bits);
		} else if (which == 3) {
			a64_and_w_imm(&c->e, d, a, (uint32_t) v - 1);
		} else {
			a64_asr_w_imm(&c->e, S1, a, 31);
			a64(&c->e, 0x0b400000 | S1 << 16 | (32 - (uint32_t) bits) << 10 | (uint32_t) a << 5 | S1);      // S1 = a + (S1 >> 32 - bits)
			if (which == 0) {
				a64_asr_w_imm(&c->e, d, S1, bits);
			} else {
				a64_and_w_imm(&c->e, S1, S1, -(uint32_t) v);
				a64_sub_w(&c->e, d, a, S1);
			}
		}
		give(c, p + 2, d);
		return;
	}
	int const b = take(c, p + 1, S2);
	if (!v) {
		uint32_t* const site = wide ? a64_cbz_x(&c->e, b) : a64_cbz_w(&c->e, b);
		remember(c, &c->traps, site, WASM_DIVIDE_BY_ZERO);
	}
	if (which == 0 && (!v || v == (wide ? ~0ull : 0xffffffff))) {
		// Is b -1, and then, does 1 off a overflow?
		a64(&c->e, 0x3100041f | wide | (uint32_t) b << 5);
		a64(&c->e, 0x7a410800 | wide | (uint32_t) a << 5);      // ccmp a, #1, #0, eq
		trapIf(c, A64_VS, WASM_OVERFLOW);
	}
	uint32_t const op = wide | (which & 1 ? UDIV : SDIV);
	int const d = place(c, p + 2, S0);
	if (which < 2) {
		three(c, op, d, a, b);
	} else {
		three(c, op, S1, a, b);
		a64(&c->e, 0x1b008000 | wide | (uint32_t) b << 16 | (uint32_t) a << 10 | S1 << 5 | (uint32_t) d);
	}
	give(c, p + 2, d);
}

// The integer instructions from clz on, which are in one order for both widths
static void integer(struct JitCode* c, int which, uint32_t wide, const struct Operand* p) {
	static const uint32_t ops[18] = { 0, 0, 0, ADD, SUB, MUL, 0, 0, 0, 0, AND, ORR, EOR, LSL, ASR, LSR, 0, ROR };
	if (which >= 6 && which < 10) {
		divide(c, p, which - 6, wide);
		return;
	}
	int const a = take(c, p, S0);
	if (which < 3) {
		int const d = place(c, p + 1, S0);
		if (which == 0) {
			two(c, CLZ | wide, d, a);
		} else if (which == 1) {
			two(c, RBIT | wide, d, a);
			two(c, CLZ | wide, d, d);
		} else {
			two(c, wide ? (uint32_t) FMOV_DX : FMOV_SW, V0, a);
			two(c, 0x0e205800, V0, V0);     // cnt
			two(c, 0x0e31b800, V0, V0);     // addv
			two(c, FMOV_WS, d, V0);
		}
		give(c, p + 1, d);
		return;
	}
	const struct Web* const by = webOf(c, p + 1);
	if (isNumber(by) && which >= 13) {
		// Shifts by a number: UBFM, SBFM and EXTR
		uint32_t const bits = wide ? 64 : 32, n = (uint32_t) by->number & (bits - 1), left = (bits - n) & (bits - 1);
		uint32_t const sf = wide ? 0x80400000 : 0, end = (bits - 1) << 10;
		int const d = place(c, p + 2, S0);
		uint32_t const from = (uint32_t) a << 5 | (uint32_t) d;
		if (which == 13) {
			a64(&c->e, 0x53000000 | sf | left << 16 | (bits - 1 - n) << 10 | from);
		} else if (which < 16) {
			a64(&c->e, (which == 14 ? 0x13000000 : 0x53000000) | sf | n << 16 | end | from);
		} else {
			a64(&c->e, 0x13800000 | sf | (uint32_t) a << 16 | (which == 16 ? left : n) << 10 | from);
		}
		give(c, p + 2, d);
		return;
	}
	if (isNumber(by) && (which == 3 || which == 4) && wide && by->number < 4096) {
		int const d = place(c, p + 2, S0);
		a64(&c->e, (which == 3 ? 0x91000000 : 0xd1000000) | (uint32_t) by->number << 10 | (uint32_t) a << 5 | (uint32_t) d);
		give(c, p + 2, d);
		return;
	}
	int b = take(c, p + 1, S2);
	int const d = place(c, p + 2, S0);
	uint32_t op = ops[which];
	if (which == 16) {
		three(c, SUB | wide, S1, XZR, b);
		b = S1;
		op = ROR;
	}
	three(c, op | wide, d, a, b);
	give(c, p + 2, d);
}

static void withNumber(struct JitCode* c, int which, uint32_t v, const struct Operand* p) {
	int const a = take(c, p, S0), d = place(c, p + 1, S0);
	if (which == 1) {
		which = 0;
		v = -v;
	}
	bool const logic = a64_logimm32(v) >= 0;
	if (which == 0 && v < 4096) {
		a64_add_w_imm(&c->e, d, a, v);
	} else if (which == 0 && -v < 4096) {
		a64_sub_w_imm(&c->e, d, a, -v);
	} else if (which == 2 && v && !(v & (v - 1))) {
		a64_lsl_w_imm(&c->e, d, a, __builtin_ctz(v));
	} else if (which == 7 && logic) {
		a64_and_w_imm(&c->e, d, a, v);
	} else if (which == 8 && logic) {
		a64_orr_w_imm(&c->e, d, a, v);
	} else if (which == 9 && logic) {
		a64_eor_w_imm(&c->e, d, a, v);
	} else if (which == 10) {
		a64_lsl_w_imm(&c->e, d, a, (int) (v & 31));
	} else if (which == 11) {
		a64_asr_w_imm(&c->e, d, a, (int) (v & 31));
	} else if (which == 12) {
		a64_lsr_w_imm(&c->e, d, a, (int) (v & 31));
	} else if (which == 13 || which == 14) {
		a64_ror_w_imm(&c->e, d, a, (int) ((which == 13 ? -v : v) & 31));
	} else {
		static const uint32_t ops[10] = { ADD, 0, MUL, 0, 0, 0, 0, AND, ORR, EOR };
		a64_mov_w_imm(&c->e, S2, v);
		three(c, ops[which], d, a, S2);
	}
	give(c, p + 1, d);
}

// The floating instructions from abs on, in one order for both widths
static void arithmetic(struct JitCode* c, int which, uint32_t wide, const struct Operand* p) {
	static const uint32_t ones[7] = { 0x1e20c000, 0x1e214000, 0x1e24c000, 0x1e254000, 0x1e25c000, 0x1e244000, 0x1e21c000 };
	static const uint32_t twos[6] = { FADD, FSUB, FMUL, FDIV, FMIN, FMAX };
	int const a = takeFloat(c, p, V0);
	if (which < 7) {
		int const d = placeFloat(c, p + 1, V0);
		two(c, ones[which] | wide, d, a);
		giveFloat(c, p + 1, d);
		return;
	}
	int const b = takeFloat(c, p + 1, V1), d = placeFloat(c, p + 2, V0);
	if (which < 13) {
		three(c, twos[which - 7] | wide, d, a, b);
	} else {
		// All of a but the sign, put into b
		two(c, wide ? (uint32_t) FMOV_XD : FMOV_WS, S0, a);
		two(c, wide ? (uint32_t) FMOV_XD : FMOV_WS, S1, b);
		a64(&c->e, (wide ? 0xb340f800u : 0x33007800u) | S0 << 5 | S1);      // the bits below the sign from S0
		two(c, wide ? (uint32_t) FMOV_DX : FMOV_SW, d, S1);
	}
	giveFloat(c, p + 2, d);
}

// To an integer, trapping when it doesn't fit
static void truncate(struct JitCode* c, bool wideFrom, bool wideTo, bool isUnsigned, const struct Operand* p) {
	uint32_t const from = wideFrom ? D : 0;
	int const a = takeFloat(c, p, V0), d = place(c, p + 1, S0);
	three(c, FCMP | from, 0, a, a);
	trapIf(c, A64_VS, WASM_BAD_CONVERSION);
	if (!wideTo) {
		// In 64 bits, where all that could fit does and the rest stays out: is it the same as its low 32?
		two(c, 0x9e380000 | from, S1, a);
		three(c, isUnsigned ? 0xeb204000 : 0xeb20c000, XZR, S1, S1);
		trapIf(c, A64_NE, WASM_OVERFLOW);
		a64_mov_w(&c->e, d, S1);
	} else {
		union WasmValue low, high;
		if (wideFrom) {
			low.d = isUnsigned ? -1.0 : -9223372036854777856.0;
			high.d = isUnsigned ? 18446744073709551616.0 : 9223372036854775808.0;
		} else {
			low.l = high.l = 0;
			low.f = isUnsigned ? -1.0f : -9223373136366403584.0f;
			high.f = isUnsigned ? 18446744073709551616.0f : 9223372036854775808.0f;
		}
		number(c, S1, low.l);
		two(c, (uint32_t) FMOV_DX, V1, S1);
		three(c, FCMP | from, 0, a, V1);
		trapIf(c, A64_LE, WASM_OVERFLOW);
		number(c, S1, high.l);
		two(c, (uint32_t) FMOV_DX, V1, S1);
		three(c, FCMP | from, 0, a, V1);
		trapIf(c, A64_GE, WASM_OVERFLOW);
		two(c, (isUnsigned ? 0x9e390000 : 0x9e380000) | from, d, a);
	}
	give(c, p + 1, d);
}

static void convert(struct JitCode* c, int op, const struct Operand* p) {
	int const which = op - 0xa7;
	if ((which >= 1 && which <= 4) || (which >= 7 && which <= 10)) {
		int const n = which <= 4 ? which - 1 : which - 7;
		truncate(c, n >= 2, which >= 7, n & 1, p);
		return;
	}
	if (op == 0xb6 || op == 0xbb) {
		int const a = takeFloat(c, p, V0), d = placeFloat(c, p + 1, V0);
		two(c, op == 0xb6 ? 0x1e624000 : 0x1e22c000, d, a);
		giveFloat(c, p + 1, d);
		return;
	}
	if (op >= 0xb2 && op <= 0xba) {
		static const uint32_t ops[9] = { 0x1e220000, 0x1e230000, 0x9e220000, 0x9e230000, 0, 0x1e620000, 0x1e630000, 0x9e620000, 0x9e630000 };
		int const a = take(c, p, S0), d = placeFloat(c, p + 1, V0);
		two(c, ops[op - 0xb2], d, a);
		giveFloat(c, p + 1, d);
		return;
	}
	if (op == 0xbe || op == 0xbf) {
		int const a = take(c, p, S0), d = placeFloat(c, p + 1, V0);
		two(c, op == 0xbe ? FMOV_SW : (uint32_t) FMOV_DX, d, a);
		giveFloat(c, p + 1, d);
		return;
	}
	if (op == 0xbc || op == 0xbd) {
		int const a = takeFloat(c, p, V0), d = place(c, p + 1, S0);
		two(c, op == 0xbc ? FMOV_WS : (uint32_t) FMOV_XD, d, a);
		give(c, p + 1, d);
		return;
	}
	int const a = take(c, p, S0), d = place(c, p + 1, S0);
	switch (op) {
	case 0xa7: case 0xad: a64_mov_w(&c->e, d, a); break;
	case 0xac: case 0xc4: a64_sxtw(&c->e, d, a); break;
	case 0xc0: a64_sxtb_w(&c->e, d, a); break;
	case 0xc1: a64_sxth_w(&c->e, d, a); break;
	case 0xc2: two(c, 0x93401c00, d, a); break;
	default: two(c, 0x93403c00, d, a); break;
	}
	give(c, p + 1, d);
}

static void saturate(struct JitCode* c, int which, const struct Operand* p) {
	int const a = takeFloat(c, p, V0), d = place(c, p + 1, S0);
	two(c, 0x1e380000 | (which >= 4 ? (uint32_t) X : 0) | (which & 2 ? D : 0) | (which & 1 ? 0x10000 : 0), d, a);
	give(c, p + 1, d);
}

// --- Moves and calls

static void move(struct JitCode* c, const struct Operand* p) {
	const struct Web* const from = webOf(c, p), * const to = webOf(c, p + 1);
	if ((from->reg >= 0 && from->floating) || (from->reg < 0 && !from->constant && to->reg >= 0 && to->floating)) {
		giveFloat(c, p + 1, takeFloat(c, p, placeFloat(c, p + 1, V0)));
	} else {
		give(c, p + 1, take(c, p, place(c, p + 1, S0)));
	}
}

static void choose(struct JitCode* c, const struct Operand* p, int condition) {
	const struct Web* const to = webOf(c, p + 3);
	if (to->reg >= 0 && to->floating) {
		int const a = takeFloat(c, p, V0), b = takeFloat(c, p + 1, V1), d = floating[to->reg];
		three(c, 0x1e600c00 | (uint32_t) condition << 12, d, a, b);
		return;
	}
	int const a = takeOrZero(c, p, S0), b = takeOrZero(c, p + 1, S1), d = place(c, p + 3, S0);
	a64_csel_x(&c->e, d, a, b, condition);
	give(c, p + 3, d);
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
		uint32_t const reg = (uint32_t) registerOf(web);
		if ((web->constant || web->isPointer) && !back) {
			continue;
		}
		if (web->isPointer) {
			// (The one it belongs to comes before it, so it is back)
			point(c, (uint32_t) web->number);
			continue;
		}
		if (web->constant && web->floating) {
			floatNumber(c, (int) reg, web->number);
		} else if (web->constant) {
			number(c, (int) reg, web->number);
		} else if (web->floating) {
			a64(&c->e, (uint32_t) (back ? LDR_D : STR_D) | web->place << 10 | FRAME << 5 | reg);
		} else if (back) {
			a64_ldr_x(&c->e, (int) reg, FRAME, web->place * 8);
		} else {
			a64_str_x(&c->e, (int) reg, FRAME, web->place * 8);
		}
	}
}

static void callC(struct JitCode* c, uint64_t function) {
	a64_mov_x_imm(&c->e, S0, function);
	a64_blr(&c->e, S0);
}

static void call(struct JitCode* c, const union Word* pc, const struct Inst* in) {
	const struct Operand* const p = &c->j->operands[in->operands];
	for (uint32_t i = 0; i < in->operandCount; i++) {
		if (!p[i].made && p[i].kind == KIND_HOME) {
			toFrame(c, &p[i]);
		}
	}
	aside(c, in, false);
	if (pc->op == OP_CALL_INDIRECT) {
		uint32_t const table = pc->b * (uint32_t) sizeof(struct Table);
		int const i = take(c, p, S0);
		a64_ldr_x(&c->e, S1, WASM, FIELD(tables));
		a64_ldr_w(&c->e, S2, S1, table + (uint32_t) offsetof(struct Table, size));
		a64_cmp_w(&c->e, i, S2);
		trapIf(c, A64_HS, WASM_UNDEFINED_ELEMENT);
		a64_ldr_x(&c->e, S1, S1, table + (uint32_t) offsetof(struct Table, elements));
		three(c, 0xb8605800, S0, S1, i);
		remember(c, &c->traps, a64_cbz_w(&c->e, S0), WASM_NULL_ELEMENT);
		a64_ldr_x(&c->e, S1, WASM, FIELD(functions));
		a64_mov_w_imm(&c->e, S2, sizeof(struct Function));
		a64(&c->e, 0x9ba00000 | S2 << 16 | S1 << 10 | S0 << 5 | S1);        // S1 += S0 * S2
		takeFrom(c, S1, S1, sizeof(struct Function));
		a64_ldr_w(&c->e, S0, S1, offsetof(struct Function, type));
		compareWith(c, S0, (uint32_t) pc[1].lo);
		trapIf(c, A64_NE, WASM_WRONG_TYPE);
	}
	takeFuel(c);
	uint32_t const deeper = c->j->copy ? pc[1].hi * SAVE_STEP : 0;
	addTo(c, FRAME, FRAME, pc->d * 8u);
	if (deeper) {
		addTo(c, SAVES, SAVES, deeper);
	}
	if (pc->op == OP_CALL_INDIRECT) {
		a64_ldr_x(&c->e, S1, S1, offsetof(struct Function, native));
		a64_blr(&c->e, S1);
	} else {
		remember(c, &c->calls, a64_bl(&c->e), (uint32_t) pc[1].lo);
	}
	takeFrom(c, FRAME, FRAME, pc->d * 8u);
	takeFrom(c, SAVES, SAVES, deeper);
	aside(c, in, true);
	for (uint32_t i = 0; i < in->operandCount; i++) {
		if (p[i].made) {
			fromFrame(c, &p[i]);
		}
	}
}

// One of the instructions that are done in C
static void bulk(struct JitCode* c, const union Word* pc, const struct Inst* in) {
	const struct Operand* const p = &c->j->operands[in->operands];
	for (uint32_t i = 0; i < in->operandCount; i++) {
		if (!p[i].made) {
			toFrame(c, &p[i]);
		}
	}
	aside(c, in, false);
	a64_str_x(&c->e, FUEL, WASM, FIELD(fuel));
	a64_mov_x(&c->e, 0, WASM);
	a64_mov_x(&c->e, 1, FRAME);
	a64_mov_x_imm(&c->e, 2, (uint64_t) (uintptr_t) (c->j->copy ? c->j->f->code + c->j->copy->origin[in->at] : pc));
	callC(c, (uint64_t) (uintptr_t) wasmBulk);
	a64_ldr_x(&c->e, FUEL, WASM, FIELD(fuel));
	a64_ldr_x(&c->e, MEMORY, WASM, FIELD(memory));
	remember(c, &c->traps, a64_cbnz_w(&c->e, 0), TRAP_GIVEN);
	aside(c, in, true);
	for (uint32_t i = 0; i < in->operandCount; i++) {
		if (p[i].made) {
			fromFrame(c, &p[i]);
		}
	}
}

static void table(struct JitCode* c, const union Word* pc, uint32_t at, const struct Operand* p) {
	uint32_t const ways = (uint32_t) pc[1].lo;
	int const i = take(c, p, S0);
	number(c, S2, ways);
	a64_cmp_w(&c->e, i, S2);
	a64_csel_w(&c->e, S0, i, S2, A64_LO);
	uint32_t* const here = a64_adr(&c->e, S1);
	three(c, 0x8b204800, S1, S1, S0);       // S1 + S0 * 4
	a64_br(&c->e, S1);
	a64_patch(here, c->e.p);
	uint32_t* const first = c->e.p;
	for (uint32_t k = 0; k <= ways; k++) {
		int32_t const offset = pc[2 + k].lo;
		uint32_t* const site = a64_b(&c->e);
		if (offset > 0) {
			remember(c, &c->branches, site, c->j->blockAt[at + (uint32_t) offset]);
		}
	}
	// Those that go back take fuel on the way
	for (uint32_t k = 0; k <= ways && !c->e.full; k++) {
		if (pc[2 + k].lo <= 0) {
			a64_patch(first + k, c->e.p);
			branch(c, A64_AL, at, pc[2 + k].lo);
		}
	}
}

// --- Functions

static bool usesKept(const struct Jit* j, bool isFloating, int reg) {
	for (uint32_t i = 0; i < j->webCount; i++) {
		if (j->webs[i].reg == reg && j->webs[i].floating == isFloating) {
			return true;
		}
	}
	return false;
}

struct Kept { bool general[6], floating[8]; };

static void keep(struct JitCode* c, const struct Kept* kept, bool back) {
	for (int i = 0; i < 6; i++) {
		if (kept->general[i]) {
			uint32_t const at = 8 + 8 * (uint32_t) i;
			if (back) {
				a64_ldr_x(&c->e, 19 + i, SAVES, at);
			} else {
				a64_str_x(&c->e, 19 + i, SAVES, at);
			}
		}
	}
	for (int i = 0; i < 8; i++) {
		if (kept->floating[i]) {
			a64(&c->e, (uint32_t) (back ? LDR_D : STR_D) | (7 + (uint32_t) i) << 10 | SAVES << 5 | (8 + (uint32_t) i));
		}
	}
}

static void leave(struct JitCode* c, const struct Kept* kept) {
	if (c->j->calls) {
		a64_sub_x_imm(&c->e, SAVES, SAVES, SAVE_STEP);
		a64_ldr_x(&c->e, LR, SAVES, 0);
	}
	keep(c, kept, true);
	a64_ret(&c->e);
}

static void noRoom(struct JitCode* c, int condition) {
	if (c->j->copy) {
		a64_patch(a64_bcond(&c->e, condition), c->plain);
	} else {
		trapIf(c, condition, WASM_STACK_FULL);
	}
}

static void begin(struct JitCode* c, struct Kept* kept) {
	const struct Jit* const j = c->j;
	for (int i = 0; i < 6; i++) {
		kept->general[i] = usesKept(j, false, jitGeneral.kept + i);
	}
	for (int i = 0; i < 8; i++) {
		kept->floating[i] = usesKept(j, true, jitFloating.kept + i);
	}
	int from = SAVES;
	if (j->copy) {
		addTo(c, S1, SAVES, j->copy->levels * SAVE_STEP);
		from = S1;
	}
	a64_ldr_x(&c->e, S0, WASM, FIELD(savesEnd));
	a64_cmp_x(&c->e, from, S0);
	noRoom(c, A64_HS);
	addTo(c, S0, FRAME, j->ownFrame * 8);
	a64_ldr_x(&c->e, S1, WASM, FIELD(stackEnd));
	a64_cmp_x(&c->e, S0, S1);
	noRoom(c, A64_HI);
	keep(c, kept, false);
	if (j->calls) {
		a64_str_x(&c->e, LR, SAVES, 0);
		a64_add_x_imm(&c->e, SAVES, SAVES, SAVE_STEP);
	}
	// Parameters are in the frame; the other locals start as 0
	for (uint32_t i = 0; i < j->frame; i++) {
		if (j->entry[i] == NO_WEB) {
			continue;
		}
		struct Operand const p = { .place = i, .web = j->entry[i], .kind = KIND_HOME, .made = true };
		if (i < j->f->params || i >= j->f->locals) {
			fromFrame(c, &p);
		} else {
			give(c, &p, XZR);
		}
		point(c, p.web);
	}
}

// Where a global's value is; S1 may be lost
struct AtGlobal { int base; uint32_t at; };
static struct AtGlobal global(struct JitCode* c, uint32_t i) {
	if (c->w->globalCount <= WASM_NEAR) {
		return (struct AtGlobal) { WASM, FIELD(nearGlobals) + i * 8 };
	}
	a64_ldr_x(&c->e, S1, WASM, FIELD(globalValues));
	return (struct AtGlobal) { S1, i * 8 };
}

// Whether a compare's result is only wanted by instructions that can take it from the flags, before the
// flags change
static bool staysInFlags(const struct Jit* j, const struct Inst* in, uint32_t web) {
	uint32_t left = j->webs[web].uses;
	const struct Inst* const end = j->insts + j->blocks[in->block].end;
	for (const struct Inst* next = in + 1; left && next < end; next++) {
		const struct Operand* const q = &j->operands[next->operands];
		int const op = next->pc->op;
		bool const takesIt = op == OP_BR_IF || op == OP_BR_IFNOT || op == OP_SELECT;
		if (takesIt) {
			if (q[op == OP_SELECT ? 2 : 0].web != web || (op == OP_SELECT && (q[0].web == web || q[1].web == web))) {
				return false;
			}
			left--;
			continue;
		}
		int const which = op >= 0x67 && op <= 0x78 ? op - 0x67 : op >= 0x79 && op <= 0x8a ? op - 0x79 : -1;
		bool const keeps = op == OP_NOTHING || op == OP_MOVE || op == OP_CONST || op == OP_GLOBAL_GET || op == OP_GLOBAL_SET32 || op == OP_GLOBAL_SET64 ||
			(which >= 0 && (which < 6 || which > 9)) || (op >= 0x8b && op <= 0xa6) || (op >= OP_I32_IMM && op < OP_I32_CMP_IMM);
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
	const struct Jit* const j = c->j;
	const union Word* const pc = in->pc;
	const struct Operand* const p = &j->operands[in->operands];
	int const op = pc->op;
	int const nearer = op >= 0x28 + OP_FAR && op <= 0x3e + OP_FAR ? op - OP_FAR : op;
	if (nearer <= 0x35) {
		load(c, pc, p);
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
		int const d = place(c, result, S0);
		a64_cset_w(&c->e, d, condition);
		give(c, result, d);
	} else if (op <= 0x78) {
		integer(c, op - 0x67, 0, p);
	} else if (op <= 0x8a) {
		integer(c, op - 0x79, (uint32_t) X, p);
	} else if (op <= 0x98) {
		arithmetic(c, op - 0x8b, 0, p);
	} else if (op <= 0xa6) {
		arithmetic(c, op - 0x99, D, p);
	} else if (op <= 0xc4) {
		convert(c, op, p);
	} else if (op >= OP_SATURATE && op < OP_SATURATE + 8) {
		saturate(c, op - OP_SATURATE, p);
	} else if (op >= OP_BR_CMP) {
		bool const byNumber = op >= OP_BR_CMP_IMM;
		int const which = op - (byNumber ? OP_BR_CMP_IMM : OP_BR_CMP), a = take(c, p, S0);
		if (byNumber && !pc->b && which < 2) {
			branchOnZero(c, which == 0, a, in->at, pc[1].lo);
			return;
		}
		if (byNumber) {
			compareWith(c, a, (uint32_t) (int16_t) pc->b);
		} else {
			a64_cmp_w(&c->e, a, take(c, p + 1, S1));
		}
		branch(c, integers[which], in->at, pc[1].lo);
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
			bool const zero = !pc[1].whole;
			int const d = zero && web->reg < 0 ? XZR : place(c, p, S0);
			if (d != XZR) {
				number(c, d, pc[1].whole);
			}
			give(c, p, d);
			break;
		}
		case OP_BR:
			branch(c, A64_AL, in->at, pc[1].lo);
			break;
		case OP_BR_IF: case OP_BR_IFNOT:
			if (p->web == c->flagsWeb) {
				branch(c, op == OP_BR_IF ? c->flagsCondition : c->flagsCondition ^ 1, in->at, pc[1].lo);
				break;
			}
			branchOnZero(c, op == OP_BR_IFNOT, take(c, p, S0), in->at, pc[1].lo);
			break;
		case OP_BR_TABLE:
			table(c, pc, in->at, p);
			break;
		case OP_RETURN_1: {
			const struct Web* const web = webOf(c, p);
			if (web->reg >= 0 && web->floating) {
				a64(&c->e, (uint32_t) STR_D | FRAME << 5 | floating[web->reg]);
			} else {
				a64_str_x(&c->e, take(c, p, S0), FRAME, 0);
			}
			leave(c, kept);
			break;
		}
		case OP_RETURN_N:
			for (uint32_t i = 0; i < in->operandCount; i++) {
				toFrame(c, &p[i]);
			}
			for (uint32_t i = 0; pc->a && i < in->operandCount; i++) {
				a64_ldr_x(&c->e, S0, FRAME, p[i].place * 8);
				a64_str_x(&c->e, S0, FRAME, i * 8);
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
			if (p[2].web == c->flagsWeb) {
				choose(c, p, c->flagsCondition);
				break;
			}
			a64_cmp_w_imm(&c->e, take(c, p + 2, S0), 0);
			choose(c, p, A64_NE);
			break;
		case OP_GLOBAL_GET: {
			const struct Web* const web = webOf(c, p);
			struct AtGlobal const g = global(c, pc->a);
			if (web->reg >= 0 && web->floating) {
				a64(&c->e, (uint32_t) LDR_D | g.at / 8 << 10 | (uint32_t) g.base << 5 | floating[web->reg]);
			} else {
				int const d = place(c, p, S0);
				a64_ldr_x(&c->e, d, g.base, g.at);
				give(c, p, d);
			}
			break;
		}
		case OP_GLOBAL_SET32: case OP_GLOBAL_SET64: {
			int a = takeOrZero(c, p, S0);
			if (a != XZR && op == OP_GLOBAL_SET32 && !(webOf(c, p)->clean && webOf(c, p)->reg >= 0 && !webOf(c, p)->floating)) {
				a64_mov_w(&c->e, S0, a);
				a = S0;
			}
			struct AtGlobal const g = global(c, pc->d);
			a64_str_x(&c->e, a, g.base, g.at);
			break;
		}
		case OP_REF_NULL: {
			a64(&c->e, 0xf100001f | (uint32_t) take(c, p, S0) << 5);
			int const d = place(c, p + 1, S0);
			a64_cset_w(&c->e, d, A64_EQ);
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
			trap(c, WASM_UNREACHABLE);
			break;
		case OP_MEMORY_SIZE: {
			int const d = place(c, p, S0);
			a64_ldr_w(&c->e, d, WASM, FIELD(pages));
			give(c, p, d);
			break;
		}
		default:
			bulk(c, pc, in);
		}
	}
}

static bool spoilsAll(int op) { return op == OP_CALL || op == OP_CALL_INDIRECT || (op >= OP_MEMORY_GROW && op <= OP_ELEM_DROP); }

bool backendFunction(struct JitCode* c, const struct Jit* j) {
	struct Kept kept;
	const uint32_t* const start = c->e.p;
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
		c->blocks[b] = c->e.p;
		c->block = b;
		c->s1Web = NO_WEB;
		for (uint32_t i = j->blocks[b].first; i < j->blocks[b].end; i++) {
			const struct Inst* const in = &j->insts[i];
			const uint32_t* const from = c->e.p;
			instruction(c, in, &kept);
			for (const uint32_t* at = c->s1Made > from ? c->s1Made : from; c->s1Web != NO_WEB && at < c->e.p; at++) {
				// (Anything that could have S1 as its result, or calls)
				c->s1Web = (*at & 31) == S1 || spoilsAll(in->pc->op) ? NO_WEB : c->s1Web;
			}
			for (uint32_t o = 0; o < in->operandCount; o++) {
				if (j->operands[in->operands + o].made) {
					c->checked[j->operands[in->operands + o].web] = 0;
					c->s1Web = c->s1Web == j->operands[in->operands + o].web ? NO_WEB : c->s1Web;
					point(c, j->operands[in->operands + o].web);
				}
			}
		}
	}
	if (good) {
		lateChecks(c);
	}
	for (uint32_t why = 1; good && why <= TRAP_GIVEN; why++) {
		const uint32_t* stub = NULL;
		for (size_t i = 0; i < c->traps.count; i++) {
			if (c->traps.list[i].to != why) {
				continue;
			}
			if (!stub) {
				stub = c->e.p;
				if (why != TRAP_GIVEN) {
					a64_movz_w(&c->e, 0, why, 0);
				}
				a64_patch(a64_b(&c->e), c->leave);
			}
			a64_patch(c->traps.list[i].at, stub);
		}
	}
	good = good && !c->failed && !c->e.full && (size_t) (c->e.p - (j->copy ? c->plain : start)) * 4 < MOST_CODE;
	for (size_t i = 0; good && i < c->branches.count; i++) {
		a64_patch(c->branches.list[i].at, c->blocks[c->branches.list[i].to]);
	}
	free(c->blocks);
	free(c->checked);
	free(c->checkedIn);
	if (!good && j->copy) {
		// As if it had never been tried
		c->e.p = c->start + (start - c->start);
		c->e.full = false;
		c->failed = false;
		c->calls.count = calls;
		c->w->functions[j->f - c->w->functions].native = c->plain;
	}
	return good;
}

// --- The module

struct JitCode* backendBegin(struct Wasm* w) {
	struct JitCode* const c = calloc(1, sizeof(*c));
	if (!c || w->globalCount > 4000 || w->tableCount > 100) {
		free(c);
		return NULL;
	}
	c->w = w;
	c->size = ((w->codeSize + jitCopyRoom(w)) * 64 + (size_t) w->functionCount * 512 + 0x10000 + 0xffff) & ~(size_t) 0xffff;
	void* const code = c->size < 1 << 27 ? mmap(NULL, c->size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0) : MAP_FAILED;
	// (Only what is used of this is ever there)
	size_t const saves = (WASM_CALLS + 2) * SAVE_STEP;
	void* const room = mmap(NULL, saves, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	c->start = code == MAP_FAILED ? NULL : code;
	w->saves = room == MAP_FAILED ? NULL : room;
	if (!c->start || !w->saves) {
		backendFree(c);
		return NULL;
	}
	w->savesEnd = w->saves + (WASM_CALLS + 1) * SAVE_STEP;
	w->stackEnd = w->stack + WASM_STACK;
	struct A64* const e = &c->e;
	e->p = c->start;
	e->end = c->start + c->size / 4;

	// The way in, with struct Wasm and the function; and out, with the trap
	a64_stp_x_pre(e, 29, 30, SP, -176);
	for (int i = 0; i < 5; i++) {
		a64_stp_x(e, 19 + i * 2, 20 + i * 2, SP, 16 + i * 16);
	}
	for (uint32_t i = 0; i < 8; i++) {
		a64(e, (uint32_t) STR_D | (12 + i) << 10 | SP << 5 | (8 + i));
	}
	a64(e, 0xd53b4400 | S0);            // FPCR
	a64_str_x(e, S0, SP, 160);
	a64(e, 0xb2670000 | S0 << 5 | S0);  // its bit 25
	a64(e, 0xd51b4400 | S0);
	a64_mov_x(e, WASM, 0);
	a64_ldr_x(e, MEMORY, WASM, FIELD(memory));
	a64_ldr_x(e, FRAME, WASM, FIELD(stack));
	a64_ldr_x(e, FUEL, WASM, FIELD(fuel));
	a64_ldr_x(e, SAVES, WASM, FIELD(saves));
	a64_blr(e, 1);
	a64_movz_w(e, 0, WASM_OK, 0);
	c->leave = e->p;
	a64_str_x(e, FUEL, WASM, FIELD(fuel));
	a64_ldr_x(e, S0, SP, 160);
	a64(e, 0xd51b4400 | S0);
	for (uint32_t i = 0; i < 8; i++) {
		a64(e, (uint32_t) LDR_D | (12 + i) << 10 | SP << 5 | (8 + i));
	}
	for (int i = 0; i < 5; i++) {
		a64_ldp_x(e, 19 + i * 2, 20 + i * 2, SP, 16 + i * 16);
	}
	a64_ldp_x_post(e, 29, 30, SP, 176);
	a64_ret(e);

	// The host's functions, to be called as compiled ones are
	for (uint32_t i = 0; i < w->importedFunctions; i++) {
		w->functions[i].native = e->p;
		a64_str_x(e, LR, SAVES, 0);
		a64_str_x(e, FUEL, WASM, FIELD(fuel));
		a64_mov_x(e, 0, WASM);
		a64_mov_x(e, 1, FRAME);
		callC(c, (uint64_t) (uintptr_t) w->functions[i].host->call);
		a64_ldr_x(e, LR, SAVES, 0);
		a64_ldr_x(e, FUEL, WASM, FIELD(fuel));
		a64_ldr_x(e, MEMORY, WASM, FIELD(memory));
		uint32_t* const good = a64_cbz_w(e, 0);
		a64_patch(a64_b(e), c->leave);
		a64_patch(good, e->p);
		a64_ret(e);
	}
	if (e->full) {
		backendFree(c);
		return NULL;
	}
	return c;
}

bool backendEnd(struct JitCode* c) {
	for (size_t i = 0; i < c->calls.count; i++) {
		a64_patch(c->calls.list[i].at, c->w->functions[c->calls.list[i].to].native);
	}
	free(c->calls.list);
	free(c->branches.list);
	free(c->traps.list);
	free(c->lates);
	c->calls.list = c->branches.list = c->traps.list = NULL;
	c->lates = NULL;
	if (mprotect(c->start, c->size, PROT_READ | PROT_EXEC)) {
		return false;
	}
	__builtin___clear_cache((char*) c->start, (char*) c->e.p);
	return true;
}

void backendFree(struct JitCode* c) {
	if (!c) {
		return;
	}
	if (c->start) {
		munmap(c->start, c->size);
	}
	if (c->w->saves) {
		munmap(c->w->saves, (WASM_CALLS + 2) * SAVE_STEP);
		c->w->saves = NULL;
	}
	free(c->calls.list);
	free(c->branches.list);
	free(c->traps.list);
	free(c->lates);
	free(c);
}

enum WasmTrap backendRun(struct JitCode* c, const struct Function* f) {
	uint32_t (*enter)(struct Wasm*, const void*);
	void* const start = c->start;
	memcpy(&enter, &start, sizeof(enter));
	return (enum WasmTrap) enter(c->w, f->native);
}
