/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 * Licensed under the GNU General Public License, version 2 or (at your option) any later version: see LICENSE. */

// The interpreter, for the code code.c writes. The module was checked when it was translated, so what is
// left to check here is what only shows when it runs: addresses, divisions, conversions, the table's
// entries, the depth of calls, and how long it goes on (fuel, taken by calls and branches back).
//
// Floating point is the computer's own, which IEEE 754 makes the same everywhere but for one thing: the
// bits of a NaN that arithmetic makes. Those are always the positive quiet one here. The build must not
// join a multiplication and an addition (-ffp-contract=off).

#include "jit.h"

#include <math.h>
#include <string.h>

#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ != __ORDER_LITTLE_ENDIAN__
#error the interpreter reads memory as a little-endian computer does
#endif

static inline float nanF(float v) {
	union WasmValue const quiet = { .i = 0x7fc00000 };
	return v == v ? v : quiet.f;
}

static inline double nanD(double v) {
	union WasmValue const quiet = { .l = 0x7ff8000000000000 };
	return v == v ? v : quiet.d;
}

// The lesser and the greater: -0 is less than 0, and a NaN wins
static inline float minF(float a, float b) { return a != a || b != b ? nanF(a + b) : a < b || (a == b && signbit(a)) ? a : b; }
static inline float maxF(float a, float b) { return a != a || b != b ? nanF(a + b) : a > b || (a == b && !signbit(a)) ? a : b; }
static inline double minD(double a, double b) { return a != a || b != b ? nanD(a + b) : a < b || (a == b && signbit(a)) ? a : b; }
static inline double maxD(double a, double b) { return a != a || b != b ? nanD(a + b) : a > b || (a == b && !signbit(a)) ? a : b; }

static inline uint32_t rotl32(uint32_t v, uint32_t by) { return v << (by & 31) | v >> (-by & 31); }
static inline uint32_t rotr32(uint32_t v, uint32_t by) { return v >> (by & 31) | v << (-by & 31); }
static inline uint64_t rotl64(uint64_t v, uint64_t by) { return v << (by & 63) | v >> (-by & 63); }
static inline uint64_t rotr64(uint64_t v, uint64_t by) { return v >> (by & 63) | v << (-by & 63); }

// Conversions that hold at the ends: NaN is 0
#define SATURATE(name, from, to, low, high, least, most) \
	static inline to name(from v) { return v != v ? 0 : v <= (from) (low) ? (to) (least) : v >= (from) (high) ? (to) (most) : (to) v; }
SATURATE(satI32F, float, int32_t, -2147483648.0, 2147483648.0, INT32_MIN, INT32_MAX)
SATURATE(satU32F, float, uint32_t, 0.0, 4294967296.0, 0, UINT32_MAX)
SATURATE(satI32D, double, int32_t, -2147483648.0, 2147483648.0, INT32_MIN, INT32_MAX)
SATURATE(satU32D, double, uint32_t, 0.0, 4294967296.0, 0, UINT32_MAX)
SATURATE(satI64F, float, int64_t, -9223372036854775808.0, 9223372036854775808.0, INT64_MIN, INT64_MAX)
SATURATE(satU64F, float, uint64_t, 0.0, 18446744073709551616.0, 0, UINT64_MAX)
SATURATE(satI64D, double, int64_t, -9223372036854775808.0, 9223372036854775808.0, INT64_MIN, INT64_MAX)
SATURATE(satU64D, double, uint64_t, 0.0, 18446744073709551616.0, 0, UINT64_MAX)

// What a bulk instruction moves takes fuel too
static enum WasmTrap spend(struct Wasm* w, uint32_t count) {
	w->fuel -= count >> 6;
	return w->fuel < 0 ? WASM_TOO_LONG : WASM_OK;
}

enum WasmTrap wasmBulk(struct Wasm* w, union WasmValue* fp, const union Word* pc) {
	uint64_t const memorySize = (uint64_t) w->pages * WASM_PAGE;
	bool const three = (pc->op >= OP_MEMORY_INIT && pc->op <= OP_MEMORY_FILL) || (pc->op >= OP_TABLE_GROW && pc->op <= OP_TABLE_INIT);
	uint32_t const d = fp[pc->d].i, a = fp[pc->a].i, n = three ? fp[pc->b].i : 0;     // (else b is a table's number)
	enum WasmTrap trap = WASM_OK;
	switch (pc->op) {
	case OP_MEMORY_GROW:
		trap = spend(w, 1024);
		if (!trap) {
			fp[pc->d].i = wasmMemoryGrow(w, a);
		}
		return trap;
	case OP_MEMORY_INIT:
		trap = wasmMemoryInit(w, (uint32_t) pc[1].lo, d, a, n);
		return trap ? trap : spend(w, n);
	case OP_DATA_DROP:
		w->dataDropped[pc[1].lo] = true;
		return WASM_OK;
	case OP_MEMORY_COPY:
		if ((uint64_t) d + n > memorySize || (uint64_t) a + n > memorySize) {
			return WASM_MEMORY_BOUNDS;
		}
		memmove(w->memory + d, w->memory + a, n);
		return spend(w, n);
	case OP_MEMORY_FILL:
		if ((uint64_t) d + n > memorySize) {
			return WASM_MEMORY_BOUNDS;
		}
		memset(w->memory + d, (uint8_t) a, n);
		return spend(w, n);
	case OP_TABLE_GET: {
		const struct Table* const t = &w->tables[pc->b];
		if (a >= t->size) {
			return WASM_TABLE_BOUNDS;
		}
		fp[pc->d].l = t->elements[a];
		return WASM_OK;
	}
	case OP_TABLE_SET: {
		const struct Table* const t = &w->tables[pc->b];
		if (a >= t->size) {
			return WASM_TABLE_BOUNDS;
		}
		t->elements[a] = (uint32_t) fp[pc->d].l;
		return WASM_OK;
	}
	case OP_TABLE_SIZE:
		fp[pc->d].i = w->tables[pc->b].size;
		return WASM_OK;
	case OP_TABLE_GROW: {
		uint32_t const before = wasmTableGrow(w, (uint32_t) pc[1].lo, n, (uint32_t) fp[pc->a].l);
		trap = before != 0xffffffff ? spend(w, n) : WASM_OK;
		if (!trap) {
			fp[pc->d].i = before;
		}
		return trap;
	}
	case OP_TABLE_FILL: {
		const struct Table* const t = &w->tables[pc[1].lo];
		if ((uint64_t) d + n > t->size) {
			return WASM_TABLE_BOUNDS;
		}
		trap = spend(w, n);
		for (uint32_t i = 0; !trap && i < n; i++) {
			t->elements[d + i] = (uint32_t) fp[pc->a].l;
		}
		return trap;
	}
	case OP_TABLE_COPY: {
		const struct Table* const t = &w->tables[pc[1].lo], * const s = &w->tables[pc[1].hi];
		if ((uint64_t) d + n > t->size || (uint64_t) a + n > s->size) {
			return WASM_TABLE_BOUNDS;
		}
		trap = spend(w, n);
		if (!trap) {
			memmove(t->elements + d, s->elements + a, n * sizeof(*t->elements));
		}
		return trap;
	}
	case OP_TABLE_INIT:
		trap = wasmTableInit(w, (uint32_t) pc[1].lo, pc[1].hi, d, a, n);
		return trap ? trap : spend(w, n);
	case OP_ELEM_DROP:
		w->elementsDropped[pc[1].lo] = true;
		return WASM_OK;
	default:
		return WASM_UNREACHABLE;
	}
}

