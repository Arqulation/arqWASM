/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

// wasmspec <test.txt>: one of the specification's test files, as tests/wasmspec.py writes it, run on the engine.

#include "wasm/wasm.h"

#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static enum WasmTrap nothing(struct Wasm* w, union WasmValue* args) {
	(void) w, (void) args;
	return WASM_OK;
}

// The table tests join a module to another's functions, which give their own numbers
#define GIVES(n) static enum WasmTrap gives##n(struct Wasm* w, union WasmValue* args) { (void) w; args[0].i = n; return WASM_OK; }
GIVES(0) GIVES(1) GIVES(2) GIVES(3) GIVES(4)

static const struct WasmHostFunction functions[] = {
	{ "a", "ef0", ":i", gives0 }, { "a", "ef1", ":i", gives1 }, { "a", "ef2", ":i", gives2 }, { "a", "ef3", ":i", gives3 }, { "a", "ef4", ":i", gives4 },
	{ "spectest", "print", ":", nothing }, { "spectest", "print_i32", "i:", nothing }, { "spectest", "print_i64", "l:", nothing },
	{ "spectest", "print_f32", "f:", nothing }, { "spectest", "print_f64", "d:", nothing }, { "spectest", "print_i32_f32", "if:", nothing },
	{ "spectest", "print_f64_f64", "dd:", nothing },
};
static const struct WasmHostGlobal globals[] = {
	{ "spectest", "global_i32", WASM_I32, { .l = 666 } }, { "spectest", "global_i64", WASM_I64, { .l = 666 } },
	{ "spectest", "global_f32", WASM_F32, { .l = 0x4426a666 } }, { "spectest", "global_f64", WASM_F64, { .l = 0x4084d4cccccccccd } },
};
static const struct WasmHost host = {
	.functions = functions, .functionCount = sizeof(functions) / sizeof(*functions), .globals = globals, .globalCount = 4,
	.memoryModule = "spectest", .memoryName = "memory", .memoryPages = 1, .memoryMax = 2,
	.tableModule = "spectest", .tableName = "table", .tableSize = 10, .tableMax = 20, .pageLimit = 0x10000,
};

static struct Named {
	char name[128];
	struct Wasm* w;
} modules[256];
static int moduleCount;
static struct Wasm* current;
static char folder[4096];

static void unhex(const char* in, char* out, size_t* length) {
	*length = 0;
	for (; *in && *in != '-' && *length < 4000; in += 2) {
		unsigned v = 0;
		sscanf(in, "%2x", &v);
		out[(*length)++] = (char) v;
	}
}

static struct Wasm* load(const char* file, char* error, size_t size) {
	char path[8192];
	snprintf(path, sizeof(path), "%s/%s", folder, file);
	FILE* const f = fopen(path, "rb");
	if (!f) {
		snprintf(error, size, "unsupported: no file");
		return NULL;
	}
	fseek(f, 0, SEEK_END);
	size_t const length = (size_t) ftell(f);
	rewind(f);
	uint8_t* const data = malloc(length + 1);
	size_t const got = fread(data, 1, length, f);
	fclose(f);
	struct Wasm* const w = wasmLoad(data, got, &host, error, size);
	free(data);
	return w;
}

static enum WasmTrap begin(struct Wasm* w) {
	int64_t fuel = 1ll << 32;
	union WasmValue none[1];
	enum WasmTrap const trap = wasmReset(w);
	return trap || wasmStart(w) < 0 ? trap : wasmCall(w, wasmStart(w), none, &fuel);
}

// Whether a trap is the one the test names, which may say less or more
static bool sameTrap(enum WasmTrap trap, const char* text) {
	char want[256];
	snprintf(want, sizeof(want), "%s", text);
	for (char* p = want; *p; p++) {
		*p = *p == '_' ? ' ' : *p;
	}
	const char* const have = wasmTrapText[trap];
	return !strncmp(want, have, strlen(have)) || !strncmp(want, have, strlen(want)) || (trap == WASM_UNDEFINED_ELEMENT && strstr(want, "undefined"));
}

static union WasmValue parse(const char* t) {
	union WasmValue v = { .l = 0 };
	v.l = t[1] == 'n' ? 0 : strtoull(t + 1, NULL, 10);
	if ((t[0] == 'E' || t[0] == 'F') && t[1] != 'n') {
		v.l++;
	}
	return v;
}

