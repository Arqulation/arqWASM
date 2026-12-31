/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 * Licensed under the GNU General Public License, version 2 or (at your option) any later version: see LICENSE. */

// Makes a function's instructions fewer before they are compiled, for games whose own compiler didn't.
//
// Every value gets a number, and each place in the frame and each global has the number of what is in it.
// What was worked out already, or was just put into memory, is then taken from where it still is; and an
// address that is another one plus a number becomes that other one, with the number in the load itself.
//
// The blocks are gone through in the order of the code. What is known at the end of the last block that every
// way to a block goes through is still so in it, but for what was written since; and at the start of a loop,
// but for what the loop writes too.
//
// What only the rest of its block takes gets a place of its own, past the frame's, so that it is still there when
// the next thing is put where it was.
//
// The memory gets everything it would have got, in the same order, and what would trap still does: a load is
// only left out when the same bytes were read or written before.

#include "jit-internal.h"

#include <stdlib.h>
#include <string.h>

enum { IN_MEMORY = 48 };            // values known to be in memory at one time

struct Value {
	uint64_t number;            // of a constant, or the instruction's own number
	uint32_t a, b;              // the values it was made from
	uint16_t op;                // by which instruction, or 0
	bool constant;
	uint32_t next;              // with the same hash
	uint32_t holder;            // a place that has it, if it still does
	uint32_t root, plus;        // it is the value root and plus, in 32 bits (root 0: plus alone)
	uint32_t from, by;          // it was made by adding by to from (or 0)
	uint32_t low, high;         // of 64 bits put together from two halves
	uint32_t reach, reachIn;    // how far past it, as an address, memory is there; and the block that found it
};

struct Known {
	uint32_t root, at, size, value, time;
	uint16_t op;                // the load that gave it, when it isn't all of its bytes as they are
};

struct Write { uint32_t from, to, time; };

struct Better {
	struct Jit* j;
	struct Value* values;
	uint32_t count, room;
	uint32_t* table, tableMask;
	uint32_t frame;             // the function's own places; then come the new ones,
	uint32_t next, most;        // which each block has afresh: the next and the end
	uint32_t globals, places;   // then one for each global, and the end
	uint32_t* real;             // where what should be in each really is
	const bool* passing;        // by operand: only the rest of its block takes it, by an instruction that can take it from elsewhere
	uint32_t* in, * time;       // what is in each, or 0 for not known; and since which instruction
	struct Write* writes;
	uint32_t writeCount, writeRoom;
	struct Known known[IN_MEMORY];
	uint32_t knownCount;
	uint32_t memoryTime;        // when it was last written
	uint32_t block, now;
	uint32_t effort;
	bool failed;
};

#define NO_PLACE 0xffffffffu

static uint32_t newValue(struct Better* s, struct Value v) {
	if (s->count == s->room) {
		uint32_t const room = s->room * 2;
		void* const more = realloc(s->values, room * sizeof(*s->values));
		if (!more) {
			s->failed = true;
			return 0;
		}
		s->values = more;
		s->room = room;
	}
	v.root = v.root || v.constant ? v.root : s->count;
	s->values[s->count] = v;
	return s->count++;
}

static uint32_t opaque(struct Better* s) { return newValue(s, (struct Value) { .holder = NO_PLACE }); }

// The value an instruction makes from others: the same number each time
static uint32_t valueOf(struct Better* s, int op, uint32_t a, uint32_t b, uint64_t number, bool* isNew) {
	uint64_t h = ((uint64_t) op << 40 ^ (uint64_t) a << 20 ^ b ^ number * 0x9e3779b97f4a7c15ull) * 0xff51afd7ed558ccdull;
	uint32_t* const slot = &s->table[h >> 32 & s->tableMask];
	for (uint32_t i = *slot; i; i = s->values[i].next) {
		const struct Value* const v = &s->values[i];
		if (v->op == op && v->a == a && v->b == b && v->number == number) {
			*isNew = false;
			return i;
		}
	}
	*isNew = true;
	struct Value v = { .op = (uint16_t) op, .a = a, .b = b, .number = number, .next = *slot, .holder = NO_PLACE };
	if (op == OP_CONST) {
		v.constant = true;
		v.plus = (uint32_t) number;
	}
	uint32_t const n = newValue(s, v);
	if (n) {
		*slot = n;
	}
	return n;
}

