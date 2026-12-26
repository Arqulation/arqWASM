/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 * Licensed under the GNU General Public License, version 2 or (at your option) any later version: see LICENSE. */
#include "w4.h"
#include "wasm/wasm.h"

#include <math.h>
#include <stdio.h>
#include <string.h>

// The game's memory is little-endian, whatever the computer is
static void put16(uint8_t* p, uint32_t v) {
	p[0] = (uint8_t) v;
	p[1] = (uint8_t) (v >> 8);
}

static void put32(uint8_t* p, uint32_t v) {
	put16(p, v);
	put16(p + 2, v >> 16);
}

static uint32_t get16(const uint8_t* p) { return p[0] | (uint32_t) p[1] << 8; }
static uint32_t get32(const uint8_t* p) { return get16(p) | get16(p + 2) << 16; }

// --- What the console gives its games

static struct W4* console(struct Wasm* w) { return wasmUser(w); }
static enum WasmTrap unless(bool good) { return good ? WASM_OK : WASM_TOO_LONG; }

#define GIVEN(name) static enum WasmTrap name(struct Wasm* w, union WasmValue* a)
#define N(which) ((int32_t) a[which].i)

GIVEN(blit) {
	struct W4Sprite const s = { .at = a[0].i, .x = N(1), .y = N(2), .width = N(3), .height = N(4), .stride = N(3), .flags = a[5].i };
	w4Blit(console(w), &s);
	return unless(wasmSpend(w, 100));
}

// A game may have it without the flags, which browsers then take as none
GIVEN(blitPlain) {
	struct W4Sprite const s = { .at = a[0].i, .x = N(1), .y = N(2), .width = N(3), .height = N(4), .stride = N(3) };
	w4Blit(console(w), &s);
	return unless(wasmSpend(w, 100));
}

GIVEN(blitSub) {
	struct W4Sprite const s = { .at = a[0].i, .x = N(1), .y = N(2), .width = N(3), .height = N(4), .sourceX = N(5), .sourceY = N(6), .stride = N(7), .flags = a[8].i };
	w4Blit(console(w), &s);
	return unless(wasmSpend(w, 100));
}

GIVEN(line) { return unless(w4Line(console(w), N(0), N(1), N(2), N(3))); }
GIVEN(oval) { return unless(w4Oval(console(w), N(0), N(1), N(2), N(3))); }
GIVEN(text) { return unless(w4Text(console(w), a[0].i, -1, 1, N(1), N(2))); }
GIVEN(textUtf8) { return unless(w4Text(console(w), a[0].i, N(1) < 0 ? 0 : N(1), 1, N(2), N(3))); }
GIVEN(textUtf16) { return unless(w4Text(console(w), a[0].i, N(1) < 0 ? 0 : N(1), 2, N(2), N(3))); }

GIVEN(hline) {
	w4HLine(console(w), N(0), N(1), N(2));
	return WASM_OK;
}

GIVEN(vline) {
	w4VLine(console(w), N(0), N(1), N(2));
	return WASM_OK;
}

GIVEN(rect) {
	w4Rect(console(w), N(0), N(1), N(2), N(3));
	return unless(wasmSpend(w, 20));
}

GIVEN(tone) {
	w4Tone(&console(w)->sound, a[0].i, a[1].i, a[2].i, a[3].i);
	return WASM_OK;
}

GIVEN(diskr) {
	struct W4* const c = console(w);
	uint32_t const have = get16(c->disk.size) < W4_DISK ? get16(c->disk.size) : W4_DISK, at = a[0].i;
	uint32_t const n = a[1].i < have ? a[1].i : have;
	if (N(1) < 0 || (uint64_t) at + n > W4_MEMORY) {
		return WASM_MEMORY_BOUNDS;
	}
	memcpy(c->memory + at, c->disk.data, n);
	a[0].i = n;
	return WASM_OK;
}

GIVEN(diskw) {
	struct W4* const c = console(w);
	uint32_t const at = a[0].i, n = a[1].i < W4_DISK ? a[1].i : W4_DISK;
	if (N(1) < 0 || (uint64_t) at + n > W4_MEMORY) {
		return WASM_MEMORY_BOUNDS;
	}
	memcpy(c->disk.data, c->memory + at, n);
	put16(c->disk.size, n);
	a[0].i = n;
	return WASM_OK;
}

// A line for the game's developer, as it is put together
struct Line {
	char text[512];
	size_t length;
};

