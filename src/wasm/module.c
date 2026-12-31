/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 * Licensed under the GNU General Public License, version 2 or (at your option) any later version: see LICENSE. */

// A module read (the specification's chapter 5, Binary Format) and checked (chapter 3, Validation), joined
// to the host, and started. Anything wrong with it leaves through wasmFail.

#include "jit.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

const char* const wasmTrapText[WASM_TRAPS] = {
	"", "unreachable", "integer divide by zero", "integer overflow", "invalid conversion to integer", "out of bounds memory access",
	"out of bounds table access", "undefined element", "uninitialized element", "indirect call type mismatch", "call stack exhausted",
	"the game ran too long",
};

_Noreturn void wasmFail(struct Wasm* w, const char* format, ...) {
	va_list args;
	va_start(args, format);
	vsnprintf(w->error, w->errorSize, format, args);
	va_end(args);
	longjmp(w->failed, 1);
}

void* wasmRoom(struct Wasm* w, size_t count, size_t each) {
	void* const room = calloc(count ? count : 1, each);
	if (!room) {
		wasmFail(w, "out of memory");
	}
	return room;
}

// --- Numbers and names

uint8_t wasmByte(struct Wasm* w) {
	if (w->p >= w->end) {
		wasmFail(w, "unexpected end");
	}
	return *w->p++;
}

uint64_t wasmUnsigned(struct Wasm* w, int bits) {
	uint64_t v = 0;
	for (int shift = 0;; shift += 7) {
		uint8_t const b = wasmByte(w);
		if (bits - shift < 7 && (b & 0x7f) >> (bits - shift)) {
			wasmFail(w, b & 0x80 ? "integer representation too long" : "integer too large");
		}
		v |= (uint64_t) (b & 0x7f) << shift;
		if (!(b & 0x80)) {
			return v;
		}
		if (shift + 7 >= bits) {
			wasmFail(w, "integer representation too long");
		}
	}
}

int64_t wasmSigned(struct Wasm* w, int bits) {
	uint64_t v = 0;
	for (int shift = 0;; shift += 7) {
		uint8_t const b = wasmByte(w);
		int const left = bits - shift;
		if (left < 7) {
			// The bits past the number's must all be its sign
			uint8_t const past = (uint8_t) ((b & 0x7f) >> (left - 1));
			if (past && past != 0x7f >> (left - 1)) {
				wasmFail(w, b & 0x80 ? "integer representation too long" : "integer too large");
			}
		}
		v |= (uint64_t) (b & 0x7f) << shift;
		if (!(b & 0x80)) {
			int const used = shift + 7;
			return (int64_t) (used < 64 && b & 0x40 ? v | ~0ull << used : v);
		}
		if (shift + 7 >= bits) {
			wasmFail(w, "integer representation too long");
		}
	}
}

static uint32_t u32(struct Wasm* w) { return (uint32_t) wasmUnsigned(w, 32); }

// A count of things that take at least a byte each: more than there are bytes is refused before room is made
static uint32_t count(struct Wasm* w) {
	uint32_t const n = u32(w);
	if (n > (size_t) (w->end - w->p)) {
		wasmFail(w, "unexpected end");
	}
	return n;
}

static bool utf8(const uint8_t* p, uint32_t n) {
	for (uint32_t i = 0; i < n;) {
		uint8_t const b = p[i++];
		int const more = b < 0x80 ? 0 : b >= 0xc2 && b < 0xe0 ? 1 : (b & 0xf0) == 0xe0 ? 2 : b >= 0xf0 && b < 0xf5 ? 3 : -1;
		if (more < 0 || (uint32_t) more > n - i) {
			return false;
		}
		if ((b == 0xe0 && p[i] < 0xa0) || (b == 0xed && p[i] >= 0xa0) || (b == 0xf0 && p[i] < 0x90) || (b == 0xf4 && p[i] >= 0x90)) {
			return false;
		}
		for (int k = 0; k < more; k++) {
			if ((p[i++] & 0xc0) != 0x80) {
				return false;
			}
		}
	}
	return true;
}

static const uint8_t* name(struct Wasm* w, uint32_t* length) {
	uint32_t const n = count(w);
	const uint8_t* const at = w->p;
	if (!utf8(at, n)) {
		wasmFail(w, "malformed UTF-8 encoding");
	}
	w->p += n;
	*length = n;
	return at;
}

static bool named(const uint8_t* at, uint32_t length, const char* name) {
	return name && strlen(name) == length && !memcmp(at, name, length);
}

bool wasmIsReference(uint8_t type) { return type == WASM_FUNCREF || type == WASM_EXTERNREF; }

uint8_t wasmValueType(struct Wasm* w) {
	uint8_t const t = wasmByte(w);
	if (t == 0x7b) {
		wasmFail(w, "unsupported: vectors");
	}
	if ((t < WASM_F64 || t > WASM_I32) && !wasmIsReference(t)) {
		wasmFail(w, t >= 0x63 && t <= 0x74 ? "unsupported: typed references" : "malformed value type");
	}
	return t;
}