// --- Pairs in one
//
// The pairs that run most in the slowest games, without the jump between the two. Only the first one's op
// is changed, so a branch to the second finds it as it was, and both keep their words. Each line has the two
// ops, what the first does with the words it takes, and what the second does and where it goes.
#define IM(value) { uint32_t const a = fp[pc->a].i, b = (uint32_t) (int16_t) pc->b; fp[pc->d].i = (value); }
#define RR(value) { uint32_t const a = fp[pc->a].i, b = fp[pc->b].i; fp[pc->d].i = (value); }
#define FL(out, in, type, value) { type const a = fp[pc->a].in, b = fp[pc->b].in; fp[pc->d].out = (value); }
#define LD(out, type) { \
		uint64_t const at = (uint64_t) fp[pc->a].i + pc->b; \
		type v; \
		if (__builtin_expect(at + sizeof(v) > memorySize, 0)) TRAP(WASM_MEMORY_BOUNDS); \
		memcpy(&v, memory + at, sizeof(v)); \
		fp[pc->d].out = v; \
	}
#define ST(in, type) { \
		uint64_t const at = (uint64_t) fp[pc->a].i + pc->d; \
		type const v = (type) fp[pc->b].in; \
		if (__builtin_expect(at + sizeof(v) > memorySize, 0)) TRAP(WASM_MEMORY_BOUNDS); \
		memcpy(memory + at, &v, sizeof(v)); \
	}