static uint32_t constant(struct Better* s, uint64_t number) {
	bool isNew;
	return valueOf(s, OP_CONST, 0, 0, number, &isNew);
}

static void wrote(struct Better* s, uint32_t from, uint32_t to) {
	if (s->writeCount == s->writeRoom) {
		uint32_t const room = s->writeRoom * 2 + 256;
		void* const more = realloc(s->writes, room * sizeof(*s->writes));
		if (!more) {
			s->failed = true;
			return;
		}
		s->writes = more;
		s->writeRoom = room;
	}
	s->writes[s->writeCount++] = (struct Write) { from, to, s->now };
}

// A place that a value really is in
static uint32_t holder(const struct Better* s, uint32_t value) {
	uint32_t const h = s->values[value].holder;
	return h != NO_PLACE && s->in[h] == value && s->real[h] == h ? h : NO_PLACE;
}

static uint32_t inPlace(struct Better* s, uint32_t place) {
	if (!s->in[place]) {
		s->in[place] = opaque(s);
	}
	uint32_t const v = s->in[place];
	if (place < s->globals && holder(s, v) == NO_PLACE) {
		uint32_t const real = s->real[place];
		s->values[v].holder = s->in[real] == v ? real : NO_PLACE;
	}
	return v;
}

static void putIn(struct Better* s, uint32_t place, uint32_t value) {
	s->in[place] = value;
	s->real[place] = place;
	s->time[place] = s->now;
	wrote(s, place, place + 1);
}

static void forget(struct Better* s, uint32_t from, uint32_t to) {
	for (uint32_t i = from; i < to; i++) {
		s->in[i] = 0;
		s->real[i] = i;
		s->time[i] = s->now;
	}
	s->effort += to - from;
}

// What an instruction writes besides memory, as a range of places; false if it's nothing. A call writes
// everything from its arguments on, and one of the module's own the globals.
static bool range(const struct Better* s, const struct Inst* in, uint32_t* from, uint32_t* to) {
	const union Word* const pc = in->pc;
	const struct Jit* const j = s->j;
	if (pc->op == OP_CALL || pc->op == OP_CALL_INDIRECT) {
		*from = pc->d;
		*to = pc->op == OP_CALL && j->w->functions[pc[1].lo].host ? s->globals : s->places;
		return true;
	}
	if (pc->op == OP_GLOBAL_SET32 || pc->op == OP_GLOBAL_SET64) {
		*from = s->globals + pc->d;
		*to = *from + 1;
		return true;
	}
	if (in->operandCount && j->operands[in->operands + in->operandCount - 1].made) {
		*from = j->operands[in->operands + in->operandCount - 1].place;     // (no other makes more than one)
		*to = *from + 1;
		return true;
	}
	return false;
}

static int plainOp(int op) { return op >= 0x28 + OP_FAR && op <= 0x3e + OP_FAR ? op - OP_FAR : op; }
static bool isStore(int op) { return op >= 0x36 && op <= 0x3e; }
static bool inBulk(int op) { return op >= OP_MEMORY_GROW && op <= OP_ELEM_DROP; }
static bool writesMemory(int op) { return isStore(plainOp(op)) || op == OP_CALL || op == OP_CALL_INDIRECT || inBulk(op); }

// Whether every way to block b goes through a
static bool goesThrough(const struct Jit* j, uint32_t a, uint32_t b) {
	for (int i = 0; i < 100 && b > a; i++) {
		b = j->blocks[b].before;
	}
	return a == b;
}

static void startBlock(struct Better* s, uint32_t b) {
	struct Jit* const j = s->j;
	const struct JitBlock* const block = &j->blocks[b];
	s->block = b;
	s->now = block->first;
	for (uint32_t i = s->frame; i < s->next; i++) {
		s->in[i] = 0;
	}
	s->next = s->frame;
	if (!b && !block->loopEnd) {
		return;
	}
	uint32_t const since = b ? j->blocks[block->before].end : 0;
	bool memory = s->memoryTime >= since && s->memoryTime != NO_PLACE;
	uint32_t const most = j->instCount * 20 + 100000;
	if (s->effort > most) {
		forget(s, 0, s->places);        // (too much to look at: start again from nothing)
		memory = true;
	} else {
		for (uint32_t i = s->writeCount; i && s->writes[i - 1].time >= since; i--) {
			forget(s, s->writes[i - 1].from, s->writes[i - 1].to);
		}
		uint32_t const end = block->loopEnd ? j->blocks[block->loopEnd - 1].end : 0;
		for (uint32_t i = block->first; i < end; i++) {
			uint32_t from, to;
			if (range(s, &j->insts[i], &from, &to)) {
				forget(s, from, to);
			}
			memory |= writesMemory(j->insts[i].pc->op);
			s->effort++;
		}
	}
	uint32_t kept = 0;
	for (uint32_t i = 0; !memory && i < s->knownCount; i++) {
		if (s->known[i].time < since) {
			s->known[kept++] = s->known[i];
		}
	}
	s->knownCount = kept;
}