static uint8_t referenceType(struct Wasm* w) {
	uint8_t const t = wasmValueType(w);
	if (!wasmIsReference(t)) {
		wasmFail(w, "malformed reference type");
	}
	return t;
}

static void limits(struct Wasm* w, uint32_t* min, uint32_t* max, uint32_t most, const char* what) {
	uint8_t const flags = wasmByte(w);
	if (flags > 1) {
		wasmFail(w, flags < 8 ? "unsupported: shared or 64-bit memories" : "malformed limits flags");
	}
	*min = u32(w);
	*max = flags ? u32(w) : most;
	if (*min > most || *max > most) {
		wasmFail(w, "%s size must be at most %u", what, most);
	}
	if (*min > *max) {
		wasmFail(w, "size minimum must not be greater than maximum");
	}
}

// --- Constant expressions

// Reads one, checks it gives that type, and leaves w->p after it
static struct Expression expression(struct Wasm* w, uint8_t type) {
	struct Expression const e = { w->p };
	uint8_t stack[16];
	int height = 0;
	for (;;) {
		uint8_t const op = wasmByte(w);
		uint8_t t = 0;
		switch (op) {
		case 0x0b:
			if (height != 1 || stack[0] != type) {
				wasmFail(w, "type mismatch in a constant expression");
			}
			return e;
		case 0x23: {
			uint32_t const g = u32(w);
			if (g >= w->globalCount) {
				wasmFail(w, "unknown global %u", g);
			}
			if (w->globals[g].changes) {
				wasmFail(w, "constant expression required");
			}
			t = w->globals[g].type;
			break;
		}
		case 0x41: wasmSigned(w, 32); t = WASM_I32; break;
		case 0x42: wasmSigned(w, 64); t = WASM_I64; break;
		case 0x43: case 0x44:
			if (w->end - w->p < (op == 0x43 ? 4 : 8)) {
				wasmFail(w, "unexpected end");
			}
			w->p += op == 0x43 ? 4 : 8;
			t = op == 0x43 ? WASM_F32 : WASM_F64;
			break;
		case 0x6a: case 0x6b: case 0x6c: case 0x7c: case 0x7d: case 0x7e:
			t = op < 0x70 ? WASM_I32 : WASM_I64;
			if (height < 2 || stack[height - 1] != t || stack[height - 2] != t) {
				wasmFail(w, "type mismatch in a constant expression");
			}
			height -= 2;
			break;
		case 0xd0: t = referenceType(w); break;
		case 0xd2: {
			uint32_t const f = u32(w);
			if (f >= w->functionCount) {
				wasmFail(w, "unknown function %u", f);
			}
			w->functions[f].declared = true;
			t = WASM_FUNCREF;
			break;
		}
		case 0xfb: case 0xfd: wasmFail(w, "unsupported: vectors or typed references");
		default: wasmFail(w, "constant expression required");
		}
		if (height >= (int) sizeof(stack)) {
			wasmFail(w, "unsupported: so long a constant expression");
		}
		stack[height++] = t;
	}
}

static union WasmValue evaluate(struct Wasm* w, struct Expression e) {
	const uint8_t* const p = w->p, * const end = w->end;
	union WasmValue stack[16];
	int height = 0;
	w->p = e.at;
	w->end = w->bytes + w->size;
	for (uint8_t op; (op = wasmByte(w)) != 0x0b;) {
		union WasmValue v = { .l = 0 };
		switch (op) {
		case 0x23: v = w->globalValues[u32(w)]; break;
		case 0x41: v.i = (uint32_t) wasmSigned(w, 32); break;
		case 0x42: v.l = (uint64_t) wasmSigned(w, 64); break;
		case 0x43: memcpy(&v, w->p, 4); w->p += 4; break;
		case 0x44: memcpy(&v, w->p, 8); w->p += 8; break;
		case 0x6a: height -= 2; v.i = stack[height].i + stack[height + 1].i; break;
		case 0x6b: height -= 2; v.i = stack[height].i - stack[height + 1].i; break;
		case 0x6c: height -= 2; v.i = stack[height].i * stack[height + 1].i; break;
		case 0x7c: height -= 2; v.l = stack[height].l + stack[height + 1].l; break;
		case 0x7d: height -= 2; v.l = stack[height].l - stack[height + 1].l; break;
		case 0x7e: height -= 2; v.l = stack[height].l * stack[height + 1].l; break;
		case 0xd0: wasmByte(w); break;
		case 0xd2: v.l = (uint64_t) u32(w) + 1; break;
		}
		stack[height++] = v;
	}
	w->p = p;
	w->end = end;
	return stack[0];
}

// --- The sections

static bool sameType(const struct Type* a, const struct Type* b) {
	return a->paramCount == b->paramCount && a->resultCount == b->resultCount && !memcmp(a->params, b->params, a->paramCount) &&
		!memcmp(a->results, b->results, a->resultCount);
}

