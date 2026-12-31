/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 * Licensed under the GNU General Public License, version 2 or (at your option) any later version: see LICENSE. */
#ifndef WASM_H
#define WASM_H

// A WebAssembly engine, written from the W3C's specification: version 2.0 without the vector
// instructions. A module is checked whole when it is loaded, and each function translated into code for
// the interpreter (run.c) as it is checked (code.c), from which the recompiler makes the processor's own
// (jit.c, with a64/, x64/ and a32/). It knows nothing of the console it runs in.
//
// Between two calls all there is of a running module is its memory, globals, tables and which segments it
// has dropped: a state is those, and the same on every computer.

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// A value: which member counts is known from the code. A reference is 0 for null, or one more than the
// function's index (or than the host's number).
union WasmValue {
	uint32_t i;
	uint64_t l;
	float f;
	double d;
};

enum WasmType { WASM_I32 = 0x7f, WASM_I64 = 0x7e, WASM_F32 = 0x7d, WASM_F64 = 0x7c, WASM_FUNCREF = 0x70, WASM_EXTERNREF = 0x6f };

enum WasmTrap {
	WASM_OK, WASM_UNREACHABLE, WASM_DIVIDE_BY_ZERO, WASM_OVERFLOW, WASM_BAD_CONVERSION, WASM_MEMORY_BOUNDS, WASM_TABLE_BOUNDS,
	WASM_UNDEFINED_ELEMENT, WASM_NULL_ELEMENT, WASM_WRONG_TYPE, WASM_STACK_FULL, WASM_TOO_LONG, WASM_TRAPS,
};
extern const char* const wasmTrapText[WASM_TRAPS];

struct Wasm;

// A function the host gives. Its arguments are at args, and its result goes to args[0].
// The signature: its parameters' types and after a colon its results', i, l, f and d ("iiii:", "ii:i").
struct WasmHostFunction {
	const char* module, * name, * signature;
	enum WasmTrap (*call)(struct Wasm* w, union WasmValue* args);
};

struct WasmHostGlobal {
	const char* module, * name;
	enum WasmType type;
	union WasmValue value;      // (never one the module can change)
};

struct WasmHost {
	const struct WasmHostFunction* functions;
	size_t functionCount;
	const struct WasmHostGlobal* globals;
	size_t globalCount;
	const char* memoryModule, * memoryName;
	uint8_t* memory;            // the host's memory, of memoryPages pages; NULL: the engine makes the module's
	uint32_t memoryPages, memoryMax;
	const char* tableModule, * tableName;
	uint32_t tableSize, tableMax;
	uint32_t pageLimit;         // the most pages a memory of the module's own may grow to
	void* user;
};

// The module in data checked and joined to the host, ready for wasmReset; NULL with why in error.
// Error begins "unsupported" when it is WebAssembly, but uses a part this engine hasn't got.
struct Wasm* wasmLoad(const uint8_t* data, size_t size, const struct WasmHost* host, char* error, size_t errorSize);
void wasmFree(struct Wasm* w);
// Whether it runs as compiled code, which it does where there is a recompiler unless it is told to be
// interpreted. Either way it does the same, so this may change between any two calls.
void wasmInterpret(struct Wasm* w, bool on);
bool wasmCompiled(const struct Wasm* w);

// Globals, tables and segments as at the start, and the data copied to memory. The host's memory is
// otherwise left alone; one of the module's own is cleared. The start section's function isn't run yet.
enum WasmTrap wasmReset(struct Wasm* w);

enum { WASM_NO_FUNCTION = -1 };
// The start section's function, or an exported one
int wasmStart(const struct Wasm* w);
int wasmExport(const struct Wasm* w, const char* name, const char* signature);
int wasmExportAny(const struct Wasm* w, const char* name, size_t length, uint8_t* params, int* paramCount, uint8_t* results, int* resultCount);
bool wasmExportedGlobal(const struct Wasm* w, const char* name, union WasmValue* value, enum WasmType* type);

// Calls a function: its arguments are taken from values and its results put there (room for the more of
// the two). Fuel is how many loops round and calls it may make; what is left of it stays there.
enum WasmTrap wasmCall(struct Wasm* w, int function, union WasmValue* values, int64_t* fuel);
// For a host's function that takes long: takes fuel from the call it was made in. False: it has run out.
bool wasmSpend(struct Wasm* w, int64_t fuel);

void* wasmUser(const struct Wasm* w);
uint8_t* wasmMemory(const struct Wasm* w, size_t* size);

// The state without the memory, which the host keeps
size_t wasmStateSize(const struct Wasm* w);
void wasmSaveState(const struct Wasm* w, uint8_t* out);
// False, with nothing changed, when it can't be one of this module's
bool wasmLoadState(struct Wasm* w, const uint8_t* in, size_t size);

#endif