// --- Changing an instruction

static union Word* change(struct Inst* in) {
	if (in->pc != in->own) {
		in->own[0] = in->pc[0];
		if (jitWords(in->pc) == 2) {
			in->own[1] = in->pc[1];
		}
		in->pc = in->own;
	}
	return in->own;
}

// Takes a value from the place that has had it longest
static uint32_t renamed(struct Better* s, uint32_t place) {
	uint32_t const h = holder(s, inPlace(s, place));
	return h == NO_PLACE ? place : h;
}

static void rename2(struct Better* s, struct Inst* in, bool a, bool b) {
	uint32_t const nowA = a ? renamed(s, in->pc->a) : in->pc->a, nowB = b ? renamed(s, in->pc->b) : in->pc->b;
	if (nowA != in->pc->a || nowB != in->pc->b) {
		union Word* const pc = change(in);
		pc->a = (uint16_t) nowA;
		pc->b = (uint16_t) nowB;
	}
}

// Where a result goes: to the place it is given, or to a new one if that will do
static uint32_t resultPlace(struct Better* s, const struct Inst* in, uint32_t d) {
	return s->passing[in->operands + in->operandCount - 1] && s->next < s->most ? s->next++ : d;
}

// The value is in a place now, that stands for d if it is another
static void made(struct Better* s, uint32_t d, uint32_t place, uint32_t value) {
	putIn(s, place, value);
	if (place != d) {
		putIn(s, d, value);
		s->real[d] = place;
	}
}

static void goesTo(struct Inst* in, uint32_t place) {
	if (in->pc->d != place) {
		change(in)->d = (uint16_t) place;
	}
}

// The result is this value, which something may have. If so it is moved from there
static bool taken(struct Better* s, struct Inst* in, uint32_t d, uint32_t value) {
	const struct Value* const v = &s->values[value];
	uint32_t const h = holder(s, value);
	if (!v->constant && h == NO_PLACE) {
		return false;
	}
	uint32_t const place = h == d ? d : resultPlace(s, in, d);
	if (v->constant) {
		in->own[0] = (union Word) { .op = OP_CONST, .d = (uint16_t) place };
		in->own[1].whole = v->number;
	} else {
		in->own[0] = (union Word) { .op = h == d ? OP_NOTHING : OP_MOVE, .d = (uint16_t) place, .a = (uint16_t) h };
	}
	in->pc = in->own;
	made(s, d, place, value);
	return true;
}

// --- Memory

static uint32_t reachOf(const struct Better* s, uint32_t value) {
	const struct Value* const v = &s->values[value];
	return v->reach && goesThrough(s->j, v->reachIn, s->block) ? v->reach : 0;
}

struct Where {
	uint32_t root, at;          // which bytes, for telling them from others
	uint32_t base, offset;      // the value the instruction starts from now, and what it adds
	bool safe;                  // it can't be past the end if any access to the same bytes wasn't
};