static void readTypes(struct Wasm* w) {
	uint32_t const n = count(w);
	w->types = wasmRoom(w, n, sizeof(*w->types));
	w->typeCount = n;
	for (uint32_t i = 0; i < n; i++) {
		struct Type* const t = &w->types[i];
		uint8_t const form = wasmByte(w);
		if (form != 0x60) {
			wasmFail(w, form >= 0x4e && form <= 0x5f ? "unsupported: structures and arrays" : "malformed function type");
		}
		t->paramCount = count(w);
		t->params = wasmRoom(w, t->paramCount, 1);
		for (uint32_t k = 0; k < t->paramCount; k++) {
			t->params[k] = wasmValueType(w);
		}
		t->resultCount = count(w);
		t->results = wasmRoom(w, t->resultCount, 1);
		for (uint32_t k = 0; k < t->resultCount; k++) {
			t->results[k] = wasmValueType(w);
		}
		if (t->paramCount > 1000 || t->resultCount > 1000) {
			wasmFail(w, "unsupported: over 1000 parameters or results");
		}
		// (A hostile module's many types: looked for among the first ones only, which costs a match, never safety)
		t->same = i;
		for (uint32_t k = 0; k < i && k < 4096; k++) {
			if (sameType(t, &w->types[k])) {
				t->same = k;
				break;
			}
		}
	}
}

static void addFunction(struct Wasm* w, struct Function* f, uint32_t type) {
	if (type >= w->typeCount) {
		wasmFail(w, "unknown type %u", type);
	}
	const struct Type* const t = &w->types[type];
	f->type = t->same;
	f->params = f->locals = t->paramCount;
	f->results = t->resultCount;
}

static const struct WasmHostFunction* hostFunction(struct Wasm* w, const uint8_t* module, uint32_t moduleLength, const uint8_t* at, uint32_t length, const struct Type* t) {
	bool known = false;
	for (size_t i = 0; i < w->host.functionCount; i++) {
		const struct WasmHostFunction* const h = &w->host.functions[i];
		if (!named(module, moduleLength, h->module) || !named(at, length, h->name)) {
			continue;
		}
		known = true;
		const char* s = h->signature;
		static const char letters[] = "dfli";   // (from f64's code up)
		uint32_t k = 0;
		while (k < t->paramCount && *s && t->params[k] >= WASM_F64 && *s == letters[t->params[k] - WASM_F64]) {
			k++, s++;
		}
		if (k < t->paramCount || *s++ != ':') {
			continue;
		}
		k = 0;
		while (k < t->resultCount && *s && t->results[k] >= WASM_F64 && *s == letters[t->results[k] - WASM_F64]) {
			k++, s++;
		}
		if (k == t->resultCount && !*s) {
			return h;
		}
	}
	wasmFail(w, "%s %.*s.%.*s", known ? "incompatible import type" : "unknown import", (int) (moduleLength < 60 ? moduleLength : 60), module,
		(int) (length < 60 ? length : 60), at);
}

static void addMemory(struct Wasm* w) {
	if (w->hasMemory) {
		wasmFail(w, "unsupported: multiple memories");
	}
	limits(w, &w->memoryMin, &w->memoryMax, 0x10000, "memory");
	w->hasMemory = true;
}

static void addTable(struct Wasm* w, struct Table* t) {
	t->type = referenceType(w);
	limits(w, &t->min, &t->max, 0xffffffff, "table");
	if (t->min > WASM_TABLE_LIMIT) {
		wasmFail(w, "unsupported: a table of over %d", WASM_TABLE_LIMIT);
	}
}

