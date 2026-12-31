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
	bool wide;                  // of 64 bits, or it can't be told (where jitNarrow is set)
	bool whole;                 // something takes 64 bits from it
	bool constant;              // always number; without a register it is made anew where it is needed
	uint32_t uses, makers;
	uint64_t number;
	double weight;
	uint32_t length;
	uint32_t alike;             // one it is moved to or from, whose register would suit it, or NO_WEB
	uint32_t pieces, pieceCount;
	uint32_t place;             // in the frame
	bool clean;                 // 32 bits with nothing above them, when it is in a register
	uint32_t pointer;           // the web that has this one's address in the computer's memory, or NO_WEB
	bool isPointer;             // it is such a one, and number is the web it belongs to
};
#define NO_WEB 0xffffffffu

struct Inst {
	const union Word* pc;       // what it is now: in the function's code, or its own words when it was changed
	union Word own[2];
	uint32_t at;                // its word in the function's code
	uint32_t operands, operandCount;    // what it takes, in the order of the interpreter's a, b, and then what it gives
	uint32_t block;
	bool safe;                  // a load of what is known to be there: it can be left out
};

// A value in a register that a call spoils, alive over it: it waits in its place in the frame
struct Crossing {
	uint32_t inst, web;
};

struct JitBlock {
	uint32_t first, end;        // instructions
	double weight;              // how often it runs, at a guess
	uint32_t before;            // the last block that every way here goes through (the first block: itself)
	uint32_t loopEnd;           // the block after the last of the loop that starts here, or 0
	bool reached;
};

// A function's code with small ones it calls put into it (inline.c)
struct JitCopy {
	union Word* code;
	uint32_t* origin;           // where each word was in the function's own code, unless it is another's
	uint32_t words;
	uint32_t frame;             // places, for all of them
	uint32_t levels;            // how deep calls in it go
};
// Makes one, if there is anything to put into it. A call that stays has its level in its second word's hi
bool jitInline(struct Wasm* w, const struct Function* f, struct JitCopy* copy);
void jitCopyFree(struct JitCopy* copy);
// The words that all of a module's copies may take together
uint32_t jitCopyRoom(const struct Wasm* w);

struct Jit {
	struct Wasm* w;
	const struct Function* f;
	const struct JitCopy* copy; // NULL: the function's own code
	const union Word* code;
	uint32_t words, frame;
	uint32_t ownFrame;          // the frame without the places better.c added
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
	struct Crossing* crossings; // in the order of the instructions
	uint32_t crossingCount;
};

// --- The backend (a64/backend.c)

// How many registers there are of each kind for webs. Those from kept on stay as they are over a call; a
// function that uses them saves them. What is in the others over a call is put away and taken back.
struct JitRegisters { int count, kept; };
extern const bool jitPointers;     // whether addresses with a number to add are better kept as pointers
extern const bool jitNarrow;       // the general registers have 32 bits, so what has 64 goes in the floating ones
extern const uint32_t jitNear;     // a function with more places than this has one general register less
extern const struct JitRegisters jitGeneral, jitFloating;
enum { JIT_REGISTERS = 32 };

// Leaves out what is worked out or loaded twice (better.c). False: there was no room for it, and nothing is lost
// Out is what is taken after each block. The frame may get longer, by places that nothing has over a call
bool jitBetter(struct Jit* j, const uint64_t* out, uint32_t setWords);
enum { JIT_PLACES = 4095 };         // that a load reaches from the frame's start

struct JitCode;
struct JitCode* backendBegin(struct Wasm* w);
// A function is written as it is first, and then perhaps with others in it. That one is what is called; it
// goes to the first when the stack hasn't room for all that is in it, so that a full stack is found where
// the interpreter finds it.
bool backendFunction(struct JitCode* c, const struct Jit* j);
// Joins the calls and makes the code one that runs; false if it can't be
bool backendEnd(struct JitCode* c);
void backendFree(struct JitCode* c);
enum WasmTrap backendRun(struct JitCode* c, const struct Function* f);

// The words an instruction takes
uint32_t jitWords(const union Word* pc);
// How many ways it branches, and where to
uint32_t jitBranchCount(const union Word* pc);
uint32_t jitBranchTarget(const union Word* pc, uint32_t at, uint32_t which);

#endif