// Where an instruction loads or stores. It is changed to start from the first of the values its address was
// made from by adding, if that is known to be inside the memory: then the sum can't have gone round.
static struct Where where(struct Better* s, struct Inst* in, uint32_t size) {
	bool const distant = in->pc->op >= 0x28 + OP_FAR;
	int const op = plainOp(in->pc->op);
	uint32_t offset = distant ? (uint32_t) in->pc[1].lo : isStore(op) ? in->pc->d : in->pc->b;
	uint32_t base = inPlace(s, in->pc->a), place = renamed(s, in->pc->a);
	uint32_t const root = s->values[base].root, at = s->values[base].plus + offset;
	uint32_t far = 0, best = base;
	for (uint32_t v = base, i = 0; i < 8; i++) {
		uint32_t const from = s->values[v].from, by = s->values[v].by;
		if (!from || s->j->w->memoryMax > 0x8000 || by >= 1u << 20 || offset >= 1u << 24 || !reachOf(s, from)) {
			break;
		}
		far += by;
		v = from;
		if (holder(s, v) != NO_PLACE) {
			best = v, place = holder(s, v), offset += far, far = 0;
		}
	}
	base = best;
	bool const wide = offset > 0xffff;
	uint32_t const was = distant ? (uint32_t) in->pc[1].lo : isStore(op) ? in->pc->d : in->pc->b;
	if (place != in->pc->a || offset != was) {
		union Word* const pc = change(in);
		pc->op = (uint16_t) (op + (wide ? OP_FAR : 0));
		pc->a = (uint16_t) place;
		if (isStore(op)) {
			pc->d = (uint16_t) (wide ? 0 : offset);
		} else {
			pc->b = (uint16_t) (wide ? 0 : offset);
		}
		pc[1].whole = 0;
		pc[1].lo = (int32_t) offset;
	}
	bool const whole = s->values[base].constant ? (uint64_t) s->values[base].plus + offset <= 0xffffffff : offset < 1u << 24 && s->j->w->memoryMax <= 0x8000;
	struct Where const w = { root, at, base, offset, whole && (s->values[base].constant || reachOf(s, base)) };
	struct Value* const v = &s->values[base];
	uint64_t const reach = (uint64_t) offset + size;
	if (reach < 0xffffffff && reachOf(s, base) < reach) {
		v->reach = (uint32_t) reach;
		v->reachIn = s->block;
	}
	return w;
}

static void remember(struct Better* s, const struct Where* at, uint32_t size, uint32_t value, int op) {
	if (s->knownCount == IN_MEMORY) {
		memmove(s->known, s->known + IN_MEMORY / 4, (IN_MEMORY - IN_MEMORY / 4) * sizeof(*s->known));
		s->knownCount -= IN_MEMORY / 4;
	}
	s->known[s->knownCount++] = (struct Known) { at->root, at->at, size, value, s->now, (uint16_t) op };
}

static uint32_t find(const struct Better* s, uint32_t root, uint32_t at, uint32_t size, int op) {
	for (uint32_t i = s->knownCount; i--;) {
		const struct Known* const k = &s->known[i];
		if (k->root == root && k->at == at && k->size == size && k->op == op) {
			return k->value;
		}
	}
	return 0;
}

static uint32_t halfOf(struct Better* s, uint32_t value, bool high) {
	const struct Value* const v = &s->values[value];
	if (v->constant) {
		return constant(s, high ? v->number >> 32 : (uint32_t) v->number);
	}
	// (The low half is what is there, when 32 bits of it are taken)
	return high ? v->high : v->low ? v->low : value;
}

static const uint8_t loadSizes[14] = { 4, 8, 4, 8, 1, 1, 2, 2, 1, 1, 2, 2, 4, 4 }, storeSizes[9] = { 4, 8, 4, 8, 1, 2, 1, 2, 4 };

static void loads(struct Better* s, struct Inst* in) {
	int const op = plainOp(in->pc->op);
	uint32_t const size = loadSizes[op - 0x28], d = in->pc->d;
	struct Where const at = where(s, in, size);
	int const how = op <= 0x2b ? 0 : op;
	uint32_t value = find(s, at.root, at.at, size, how), low = 0, high = 0;
	if (!value && !how && size == 4) {
		uint32_t const first = find(s, at.root, at.at, 8, 0), second = first ? 0 : find(s, at.root, at.at - 4, 8, 0);
		value = first ? halfOf(s, first, false) : second ? halfOf(s, second, true) : 0;
	} else if (!value && !how) {
		low = find(s, at.root, at.at, 4, 0);
		high = find(s, at.root, at.at + 4, 4, 0);
	}
	if (value && at.safe && taken(s, in, d, value)) {
		return;
	}
	value = value ? value : opaque(s);
	if (low && high) {
		s->values[value].low = low;
		s->values[value].high = high;
	}
	in->safe = low && high && at.safe;
	uint32_t const place = resultPlace(s, in, d);
	goesTo(in, place);
	made(s, d, place, value);
	if (holder(s, value) == NO_PLACE) {
		s->values[value].holder = place;
	}
	remember(s, &at, size, value, how);
}