#define MV fp[pc->d].l = fp[pc->a].l;
#define CN fp[pc->d].l = pc[1].whole;
#define SE fp[pc->d].l = fp[fp[pc[1].lo].i ? pc->a : pc->b].l;
#define IFNOT if (!fp[pc->a].i) JUMP(pc[1].lo);
#define IF if (fp[pc->a].i) JUMP(pc[1].lo);
#define ADD_ (OP_I32_IMM + 0)
#define AND_ (OP_I32_IMM + 7)
#define SHL_ (OP_I32_IMM + 10)
#define SHR_ (OP_I32_IMM + 12)
#define PAIRS(X) \
	X(0, ADD_, ADD_, IM(a + b) pc += 1, IM(a + b) GO(1)) \
	X(1, ADD_, OP_BR, IM(a + b) pc += 1, JUMP(pc[1].lo)) \
	X(2, OP_BR_IFNOT, ADD_, IFNOT pc += 2, IM(a + b) GO(1)) \
	X(3, 0x2d, 0x3a, LD(i, uint8_t) pc += 1, ST(i, uint8_t) GO(1)) \
	X(4, 0x3a, OP_BR_IFNOT, ST(i, uint8_t) pc += 1, IFNOT GO(2)) \
	X(5, 0x3a, ADD_, ST(i, uint8_t) pc += 1, IM(a + b) GO(1)) \
	X(6, 0x6a, 0x2d, RR(a + b) pc += 1, LD(i, uint8_t) GO(1)) \
	X(7, 0x6a, 0x6a, RR(a + b) pc += 1, RR(a + b) GO(1)) \
	X(8, 0x6a, ADD_, RR(a + b) pc += 1, IM(a + b) GO(1)) \
	X(9, ADD_, 0x6a, IM(a + b) pc += 1, RR(a + b) GO(1)) \
	X(10, ADD_, 0xa2, IM(a + b) pc += 1, FL(d, d, double, nanD(a * b)) GO(1)) \
	X(11, 0xa2, OP_BR, FL(d, d, double, nanD(a * b)) pc += 1, JUMP(pc[1].lo)) \
	X(12, 0x63, OP_BR_IFNOT, FL(i, d, double, a < b) pc += 1, IFNOT GO(2)) \
	X(13, 0x65, OP_BR_IFNOT, FL(i, d, double, a <= b) pc += 1, IFNOT GO(2)) \
	X(14, 0xb7, 0x63, fp[pc->d].d = (double) (int32_t) fp[pc->a].i; pc += 1, FL(i, d, double, a < b) GO(1)) \
	X(15, 0xb7, 0x65, fp[pc->d].d = (double) (int32_t) fp[pc->a].i; pc += 1, FL(i, d, double, a <= b) GO(1)) \
	X(16, 0x5d, OP_BR_IFNOT, FL(i, f, float, a < b) pc += 1, IFNOT GO(2)) \
	X(17, OP_CONST, OP_CONST, CN pc += 2, CN GO(2)) \
	X(18, OP_MOVE, OP_MOVE, MV pc += 1, MV GO(1)) \
	X(19, OP_CONST, OP_SELECT, CN pc += 2, SE GO(2)) \
	X(20, OP_CONST, 0x6a, CN pc += 2, RR(a + b) GO(1)) \
	X(21, OP_CONST, 0x37, CN pc += 2, ST(l, uint64_t) GO(1)) \
	X(22, OP_MOVE, OP_CALL, MV pc += 1, f = &w->functions[pc[1].lo]; goto call) \
	X(23, OP_CONST, OP_CALL, CN pc += 2, f = &w->functions[pc[1].lo]; goto call) \
	X(24, 0x6c, 0x6a, RR(a * b) pc += 1, RR(a + b) GO(1)) \
	X(25, 0x6b, 0x6c, RR(a - b) pc += 1, RR(a * b) GO(1)) \
	X(26, 0x2d, 0x6c, LD(i, uint8_t) pc += 1, RR(a * b) GO(1)) \
	X(27, 0x94, 0x92, FL(f, f, float, nanF(a * b)) pc += 1, FL(f, f, float, nanF(a + b)) GO(1)) \
	X(28, 0x2a, 0x94, LD(i, uint32_t) pc += 1, FL(f, f, float, nanF(a * b)) GO(1)) \
	X(29, 0x28, 0x28, LD(i, uint32_t) pc += 1, LD(i, uint32_t) GO(1)) \
	X(30, 0x29, 0x37, LD(l, uint64_t) pc += 1, ST(l, uint64_t) GO(1)) \
	X(31, ADD_, 0x36, IM(a + b) pc += 1, ST(i, uint32_t) GO(1)) \
	X(32, ADD_, 0x28, IM(a + b) pc += 1, LD(i, uint32_t) GO(1)) \
	X(33, ADD_, 0x29, IM(a + b) pc += 1, LD(l, uint64_t) GO(1)) \
	X(34, ADD_, 0x2d, IM(a + b) pc += 1, LD(i, uint8_t) GO(1)) \
	X(35, SHL_, 0x6a, IM(a << (b & 31)) pc += 1, RR(a + b) GO(1)) \
	X(36, SHL_, 0x72, IM(a << (b & 31)) pc += 1, RR(a | b) GO(1)) \
	X(37, 0x72, OP_BR_IF, RR(a | b) pc += 1, IF GO(2)) \
	X(38, 0x71, OP_BR_IF, RR(a & b) pc += 1, IF GO(2)) \
	X(39, AND_, OP_BR_IFNOT, IM(a & b) pc += 1, IFNOT GO(2)) \
	X(40, AND_, OP_BR_IF, IM(a & b) pc += 1, IF GO(2)) \
	X(41, SHR_, OP_BR_IF, IM(a >> (b & 31)) pc += 1, IF GO(2)) \
	X(42, SHR_, AND_, IM(a >> (b & 31)) pc += 1, IM(a & b) GO(1)) \
	X(43, OP_BR_IF, AND_, IF pc += 2, IM(a & b) GO(1)) \
	X(44, OP_BR_IF, 0x28, IF pc += 2, LD(i, uint32_t) GO(1)) \
	X(45, 0x2d, SHL_, LD(i, uint8_t) pc += 1, IM(a << (b & 31)) GO(1)) \
	X(46, 0x37, ADD_, ST(l, uint64_t) pc += 1, IM(a + b) GO(1)) \
	X(47, OP_CONST, 0x71, CN pc += 2, RR(a & b) GO(1))

void wasmJoin(struct Wasm* w) {
	static const uint16_t pairs[][2] = {
#define X(n, first, second, does, then) { first, second },
		PAIRS(X)
#undef X
	};
	enum { COUNT = sizeof(pairs) / sizeof(*pairs) };
	_Static_assert(COUNT <= OP_COUNT - OP_JOINED, "room for the pairs");
	for (uint32_t i = w->importedFunctions; i < w->functionCount; i++) {
		union Word* const code = w->code + w->functions[i].codeAt;
		uint32_t const words = w->functions[i].words;
		for (uint32_t at = 0, next; at < words; at = next) {
			next = at + wasmWords(code + at);
			for (int p = 0; p < COUNT && next < words; p++) {
				if (code[at].op == pairs[p][0] && code[next].op == pairs[p][1]) {
					code[at].op = (uint16_t) (OP_JOINED + p);
					break;
				}
			}
		}
	}
}

enum WasmTrap wasmCall(struct Wasm* w, int function, union WasmValue* values, int64_t* fuel) {
	const struct Function* f = &w->functions[function];
	uint32_t const params = f->params, results = f->results;
	w->fuel = *fuel;
	if (f->host) {
		enum WasmTrap const trap = f->host->call(w, values);
		*fuel = w->fuel;
		return trap;
	}

	if (wasmCompiled(w)) {
		memcpy(w->stack, values, params * sizeof(*values));
		enum WasmTrap const trap = wasmJitRun(w, f);
		if (!trap) {
			memcpy(values, w->stack, results * sizeof(*values));
		}
		*fuel = w->fuel < 0 ? 0 : w->fuel;
		return trap;
	}

