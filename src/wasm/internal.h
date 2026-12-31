/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 * Licensed under the GNU General Public License, version 2 or (at your option) any later version: see LICENSE. */
#ifndef WASM_INTERNAL_H
#define WASM_INTERNAL_H

#include "wasm.h"

#include <setjmp.h>

enum { WASM_PAGE = 0x10000 };

// The interpreter's code: words of 8 bytes. An instruction is one word, and for some a second with a
// number in it. D, a and b are places in the function's frame: its locals, then its operand stack.
// The numeric instructions, loads and stores keep WebAssembly's own opcodes; the rest are below.
union Word {
	struct { uint16_t op, d, a, b; };
	struct { int32_t lo; uint32_t hi; };
	uint64_t whole;
};

enum Op {
	// Loads and stores (0x28 to 0x3e) have the offset in b, or in d for a store; these, the same plus
	// OP_FAR, have it in the next word
	OP_FAR = 0xd8,              // 0x100 to 0x116
	OP_ENTER = 0x118,           // (only in the recompiler's copies: a call whose function follows, inline.c)
	OP_NOTHING,                 // (only in the recompiler, for one left out: better.c)
	OP_STORE_PAIR,              // (as well: b and d, 32 bits each, to a plus the next word's lo and after it)
	OP_MOVE = 0x120,            // d = a
	OP_CONST,                   // d = the next word
	OP_BR,                      // to the next word's lo, words from this one (as in every branch)
	OP_BR_IF, OP_BR_IFNOT,      // on a
	OP_BR_TABLE,                // by a, of b (or the last word's) ways; a word for each, then the default
	OP_RETURN, OP_RETURN_1,     // nothing; a
	OP_RETURN_N,                // b values from a
	OP_CALL,                    // the next word's function, its arguments from d
	OP_CALL_INDIRECT,           // by a, through table b, of the next word's type
	OP_SELECT,                  // d = next word's lo ? a : b
	OP_GLOBAL_GET,              // d = global a
	OP_GLOBAL_SET32, OP_GLOBAL_SET64,   // global d = a
	OP_UNREACHABLE,
	OP_MEMORY_SIZE, OP_MEMORY_GROW, OP_MEMORY_INIT, OP_DATA_DROP, OP_MEMORY_COPY, OP_MEMORY_FILL,
	OP_TABLE_GET, OP_TABLE_SET, OP_TABLE_SIZE, OP_TABLE_GROW, OP_TABLE_FILL, OP_TABLE_COPY, OP_TABLE_INIT, OP_ELEM_DROP,
	OP_REF_NULL,                // d = whether a is null
	OP_SATURATE,                // the 8 conversions that don't trap
	OP_I32_IMM = OP_SATURATE + 8,   // i32.add to i32.rotr with b the number itself (15, the divisions unused)
	OP_I32_CMP_IMM = OP_I32_IMM + 15,       // i32.eq to i32.ge_u with b a number
	OP_BR_CMP = OP_I32_CMP_IMM + 10,        // branches if a compares so with b
	OP_BR_CMP_IMM = OP_BR_CMP + 10,         // and with b a number
	OP_JOINED = OP_BR_CMP_IMM + 10,         // two instructions in one (run.c), only once the recompiler has read the code
	OP_COUNT = OP_JOINED + 64,
};

// How many words an instruction is (none of the joined ones)
static inline uint32_t wasmWords(const union Word* pc) {
	switch (pc->op) {
	case OP_STORE_PAIR: case OP_CONST: case OP_BR: case OP_BR_IF: case OP_BR_IFNOT: case OP_CALL: case OP_CALL_INDIRECT: case OP_SELECT:
	case OP_MEMORY_INIT: case OP_DATA_DROP: case OP_MEMORY_COPY: case OP_MEMORY_FILL:
	case OP_TABLE_GROW: case OP_TABLE_FILL: case OP_TABLE_COPY: case OP_TABLE_INIT: case OP_ELEM_DROP:
		return 2;
	case OP_BR_TABLE:
		return 3 + (uint32_t) pc[1].lo;
	default:
		return (pc->op >= 0x28 + OP_FAR && pc->op <= 0x3e + OP_FAR) || pc->op >= OP_BR_CMP ? 2 : 1;
	}
}

struct Type {
	uint8_t* params, * results;
	uint32_t paramCount, resultCount;
	uint32_t same;              // the first type equal to this one, which stands for it
};

