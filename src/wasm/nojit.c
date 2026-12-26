/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 * Licensed under the GNU General Public License, version 2 or (at your option) any later version: see LICENSE. */

// The engine without a recompiler, for processors that have no backend.

#include "jit.h"

bool wasmJitCompile(struct Wasm* w) {
	(void) w;
	return false;
}

void wasmJitFree(struct Wasm* w) { (void) w; }

enum WasmTrap wasmJitRun(struct Wasm* w, const struct Function* f) {
	(void) w, (void) f;
	return WASM_UNREACHABLE;
}