	static const void* const to[OP_COUNT] = {
#define L(op) [op] = &&op_##op
#define L8(a, b, c, d, e, f, g, h) L(a), L(b), L(c), L(d), L(e), L(f), L(g), L(h)
		L8(0x28, 0x29, 0x2a, 0x2b, 0x2c, 0x2d, 0x2e, 0x2f), L8(0x30, 0x31, 0x32, 0x33, 0x34, 0x35, 0x36, 0x37),
		L8(0x38, 0x39, 0x3a, 0x3b, 0x3c, 0x3d, 0x3e, 0x45),
#define F(op) [op + OP_FAR] = &&far_##op
#define F8(a, b, c, d, e, f, g, h) F(a), F(b), F(c), F(d), F(e), F(f), F(g), F(h)
		F8(0x28, 0x29, 0x2a, 0x2b, 0x2c, 0x2d, 0x2e, 0x2f), F8(0x30, 0x31, 0x32, 0x33, 0x34, 0x35, 0x36, 0x37),
		F(0x38), F(0x39), F(0x3a), F(0x3b), F(0x3c), F(0x3d), F(0x3e),
		L8(0x46, 0x47, 0x48, 0x49, 0x4a, 0x4b, 0x4c, 0x4d), L8(0x4e, 0x4f, 0x50, 0x51, 0x52, 0x53, 0x54, 0x55),
		L8(0x56, 0x57, 0x58, 0x59, 0x5a, 0x5b, 0x5c, 0x5d), L8(0x5e, 0x5f, 0x60, 0x61, 0x62, 0x63, 0x64, 0x65),
		L8(0x66, 0x67, 0x68, 0x69, 0x6a, 0x6b, 0x6c, 0x6d), L8(0x6e, 0x6f, 0x70, 0x71, 0x72, 0x73, 0x74, 0x75),
		L8(0x76, 0x77, 0x78, 0x79, 0x7a, 0x7b, 0x7c, 0x7d), L8(0x7e, 0x7f, 0x80, 0x81, 0x82, 0x83, 0x84, 0x85),
		L8(0x86, 0x87, 0x88, 0x89, 0x8a, 0x8b, 0x8c, 0x8d), L8(0x8e, 0x8f, 0x90, 0x91, 0x92, 0x93, 0x94, 0x95),
		L8(0x96, 0x97, 0x98, 0x99, 0x9a, 0x9b, 0x9c, 0x9d), L8(0x9e, 0x9f, 0xa0, 0xa1, 0xa2, 0xa3, 0xa4, 0xa5),
		L8(0xa6, 0xa7, 0xa8, 0xa9, 0xaa, 0xab, 0xac, 0xad), L8(0xae, 0xaf, 0xb0, 0xb1, 0xb2, 0xb3, 0xb4, 0xb5),
		L8(0xb6, 0xb7, 0xb8, 0xb9, 0xba, 0xbb, 0xbc, 0xbd), L8(0xbe, 0xbf, 0xc0, 0xc1, 0xc2, 0xc3, 0xc4, OP_MOVE),
		L8(OP_CONST, OP_BR, OP_BR_IF, OP_BR_IFNOT, OP_BR_TABLE, OP_RETURN, OP_RETURN_1, OP_RETURN_N),
		L8(OP_CALL, OP_CALL_INDIRECT, OP_SELECT, OP_GLOBAL_GET, OP_GLOBAL_SET32, OP_GLOBAL_SET64, OP_UNREACHABLE, OP_MEMORY_SIZE),
		L8(OP_MEMORY_GROW, OP_MEMORY_INIT, OP_DATA_DROP, OP_MEMORY_COPY, OP_MEMORY_FILL, OP_TABLE_GET, OP_TABLE_SET, OP_TABLE_SIZE),
		L(OP_TABLE_GROW), L(OP_TABLE_FILL), L(OP_TABLE_COPY), L(OP_TABLE_INIT), L(OP_ELEM_DROP), L(OP_REF_NULL),
#define N(base, n) [base + n] = &&op_##base##_##n
#define N10(base) N(base, 0), N(base, 1), N(base, 2), N(base, 3), N(base, 4), N(base, 5), N(base, 6), N(base, 7), N(base, 8), N(base, 9)
		N(OP_SATURATE, 0), N(OP_SATURATE, 1), N(OP_SATURATE, 2), N(OP_SATURATE, 3), N(OP_SATURATE, 4), N(OP_SATURATE, 5), N(OP_SATURATE, 6), N(OP_SATURATE, 7),
		N(OP_I32_IMM, 0), N(OP_I32_IMM, 1), N(OP_I32_IMM, 2), N(OP_I32_IMM, 7), N(OP_I32_IMM, 8), N(OP_I32_IMM, 9), N(OP_I32_IMM, 10),
		N(OP_I32_IMM, 11), N(OP_I32_IMM, 12), N(OP_I32_IMM, 13), N(OP_I32_IMM, 14),
		N10(OP_I32_CMP_IMM), N10(OP_BR_CMP), N10(OP_BR_CMP_IMM),
#define X(n, first, second, does, then) [OP_JOINED + n] = &&joined_##n,
		PAIRS(X)
#undef X
	};