static void readImports(struct Wasm* w) {
	uint32_t const n = count(w);
	w->functions = wasmRoom(w, n, sizeof(*w->functions));
	w->globals = wasmRoom(w, n, sizeof(*w->globals));
	w->tables = wasmRoom(w, n, sizeof(*w->tables));
	for (uint32_t i = 0; i < n; i++) {
		uint32_t moduleLength, length;
		const uint8_t* const module = name(w, &moduleLength), * const at = name(w, &length);
		uint8_t const kind = wasmByte(w);
		if (kind == 0) {
			struct Function* const f = &w->functions[w->functionCount];
			uint32_t const type = u32(w);
			addFunction(w, f, type);
			f->host = hostFunction(w, module, moduleLength, at, length, &w->types[type]);
			w->importedFunctions = ++w->functionCount;
		} else if (kind == 1) {
			struct Table* const t = &w->tables[w->tableCount++];
			addTable(w, t);
			if (!named(module, moduleLength, w->host.tableModule) || !named(at, length, w->host.tableName)) {
				wasmFail(w, "unknown import");
			}
			if (t->min > w->host.tableSize || t->max < w->host.tableMax || t->type != WASM_FUNCREF) {
				wasmFail(w, "incompatible import type");
			}
			t->min = w->host.tableSize;
			t->max = w->host.tableMax;
		} else if (kind == 2) {
			addMemory(w);
			if (!named(module, moduleLength, w->host.memoryModule) || !named(at, length, w->host.memoryName)) {
				wasmFail(w, "unknown import");
			}
			if (w->memoryMin > w->host.memoryPages || w->memoryMax < w->host.memoryMax) {
				wasmFail(w, "incompatible import type");
			}
			w->memoryMin = w->host.memoryPages;
			w->memoryMax = w->host.memoryMax;
		} else if (kind == 3) {
			struct Global* const g = &w->globals[w->globalCount++];
			g->type = wasmValueType(w);
			uint8_t const changes = wasmByte(w);
			if (changes > 1) {
				wasmFail(w, "malformed mutability");
			}
			const struct WasmHostGlobal* h = NULL;
			for (size_t k = 0; k < w->host.globalCount && !h; k++) {
				h = named(module, moduleLength, w->host.globals[k].module) && named(at, length, w->host.globals[k].name) ? &w->host.globals[k] : NULL;
			}
			if (!h || changes || h->type != (enum WasmType) g->type) {
				wasmFail(w, h ? "incompatible import type" : "unknown import");
			}
			g->imported = true;
			g->given = h->value;
		} else {
			wasmFail(w, kind == 4 ? "unsupported: exceptions" : "malformed import kind");
		}
	}
}

// More room for what a section adds to what was imported
static void* more(struct Wasm* w, void* old, uint32_t have, uint32_t add, size_t each) {
	void* const room = realloc(old, ((size_t) have + add + 1) * each);
	if (!room) {
		wasmFail(w, "out of memory");
	}
	memset((char*) room + have * each, 0, ((size_t) add + 1) * each);
	return room;
}

static void readFunctions(struct Wasm* w) {
	uint32_t const n = count(w);
	w->functions = more(w, w->functions, w->functionCount, n, sizeof(*w->functions));
	for (uint32_t i = 0; i < n; i++) {
		addFunction(w, &w->functions[w->functionCount], u32(w));
		w->functionCount++;
	}
}

static void readTables(struct Wasm* w) {
	uint32_t const n = count(w);
	w->tables = more(w, w->tables, w->tableCount, n, sizeof(*w->tables));
	for (uint32_t i = 0; i < n; i++) {
		if (w->p < w->end && *w->p == 0x40) {
			wasmFail(w, "unsupported: a table with a first value");
		}
		addTable(w, &w->tables[w->tableCount]);
		w->tableCount++;
	}
	if (w->tableCount > 100) {
		wasmFail(w, "unsupported: over 100 tables");
	}
}

static void readGlobals(struct Wasm* w) {
	uint32_t const n = count(w);
	w->globals = more(w, w->globals, w->globalCount, n, sizeof(*w->globals));
	for (uint32_t i = 0; i < n; i++) {
		struct Global* const g = &w->globals[w->globalCount];
		g->type = wasmValueType(w);
		uint8_t const changes = wasmByte(w);
		if (changes > 1) {
			wasmFail(w, "malformed mutability");
		}
		g->changes = changes;
		g->start = expression(w, g->type);
		w->globalCount++;
	}
	if (w->globalCount > 0xffff) {
		wasmFail(w, "unsupported: so many globals");
	}
}

static int byName(const void* a, const void* b) {
	const struct Export* const x = *(const struct Export* const*) a, * const y = *(const struct Export* const*) b;
	int const order = memcmp(x->name, y->name, x->length < y->length ? x->length : y->length);
	return order ? order : (x->length > y->length) - (x->length < y->length);
}

static void readExports(struct Wasm* w) {
	uint32_t const n = count(w);
	w->exports = wasmRoom(w, n, sizeof(*w->exports));
	for (uint32_t i = 0; i < n; i++) {
		struct Export* const e = &w->exports[i];
		e->name = name(w, &e->length);
		e->kind = wasmByte(w);
		e->index = u32(w);
		if (e->kind == 4) {
			wasmFail(w, "unsupported: exceptions");
		}
		if (e->kind > 3) {
			wasmFail(w, "malformed export kind");
		}
		uint32_t const have = e->kind == 0 ? w->functionCount : e->kind == 1 ? w->tableCount : e->kind == 2 ? w->hasMemory : w->globalCount;
		if (e->index >= have) {
			static const char* const kinds[] = { "function", "table", "memory", "global" };
			wasmFail(w, "unknown %s %u", kinds[e->kind], e->index);
		}
		if (e->kind == 0) {
			w->functions[e->index].declared = true;
		}
		w->exportCount++;
	}
	const struct Export** const sorted = wasmRoom(w, n, sizeof(*sorted));
	for (uint32_t i = 0; i < n; i++) {
		sorted[i] = &w->exports[i];
	}
	qsort(sorted, n, sizeof(*sorted), byName);
	bool twice = false;
	for (uint32_t i = 1; i < n; i++) {
		twice |= !byName(&sorted[i - 1], &sorted[i]);
	}
	free(sorted);
	if (twice) {
		wasmFail(w, "duplicate export name");
	}
}