static void stores(struct Better* s, struct Inst* in) {
	int const op = plainOp(in->pc->op);
	uint32_t const size = storeSizes[op - 0x36];
	uint32_t const value = inPlace(s, in->pc->b), from = renamed(s, in->pc->b);
	if (from != in->pc->b) {
		change(in)->b = (uint16_t) from;
	}
	struct Where const at = where(s, in, size);
	uint32_t kept = 0;
	for (uint32_t i = 0; i < s->knownCount; i++) {
		const struct Known* const k = &s->known[i];
		uint32_t const past = k->at - at.at;
		if (k->root == at.root && past >= size && past <= 0u - k->size) {
			s->known[kept++] = *k;
		}
	}
	s->knownCount = kept;
	s->memoryTime = s->now;
	if (op <= 0x39) {
		remember(s, &at, size, value, 0);
	}
	uint32_t const low = s->values[value].low, high = s->values[value].high;
	if (size == 8 && low && high && holder(s, low) != NO_PLACE && holder(s, high) != NO_PLACE) {
		// The two halves are here still: the whole of them needn't be
		uint32_t const base = in->pc->a;
		in->own[0] = (union Word) { .op = OP_STORE_PAIR, .a = (uint16_t) base, .b = (uint16_t) holder(s, low), .d = (uint16_t) holder(s, high) };
		in->own[1] = (union Word) { .lo = (int32_t) at.offset };
		in->pc = in->own;
	}
}

// --- The rest

static bool isNumeric(int op) {
	return (op >= 0x45 && op <= 0xc4) || (op >= OP_SATURATE && op < OP_SATURATE + 8) || (op >= OP_I32_IMM && op < OP_BR_CMP);
}

static bool takesTwo(int op) {
	return (op >= 0x46 && op <= 0x4f) || (op >= 0x51 && op <= 0x66) || (op >= 0x6a && op <= 0x78) || (op >= 0x7c && op <= 0x8a) ||
		(op >= 0x92 && op <= 0x98) || (op >= 0xa0 && op <= 0xa6);
}

static bool eitherWay(int op) {
	return op == 0x6a || op == 0x6c || (op >= 0x71 && op <= 0x73) || op == 0x7c || op == 0x7e || (op >= 0x83 && op <= 0x85) ||
		op == 0x46 || op == 0x47 || op == 0x51 || op == 0x52;
}

// Takes so little that a register for it from another block isn't worth it
static bool isCheap(int op) {
	return op < 0x67 || (op >= 0x71 && op <= 0x78) || op == 0x6a || op == 0x6b || (op >= OP_I32_IMM && op < OP_BR_CMP) || op == 0xa7 || op == 0xac || op == 0xad;
}

// One with a constant in it can have it as its number; and whether something is below a number and not
// negative is one compare, without signs
static bool simpler(struct Better* s, struct Inst* in, uint32_t a, uint32_t b) {
	const struct Value* const x = &s->values[a], * const y = &s->values[b];
	int const op = in->pc->op;
	int const number = (int) (int32_t) (uint32_t) y->number;
	if (y->constant && number >= -0x8000 && number < 0x8000 && ((op >= 0x46 && op <= 0x4f) || (op >= 0x6a && op <= 0x6c) || (op >= 0x71 && op <= 0x78))) {
		union Word* const pc = change(in);
		pc->op = (uint16_t) (op <= 0x4f ? op - 0x46 + OP_I32_CMP_IMM : op - 0x6a + OP_I32_IMM);
		pc->b = (uint16_t) number;
		return true;
	}
	enum { BELOW = OP_I32_CMP_IMM + 2, BELOW_UNSIGNED, NOT_BELOW = OP_I32_CMP_IMM + 8 };
	if (op == 0x71 && x->a == y->a && ((x->op == BELOW && y->op == NOT_BELOW) || (x->op == NOT_BELOW && y->op == BELOW))) {
		uint32_t const most = (uint32_t) (x->op == BELOW ? x->number : y->number), least = (uint32_t) (x->op == BELOW ? y->number : x->number);
		uint32_t const h = holder(s, x->a);
		if (!least && most < 0x8000 && h != NO_PLACE) {
			union Word* const pc = change(in);
			pc->op = BELOW_UNSIGNED;
			pc->a = (uint16_t) h;
			pc->b = (uint16_t) most;
			return true;
		}
	}
	return false;
}