static void add(struct Line* l, unsigned c) {
	if (l->length < sizeof(l->text) - 1) {
		l->text[l->length++] = c >= 32 && c < 127 ? (char) c : c == '\n' || c == '\t' ? ' ' : '?';
	}
}

static void addText(struct Line* l, const struct W4* c, uint32_t at, uint32_t most, int letterSize) {
	for (; most >= (uint32_t) letterSize && at < W4_MEMORY && c->memory[at] && l->length < sizeof(l->text) - 1; at += (uint32_t) letterSize, most -= (uint32_t) letterSize) {
		add(l, c->memory[at]);
	}
}

static enum WasmTrap say(struct Wasm* w, uint32_t at, uint32_t most, int letterSize) {
	const struct W4* const c = console(w);
	if (c->trace) {
		struct Line l = { .length = 0 };
		addText(&l, c, at, most, letterSize);
		l.text[l.length] = 0;
		c->trace(l.text);
	}
	return unless(wasmSpend(w, 1000));
}

GIVEN(trace) { return say(w, a[0].i, W4_MEMORY, 1); }
GIVEN(traceUtf8) { return say(w, a[0].i, a[1].i, 1); }
GIVEN(traceUtf16) { return say(w, a[0].i, a[1].i, 2); }

GIVEN(tracef) {
	const struct W4* const c = console(w);
	if (!c->trace) {
		return unless(wasmSpend(w, 1000));
	}
	struct Line l = { .length = 0 };
	uint32_t from = a[1].i;
	for (uint32_t at = a[0].i; at < W4_MEMORY && c->memory[at] && l.length < sizeof(l.text) - 1; at++) {
		if (c->memory[at] != '%') {
			add(&l, c->memory[at]);
			continue;
		}
		int const kind = ++at < W4_MEMORY ? c->memory[at] : 0;
		uint32_t const size = kind == 'f' ? 8 : kind == 'c' || kind == 'd' || kind == 'x' || kind == 's' ? 4 : 0;
		if (!kind || (uint64_t) from + size > W4_MEMORY) {
			break;
		}
		char number[64] = "";
		union WasmValue v = { .l = 0 };
		memcpy(&v, c->memory + from, size);
		from += size;
		switch (kind) {
		case '%': add(&l, '%'); break;
		case 'c': add(&l, v.i & 0xff); break;
		case 'd': snprintf(number, sizeof(number), "%d", (int) v.i); break;
		case 'x': snprintf(number, sizeof(number), "%x", (unsigned) v.i); break;
		case 'f': snprintf(number, sizeof(number), "%g", v.d); break;
		case 's': addText(&l, c, v.i, W4_MEMORY, 1); break;
		default: add(&l, '%'); add(&l, (unsigned) kind);
		}
		for (const char* p = number; *p; p++) {
			add(&l, (unsigned char) *p);
		}
	}
	l.text[l.length] = 0;
	c->trace(l.text);
	return unless(wasmSpend(w, 1000));
}

static const struct WasmHostFunction given[] = {
	{ "env", "blit", "iiiiii:", blit }, { "env", "blit", "iiiii:", blitPlain }, { "env", "blitSub", "iiiiiiiii:", blitSub }, { "env", "line", "iiii:", line },
	{ "env", "hline", "iii:", hline }, { "env", "vline", "iii:", vline }, { "env", "oval", "iiii:", oval }, { "env", "rect", "iiii:", rect },
	{ "env", "text", "iii:", text }, { "env", "textUtf8", "iiii:", textUtf8 }, { "env", "textUtf16", "iiii:", textUtf16 },
	{ "env", "tone", "iiii:", tone }, { "env", "diskr", "ii:i", diskr }, { "env", "diskw", "ii:i", diskw },
	{ "env", "trace", "i:", trace }, { "env", "traceUtf8", "ii:", traceUtf8 }, { "env", "traceUtf16", "ii:", traceUtf16 }, { "env", "tracef", "ii:", tracef },
};

// --- The game

bool w4Load(struct W4* w, const uint8_t* data, size_t size) {
	struct WasmHost const host = {
		.functions = given, .functionCount = sizeof(given) / sizeof(*given),
		.memoryModule = "env", .memoryName = "memory", .memory = w->memory, .memoryPages = 1, .memoryMax = 1, .user = w,
	};
	w4Unload(w);
	w->game = wasmLoad(data, size, &host, w->why, sizeof(w->why));
	return w->game != NULL;
}

void w4Unload(struct W4* w) {
	wasmFree(w->game);
	w->game = NULL;
}

