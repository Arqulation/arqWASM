/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 * Licensed under the GNU General Public License, version 2 or (at your option) any later version: see LICENSE. */
#ifndef WASM_JIT_H
#define WASM_JIT_H

// The recompiler as the rest of the engine sees it. A module's code never changes, so all of it is
// compiled once, from the interpreter's code (code.c), and does just what the interpreter would: the same
// traps at the same places, and the same fuel taken.

#include "internal.h"

// False when there is no compiled code, for want of a backend or of memory, or as the module is of a size
// nobody makes: it is then interpreted.
bool wasmJitCompile(struct Wasm* w);
void wasmJitFree(struct Wasm* w);
// The function with its arguments in the stack's first places, where its results are left
enum WasmTrap wasmJitRun(struct Wasm* w, const struct Function* f);

#endif