static void numeric(struct Better* s, struct Inst* in) {
	int const op = in->pc->op;
	bool const isNumber = op >= OP_I32_IMM, two = takesTwo(op);
	uint32_t const d = in->pc->d, a = inPlace(s, in->pc->a), b = two ? inPlace(s, in->pc->b) : 0;
	rename2(s, in, true, two);
	uint64_t number = isNumber ? (uint32_t) (int16_t) in->pc->b : 0;
	int key = op;
	if (op == OP_I32_IMM + 1) {
		key = OP_I32_IMM;
		number = (uint32_t) -(uint32_t) number;
	}
	if (key == OP_I32_IMM && s->values[a].constant) {
		taken(s, in, d, constant(s, (uint32_t) (s->values[a].number + number)));
		return;
	}
	if (two && simpler(s, in, a, b)) {
		numeric(s, in);
		return;
	}
	if (key == OP_I32_IMM && s->values[a].root && s->values[a].plus + (uint32_t) number == 0 &&
		taken(s, in, d, s->values[a].root)) {
		return;             // (back to what it was before something was taken off)
	}
	bool isNew, swap = eitherWay(op) && a > b;
	uint32_t const value = valueOf(s, key, swap ? b : a, swap ? a : b, number, &isNew);
	if (s->failed) {
		return;
	}
	if (isNew && key == OP_I32_IMM) {
		struct Value* const v = &s->values[value];
		v->root = s->values[a].root;
		v->plus = s->values[a].plus + (uint32_t) number;
		if ((int32_t) number > 0) {
			v->from = a;
			v->by = (uint32_t) number;
		}
	}
	uint32_t const h = holder(s, value);
	if (h != NO_PLACE && (!isCheap(op) || s->time[h] >= s->j->blocks[s->block].first) && taken(s, in, d, value)) {
		return;
	}
	uint32_t const place = resultPlace(s, in, d);
	goesTo(in, place);
	made(s, d, place, value);
	s->values[value].holder = place;
}

static void one(struct Better* s, struct Inst* in) {
	const union Word* const pc = in->pc;
	int const op = pc->op;
	uint32_t from, to;
	if (plainOp(op) <= 0x35) {
		loads(s, in);
	} else if (isStore(plainOp(op))) {
		stores(s, in);
	} else if (isNumeric(op)) {
		numeric(s, in);
	} else if (op == OP_MOVE) {
		uint32_t const value = inPlace(s, pc->a), d = pc->d;
		if (s->values[value].constant && taken(s, in, d, value)) {
			return;
		}
		rename2(s, in, true, false);
		if (in->pc->a == d) {
			change(in)->op = OP_NOTHING;
		}
		uint32_t const h = holder(s, value);
		if (h != NO_PLACE && h != d && taken(s, in, d, value)) {
			s->values[value].holder = h < s->real[d] ? h : s->real[d];
			return;
		}
		putIn(s, d, value);
		// (The lower place is the one that lasts: a local, or the caller's)
		s->values[value].holder = h < d ? h : d;
	} else if (op == OP_CONST) {
		uint32_t const value = constant(s, pc[1].whole), d = pc->d;
		taken(s, in, d, value);
		s->values[value].holder = s->real[d];
	} else if (op == OP_GLOBAL_GET) {
		uint32_t const value = inPlace(s, s->globals + pc->a), d = pc->d;
		if (!taken(s, in, d, value)) {
			uint32_t const place = resultPlace(s, in, d);
			goesTo(in, place);
			made(s, d, place, value);
			s->values[value].holder = place;
		}
	} else if (op == OP_GLOBAL_SET32 || op == OP_GLOBAL_SET64) {
		uint32_t const value = inPlace(s, pc->a), to_ = s->globals + pc->d;
		rename2(s, in, true, false);
		putIn(s, to_, value);
	} else {
		if (op >= OP_BR_CMP && op < OP_BR_CMP_IMM) {
			const struct Value* const y = &s->values[inPlace(s, pc->b)];
			int const number = (int) (int32_t) (uint32_t) y->number;
			if (y->constant && number >= -0x8000 && number < 0x8000) {
				union Word* const now = change(in);
				now->op = (uint16_t) (op - OP_BR_CMP + OP_BR_CMP_IMM);
				now->b = (uint16_t) number;
			}
		}
		if (op == OP_BR_IF || op == OP_BR_IFNOT || op == OP_RETURN_1 || op == OP_REF_NULL || op >= OP_BR_CMP) {
			rename2(s, in, true, in->pc->op >= OP_BR_CMP && in->pc->op < OP_BR_CMP_IMM);
		} else if (op == OP_SELECT) {
			rename2(s, in, true, true);
			uint32_t const by = renamed(s, (uint32_t) in->pc[1].lo);
			if (by != (uint32_t) in->pc[1].lo) {
				change(in)[1].lo = (int32_t) by;
			}
		}
		if (writesMemory(op)) {
			s->knownCount = 0;
			s->memoryTime = s->now;
		}
		if (range(s, in, &from, &to)) {
			forget(s, from, to);
			wrote(s, from, to);
		}
	}
}