static void readElements(struct Wasm* w) {
	uint32_t const n = count(w);
	w->elements = wasmRoom(w, n, sizeof(*w->elements));
	w->elementCount = n;
	for (uint32_t i = 0; i < n; i++) {
		struct Elements* const e = &w->elements[i];
		uint32_t const flags = u32(w);
		if (flags > 7) {
			wasmFail(w, "malformed elements segment kind");
		}
		e->mode = !(flags & 1) ? 0 : flags & 2 ? 2 : 1;
		e->type = WASM_FUNCREF;
		if (!e->mode) {
			e->table = flags & 2 ? u32(w) : 0;
			if (e->table >= w->tableCount) {
				wasmFail(w, "unknown table %u", e->table);
			}
			e->offset = expression(w, WASM_I32);
		}
		if (flags & 3) {
			if (flags & 4) {
				e->type = referenceType(w);
			} else if (wasmByte(w)) {
				wasmFail(w, "malformed element kind");
			}
		}
		if (!e->mode && w->tables[e->table].type != e->type) {
			wasmFail(w, "type mismatch");
		}
		e->count = count(w);
		if (flags & 4) {
			e->values = wasmRoom(w, e->count, sizeof(*e->values));
			for (uint32_t k = 0; k < e->count; k++) {
				e->values[k] = expression(w, e->type);
			}
		} else {
			e->functions = wasmRoom(w, e->count, sizeof(*e->functions));
			for (uint32_t k = 0; k < e->count; k++) {
				e->functions[k] = u32(w);
				if (e->functions[k] >= w->functionCount) {
					wasmFail(w, "unknown function %u", e->functions[k]);
				}
				w->functions[e->functions[k]].declared = true;
			}
		}
	}
}

static void readCode(struct Wasm* w) {
	uint32_t const n = count(w);
	if (n != w->functionCount - w->importedFunctions) {
		wasmFail(w, "function and code section have inconsistent lengths");
	}
	const uint8_t* const sectionEnd = w->end;
	for (uint32_t i = 0; i < n; i++) {
		uint32_t const size = count(w);
		const uint8_t* const end = w->p + size;
		w->end = end;
		wasmTranslate(w, &w->functions[w->importedFunctions + i], end);
		w->end = sectionEnd;
	}
	for (uint32_t i = w->importedFunctions; i < w->functionCount; i++) {
		w->functions[i].code = w->code + w->functions[i].codeAt;
	}
}

static void readData(struct Wasm* w) {
	uint32_t const n = count(w);
	if (w->dataCounted && n != w->dataCount) {
		wasmFail(w, "data count and data section have inconsistent lengths");
	}
	w->data = wasmRoom(w, n, sizeof(*w->data));
	w->dataCount = n;
	for (uint32_t i = 0; i < n; i++) {
		struct Data* const d = &w->data[i];
		uint32_t const flags = u32(w);
		if (flags > 2) {
			wasmFail(w, "malformed data segment kind");
		}
		d->passive = flags == 1;
		uint32_t const memory = flags == 2 ? u32(w) : 0;
		if (!d->passive) {
			if (memory || !w->hasMemory) {
				wasmFail(w, "unknown memory %u", memory);
			}
			d->offset = expression(w, WASM_I32);
		}
		d->size = count(w);
		d->bytes = w->p;
		w->p += d->size;
	}
}

static void readModule(struct Wasm* w) {
	if (w->size < 8 || memcmp(w->bytes, "\0asm", 4)) {
		wasmFail(w, "magic header not detected");
	}
	if (memcmp(w->bytes + 4, "\1\0\0\0", 4)) {
		wasmFail(w, "unknown binary version");
	}
	w->p += 8;
	// The sections' order: data count (12) comes between elements and code
	static const uint8_t order[13] = { 0, 1, 2, 3, 4, 5, 7, 8, 9, 10, 12, 13, 11 };
	const uint8_t* const end = w->end;
	int last = 0;
	bool code = false, data = false;
	while (w->p < end) {
		uint8_t const id = wasmByte(w);
		uint32_t const size = count(w);
		if (id > 12) {
			wasmFail(w, id == 13 ? "unsupported: exceptions" : "malformed section id");
		}
		w->end = w->p + size;
		if (id && order[id] <= last) {
			wasmFail(w, "unexpected content after last section");
		}
		last = id ? order[id] : last;
		uint32_t length;
		switch (id) {
		case 0: name(w, &length); w->p = w->end; break;
		case 1: readTypes(w); break;
		case 2: readImports(w); break;
		case 3: readFunctions(w); break;
		case 4: readTables(w); break;
		case 5:
			for (uint32_t n = count(w); n; n--) {
				addMemory(w);
				w->ownMemory = true;
			}
			break;
		case 6: readGlobals(w); break;
		case 7: readExports(w); break;
		case 8: {
			uint32_t const f = u32(w);
			if (f >= w->functionCount) {
				wasmFail(w, "unknown function %u", f);
			}
			if (w->functions[f].params || w->functions[f].results) {
				wasmFail(w, "start function");
			}
			w->start = f;
			break;
		}
		case 9: readElements(w); break;
		case 10: readCode(w); code = true; break;
		case 11: readData(w); data = true; break;
		case 12: w->dataCount = u32(w); w->dataCounted = true; break;
		}
		if (w->p != w->end) {
			wasmFail(w, "section size mismatch");
		}
		w->end = end;
	}
	if (!code && w->functionCount != w->importedFunctions) {
		wasmFail(w, "function and code section have inconsistent lengths");
	}
	if (!data && w->dataCounted && w->dataCount) {
		wasmFail(w, "data count and data section have inconsistent lengths");
	}
}

