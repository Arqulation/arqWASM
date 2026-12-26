/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 * Licensed under the GNU General Public License, version 2 or (at your option) any later version: see LICENSE. */
#ifndef W4_H
#define W4_H

// The WASM-4 console: its memory, picture, pads, mouse and save. The addresses, the power-on values and
// the bits are from general knowledge until they are checked against its documentation (docs/ROADMAP.md).

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

enum {
	W4_WIDTH = 160, W4_HEIGHT = 160,
	W4_MEMORY = 0x10000,
	W4_DISK = 1024,
	W4_RATE = 44100, W4_FRAME_SAMPLES = W4_RATE / 60,
	W4_PLAYERS = 4,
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

struct W4Input {
	uint8_t pads[W4_PLAYERS];
	int16_t mouseX, mouseY;
	uint8_t mouseButtons;
};

// What a save state holds
struct W4State {
	uint8_t memory[W4_MEMORY];
	uint8_t disk[W4_DISK];
	uint32_t diskSize;          // how much of it was last written
};

struct W4 {
	struct W4State s;
	struct W4Input input;
	uint32_t picture[W4_WIDTH * W4_HEIGHT];
	int16_t samples[W4_FRAME_SAMPLES * 2];
};

// Power on; the disk stays as it is.
void w4Power(struct W4* w);
void w4RunFrame(struct W4* w);

size_t w4StateSize(void);
void w4SaveState(const struct W4* w, uint8_t* out);
// False, with nothing changed, when it isn't a state of this console.
bool w4LoadState(struct W4* w, const uint8_t* in, size_t size);

#endif