// Whether an instruction can take this one of its values from another place than the one it has
static bool takesAnywhere(const struct Inst* in, const struct Operand* p) {
	int const op = in->pc->op;
	return p->kind != KIND_HOME && op != OP_BR_TABLE && op != OP_CALL_INDIRECT;
}

// Which results only the rest of their block takes. Out has the places something after each block takes
static bool* findPassing(const struct Jit* j, const uint64_t* out, uint32_t setWords, uint32_t* most) {
	enum { UNUSED, PASSING, STAYS };
	bool* const passing = calloc(j->operandCount + 1, 1);
	uint8_t* const use = calloc(j->frame + 1, 1);
	*most = 0;
	for (uint32_t b = 0; passing && use && b < j->blockCount; b++) {
		if (!j->blocks[b].reached) {
			continue;
		}
		for (uint32_t i = 0; i < j->frame; i++) {
			use[i] = out[(size_t) b * setWords + (i >> 6)] >> (i & 63) & 1 ? STAYS : UNUSED;
		}
		uint32_t count = 0;
		for (uint32_t i = j->blocks[b].end; i-- > j->blocks[b].first;) {
			const struct Inst* const in = &j->insts[i];
			const struct Operand* const p = &j->operands[in->operands];
			bool const call = in->pc->op == OP_CALL || in->pc->op == OP_CALL_INDIRECT || inBulk(in->pc->op);
			for (uint32_t o = 0; o < in->operandCount; o++) {
				if (p[o].made) {
					passing[in->operands + o] = !call && use[p[o].place] == PASSING;
					count += passing[in->operands + o];
					use[p[o].place] = UNUSED;
				}
			}
			// (The places past the frame are where a called function has its own)
			for (uint32_t k = 0; call && k < j->frame; k++) {
				use[k] = use[k] == PASSING ? STAYS : use[k];
			}
			for (uint32_t o = 0; o < in->operandCount; o++) {
				if (!p[o].made) {
					use[p[o].place] = use[p[o].place] == STAYS || !takesAnywhere(in, &p[o]) ? STAYS : PASSING;
				}
			}
		}
		*most = count > *most ? count : *most;
	}
	free(use);
	if (!passing || !use) {
		free(passing);
		return NULL;
	}
	return passing;
}

bool jitBetter(struct Jit* j, const uint64_t* out, uint32_t setWords) {
	uint32_t most;
	bool* const passing = findPassing(j, out, setWords, &most);
	struct Better s = { .j = j, .count = 1, .room = j->instCount + 64, .memoryTime = NO_PLACE, .passing = passing, .frame = j->frame, .next = j->frame };
	s.most = s.globals = j->frame + (most < JIT_PLACES - j->frame ? most : JIT_PLACES - j->frame);
	s.places = s.globals + j->w->globalCount;
	uint32_t size = 64;
	while (size < j->instCount * 2) {
		size *= 2;
	}
	s.tableMask = size - 1;
	s.values = calloc(s.room, sizeof(*s.values));
	s.table = calloc(size, sizeof(*s.table));
	s.in = calloc(s.places + 1, sizeof(*s.in));
	s.time = calloc(s.places + 1, sizeof(*s.time));
	s.real = calloc(s.places + 1, sizeof(*s.real));
	s.failed = !passing || !s.values || !s.table || !s.in || !s.time || !s.real;
	for (uint32_t i = 0; !s.failed && i < s.places; i++) {
		s.real[i] = i;
	}
	for (uint32_t b = 0; b < j->blockCount && !s.failed; b++) {
		if (!j->blocks[b].reached) {
			continue;
		}
		startBlock(&s, b);
		for (uint32_t i = j->blocks[b].first; i < j->blocks[b].end && !s.failed; i++) {
			s.now = i;
			one(&s, &j->insts[i]);
		}
	}
	free(s.values);
	free(s.table);
	free(s.in);
	free(s.time);
	free(s.writes);
	free(s.real);
	free(passing);
	j->frame = s.globals;
	return !s.failed;
}
