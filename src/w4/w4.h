/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 * Licensed under the GNU General Public License, version 2 or (at your option) any later version: see LICENSE. */
#ifndef W4_H
#define W4_H

// The WASM-4 console: its memory, picture, sound, pads, mouse and save, round the WebAssembly engine that
// runs its games. What it does is as its documentation says (wasm4.org/docs/reference), and as its own
// native runtime does where that says too little; docs/ROADMAP.md lists where this differs, and why.

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

struct Wasm;

enum {
	W4_WIDTH = 160, W4_HEIGHT = 160,
	W4_MEMORY = 0x10000,
	W4_DISK = 1024,
	W4_RATE = 44100, W4_FRAME_SAMPLES = W4_RATE / 60,
	W4_PLAYERS = 4,
	W4_FUEL = 100000000,        // loops round and calls a game may make in a frame before it counts as stuck
};

// Where things are in the game's memory
enum {
	W4_AT_PALETTE = 0x04,       // four colours, 0x00RRGGBB
	W4_AT_DRAW_COLORS = 0x14,
	W4_AT_PADS = 0x16,
	W4_AT_MOUSE_X = 0x1a, W4_AT_MOUSE_Y = 0x1c, W4_AT_MOUSE_BUTTONS = 0x1e,
	W4_AT_FLAGS = 0x1f,
	W4_AT_NETPLAY = 0x20,
	W4_AT_PICTURE = 0xa0,       // 2 bits a dot, the leftmost lowest
	W4_PICTURE_SIZE = W4_WIDTH * W4_HEIGHT / 4,
};

enum { W4_BUTTON_1 = 0x01, W4_BUTTON_2 = 0x02, W4_LEFT = 0x10, W4_RIGHT = 0x20, W4_UP = 0x40, W4_DOWN = 0x80 };
enum { W4_MOUSE_LEFT = 0x01, W4_MOUSE_RIGHT = 0x02, W4_MOUSE_MIDDLE = 0x04 };
enum { W4_KEEP_PICTURE = 0x01 };    // in the flags: the picture isn't cleared before each update
enum { W4_NO_MOUSE = 0x7fff };      // the mouse's place until there is one

struct W4Input {
	uint8_t pads[W4_PLAYERS];
	int16_t mouseX, mouseY;
	uint8_t mouseButtons;
};

struct W4Channel {
	float from, to;             // frequencies; to is 0 when it doesn't slide
	uint64_t start, attack, decay, sustain, release;    // when each part of the envelope ends, in samples
	uint64_t endTick;
	int16_t sustainVolume, peakVolume;
	float phase;
	uint8_t pan;                // 0 both sides, 1 left, 2 right
	float duty;
	uint16_t seed;
	int16_t random;             // the noise's last, -1 or 1
};

struct W4Sound {
	struct W4Channel channels[4];
	uint64_t time, ticks;
};

struct W4 {
	uint8_t memory[W4_MEMORY];
	// The save, as the reference runtime's libretro core has it in its save files: how many bytes, then them
	struct W4Disk {
		uint8_t size[2];
		uint8_t data[W4_DISK];
	} disk;
	struct W4Sound sound;
	bool started;               // the game's start() has run
	bool stopped;               // it broke a rule, and doesn't go on
	struct W4Input input;
	uint32_t picture[W4_WIDTH * W4_HEIGHT];
	int16_t samples[W4_FRAME_SAMPLES * 2];

	struct Wasm* game;
	int start, update;
	int64_t most;               // of W4_FUEL that one of its functions has used so far
	char why[160];              // it was stopped
	void (*trace)(const char* text);    // what the game has to say to its developer; or NULL
};

// The game in data, ready for w4Power. False with why it can't be in w->why.
bool w4Load(struct W4* w, const uint8_t* data, size_t size);
void w4Unload(struct W4* w);
// Without the recompiler, or with it again: the same comes out
void w4Interpret(struct W4* w, bool on);
// Power on; the disk stays as it is.
void w4Power(struct W4* w);
void w4RunFrame(struct W4* w);

size_t w4StateSize(const struct W4* w);
void w4SaveState(const struct W4* w, uint8_t* out);
// False, with nothing changed, when it isn't a state of this console and game.
bool w4LoadState(struct W4* w, const uint8_t* in, size_t size);

// The drawing calls (draw.c). Those that could go on for long say how many steps they took.
void w4Clear(struct W4* w);
void w4HLine(struct W4* w, int32_t x, int32_t y, int32_t length);
void w4VLine(struct W4* w, int32_t x, int32_t y, int32_t length);
void w4Rect(struct W4* w, int32_t x, int32_t y, int32_t width, int32_t height);
bool w4Line(struct W4* w, int32_t x1, int32_t y1, int32_t x2, int32_t y2);
bool w4Oval(struct W4* w, int32_t x, int32_t y, int32_t width, int32_t height);
bool w4Text(struct W4* w, uint32_t text, int32_t length, int letterSize, int32_t x, int32_t y);
enum { W4_TWO_BITS = 1, W4_FLIP_X = 2, W4_FLIP_Y = 4, W4_ROTATE = 8 };
struct W4Sprite {
	uint32_t at;
	int32_t x, y, width, height, sourceX, sourceY, stride;
	uint32_t flags;
};
void w4Blit(struct W4* w, const struct W4Sprite* s);

// The sound (tone.c)
void w4SoundPower(struct W4Sound* s);
void w4Tone(struct W4Sound* s, uint32_t frequency, uint32_t duration, uint32_t volume, uint32_t flags);
void w4Samples(struct W4Sound* s, int16_t* out, int frames);
// A MIDI note's frequency, bend 256ths of a note higher
float w4NoteFrequency(uint8_t note, uint8_t bend);

#endif
