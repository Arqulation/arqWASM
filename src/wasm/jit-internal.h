/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 * Licensed under the GNU General Public License, version 2 or (at your option) any later version: see LICENSE. */
#ifndef WASM_JIT_INTERNAL_H
#define WASM_JIT_INTERNAL_H

// What jit.c finds out about a function, for the backend to write code from.

#include "jit.h"

// How an instruction takes or gives a value. ANY: 64 bits as they are. HOME: in its place in the frame.
enum Kind { KIND_I, KIND_L, KIND_F, KIND_D, KIND_ANY, KIND_HOME };

struct Operand {
	uint32_t place;             // in the frame
	uint32_t web;
	uint8_t kind;
	bool made;                  // given, not taken
};

// A web is a value with all the places that make it and all that take it: what one register can hold from
// its making to its last use. A place in the frame holds many, one after another.
struct Web {
	int8_t reg;                 // which of the backend's registers, or -1: it lives in the frame
	bool floating;              // of which kind
	bool constant;              // always number; without a register it is made anew where it is needed
	uint32_t uses, makers;
	uint64_t number;
	double weight;
	uint32_t length;
	uint32_t alike;             // one it is moved to or from, whose register would suit it, or NO_WEB
	uint32_t pieces, pieceCount;
};
#define NO_WEB 0xffffffffu

struct Inst {
	uint32_t at;                // its word in the function's code
	uint32_t operands, operandCount;    // what it takes, in the order of the interpreter's a, b, and then what it gives
	uint32_t block;
};

struct JitBlock {
	uint32_t first, end;        // instructions
	uint8_t depth;              // how many loops it is in
	bool reached;
};

struct Jit {
	struct Wasm* w;
	const struct Function* f;
	const union Word* code;
	uint32_t words;
	struct Inst* insts;
	uint32_t instCount;
	uint32_t* blockAt;          // the block that starts at a word, or NO_WEB
	struct JitBlock* blocks;
	uint32_t blockCount;
	struct Operand* operands;
	size_t operandCount, operandRoom;
	struct Web* webs;
	uint32_t webCount;
	// What is in a place when the function starts: its web, or NO_WEB if nothing takes it
	uint32_t* entry;
	bool calls;                 // it calls something, C included
};

// --- The backend (a64/backend.c)

// How many registers there are of each kind for webs. Those from kept on stay as they are over a call; a
// function that uses them saves them.
struct JitRegisters { int count, kept; };
extern const struct JitRegisters jitGeneral, jitFloating;
enum { JIT_REGISTERS = 32 };

struct JitCode;
struct JitCode* backendBegin(struct Wasm* w);
bool backendFunction(struct JitCode* c, const struct Jit* j);
// Joins the calls and makes the code one that runs; false if it can't be
bool backendEnd(struct JitCode* c);
void backendFree(struct JitCode* c);
enum WasmTrap backendRun(struct JitCode* c, const struct Function* f);

// The words an instruction takes
uint32_t jitWords(const union Word* pc);

#endif
