/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

// enginetest: what the specification's tests don't ask of the engine: that endless loops stop, and
// that a full stack is found at the same call compiled and interpreted, and that the host's memory is the limit.

#include "wasm/wasm.h"

#include <stdio.h>
#include <string.h>

static const uint8_t toItself[] = {   // loop (result i32) br 0 end
	0, 'a', 's', 'm', 1, 0, 0, 0, 1, 5, 1, 0x60, 0, 1, 0x7f, 3, 2, 1, 0, 10, 11, 1, 9, 0, 0x03, 0x7f, 0x0c, 0, 0x41, 1, 0x0b, 0x0b,
};
static const uint8_t byTable[] = {    // loop (result i32) local.get 0 br_table 0 0 end
	0, 'a', 's', 'm', 1, 0, 0, 0, 1, 6, 1, 0x60, 1, 0x7f, 1, 0x7f, 3, 2, 1, 0, 10, 13, 1, 11, 0, 0x03, 0x7f, 0x20, 0, 0x0e, 1, 0, 0, 0x0b, 0x0b,
};
static const uint8_t onItself[] = {   // a function that only calls itself
	0, 'a', 's', 'm', 1, 0, 0, 0, 1, 4, 1, 0x60, 0, 0, 3, 2, 1, 0, 10, 6, 1, 4, 0, 0x10, 0, 0x0b,
};

// 0: calls 1, then itself with one less until it is 0. 1: calls 2. 2: nothing. Each has as many locals as deeper() says
static uint8_t deep[] = {
	0, 'a', 's', 'm', 1, 0, 0, 0, 1, 8, 2, 0x60, 1, 0x7f, 0, 0x60, 0, 0, 3, 4, 3, 0, 1, 1, 10, 32, 3,
	18, 1, 0, 0x7f, 0x10, 1, 0x20, 0, 0x04, 0x40, 0x20, 0, 0x41, 1, 0x6b, 0x10, 0, 0x0b, 0x0b,
	6, 1, 0, 0x7f, 0x10, 2, 0x0b,
	4, 1, 0, 0x7f, 0x0b,
};

static const uint8_t ownMemory[] = {  // a memory of 9 pages; i32.const 0x20000 i32.load
	0, 'a', 's', 'm', 1, 0, 0, 0, 1, 5, 1, 0x60, 0, 1, 0x7f, 3, 2, 1, 0, 5, 4, 1, 1, 9, 9, 10, 11, 1, 9, 0, 0x41, 0x80, 0x80, 8, 0x28, 2, 0, 0x0b,
};

static const uint8_t halfGlobal[] = {  // a global f32 that is set to an f64 parameter's f32.demote_f64
	0, 'a', 's', 'm', 1, 0, 0, 0, 1, 5, 1, 0x60, 1, 0x7c, 0, 3, 2, 1, 0, 6, 9, 1, 0x7d, 1, 0x43, 0, 0, 0, 0, 0x0b, 10, 9, 1, 7, 0, 0x20, 0, 0xb6, 0x24, 0, 0x0b,
};

static int failures;

static void stops(const uint8_t* module, size_t size, enum WasmTrap wanted, const char* what) {
	struct WasmHost const host = { .pageLimit = 1 };
	char error[200] = "";
	union WasmValue values[1] = { { .l = 0 } };
	int64_t fuel = 1000000;
	struct Wasm* const w = wasmLoad(module, size, &host, error, sizeof(error));
	enum WasmTrap const trap = w && !wasmReset(w) ? wasmCall(w, 0, values, &fuel) : WASM_OK;
	if (trap != wanted) {
		printf("FAILED: %s: %s%s\n", what, error, wasmTrapText[trap]);
		failures++;
	}
	wasmFree(w);
}