	union WasmValue* fp = w->stack;
	union WasmValue* const stackEnd = w->stack + WASM_STACK;
	struct CallFrame* const calls = w->calls;
	uint32_t depth = 0;
	uint8_t* memory = w->memory;
	uint64_t memorySize = (uint64_t) w->pages * WASM_PAGE;
	enum WasmTrap trap = WASM_OK;
	const union Word* pc = f->code;
	if (f->frame > WASM_STACK) {
		return WASM_STACK_FULL;
	}
	memcpy(fp, values, params * sizeof(*fp));
	memset(fp + params, 0, (f->locals - params) * sizeof(*fp));

#define NEXT goto *to[pc->op]
#define GO(words) do { pc += (words); NEXT; } while (0)
#define TRAP(why) do { trap = (why); goto stop; } while (0)
// (A branch back takes fuel: its offset is below 1, 0 being one to itself)
#define JUMP(offset) do { \
		int32_t const by_ = (offset); \
		pc += by_; \
		w->fuel += (by_ - 1) >> 31; \
		if (__builtin_expect(w->fuel < 0, 0)) { \
			TRAP(WASM_TOO_LONG); \
		} \
		NEXT; \
	} while (0)

#define UNARY(op, out, in, type, value) op_##op: { type const a = fp[pc->a].in; fp[pc->d].out = (value); GO(1); }
#define BINARY(op, out, in, type, value) op_##op: { type const a = (type) fp[pc->a].in, b = (type) fp[pc->b].in; fp[pc->d].out = (value); GO(1); }

	NEXT;

	// --- Memory
#define LOAD(op, out, type, as) \
	op_##op: { \
		uint64_t const at = (uint64_t) fp[pc->a].i + pc->b; \
		type v; \
		if (__builtin_expect(at + sizeof(v) > memorySize, 0)) TRAP(WASM_MEMORY_BOUNDS); \
		memcpy(&v, memory + at, sizeof(v)); \
		fp[pc->d].out = (as) v; \
		GO(1); \
	} \
	far_##op: { \
		uint64_t const at = (uint64_t) fp[pc->a].i + (uint32_t) pc[1].lo; \
		type v; \
		if (at + sizeof(v) > memorySize) TRAP(WASM_MEMORY_BOUNDS); \
		memcpy(&v, memory + at, sizeof(v)); \
		fp[pc->d].out = (as) v; \
		GO(2); \
	}
#define STORE(op, in, type) \
	op_##op: { \
		uint64_t const at = (uint64_t) fp[pc->a].i + pc->d; \
		type const v = (type) fp[pc->b].in; \
		if (__builtin_expect(at + sizeof(v) > memorySize, 0)) TRAP(WASM_MEMORY_BOUNDS); \
		memcpy(memory + at, &v, sizeof(v)); \
		GO(1); \
	} \
	far_##op: { \
		uint64_t const at = (uint64_t) fp[pc->a].i + (uint32_t) pc[1].lo; \
		type const v = (type) fp[pc->b].in; \
		if (at + sizeof(v) > memorySize) TRAP(WASM_MEMORY_BOUNDS); \
		memcpy(memory + at, &v, sizeof(v)); \
		GO(2); \
	}
	LOAD(0x28, i, uint32_t, uint32_t)
	LOAD(0x29, l, uint64_t, uint64_t)
	LOAD(0x2a, i, uint32_t, uint32_t)   // (floats go by as bits, which keeps a NaN's)
	LOAD(0x2b, l, uint64_t, uint64_t)
	LOAD(0x2c, i, int8_t, int32_t)
	LOAD(0x2d, i, uint8_t, uint32_t)
	LOAD(0x2e, i, int16_t, int32_t)
	LOAD(0x2f, i, uint16_t, uint32_t)
	LOAD(0x30, l, int8_t, int64_t)
	LOAD(0x31, l, uint8_t, uint64_t)
	LOAD(0x32, l, int16_t, int64_t)
	LOAD(0x33, l, uint16_t, uint64_t)
	LOAD(0x34, l, int32_t, int64_t)
	LOAD(0x35, l, uint32_t, uint64_t)
	STORE(0x36, i, uint32_t)
	STORE(0x37, l, uint64_t)
	STORE(0x38, i, uint32_t)
	STORE(0x39, l, uint64_t)
	STORE(0x3a, i, uint8_t)
	STORE(0x3b, i, uint16_t)
	STORE(0x3c, l, uint8_t)
	STORE(0x3d, l, uint16_t)
	STORE(0x3e, l, uint32_t)

	// --- Integers
#define COMPARES(X, unsigned_, signed_) \
	X(0, unsigned_, a == b) X(1, unsigned_, a != b) X(2, signed_, a < b) X(3, unsigned_, a < b) X(4, signed_, a > b) \
	X(5, unsigned_, a > b) X(6, signed_, a <= b) X(7, unsigned_, a <= b) X(8, signed_, a >= b) X(9, unsigned_, a >= b)

	UNARY(0x45, i, i, uint32_t, !a)
	BINARY(0x46, i, i, uint32_t, a == b)
	BINARY(0x47, i, i, uint32_t, a != b)
	BINARY(0x48, i, i, int32_t, a < b)
	BINARY(0x49, i, i, uint32_t, a < b)
	BINARY(0x4a, i, i, int32_t, a > b)
	BINARY(0x4b, i, i, uint32_t, a > b)
	BINARY(0x4c, i, i, int32_t, a <= b)
	BINARY(0x4d, i, i, uint32_t, a <= b)
	BINARY(0x4e, i, i, int32_t, a >= b)
	BINARY(0x4f, i, i, uint32_t, a >= b)
	UNARY(0x50, i, l, uint64_t, !a)
	BINARY(0x51, i, l, uint64_t, a == b)
	BINARY(0x52, i, l, uint64_t, a != b)
	BINARY(0x53, i, l, int64_t, a < b)
	BINARY(0x54, i, l, uint64_t, a < b)
	BINARY(0x55, i, l, int64_t, a > b)
	BINARY(0x56, i, l, uint64_t, a > b)
	BINARY(0x57, i, l, int64_t, a <= b)
	BINARY(0x58, i, l, uint64_t, a <= b)
	BINARY(0x59, i, l, int64_t, a >= b)
	BINARY(0x5a, i, l, uint64_t, a >= b)