// False when something was wrong, which w->error then says
static bool load(struct Wasm* w, const uint8_t* data, size_t size) {
	if (setjmp(w->failed)) {
		return false;
	}
	if (size > 0x4000000) {
		wasmFail(w, "unsupported: a module of over 64 MB");
	}
	w->bytes = wasmRoom(w, size, 1);
	memcpy(w->bytes, data, size);
	w->size = size;
	w->p = w->bytes;
	w->end = w->bytes + size;
	readModule(w);

	w->globalValues = w->globalCount <= WASM_NEAR ? w->nearGlobals : wasmRoom(w, w->globalCount, sizeof(*w->globalValues));
	w->dataDropped = wasmRoom(w, w->dataCount, sizeof(bool));
	w->elementsDropped = wasmRoom(w, w->elementCount, sizeof(bool));
	w->stack = wasmRoom(w, WASM_STACK + WASM_PAST, sizeof(*w->stack));
	w->calls = wasmRoom(w, WASM_CALLS, sizeof(*w->calls));
	for (uint32_t i = 0; i < w->tableCount; i++) {
		struct Table* const t = &w->tables[i];
		t->room = w->tablesChange ? (t->max < WASM_TABLE_LIMIT ? t->max : WASM_TABLE_LIMIT) : t->min;
		t->elements = wasmRoom(w, t->room, sizeof(*t->elements));
	}
	if (w->host.memory) {
		w->memory = w->host.memory;
		w->pages = w->host.memoryPages;
		w->ownMemory = false;
	}
	return true;
}

bool wasmCompiled(const struct Wasm* w) { return w->jit && !w->interpret; }
void wasmInterpret(struct Wasm* w, bool on) { w->interpret = on; }

struct Wasm* wasmLoad(const uint8_t* data, size_t size, const struct WasmHost* host, char* error, size_t errorSize) {
	struct Wasm* const w = calloc(1, sizeof(*w));
	if (!w) {
		snprintf(error, errorSize, "out of memory");
		return NULL;
	}
	w->host = *host;
	w->error = error;
	w->errorSize = errorSize;
	w->start = WASM_NO_FUNCTION;
	if (!load(w, data, size)) {
		wasmFree(w);
		return NULL;
	}
	if (w->hasMemory && w->host.memory) {
		// (What the host gives is all there is, whatever size the module says its own has)
		w->memoryMin = w->memoryMax = w->host.memoryPages;
	}
	wasmJitCompile(w);
	wasmJoin(w);
	return w;
}

void wasmFree(struct Wasm* w) {
	if (!w) {
		return;
	}
	for (uint32_t i = 0; w->types && i < w->typeCount; i++) {
		free(w->types[i].params);
		free(w->types[i].results);
	}
	for (uint32_t i = 0; w->tables && i < w->tableCount; i++) {
		free(w->tables[i].elements);
	}
	for (uint32_t i = 0; w->elements && i < w->elementCount; i++) {
		free(w->elements[i].values);
		free(w->elements[i].functions);
	}
	wasmJitFree(w);
	if (w->memory != w->host.memory) {
		free(w->memory);
	}
	free(w->types);
	free(w->functions);
	free(w->globals);
	free(w->tables);
	free(w->data);
	free(w->elements);
	free(w->exports);
	free(w->code);
	if (w->globalValues != w->nearGlobals) {
		free(w->globalValues);
	}
	free(w->dataDropped);
	free(w->elementsDropped);
	free(w->stack);
	free(w->calls);
	free(w->bytes);
	free(w);
}

// --- Starting