struct Function {
	const union Word* code;     // NULL: the host's
	const struct WasmHostFunction* host;
	uint32_t type;              // the one that stands for its type
	uint32_t params, results;
	uint32_t locals;            // with the parameters
	uint32_t frame;             // places its frame takes
	uint32_t codeAt;            // where in the words it starts, while they may still move
	uint32_t words;             // how many it has
	const void* native;         // compiled (jit.c)
	bool declared;              // ref.func may name it
};

struct Expression {             // a constant one, checked when it was read
	const uint8_t* at;
};

struct Global {
	uint8_t type;
	bool changes, imported;
	struct Expression start;
	union WasmValue given;
};

struct Table {
	uint8_t type;
	uint32_t min, max;
	uint32_t size, room;
	uint32_t* elements;
};

struct Data {
	const uint8_t* bytes;
	uint32_t size;
	bool passive;
	struct Expression offset;
};

struct Elements {
	uint8_t type, mode;         // 0 active, 1 passive, 2 declarative
	uint32_t table, count;
	struct Expression offset;
	struct Expression* values;  // NULL: functions
	uint32_t* functions;
};

struct Export {
	const uint8_t* name;
	uint32_t length;
	uint8_t kind;
	uint32_t index;
};

struct CallFrame {
	const union Word* pc;
	union WasmValue* fp;
};

enum { WASM_NEAR = 16 };

struct Wasm {
	struct WasmHost host;
	uint8_t* bytes;             // the module, which names and segments point into
	size_t size;

	struct Type* types;
	uint32_t typeCount;
	struct Function* functions;
	uint32_t functionCount, importedFunctions;
	struct Global* globals;
	uint32_t globalCount;
	struct Table* tables;
	uint32_t tableCount;
	struct Data* data;
	uint32_t dataCount;
	bool dataCounted;
	struct Elements* elements;
	uint32_t elementCount;
	struct Export* exports;
	uint32_t exportCount;
	int64_t start;
	bool hasMemory, ownMemory, tablesChange;
	uint32_t memoryMin, memoryMax;

	union Word* code;
	size_t codeSize, codeRoom;

	// Running
	union WasmValue* globalValues;
	bool* dataDropped, * elementsDropped;
	uint8_t* memory;
	uint32_t pages;
	union WasmValue* stack;
	struct CallFrame* calls;
	int64_t fuel;

	// Compiled code, or NULL; where it keeps registers over calls, and the ends of that and of the stack
	struct JitCode* jit;
	bool interpret;             // it isn't to be used
	uint8_t* saves, * savesEnd;
	enum WasmTrap rareTrap;                     // of what the 32-bit ARM code has done in C
	void* hostStack, * codeStack;               // x86-64 and 32-bit ARM: the processor's stack pointer, while the other one is used
	union WasmValue* stackEnd;
	union WasmValue nearGlobals[WASM_NEAR];     // the globals, when they are no more

	// Loading
	const uint8_t* p, * end;
	jmp_buf failed;
	char* error;
	size_t errorSize;
};

enum { WASM_PAST = 0x1000 };        // places past the stack's end, for what compiled code has besides
enum { WASM_STACK = 0x20000, WASM_CALLS = 0x4000, WASM_TABLE_LIMIT = 0x10000 };

_Noreturn void wasmFail(struct Wasm* w, const char* format, ...) __attribute__((format(printf, 2, 3)));
void* wasmRoom(struct Wasm* w, size_t count, size_t each);
uint8_t wasmByte(struct Wasm* w);
uint64_t wasmUnsigned(struct Wasm* w, int bits);
int64_t wasmSigned(struct Wasm* w, int bits);
uint8_t wasmValueType(struct Wasm* w);
bool wasmIsReference(uint8_t type);
// One function's body, from w->p to end (code.c)
void wasmTranslate(struct Wasm* w, struct Function* f, const uint8_t* end);

// Marks the pairs of instructions the interpreter has in one (run.c): after this the code is only for it
void wasmJoin(struct Wasm* w);

// Bulk moves, for the instructions and for the segments at the start
enum WasmTrap wasmMemoryInit(struct Wasm* w, uint32_t segment, uint32_t to, uint32_t from, uint32_t count);
enum WasmTrap wasmTableInit(struct Wasm* w, uint32_t table, uint32_t segment, uint32_t to, uint32_t from, uint32_t count);
uint32_t wasmTableGrow(struct Wasm* w, uint32_t table, uint32_t by, uint32_t value);
uint32_t wasmMemoryGrow(struct Wasm* w, uint32_t by);
// The instructions on memory and tables in bulk, OP_MEMORY_GROW to OP_ELEM_DROP, with the fuel they take
enum WasmTrap wasmBulk(struct Wasm* w, union WasmValue* fp, const union Word* pc);

#endif