#define COMPARE_IMM(n, type, value) op_OP_I32_CMP_IMM_##n: { type const a = (type) fp[pc->a].i, b = (type) (int16_t) pc->b; fp[pc->d].i = (value); GO(1); }
	COMPARES(COMPARE_IMM, uint32_t, int32_t)
#define BR_CMP(n, type, value) op_OP_BR_CMP_##n: { type const a = (type) fp[pc->a].i, b = (type) fp[pc->b].i; if (value) JUMP(pc[1].lo); GO(2); }
	COMPARES(BR_CMP, uint32_t, int32_t)
#define BR_CMP_IMM(n, type, value) op_OP_BR_CMP_IMM_##n: { type const a = (type) fp[pc->a].i, b = (type) (int16_t) pc->b; if (value) JUMP(pc[1].lo); GO(2); }
	COMPARES(BR_CMP_IMM, uint32_t, int32_t)

	UNARY(0x67, i, i, uint32_t, a ? (uint32_t) __builtin_clz(a) : 32)
	UNARY(0x68, i, i, uint32_t, a ? (uint32_t) __builtin_ctz(a) : 32)
	UNARY(0x69, i, i, uint32_t, (uint32_t) __builtin_popcount(a))
	BINARY(0x6a, i, i, uint32_t, a + b)
	BINARY(0x6b, i, i, uint32_t, a - b)
	BINARY(0x6c, i, i, uint32_t, a * b)
	op_0x6d: {
		int32_t const a = (int32_t) fp[pc->a].i, b = (int32_t) fp[pc->b].i;
		if (!b) TRAP(WASM_DIVIDE_BY_ZERO);
		if (a == INT32_MIN && b == -1) TRAP(WASM_OVERFLOW);
		fp[pc->d].i = (uint32_t) (a / b);
		GO(1);
	}
	op_0x6e: {
		uint32_t const a = fp[pc->a].i, b = fp[pc->b].i;
		if (!b) TRAP(WASM_DIVIDE_BY_ZERO);
		fp[pc->d].i = a / b;
		GO(1);
	}
	op_0x6f: {
		int32_t const a = (int32_t) fp[pc->a].i, b = (int32_t) fp[pc->b].i;
		if (!b) TRAP(WASM_DIVIDE_BY_ZERO);
		fp[pc->d].i = b == -1 ? 0 : (uint32_t) (a % b);
		GO(1);
	}
	op_0x70: {
		uint32_t const a = fp[pc->a].i, b = fp[pc->b].i;
		if (!b) TRAP(WASM_DIVIDE_BY_ZERO);
		fp[pc->d].i = a % b;
		GO(1);
	}
	BINARY(0x71, i, i, uint32_t, a & b)
	BINARY(0x72, i, i, uint32_t, a | b)
	BINARY(0x73, i, i, uint32_t, a ^ b)
	BINARY(0x74, i, i, uint32_t, a << (b & 31))
	BINARY(0x75, i, i, uint32_t, (uint32_t) ((int32_t) a >> (b & 31)))
	BINARY(0x76, i, i, uint32_t, a >> (b & 31))
	BINARY(0x77, i, i, uint32_t, rotl32(a, b))
	BINARY(0x78, i, i, uint32_t, rotr32(a, b))