enum WasmTrap wasmReset(struct Wasm* w) {
	for (uint32_t i = 0; i < w->globalCount; i++) {
		w->globalValues[i] = w->globals[i].imported ? w->globals[i].given : evaluate(w, w->globals[i].start);
	}
	for (uint32_t i = 0; i < w->tableCount; i++) {
		w->tables[i].size = w->tables[i].min;
		memset(w->tables[i].elements, 0, w->tables[i].room * sizeof(*w->tables[i].elements));
	}
	memset(w->dataDropped, 0, w->dataCount * sizeof(bool));
	memset(w->elementsDropped, 0, w->elementCount * sizeof(bool));
	if (w->hasMemory && !w->host.memory) {
		free(w->memory);
		w->pages = w->memoryMin;
		w->memory = w->pages <= w->host.pageLimit || w->pages <= 1 ? calloc((size_t) w->pages * WASM_PAGE + 1, 1) : NULL;
		if (!w->memory) {
			w->pages = 0;
			return WASM_MEMORY_BOUNDS;
		}
	}
	for (uint32_t i = 0; i < w->elementCount; i++) {
		const struct Elements* const e = &w->elements[i];
		if (!e->mode) {
			enum WasmTrap const trap = wasmTableInit(w, e->table, i, evaluate(w, e->offset).i, 0, e->count);
			if (trap) {
				return trap;
			}
		}
		w->elementsDropped[i] = e->mode != 1;
	}
	for (uint32_t i = 0; i < w->dataCount; i++) {
		const struct Data* const d = &w->data[i];
		if (!d->passive) {
			enum WasmTrap const trap = wasmMemoryInit(w, i, evaluate(w, d->offset).i, 0, d->size);
			if (trap) {
				return trap;
			}
		}
		w->dataDropped[i] = !d->passive;
	}
	return WASM_OK;
}

enum WasmTrap wasmMemoryInit(struct Wasm* w, uint32_t segment, uint32_t to, uint32_t from, uint32_t count) {
	const struct Data* const d = &w->data[segment];
	uint32_t const size = w->dataDropped[segment] ? 0 : d->size;
	if ((uint64_t) from + count > size || (uint64_t) to + count > (uint64_t) w->pages * WASM_PAGE) {
		return WASM_MEMORY_BOUNDS;
	}
	if (count) {
		memcpy(w->memory + to, d->bytes + from, count);
	}
	return WASM_OK;
}

enum WasmTrap wasmTableInit(struct Wasm* w, uint32_t table, uint32_t segment, uint32_t to, uint32_t from, uint32_t count) {
	const struct Elements* const e = &w->elements[segment];
	struct Table* const t = &w->tables[table];
	uint32_t const size = w->elementsDropped[segment] ? 0 : e->count;
	if ((uint64_t) from + count > size || (uint64_t) to + count > t->size) {
		return WASM_TABLE_BOUNDS;
	}
	for (uint32_t i = 0; i < count; i++) {
		t->elements[to + i] = e->values ? (uint32_t) evaluate(w, e->values[from + i]).l : e->functions[from + i] + 1;
	}
	return WASM_OK;
}

uint32_t wasmTableGrow(struct Wasm* w, uint32_t table, uint32_t by, uint32_t value) {
	struct Table* const t = &w->tables[table];
	uint32_t const before = t->size;
	if (by > t->room - before) {
		return 0xffffffff;
	}
	for (uint32_t i = 0; i < by; i++) {
		t->elements[before + i] = value;
	}
	t->size += by;
	return before;
}

uint32_t wasmMemoryGrow(struct Wasm* w, uint32_t by) {
	uint32_t const before = w->pages;
	uint32_t const most = w->host.memory ? before : w->memoryMax < w->host.pageLimit ? w->memoryMax : w->host.pageLimit;
	if (!by) {
		return before;
	}
	if (before > most || by > most - before) {
		return 0xffffffff;
	}
	uint8_t* const memory = realloc(w->memory, (size_t) (before + by) * WASM_PAGE + 1);
	if (!memory) {
		return 0xffffffff;
	}
	memset(memory + (size_t) before * WASM_PAGE, 0, (size_t) by * WASM_PAGE);
	w->memory = memory;
	w->pages = before + by;
	return before;
}

// --- What the host asks

int wasmStart(const struct Wasm* w) { return (int) w->start; }

static const struct Export* find(const struct Wasm* w, const char* name, size_t length, uint8_t kind) {
	for (uint32_t i = 0; i < w->exportCount; i++) {
		const struct Export* const e = &w->exports[i];
		if (e->kind == kind && e->length == length && !memcmp(e->name, name, length)) {
			return e;
		}
	}
	return NULL;
}

int wasmExportAny(const struct Wasm* w, const char* name, size_t length, uint8_t* params, int* paramCount, uint8_t* results, int* resultCount) {
	const struct Export* const e = find(w, name, length, 0);
	if (!e) {
		return WASM_NO_FUNCTION;
	}
	const struct Type* const t = &w->types[w->functions[e->index].type];
	*paramCount = (int) t->paramCount;
	*resultCount = (int) t->resultCount;
	memcpy(params, t->params, t->paramCount);
	memcpy(results, t->results, t->resultCount);
	return (int) e->index;
}

