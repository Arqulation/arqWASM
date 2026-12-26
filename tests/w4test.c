/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

// w4test: the console's memory, picture and states, without a game.

#include "w4/w4.h"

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

int main(void) {
	static struct W4 w, before;
	w4Power(&w);
	w.input = (struct W4Input) { { W4_BUTTON_1, 0, 0, W4_DOWN }, -2, 0x123, W4_MOUSE_RIGHT };
	w.s.memory[W4_AT_PICTURE] = 0xe4;   // colours 0, 1, 2, 3 from the left
	w.s.memory[W4_AT_PICTURE + W4_PICTURE_SIZE - 1] = 0xc0;
	w.s.memory[W4_AT_PALETTE + 3] = 0xff;   // (the top byte isn't part of a colour)
	w4RunFrame(&w);
	check(w.picture[0] == 0xe0f8cf && w.picture[1] == 0x86c06c && w.picture[2] == 0x306850 && w.picture[3] == 0x071821, "the leftmost dot is the lowest bits");
	check(w.picture[W4_WIDTH * W4_HEIGHT - 1] == 0x071821, "the last dot");
	check(!memcmp(w.s.memory + W4_AT_PADS, "\x01\x00\x00\x80\xfe\xff\x23\x01\x02", 9), "pads and mouse in memory");

	uint8_t* const state = malloc(w4StateSize());
	w.s.diskSize = 7;
	memcpy(w.s.disk, "arqWASM", 7);
	w4SaveState(&w, state);
	before = w;
	memset(&w.s, 0x55, sizeof(w.s));
	check(w4LoadState(&w, state, w4StateSize()) && !memcmp(&w.s, &before.s, sizeof(w.s)), "a state brings everything back");
	check(!w4LoadState(&w, state, w4StateSize() - 1), "a short state is refused");
	state[8 + W4_MEMORY + 1] = 0xff;
	check(!w4LoadState(&w, state, w4StateSize()), "a state with too large a disk is refused");
	state[0] ^= 1;
	check(!w4LoadState(&w, state, w4StateSize()), "another program's state is refused");
	check(!memcmp(&w.s, &before.s, sizeof(w.s)), "a refused state changes nothing");
	free(state);
	printf(failures ? "%d failed\n" : "all passed\n", failures);
	return failures != 0;
}
