/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

// w4test: the console's memory, picture, sound and states, without a game.

#include "w4/w4.h"
#include "wasm/wasm.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int failures;

static void check(bool good, const char* what) {
	if (!good) {
		printf("FAILED: %s\n", what);
		failures++;
	}
}

// A module with nothing in it, which is enough for the calls to be made on
static const uint8_t empty[] = { 0, 'a', 's', 'm', 1, 0, 0, 0 };
static struct W4 w, before;

static int dotAt(int x, int y) { return w.memory[W4_AT_PICTURE + (y * W4_WIDTH + x) / 4] >> x % 4 * 2 & 3; }

static int dots(int colour) {
	int n = 0;
	for (int i = 0; i < W4_WIDTH * W4_HEIGHT; i++) {
		n += dotAt(i % W4_WIDTH, i / W4_WIDTH) == colour;
	}
	return n;
}

static void drawing(void) {
	int32_t const far[] = { INT32_MIN, INT32_MIN + 1, -161, -1, 0, 1, 159, 160, 161, 0x7ffffff0, INT32_MAX };
	enum { FAR = sizeof(far) / sizeof(*far) };
	w4Clear(&w);
	w.memory[W4_AT_DRAW_COLORS] = 0x32;
	w4Rect(&w, 10, 20, 5, 4);
	check(dots(1) == 3 * 2 && dots(2) == 14 && dotAt(10, 20) == 2 && dotAt(14, 23) == 2 && dotAt(11, 21) == 1, "a rectangle and its outline");
	w4Clear(&w);
	w4HLine(&w, -5, 3, 170);
	w4VLine(&w, 7, -5, 170);
	check(dots(1) == 160 + 159, "lines across and down, cut at the edges");
	// Numbers from everywhere, which must neither write outside the picture nor go on for ever
	uint8_t guard[2][64];
	memcpy(guard[0], w.memory + W4_AT_PICTURE - 64, 64);
	memcpy(guard[1], w.memory + W4_AT_PICTURE + W4_PICTURE_SIZE, 64);
	for (int i = 0; i < FAR * FAR * FAR * FAR; i++) {
		int32_t const a = far[i % FAR], b = far[i / FAR % FAR], c = far[i / FAR / FAR % FAR], d = far[i / FAR / FAR / FAR];
		w4HLine(&w, a, b, c);
		w4VLine(&w, a, b, c);
		w4Rect(&w, a, b, c, d);
		struct W4Sprite const s = { .at = 0xff00, .x = a, .y = b, .width = c, .height = d, .sourceX = d, .sourceY = a, .stride = c, .flags = (uint32_t) i & 15 };
		w4Blit(&w, &s);
	}
	check(!memcmp(guard[0], w.memory + W4_AT_PICTURE - 64, 64) && !memcmp(guard[1], w.memory + W4_AT_PICTURE + W4_PICTURE_SIZE, 64), "nothing drawn outside the picture");
}

static void sound(void) {
	check(w4NoteFrequency(69, 0) == 440.0f, "note 69 is 440 Hz");
	int apart = 0;
	for (int i = 0; i < 0x10000; i++) {
		double const exact = 440 * pow(2, ((i & 255) - 69 + (i >> 8) / 256.0) / 12);
		apart += fabs(w4NoteFrequency((uint8_t) i, (uint8_t) (i >> 8)) / exact - 1) > 1e-6;
	}
	check(!apart, "every note's frequency");
	// The highest notes and frequencies, on every channel, end in time and in range
	static int16_t out[2 * 735];
	for (int channel = 0; channel < 4; channel++) {
		w4Tone(&w.sound, 0xff << 8 | 0xff, 255, 100, (uint32_t) channel | 0x40);
		w4Samples(&w.sound, out, 735);
		w4Tone(&w.sound, 0xffff, 255, 100, (uint32_t) channel);
		w4Samples(&w.sound, out, 735);
	}
}

int main(void) {
	check(w4Load(&w, empty, sizeof(empty)), "an empty module");
	w4Power(&w);
	w.input = (struct W4Input) { { W4_BUTTON_1, 0, 0, W4_DOWN }, -2, 0x123, W4_MOUSE_RIGHT };
	w4RunFrame(&w);
	check(!memcmp(w.memory + W4_AT_PADS, "\x01\x00\x00\x80\xfe\xff\x23\x01\x02", 9), "pads and mouse in memory");
	w.memory[W4_AT_FLAGS] = W4_KEEP_PICTURE;
	w.memory[W4_AT_PICTURE] = 0xe4;   // colours 0, 1, 2, 3 from the left
	w.memory[W4_AT_PICTURE + W4_PICTURE_SIZE - 1] = 0xc0;
	w.memory[W4_AT_PALETTE + 3] = 0xff;   // (the top byte isn't part of a colour)
	w4RunFrame(&w);
	check(w.picture[0] == 0xe0f8cf && w.picture[1] == 0x86c06c && w.picture[2] == 0x306850 && w.picture[3] == 0x071821, "the leftmost dot is the lowest bits");
	check(w.picture[W4_WIDTH * W4_HEIGHT - 1] == 0x071821, "the last dot");
	drawing();
	sound();

	size_t const size = w4StateSize(&w);
	uint8_t* const state = malloc(size), * const second = malloc(size);
	w.disk.size[0] = 7;
	memcpy(w.disk.data, "arqWASM", 7);
	w4SaveState(&w, state);
	before = w;
	memset(w.memory, 0x55, sizeof(w.memory));
	memset(&w.disk, 0x55, sizeof(w.disk));
	w4SoundPower(&w.sound);
	check(w4LoadState(&w, state, size), "a state is taken");
	w4SaveState(&w, second);
	check(!memcmp(state, second, size) && !memcmp(w.memory, before.memory, sizeof(w.memory)), "a state brings everything back");
	check(!w4LoadState(&w, state, size - 1), "a short state is refused");
	state[8 + W4_MEMORY + 1] = 0xff;
	check(!w4LoadState(&w, state, size), "a state with too large a disk is refused");
	state[0] ^= 1;
	check(!w4LoadState(&w, state, size), "another program's state is refused");
	w4SaveState(&w, state);
	check(!memcmp(state, second, size), "a refused state changes nothing");
	// States with bytes wrong: refused or run, and never more than that
	for (uint32_t i = 0; i < 4000; i++) {
		memcpy(state, second, size);
		state[8 + W4_MEMORY + 1026 + i * 7 % (size - 8 - W4_MEMORY - 1026)] = (uint8_t) (i * 37 >> 2);
		if (w4LoadState(&w, state, size)) {
			w4RunFrame(&w);
		}
	}
	free(state);
	free(second);
	w4Unload(&w);
	printf(failures ? "%d failed\n" : "all passed\n", failures);
	return failures != 0;
}