#define IMMEDIATE(n, value) op_OP_I32_IMM_##n: { uint32_t const a = fp[pc->a].i, b = (uint32_t) (int16_t) pc->b; fp[pc->d].i = (value); GO(1); }
	IMMEDIATE(0, a + b)
	IMMEDIATE(1, a - b)
	IMMEDIATE(2, a * b)
	IMMEDIATE(7, a & b)
	IMMEDIATE(8, a | b)
	IMMEDIATE(9, a ^ b)
	IMMEDIATE(10, a << (b & 31))
	IMMEDIATE(11, (uint32_t) ((int32_t) a >> (b & 31)))
	IMMEDIATE(12, a >> (b & 31))
	IMMEDIATE(13, rotl32(a, b))
	IMMEDIATE(14, rotr32(a, b))

	UNARY(0x79, l, l, uint64_t, a ? (uint64_t) __builtin_clzll(a) : 64)
	UNARY(0x7a, l, l, uint64_t, a ? (uint64_t) __builtin_ctzll(a) : 64)
	UNARY(0x7b, l, l, uint64_t, (uint64_t) __builtin_popcountll(a))
	BINARY(0x7c, l, l, uint64_t, a + b)
	BINARY(0x7d, l, l, uint64_t, a - b)
	BINARY(0x7e, l, l, uint64_t, a * b)
	op_0x7f: {
		int64_t const a = (int64_t) fp[pc->a].l, b = (int64_t) fp[pc->b].l;
		if (!b) TRAP(WASM_DIVIDE_BY_ZERO);
		if (a == INT64_MIN && b == -1) TRAP(WASM_OVERFLOW);
		fp[pc->d].l = (uint64_t) (a / b);
		GO(1);
	}
	op_0x80: {
		uint64_t const a = fp[pc->a].l, b = fp[pc->b].l;
		if (!b) TRAP(WASM_DIVIDE_BY_ZERO);
		fp[pc->d].l = a / b;
		GO(1);
	}
	op_0x81: {
		int64_t const a = (int64_t) fp[pc->a].l, b = (int64_t) fp[pc->b].l;
		if (!b) TRAP(WASM_DIVIDE_BY_ZERO);
		fp[pc->d].l = b == -1 ? 0 : (uint64_t) (a % b);
		GO(1);
	}
	op_0x82: {
		uint64_t const a = fp[pc->a].l, b = fp[pc->b].l;
		if (!b) TRAP(WASM_DIVIDE_BY_ZERO);
		fp[pc->d].l = a % b;
		GO(1);
	}
	BINARY(0x83, l, l, uint64_t, a & b)
	BINARY(0x84, l, l, uint64_t, a | b)
	BINARY(0x85, l, l, uint64_t, a ^ b)
	BINARY(0x86, l, l, uint64_t, a << (b & 63))
	BINARY(0x87, l, l, uint64_t, (uint64_t) ((int64_t) a >> (b & 63)))
	BINARY(0x88, l, l, uint64_t, a >> (b & 63))
	BINARY(0x89, l, l, uint64_t, rotl64(a, b))
	BINARY(0x8a, l, l, uint64_t, rotr64(a, b))

	// --- Floating point
	BINARY(0x5b, i, f, float, a == b)
	BINARY(0x5c, i, f, float, a != b)
	BINARY(0x5d, i, f, float, a < b)
	BINARY(0x5e, i, f, float, a > b)
	BINARY(0x5f, i, f, float, a <= b)
	BINARY(0x60, i, f, float, a >= b)
	BINARY(0x61, i, d, double, a == b)
	BINARY(0x62, i, d, double, a != b)
	BINARY(0x63, i, d, double, a < b)
	BINARY(0x64, i, d, double, a > b)
	BINARY(0x65, i, d, double, a <= b)
	BINARY(0x66, i, d, double, a >= b)
	UNARY(0x8b, i, i, uint32_t, a & 0x7fffffff)
	UNARY(0x8c, i, i, uint32_t, a ^ 0x80000000)
	UNARY(0x8d, f, f, float, nanF(ceilf(a)))
	UNARY(0x8e, f, f, float, nanF(floorf(a)))
	UNARY(0x8f, f, f, float, nanF(truncf(a)))
	UNARY(0x90, f, f, float, nanF(nearbyintf(a)))
	UNARY(0x91, f, f, float, nanF(sqrtf(a)))
	BINARY(0x92, f, f, float, nanF(a + b))
	BINARY(0x93, f, f, float, nanF(a - b))
	BINARY(0x94, f, f, float, nanF(a * b))
	BINARY(0x95, f, f, float, nanF(a / b))
	BINARY(0x96, f, f, float, minF(a, b))
	BINARY(0x97, f, f, float, maxF(a, b))
	BINARY(0x98, i, i, uint32_t, (a & 0x7fffffff) | (b & 0x80000000))
	UNARY(0x99, l, l, uint64_t, a & 0x7fffffffffffffff)
	UNARY(0x9a, l, l, uint64_t, a ^ 0x8000000000000000)
	UNARY(0x9b, d, d, double, nanD(ceil(a)))
	UNARY(0x9c, d, d, double, nanD(floor(a)))
	UNARY(0x9d, d, d, double, nanD(trunc(a)))
	UNARY(0x9e, d, d, double, nanD(nearbyint(a)))
	UNARY(0x9f, d, d, double, nanD(sqrt(a)))
	BINARY(0xa0, d, d, double, nanD(a + b))
	BINARY(0xa1, d, d, double, nanD(a - b))
	BINARY(0xa2, d, d, double, nanD(a * b))
	BINARY(0xa3, d, d, double, nanD(a / b))
	BINARY(0xa4, d, d, double, minD(a, b))
	BINARY(0xa5, d, d, double, maxD(a, b))
	BINARY(0xa6, l, l, uint64_t, (a & 0x7fffffffffffffff) | (b & 0x8000000000000000))

	// --- Conversions
	UNARY(0xa7, i, l, uint64_t, (uint32_t) a)
	// (Between the two limits, neither of them included, the number without its fraction fits)
#define TRUNCATE(op, out, in, type, to, low, high) \
	op_##op: { \
		type const a = fp[pc->a].in; \
		if (a != a) TRAP(WASM_BAD_CONVERSION); \
		if (!(a > (type) (low) && a < (type) (high))) TRAP(WASM_OVERFLOW); \
		fp[pc->d].out = (to) a; \
		GO(1); \
	}
	TRUNCATE(0xa8, i, f, float, int32_t, -2147483904.0, 2147483648.0)
	TRUNCATE(0xa9, i, f, float, uint32_t, -1.0, 4294967296.0)
	TRUNCATE(0xaa, i, d, double, int32_t, -2147483649.0, 2147483648.0)
	TRUNCATE(0xab, i, d, double, uint32_t, -1.0, 4294967296.0)
	UNARY(0xac, l, i, uint32_t, (uint64_t) (int32_t) a)
	UNARY(0xad, l, i, uint32_t, a)
	TRUNCATE(0xae, l, f, float, int64_t, -9223373136366403584.0, 9223372036854775808.0)
	TRUNCATE(0xaf, l, f, float, uint64_t, -1.0, 18446744073709551616.0)
	TRUNCATE(0xb0, l, d, double, int64_t, -9223372036854777856.0, 9223372036854775808.0)
	TRUNCATE(0xb1, l, d, double, uint64_t, -1.0, 18446744073709551616.0)
	UNARY(0xb2, f, i, uint32_t, (float) (int32_t) a)
	UNARY(0xb3, f, i, uint32_t, (float) a)
	UNARY(0xb4, f, l, uint64_t, (float) (int64_t) a)
	UNARY(0xb5, f, l, uint64_t, (float) a)
	UNARY(0xb6, f, d, double, nanF((float) a))
	UNARY(0xb7, d, i, uint32_t, (double) (int32_t) a)
	UNARY(0xb8, d, i, uint32_t, (double) a)
	UNARY(0xb9, d, l, uint64_t, (double) (int64_t) a)
	UNARY(0xba, d, l, uint64_t, (double) a)
	UNARY(0xbb, d, f, float, nanD((double) a))
	UNARY(0xbc, i, i, uint32_t, a)
	UNARY(0xbd, l, l, uint64_t, a)
	UNARY(0xbe, i, i, uint32_t, a)
	UNARY(0xbf, l, l, uint64_t, a)
	UNARY(0xc0, i, i, uint32_t, (uint32_t) (int8_t) a)
	UNARY(0xc1, i, i, uint32_t, (uint32_t) (int16_t) a)
	UNARY(0xc2, l, l, uint64_t, (uint64_t) (int8_t) a)
	UNARY(0xc3, l, l, uint64_t, (uint64_t) (int16_t) a)
	UNARY(0xc4, l, l, uint64_t, (uint64_t) (int32_t) a)
	UNARY(OP_SATURATE_0, i, f, float, (uint32_t) satI32F(a))
	UNARY(OP_SATURATE_1, i, f, float, satU32F(a))
	UNARY(OP_SATURATE_2, i, d, double, (uint32_t) satI32D(a))
	UNARY(OP_SATURATE_3, i, d, double, satU32D(a))
	UNARY(OP_SATURATE_4, l, f, float, (uint64_t) satI64F(a))
	UNARY(OP_SATURATE_5, l, f, float, satU64F(a))
	UNARY(OP_SATURATE_6, l, d, double, (uint64_t) satI64D(a))
	UNARY(OP_SATURATE_7, l, d, double, satU64D(a))

	// --- Pairs
