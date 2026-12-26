/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

// wasmfuzz <seconds> <seed> <file.wasm ...>: damages modules at random and loads and runs what still passes.
// Build it with the sanitizers, for what they or a crash show. Where there is a recompiler, each module also
// runs interpreted, and everything that comes out must be the same: the first that isn't stays in wasmfuzz.wasm.

#include "wasm/internal.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <signal.h>
#include <unistd.h>

static uint64_t seed;
static uint32_t chance(uint32_t n) {
	seed ^= seed << 13, seed ^= seed >> 7, seed ^= seed << 17;
	return (uint32_t) (seed >> 16) % n;
}

static enum WasmTrap nothing(struct Wasm* w, union WasmValue* args) {
	(void) w, (void) args;
	return WASM_OK;
}

static const struct WasmHostFunction functions[] = {
	{ "spectest", "print", ":", nothing }, { "spectest", "print_i32", "i:", nothing }, { "spectest", "print_i64", "l:", nothing },
	{ "spectest", "print_f32", "f:", nothing }, { "spectest", "print_f64", "d:", nothing },
};

// A module that takes over five seconds: kept in wasmfuzz.wasm, and where it was shown by the sanitizer
static uint8_t now[0x40000];
static size_t nowSize;
static void keep(void) {
	FILE* const f = fopen("wasmfuzz.wasm", "wb");
	if (f) {
		fwrite(now, 1, nowSize, f);
		fclose(f);
	}
}

static void stuck(int signal) {
	(void) signal;
	keep();
	abort();
}

static void different(const char* what, uint32_t function) {
	keep();
	printf("DIFFERENT %s in function %u: see wasmfuzz.wasm\n", what, function);
	exit(1);
}

// One function on both
static bool both(struct Wasm* w, struct Wasm* plain, uint32_t function, const union WasmValue* given, int64_t limit) {
	static union WasmValue a[2000], b[2000];
	memcpy(a, given, sizeof(a));
	int64_t fuel = limit, plainFuel = limit;
	enum WasmTrap const trap = wasmCall(w, (int) function, a, &fuel);
	if (!plain) {
		return !trap;
	}
	memcpy(b, given, sizeof(b));
	enum WasmTrap const plainTrap = wasmCall(plain, (int) function, b, &plainFuel);
	if (trap != plainTrap) {
		printf("%s, not %s\n", wasmTrapText[trap] ? wasmTrapText[trap] : "no trap", wasmTrapText[plainTrap] ? wasmTrapText[plainTrap] : "no trap");
		different("trap", function);
	}
	if (fuel != plainFuel) {
		different("fuel", function);
	}
	const struct Type* const t = &w->types[w->functions[function].type];
	for (uint32_t i = 0; !trap && i < t->resultCount; i++) {
		bool const half = t->results[i] == WASM_I32 || t->results[i] == WASM_F32;
		if (half ? a[i].i != b[i].i : a[i].l != b[i].l) {
			printf("%llx, not %llx\n", (unsigned long long) a[i].l, (unsigned long long) b[i].l);
			different("result", function);
		}
	}
	if (w->pages != plain->pages || (w->memory && memcmp(w->memory, plain->memory, (size_t) w->pages * WASM_PAGE))) {
		different("memory", function);
	}
	return !trap;
}

