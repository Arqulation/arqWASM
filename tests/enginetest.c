/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

// enginetest: what the specification's tests don't ask of the engine: that endless loops stop.

#include "wasm/wasm.h"

#include <stdio.h>

static const uint8_t toItself[] = {   // loop (result i32) br 0 end
	0, 'a', 's', 'm', 1, 0, 0, 0, 1, 5, 1, 0x60, 0, 1, 0x7f, 3, 2, 1, 0, 10, 11, 1, 9, 0, 0x03, 0x7f, 0x0c, 0, 0x41, 1, 0x0b, 0x0b,
};
static const uint8_t byTable[] = {    // loop (result i32) local.get 0 br_table 0 0 end
	0, 'a', 's', 'm', 1, 0, 0, 0, 1, 6, 1, 0x60, 1, 0x7f, 1, 0x7f, 3, 2, 1, 0, 10, 13, 1, 11, 0, 0x03, 0x7f, 0x20, 0, 0x0e, 1, 0, 0, 0x0b, 0x0b,
};
static const uint8_t onItself[] = {   // a function that only calls itself
	0, 'a', 's', 'm', 1, 0, 0, 0, 1, 4, 1, 0x60, 0, 0, 3, 2, 1, 0, 10, 6, 1, 4, 0, 0x10, 0, 0x0b,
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

int main(void) {
	stops(toItself, sizeof(toItself), WASM_TOO_LONG, "a branch to itself");
	stops(byTable, sizeof(byTable), WASM_TOO_LONG, "a table's branch back");
	stops(onItself, sizeof(onItself), WASM_STACK_FULL, "a function that calls itself");
	printf(failures ? "%d failed\n" : "all passed\n", failures);
	return failures != 0;
}