void w4Interpret(struct W4* w, bool on) {
	if (w->game) {
		wasmInterpret(w->game, on);
	}
}

// Runs one of the game's functions, which take nothing; what one gives is of no use
static void run(struct W4* w, int function, const char* what) {
	static union WasmValue none[1000];
	int64_t fuel = W4_FUEL;
	enum WasmTrap const trap = function == WASM_NO_FUNCTION || w->stopped ? WASM_OK : wasmCall(w->game, function, none, &fuel);
	w->most = W4_FUEL - fuel > w->most ? W4_FUEL - fuel : w->most;
	if (trap) {
		w->stopped = true;
		snprintf(w->why, sizeof(w->why), "%s: %s", what, wasmTrapText[trap]);
	}
}

static int exported(const struct W4* w, const char* name) {
	uint8_t params[1000], results[1000];
	int paramCount = 0, resultCount = 0;
	int const function = wasmExportAny(w->game, name, strlen(name), params, &paramCount, results, &resultCount);
	return paramCount ? WASM_NO_FUNCTION : function;
}

void w4Power(struct W4* w) {
	static const uint32_t palette[4] = { 0xe0f8cf, 0x86c06c, 0x306850, 0x071821 };
	memset(w->memory, 0, sizeof(w->memory));
	for (int i = 0; i < 4; i++) {
		put32(w->memory + W4_AT_PALETTE + i * 4, palette[i]);
	}
	put16(w->memory + W4_AT_DRAW_COLORS, 0x1203);
	put16(w->memory + W4_AT_MOUSE_X, W4_NO_MOUSE);
	put16(w->memory + W4_AT_MOUSE_Y, W4_NO_MOUSE);
	memset(w->samples, 0, sizeof(w->samples));
	w4SoundPower(&w->sound);
	w->started = w->stopped = false;
	w->why[0] = 0;
	if (!w->game) {
		return;
	}
	w->start = exported(w, "start");
	w->update = exported(w, "update");
	enum WasmTrap const trap = wasmReset(w->game);
	if (trap) {
		w->stopped = true;
		snprintf(w->why, sizeof(w->why), "its data: %s", wasmTrapText[trap]);
	}
	// What a compiler's own start code is called, all before the game's start()
	run(w, wasmStart(w->game), "start section");
	run(w, exported(w, "_start"), "_start");
	run(w, exported(w, "_initialize"), "_initialize");
}

static void giveInput(struct W4* w) {
	uint8_t* const m = w->memory;
	memcpy(m + W4_AT_PADS, w->input.pads, W4_PLAYERS);
	put16(m + W4_AT_MOUSE_X, (uint16_t) w->input.mouseX);
	put16(m + W4_AT_MOUSE_Y, (uint16_t) w->input.mouseY);
	m[W4_AT_MOUSE_BUTTONS] = w->input.mouseButtons;
}

static void showPicture(struct W4* w) {
	uint32_t colours[4];
	for (int i = 0; i < 4; i++) {
		colours[i] = get32(w->memory + W4_AT_PALETTE + i * 4) & 0xffffff;
	}
	uint32_t* out = w->picture;
	for (int i = 0; i < W4_PICTURE_SIZE; i++) {
		uint8_t const four = w->memory[W4_AT_PICTURE + i];
		*out++ = colours[four & 3];
		*out++ = colours[four >> 2 & 3];
		*out++ = colours[four >> 4 & 3];
		*out++ = colours[four >> 6];
	}
}

void w4RunFrame(struct W4* w) {
	if (w->stopped) {
		// (The last picture stays, in silence)
		memset(w->samples, 0, sizeof(w->samples));
		showPicture(w);
		return;
	}
	giveInput(w);
	if (!w->started) {
		w->started = true;
		run(w, w->start, "start");
	} else if (!(w->memory[W4_AT_FLAGS] & W4_KEEP_PICTURE)) {
		w4Clear(w);
	}
	run(w, w->update, "update");
	w->sound.ticks++;
	w4Samples(&w->sound, w->samples, W4_FRAME_SAMPLES);
	showPicture(w);
}

// --- States: a header, the memory, the disk, the sound, and the engine's part

static const uint8_t stateHeader[8] = { 'a', 'r', 'q', 'W', '4', 0, 0, 2 };
enum { CHANNEL_SIZE = 4 * 4 + 6 * 8 + 4 * 2 + 1 };
enum { FIXED_SIZE = sizeof(stateHeader) + W4_MEMORY + sizeof(struct W4Disk) + 4 * CHANNEL_SIZE + 2 * 8 + 2 };