static bool matches(const char* t, union WasmValue v) {
	bool const single = t[0] == 'f';
	if (t[1] == 'c') {
		return single ? (v.i & 0x7fffffff) == 0x7fc00000 : (v.l & 0x7fffffffffffffff) == 0x7ff8000000000000;
	}
	if (t[1] == 'a') {
		return single ? (v.i & 0x7fc00000) == 0x7fc00000 : (v.l & 0x7ff8000000000000) == 0x7ff8000000000000;
	}
	if (t[1] == '?') {
		return v.l != 0;
	}
	return t[0] == 'i' || single ? parse(t).i == v.i : parse(t).l == v.l;
}

int main(int argc, char** argv) {
	FILE* const f = argc > 1 ? fopen(argv[1], "r") : NULL;
	if (!f) {
		return 2;
	}
	snprintf(folder, sizeof(folder), "%s", argv[1]);
	*strrchr(folder, '/') = 0;
	int passed = 0, failed = 0, skipped = 0;
	static char line[0x40000], field[4096];
	while (fgets(line, sizeof(line), f)) {
		const char* words[600];
		int n = 0;
		for (char* t = strtok(line, " \n"); t && n < 600; t = strtok(NULL, " \n")) {
			words[n++] = t;
		}
		if (n < 4) {
			continue;
		}
		char error[256] = "";
		const char* const kind = words[0], * const at = words[1];
		if (!strcmp(kind, "module")) {
			current = load(words[3], error, sizeof(error));
			enum WasmTrap const trap = current ? begin(current) : WASM_OK;
			if (!current && (strstr(error, "unsupported") || strstr(error, "import"))) {
				printf("line %s: skipped: %s\n", at, error);
				skipped++;
			} else if (!current || trap) {
				printf("line %s: a good module refused: %s%s\n", at, error, wasmTrapText[trap]);
				failed++;
			} else {
				passed++;
			}
			// (Modules stay loaded until the end, as later ones may be asked for by name)
			if (moduleCount < 256) {
				snprintf(modules[moduleCount].name, sizeof(modules->name), "%s", words[2]);
				modules[moduleCount++].w = current;
			}
			continue;
		}
		if (!strcmp(kind, "refuse") || !strcmp(kind, "halt")) {
			struct Wasm* const w = load(words[3], error, sizeof(error));
			bool const halts = !strcmp(kind, "halt");
			if (!w && strstr(error, "unsupported")) {
				skipped++;
			} else if (halts ? w && begin(w) : !w) {
				passed++;
			} else if (halts && strstr(error, "import")) {
				skipped++;
			} else {
				printf("line %s: a bad module taken (%s) %s\n", at, words[3], error);
				failed++;
			}
			wasmFree(w);
			continue;
		}
		struct Wasm* w = current;
		if (strcmp(words[2], "-")) {
			w = NULL;
			for (int i = 0; i < moduleCount; i++) {
				w = !strcmp(modules[i].name, words[2]) ? modules[i].w : w;
			}
		}
		if (!w || !strcmp(kind, "skip")) {
			skipped++;
			continue;
		}
		size_t length;
		unhex(words[3], field, &length);
		field[length] = 0;
		static union WasmValue values[1200];
		if (!strcmp(kind, "get")) {
			enum WasmType type;
			bool const good = wasmExportedGlobal(w, field, values, &type) && n > 7 && matches(words[7], values[0]);
			if (!good) {
				printf("line %s: global %s is %" PRIx64 "\n", at, field, values[0].l);
			}
			passed += good, failed += !good;
			continue;
		}
		uint8_t params[1000], results[1000];
		int paramCount = 0, resultCount = 0;
		int const function = wasmExportAny(w, field, length, params, &paramCount, results, &resultCount);
		int const args = atoi(words[5]);
		if (function < 0 || args != paramCount) {
			printf("line %s: no function %s\n", at, field);
			failed++;
			continue;
		}
		for (int i = 0; i < args; i++) {
			values[i] = parse(words[6 + i]);
		}
		int64_t fuel = 1ll << 32;
		enum WasmTrap const trap = wasmCall(w, function, values, &fuel);
		bool good;
		if (strcmp(words[4], "-")) {
			good = trap && sameTrap(trap, words[4]);
		} else {
			int const expected = atoi(words[6 + args]);
			good = !trap && (!strcmp(kind, "do") || expected == resultCount);
			for (int i = 0; good && i < expected; i++) {
				good = matches(words[7 + args + i], values[i]);
			}
		}
		if (!good) {
			printf("line %s: %s gave %s %" PRIx64 ", not %s\n", at, field, wasmTrapText[trap], values[0].l, strcmp(words[4], "-") ? words[4] : n > 7 + args ? words[7 + args] : "");
		}
		passed += good, failed += !good;
	}
	fclose(f);
	for (int i = 0; i < moduleCount; i++) {
		wasmFree(modules[i].w);
	}
	printf("passed %d failed %d skipped %d\n", passed, failed, skipped);
	return failed != 0;
}