int wasmExport(const struct Wasm* w, const char* name, const char* signature) {
	const struct Export* const e = find(w, name, strlen(name), 0);
	if (!e) {
		return WASM_NO_FUNCTION;
	}
	const struct Type* const t = &w->types[w->functions[e->index].type];
	const char* const colon = strchr(signature, ':');
	static const char letters[] = "dfli";
	bool good = (size_t) (colon - signature) == t->paramCount && strlen(colon + 1) == t->resultCount;
	for (uint32_t i = 0; good && i < t->paramCount; i++) {
		good = t->params[i] >= WASM_F64 && signature[i] == letters[t->params[i] - WASM_F64];
	}
	for (uint32_t i = 0; good && i < t->resultCount; i++) {
		good = t->results[i] >= WASM_F64 && colon[1 + i] == letters[t->results[i] - WASM_F64];
	}
	return good ? (int) e->index : WASM_NO_FUNCTION;
}

bool wasmExportedGlobal(const struct Wasm* w, const char* name, union WasmValue* value, enum WasmType* type) {
	const struct Export* const e = find(w, name, strlen(name), 3);
	if (e) {
		*value = w->globalValues[e->index];
		*type = w->globals[e->index].type;
	}
	return e != NULL;
}

void* wasmUser(const struct Wasm* w) { return w->host.user; }

uint8_t* wasmMemory(const struct Wasm* w, size_t* size) {
	*size = (size_t) w->pages * WASM_PAGE;
	return w->memory;
}

bool wasmSpend(struct Wasm* w, int64_t fuel) { return (w->fuel -= fuel) >= 0; }

// --- States: the globals that change, the tables if anything changes them, and the segments dropped

static void put(uint8_t** p, uint64_t v, int bytes) {
	for (int i = 0; i < bytes; i++) {
		*(*p)++ = (uint8_t) (v >> i * 8);
	}
}

static uint64_t take(const uint8_t** p, int bytes) {
	uint64_t v = 0;
	for (int i = 0; i < bytes; i++) {
		v |= (uint64_t) *(*p)++ << i * 8;
	}
	return v;
}

size_t wasmStateSize(const struct Wasm* w) {
	size_t size = w->dataCount + w->elementCount;
	for (uint32_t i = 0; i < w->globalCount; i++) {
		size += w->globals[i].changes ? 8 : 0;
	}
	for (uint32_t i = 0; w->tablesChange && i < w->tableCount; i++) {
		size += 4 + (size_t) w->tables[i].room * 4;
	}
	return size;
}

void wasmSaveState(const struct Wasm* w, uint8_t* p) {
	for (uint32_t i = 0; i < w->globalCount; i++) {
		if (w->globals[i].changes) {
			put(&p, w->globalValues[i].l, 8);
		}
	}
	for (uint32_t i = 0; w->tablesChange && i < w->tableCount; i++) {
		put(&p, w->tables[i].size, 4);
		for (uint32_t k = 0; k < w->tables[i].room; k++) {
			put(&p, w->tables[i].elements[k], 4);
		}
	}
	for (uint32_t i = 0; i < w->dataCount; i++) {
		*p++ = w->dataDropped[i];
	}
	for (uint32_t i = 0; i < w->elementCount; i++) {
		*p++ = w->elementsDropped[i];
	}
}

// Reads it twice: the first time only to check it
bool wasmLoadState(struct Wasm* w, const uint8_t* in, size_t size) {
	if (size < wasmStateSize(w)) {
		return false;
	}
	for (int keep = 0; keep < 2; keep++) {
		const uint8_t* p = in;
		for (uint32_t i = 0; i < w->globalCount; i++) {
			if (!w->globals[i].changes) {
				continue;
			}
			uint64_t const v = take(&p, 8);
			uint8_t const type = w->globals[i].type;
			if ((type == WASM_FUNCREF && v > w->functionCount) || ((type == WASM_I32 || type == WASM_F32) && v >> 32)) {
				return false;
			}
			if (keep) {
				w->globalValues[i].l = v;
			}
		}
		for (uint32_t i = 0; w->tablesChange && i < w->tableCount; i++) {
			struct Table* const t = &w->tables[i];
			uint32_t const length = (uint32_t) take(&p, 4);
			if (length < t->min || length > t->room) {
				return false;
			}
			if (keep) {
				t->size = length;
			}
			for (uint32_t k = 0; k < t->room; k++) {
				uint32_t const v = (uint32_t) take(&p, 4);
				if (t->type == WASM_FUNCREF && v > w->functionCount) {
					return false;
				}
				if (keep) {
					t->elements[k] = v;
				}
			}
		}
		for (uint32_t i = 0; keep && i < w->dataCount; i++) {
			w->dataDropped[i] = *p++ != 0;
		}
		for (uint32_t i = 0; keep && i < w->elementCount; i++) {
			w->elementsDropped[i] = *p++ != 0;
		}
	}
	return true;
}