#define X(n, first, second, does, then) joined_##n: { does; then; }
	PAIRS(X)
#undef X

	// --- Moves, branches and calls
	UNARY(OP_MOVE, l, l, uint64_t, a)
	op_OP_CONST: fp[pc->d].l = pc[1].whole; GO(2);
	op_OP_SELECT: fp[pc->d].l = fp[fp[pc[1].lo].i ? pc->a : pc->b].l; GO(2);
	op_OP_GLOBAL_GET: fp[pc->d].l = w->globalValues[pc->a].l; GO(1);
	op_OP_GLOBAL_SET32: w->globalValues[pc->d].l = fp[pc->a].i; GO(1);   // (its upper half 0, for the states)
	op_OP_GLOBAL_SET64: w->globalValues[pc->d].l = fp[pc->a].l; GO(1);
	op_OP_REF_NULL: fp[pc->d].i = !fp[pc->a].l; GO(1);

	op_OP_BR: JUMP(pc[1].lo);
	op_OP_BR_IF: if (fp[pc->a].i) JUMP(pc[1].lo); GO(2);
	op_OP_BR_IFNOT: if (!fp[pc->a].i) JUMP(pc[1].lo); GO(2);
	op_OP_BR_TABLE: {
		uint32_t const n = (uint32_t) pc[1].lo, i = fp[pc->a].i;
		JUMP(pc[2 + (i < n ? i : n)].lo);
	}

	op_OP_CALL: f = &w->functions[pc[1].lo]; goto call;
	op_OP_CALL_INDIRECT: {
		const struct Table* const t = &w->tables[pc->b];
		uint32_t const i = fp[pc->a].i;
		if (i >= t->size) TRAP(WASM_UNDEFINED_ELEMENT);
		if (!t->elements[i]) TRAP(WASM_NULL_ELEMENT);
		f = &w->functions[t->elements[i] - 1];
		if (f->type != (uint32_t) pc[1].lo) TRAP(WASM_WRONG_TYPE);
	}
	call: {
		union WasmValue* const args = fp + pc->d;
		if (--w->fuel < 0) TRAP(WASM_TOO_LONG);
		if (f->host) {
			trap = f->host->call(w, args);
			if (trap) goto stop;
			memory = w->memory;
			memorySize = (uint64_t) w->pages * WASM_PAGE;
			GO(2);
		}
		if (f->frame > (size_t) (stackEnd - args) || depth == WASM_CALLS) TRAP(WASM_STACK_FULL);
		calls[depth++] = (struct CallFrame) { pc + 2, fp };
		fp = args;
		for (uint32_t i = f->params; i < f->locals; i++) {
			fp[i].l = 0;
		}
		pc = f->code;
		NEXT;
	}

	op_OP_RETURN_1: fp[0].l = fp[pc->a].l; goto back;
	op_OP_RETURN_N:
		for (uint32_t i = 0; i < pc->b; i++) {
			fp[i].l = fp[pc->a + i].l;
		}
	op_OP_RETURN:
	back:
		if (!depth) goto stop;
		depth--;
		pc = calls[depth].pc;
		fp = calls[depth].fp;
		NEXT;
	op_OP_UNREACHABLE: TRAP(WASM_UNREACHABLE);

	op_OP_MEMORY_SIZE: fp[pc->d].i = w->pages; GO(1);
	op_OP_MEMORY_GROW: op_OP_TABLE_GET: op_OP_TABLE_SET: op_OP_TABLE_SIZE:
		trap = wasmBulk(w, fp, pc);
		if (trap) goto stop;
		memory = w->memory;
		memorySize = (uint64_t) w->pages * WASM_PAGE;
		GO(1);
	op_OP_MEMORY_INIT: op_OP_DATA_DROP: op_OP_MEMORY_COPY: op_OP_MEMORY_FILL: op_OP_TABLE_GROW:
	op_OP_TABLE_FILL: op_OP_TABLE_COPY: op_OP_TABLE_INIT: op_OP_ELEM_DROP:
		trap = wasmBulk(w, fp, pc);
		if (trap) goto stop;
		GO(2);

stop:
	if (!trap) {
		memcpy(values, w->stack, results * sizeof(*values));
	}
	*fuel = w->fuel < 0 ? 0 : w->fuel;
	return trap;
}