int main(int argc, char** argv) {
	time_t const until = time(NULL) + atoi(argv[1]);
	seed = strtoull(argv[2], NULL, 10) * 0x9e3779b97f4a7c15 + 1;
	signal(SIGALRM, stuck);
	static uint8_t shared[WASM_PAGE], plainShared[WASM_PAGE];
	long compiled = 0, tries = 0, loaded = 0, ran = 0, restored = 0;
	while (time(NULL) < until) {
		FILE* const f = fopen(argv[3 + chance((uint32_t) argc - 3)], "rb");
		static uint8_t data[0x40000];
		size_t size = f ? fread(data, 1, sizeof(data) - 64, f) : 0;
		if (f) {
			fclose(f);
		}
		if (size < 9) {
			continue;
		}
		for (int round = 0; round < 40; round++, tries++) {
			uint8_t* const copy = malloc(size + 64);
			memcpy(copy, data, size);
			size_t length = size;
			for (uint32_t n = chance(4) + (round > 0); n; n--) {
				uint32_t const at = 8 + chance((uint32_t) length - 8);
				switch (chance(6)) {
				case 0: copy[at] = (uint8_t) chance(256); break;
				case 1: copy[at] ^= (uint8_t) (1 << chance(8)); break;
				case 2: copy[at] = (uint8_t) (0x7c + chance(8)); break;
				case 3: copy[at] = copy[8 + chance((uint32_t) length - 8)]; break;
				case 4: length = chance(20) ? length : at + 1; break;
				case 5: copy[at] = (uint8_t) (chance(0xd3)); break;
				}
			}
			struct WasmHost host = { .functions = functions, .functionCount = 5, .memoryModule = "spectest", .memoryName = "memory",
				.memory = chance(2) ? shared : NULL, .memoryPages = 1, .memoryMax = 1, .tableModule = "spectest", .tableName = "table",
				.tableSize = 10, .tableMax = 20, .pageLimit = 16 };
			char error[200];
			memcpy(now, copy, nowSize = length);
			alarm(5);
			struct Wasm* const w = wasmLoad(copy, length, &host, error, sizeof(error));
			host.memory = host.memory ? plainShared : NULL;
#ifdef COMPILE_ONLY         // (for sanitizers on another processor: the compiled code can't run here)
			if (w) {
				compiled += wasmCompiled(w);
				wasmInterpret(w, true);
			}
#endif
			struct Wasm* const plain = w && wasmCompiled(w) ? wasmLoad(copy, length, &host, error, sizeof(error)) : NULL;
			compiled += plain != NULL;
			if (plain) {
				wasmInterpret(plain, true);
			}
			memcpy(plainShared, shared, sizeof(shared));
			free(copy);
			if (!w) {
				continue;
			}
			loaded++;
			enum WasmTrap const start = wasmReset(w);
			if (plain && wasmReset(plain) != start) {
				different("start", 0);
			}
			if (!start) {
				size_t const stateSize = wasmStateSize(w);
				uint8_t* const state = malloc(stateSize + 1), * const plainState = malloc(stateSize + 1);
				for (uint32_t i = 0; i < w->functionCount && i < 40; i++) {
					static union WasmValue values[2000];
					for (int k = 0; k < 8; k++) {
						values[k].l = chance(3) ? chance(100) : seed;
					}
					const struct Type* const t = &w->types[w->functions[i].type];
					for (uint32_t k = 0; k < t->paramCount; k++) {
						if (wasmIsReference(t->params[k])) {
							values[k].l = chance(w->functionCount + 1);
						}
					}
					ran += both(w, plain, i, values, 20000);
				}
				wasmSaveState(w, state);
				if (plain) {
					wasmSaveState(plain, plainState);
					if (memcmp(state, plainState, stateSize)) {
						different("state", 0);
					}
				}
				for (int k = 0; k < 3 && stateSize; k++) {
					restored += wasmLoadState(w, state, stateSize);
					if (plain) {
						wasmLoadState(plain, state, stateSize);
					}
					state[chance((uint32_t) stateSize)] = (uint8_t) chance(256);
				}
				for (uint32_t i = 0; i < w->functionCount && i < 10; i++) {
					static union WasmValue values[2000];
					memset(values, 0, sizeof(values));
					both(w, plain, i, values, 2000);
				}
				free(state);
				free(plainState);
			}
			wasmFree(w);
			wasmFree(plain);
		}
	}
	printf("%ld modules, %ld passed the checks, %ld ran compiled and interpreted alike, %ld calls ended well, %ld states put back\n", tries, loaded, compiled, ran, restored);
	return 0;
}