// The memory a host gives is all there is, compiled too, whatever a module says of its own
static void keepsToHostMemory(void) {
	static uint8_t memory[0x10000];
	struct WasmHost const host = { .memory = memory, .memoryPages = 1, .memoryMax = 1, .pageLimit = 1 };
	for (int interpret = 0; interpret < 2; interpret++) {
		char error[200] = "";
		union WasmValue values[1] = { { .l = 0 } };
		int64_t fuel = 1000;
		struct Wasm* const w = wasmLoad(ownMemory, sizeof(ownMemory), &host, error, sizeof(error));
		if (w) {
			wasmInterpret(w, interpret);
		}
		if (!w || wasmReset(w) || wasmCall(w, 0, values, &fuel) != WASM_MEMORY_BOUNDS) {
			printf("FAILED: a module past the host's memory: %s\n", error);
			failures++;
		}
		wasmFree(w);
	}
}

static enum WasmTrap deeper(int outer, int inner, uint32_t calls, bool interpret, int64_t* left) {
	deep[29] = (uint8_t) outer, deep[48] = deep[55] = (uint8_t) inner;
	struct WasmHost const host = { .pageLimit = 1 };
	char error[200] = "";
	union WasmValue values[1] = { { .l = calls } };
	*left = 1000000;
	struct Wasm* const w = wasmLoad(deep, sizeof(deep), &host, error, sizeof(error));
	if (!w || wasmReset(w)) {
		printf("FAILED: a deep stack: %s\n", error);
		failures++;
		return WASM_OK;
	}
	wasmInterpret(w, interpret);
	enum WasmTrap const trap = wasmCall(w, 0, values, left);
	wasmFree(w);
	return trap;
}

static void fillsAlike(int outer, int inner) {
	int64_t left, other;
	uint32_t low = 0, high = 100000;    // the most calls that there is room for, and one too many
	while (high - low > 1) {
		uint32_t const middle = (low + high) / 2;
		*(deeper(outer, inner, middle, true, &left) ? &high : &low) = middle;
	}
	bool same = low > 100;
	for (uint32_t calls = low - 5; calls < high + 5; calls++) {
		enum WasmTrap const trap = deeper(outer, inner, calls, true, &left);
		same = same && trap == (calls > low ? WASM_STACK_FULL : WASM_OK) && deeper(outer, inner, calls, false, &other) == trap && left == other;
	}
	if (!same) {
		printf("FAILED: a stack full after %u calls with %d and %d locals\n", low, outer, inner);
		failures++;
	}
}

// A state has nothing above a global's 32 bits, compiled too, and so can be loaded
static void savesHalfGlobal(void) {
	struct WasmHost const host = { .pageLimit = 1 };
	uint8_t states[2][64] = { { 0 } };
	for (int interpret = 0; interpret < 2; interpret++) {
		char error[200] = "";
		union WasmValue values[1] = { { .d = 1234.5678 } };
		int64_t fuel = 1000;
		struct Wasm* const w = wasmLoad(halfGlobal, sizeof(halfGlobal), &host, error, sizeof(error));
		if (!w || wasmReset(w) || wasmStateSize(w) > sizeof(states[0])) {
			printf("FAILED: a global's module: %s\n", error);
			failures++;
			wasmFree(w);
			return;
		}
		wasmInterpret(w, interpret);
		enum WasmTrap const trap = wasmCall(w, 0, values, &fuel);
		wasmSaveState(w, states[interpret]);
		if (trap || !wasmLoadState(w, states[interpret], wasmStateSize(w))) {
			printf("FAILED: a state with a 32-bit global isn't taken back, %s\n", interpret ? "interpreted" : "compiled");
			failures++;
		}
		wasmFree(w);
	}
	if (memcmp(states[0], states[1], sizeof(states[0]))) {
		printf("FAILED: a 32-bit global is another one compiled\n");
		failures++;
	}
}

int main(void) {
	stops(toItself, sizeof(toItself), WASM_TOO_LONG, "a branch to itself");
	stops(byTable, sizeof(byTable), WASM_TOO_LONG, "a table's branch back");
	stops(onItself, sizeof(onItself), WASM_STACK_FULL, "a function that calls itself");
	keepsToHostMemory();
	savesHalfGlobal();
	fillsAlike(0, 0);
	fillsAlike(20, 1);
	fillsAlike(20, 100);
	fillsAlike(3, 120);
	printf(failures ? "%d failed\n" : "all passed\n", failures);
	return failures != 0;
}