// Goes through the numbers of a state one way or the other
struct Pass {
	uint8_t* out;
	const uint8_t* in;
};

static uint64_t number(struct Pass* p, uint64_t v, int bytes) {
	uint64_t back = 0;
	for (int i = 0; i < bytes; i++) {
		if (p->out) {
			*p->out++ = (uint8_t) (v >> i * 8);
		} else {
			back |= (uint64_t) *p->in++ << i * 8;
		}
	}
	return p->out ? v : back;
}

static float single(struct Pass* p, float v) {
	union WasmValue bits = { .f = v };
	bits.i = (uint32_t) number(p, bits.i, 4);
	return bits.f;
}

static void soundPass(struct Pass* p, struct W4Sound* s) {
	for (int i = 0; i < 4; i++) {
		struct W4Channel* const c = &s->channels[i];
		c->from = single(p, c->from);
		c->to = single(p, c->to);
		c->phase = single(p, c->phase);
		c->duty = single(p, c->duty);
		c->start = number(p, c->start, 8);
		c->attack = number(p, c->attack, 8);
		c->decay = number(p, c->decay, 8);
		c->sustain = number(p, c->sustain, 8);
		c->release = number(p, c->release, 8);
		c->endTick = number(p, c->endTick, 8);
		c->sustainVolume = (int16_t) number(p, (uint16_t) c->sustainVolume, 2);
		c->peakVolume = (int16_t) number(p, (uint16_t) c->peakVolume, 2);
		c->seed = (uint16_t) number(p, c->seed, 2);
		c->random = (int16_t) number(p, (uint16_t) c->random, 2);
		c->pan = (uint8_t) number(p, c->pan, 1);
	}
	s->time = number(p, s->time, 8);
	s->ticks = number(p, s->ticks, 8);
}

// Whether a sound is one the console could be making: its times in order, and no number that can't be worked with
static bool soundGood(const struct W4Sound* s) {
	bool good = true;
	for (int i = 0; i < 4; i++) {
		const struct W4Channel* const c = &s->channels[i];
		good = good && c->from >= 0 && c->from < 1e9f && c->to >= 0 && c->to < 1e9f && fabsf(c->phase) < 1e15f && c->duty >= 0 && c->duty <= 0.5f;
		good = good && (i > 1 || c->duty > 0.1f || !c->release) && (i < 3 || c->seed);
		good = good && c->start <= s->time && c->start <= c->attack && c->attack <= c->decay && c->decay <= c->sustain && c->sustain <= c->release;
		good = good && c->sustainVolume >= 0 && c->sustainVolume <= 0x2000 && c->peakVolume >= 0 && c->peakVolume <= 0x2000;
		good = good && c->pan <= 3 && c->random >= -1 && c->random <= 1;
	}
	return good;
}

size_t w4StateSize(const struct W4* w) { return FIXED_SIZE + (w->game ? wasmStateSize(w->game) : 0); }

void w4SaveState(const struct W4* w, uint8_t* out) {
	memcpy(out, stateHeader, sizeof(stateHeader));
	out += sizeof(stateHeader);
	memcpy(out, w->memory, W4_MEMORY);
	out += W4_MEMORY;
	memcpy(out, &w->disk, sizeof(w->disk));
	struct Pass p = { .out = out + sizeof(w->disk) };
	struct W4Sound sound = w->sound;
	soundPass(&p, &sound);
	*p.out++ = w->started;
	*p.out++ = w->stopped;
	if (w->game) {
		wasmSaveState(w->game, p.out);
	}
}

bool w4LoadState(struct W4* w, const uint8_t* in, size_t size) {
	if (size < w4StateSize(w) || memcmp(in, stateHeader, sizeof(stateHeader))) {
		return false;
	}
	const uint8_t* const memory = in + sizeof(stateHeader), * const disk = memory + W4_MEMORY;
	struct W4Sound sound = { .time = 0 };
	struct Pass p = { .in = disk + sizeof(w->disk) };
	soundPass(&p, &sound);
	if (get16(disk) > W4_DISK || !soundGood(&sound) || p.in[0] > 1 || p.in[1] > 1 ||
		(w->game && !wasmLoadState(w->game, p.in + 2, size - FIXED_SIZE))) {
		return false;
	}
	memcpy(w->memory, memory, W4_MEMORY);
	memcpy(&w->disk, disk, sizeof(w->disk));
	w->sound = sound;
	w->started = p.in[0];
	w->stopped = p.in[1];
	return true;
}
