/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */
#include "libretro.h"
#include "w4input.h"

#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// rolltest <core.so> <a copy of it> <game.wasm> <frames> <seed>: does with states what frontends do for
// rewind, run-ahead and netplay, and checks that every frame that counts has the picture, sound and state of
// a plain run. The last line has a hash of the whole plain run, to compare between computers.

enum { BACK = 60, AHEAD = 3, LATE = 7, JOINS = 40 };

struct Core {
	void (*run)(void);
	size_t (*stateSize)(void);
	bool (*save)(void*, size_t);
	bool (*load)(const void*, size_t);
	void (*unloadGame)(void);
	const char* cpu;
};

static struct Core* now;          // the core being called, for its options
static struct MadeInput input;
static int moveX, moveY;
static uint64_t frameHash;

static bool environment(unsigned command, void* data) {
	switch (command) {
	case RETRO_ENVIRONMENT_SET_PIXEL_FORMAT:
		return true;
	case RETRO_ENVIRONMENT_GET_VARIABLE: {
		struct retro_variable* const v = data;
		v->value = !strcmp(v->key, "arq_wasm_cpu_core") ? now->cpu : NULL;
		return v->value != NULL;
	}
	default:
		return false;
	}
}

static void video(const void* data, unsigned width, unsigned height, size_t pitch) {
	for (unsigned y = 0; data && y < height; y++) {
		frameHash = hashBytes(frameHash, (const uint8_t*) data + y * pitch, width * 4);
	}
}

static size_t audio(const int16_t* data, size_t frames) {
	uint64_t const h = hashSamples(data, frames * 2);
	frameHash = hashBytes(frameHash, (const uint8_t*) &h, sizeof(h));
	return frames;
}

static void audioOne(int16_t left, int16_t right) { (void) left, (void) right; }
static void poll(void) {}

static int16_t inputState(unsigned port, unsigned device, unsigned index, unsigned id) {
	(void) index;
	if (device == RETRO_DEVICE_JOYPAD && port < 4) {
		uint8_t const p = input.pads[port];
		switch (id) {
		case RETRO_DEVICE_ID_JOYPAD_A: return p & 1;
		case RETRO_DEVICE_ID_JOYPAD_B: return p >> 1 & 1;
		case RETRO_DEVICE_ID_JOYPAD_LEFT: return p >> 4 & 1;
		case RETRO_DEVICE_ID_JOYPAD_RIGHT: return p >> 5 & 1;
		case RETRO_DEVICE_ID_JOYPAD_UP: return p >> 6 & 1;
		case RETRO_DEVICE_ID_JOYPAD_DOWN: return p >> 7 & 1;
		}
	} else if (device == RETRO_DEVICE_MOUSE && !port) {
		switch (id) {
		case RETRO_DEVICE_ID_MOUSE_X: return (int16_t) moveX;
		case RETRO_DEVICE_ID_MOUSE_Y: return (int16_t) moveY;
		case RETRO_DEVICE_ID_MOUSE_LEFT: return input.mouseButtons & 1;
		}
	}
	return 0;
}

static uint32_t seed;
static size_t stateSize;

// A frame's input. With guess, everyone but player 1 does what they did LATE frames before, as in netplay.
static void giveInput(int frame, bool guess) {
	input = madeInput(seed, frame, false);
	struct MadeInput const before = madeInput(seed, frame ? frame - 1 : 0, false);
	moveX = before.mouseX == 0x7fff ? 0 : input.mouseX - before.mouseX;
	moveY = before.mouseX == 0x7fff ? 0 : input.mouseY - before.mouseY;
	if (guess) {
		struct MadeInput const old = madeInput(seed, frame > LATE ? frame - LATE : 0, false);
		memcpy(input.pads + 1, old.pads + 1, 3);
		input.pads[0] ^= 0x20;            // (and a wrong guess every time, as many games have one player)
	}
}

static void fail(const char* what, int frame) {
	printf("FAILED %s, frame %d\n", what, frame);
	exit(1);
}

static void save(struct Core* c, uint8_t* to, int frame) {
	now = c;
	if (!c->save(to, stateSize)) {
		fail("saving", frame);
	}
}

static void load(struct Core* c, const uint8_t* from, int frame) {
	now = c;
	if (!c->load(from, stateSize)) {
		fail("loading", frame);
	}
}

static uint64_t run(struct Core* c, int frame, bool guess) {
	now = c;
	giveInput(frame, guess);
	frameHash = HASH_START;
	c->run();
	return frameHash;
}

static void* need(void* library, const char* name) {
	void* const f = dlsym(library, name);
	if (!f) {
		printf("FAILED: no %s\n", name);
		exit(1);
	}
	return f;
}

static void start(struct Core* c, const char* path, const struct retro_game_info* game, const char* cpu) {
	void* const l = dlopen(path, RTLD_NOW | RTLD_LOCAL);
	if (!l) {
		printf("FAILED: %s\n", dlerror());
		exit(1);
	}
	now = c;
	c->cpu = cpu;
	c->run = (void (*)(void)) need(l, "retro_run");
	c->stateSize = (size_t (*)(void)) need(l, "retro_serialize_size");
	c->save = (bool (*)(void*, size_t)) need(l, "retro_serialize");
	c->load = (bool (*)(const void*, size_t)) need(l, "retro_unserialize");
	c->unloadGame = (void (*)(void)) need(l, "retro_unload_game");
	((void (*)(retro_environment_t)) need(l, "retro_set_environment"))(environment);
	((void (*)(retro_video_refresh_t)) need(l, "retro_set_video_refresh"))(video);
	((void (*)(retro_audio_sample_t)) need(l, "retro_set_audio_sample"))(audioOne);
	((void (*)(retro_audio_sample_batch_t)) need(l, "retro_set_audio_sample_batch"))(audio);
	((void (*)(retro_input_poll_t)) need(l, "retro_set_input_poll"))(poll);
	((void (*)(retro_input_state_t)) need(l, "retro_set_input_state"))(inputState);
	((void (*)(void)) need(l, "retro_init"))();
	if (!((bool (*)(const struct retro_game_info*)) need(l, "retro_load_game"))(game)) {
		printf("FAILED: the game doesn't load\n");
		exit(1);
	}
}

int main(int argc, char** argv) {
	if (argc != 6) {
		printf("rolltest <core.so> <a copy of it> <game.wasm> <frames> <seed>\n");
		return 2;
	}
	int const frames = atoi(argv[4]);
	seed = (uint32_t) atoi(argv[5]);
	FILE* const f = fopen(argv[3], "rb");
	static uint8_t file[1 << 20];
	size_t const size = f ? fread(file, 1, sizeof(file), f) : 0;
	if (!size || frames <= JOINS + LATE) {
		printf("FAILED: no game, or too few frames\n");
		return 1;
	}
	fclose(f);
	struct retro_game_info const game = { argv[3], file, size, NULL };
	struct Core one, other;
	start(&one, argv[1], &game, "recompiler");
	start(&other, argv[2], &game, "interpreter");
	stateSize = one.stateSize();
	if (stateSize != other.stateSize()) {
		fail("the size of the states", 0);
	}
	// states[n] is the state before frame n, seen[n] what frame n shows
	uint8_t* const states = malloc(stateSize * (size_t) (frames + 1));
	uint8_t* const state = malloc(stateSize);
	uint64_t* const seen = malloc(sizeof(uint64_t) * (size_t) frames);
	if (!states || !state || !seen) {
		return 2;
	}
#define STATE(n) (states + stateSize * (size_t) (n))

	uint64_t all = HASH_START;
	for (int i = 0; i < frames; i++) {
		save(&one, STATE(i), i);
		seen[i] = run(&one, i, false);
		all = hashBytes(hashBytes(all, (const uint8_t*) &seen[i], 8), STATE(i), stateSize);
	}
	save(&one, STATE(frames), frames);

	// Rewind: back by some frames, now and then, and on from there
	load(&one, STATE(0), 0);
	for (int i = 0, turn = 0, most = 0; i < frames; i++) {
		if (run(&one, i, false) != seen[i]) {
			fail("rewind: picture or sound", i);
		}
		save(&one, state, i);
		if (memcmp(state, STATE(i + 1), stateSize)) {
			fail("rewind: state", i);
		}
		if (i > most && i % 45 == 44) {
			most = i;
			int const back = 1 + (int) (madeNumber(seed + (uint32_t) turn++) % BACK);
			i = back > i ? 0 : i - back;
			load(&one, STATE(i), i);
			i--;
		}
	}

	// Run-ahead in one core: the frame, a state, some frames more, and back
	load(&one, STATE(0), 0);
	for (int i = 0; i < frames; i++) {
		if (run(&one, i, false) != seen[i]) {
			fail("run-ahead: picture or sound", i);
		}
		save(&one, state, i);
		if (memcmp(state, STATE(i + 1), stateSize)) {
			fail("run-ahead: state", i);
		}
		for (int k = 0; k < 1 + i % AHEAD; k++) {
			run(&one, i, true);
		}
		load(&one, state, i);
	}

	// Run-ahead with a second core, which is given the first one's state at every frame
	load(&one, STATE(0), 0);
	for (int i = 0; i + 1 < frames; i++) {
		run(&one, i, false);
		save(&one, state, i);
		load(&other, state, i);
		if (run(&other, i + 1, false) != seen[i + 1]) {
			fail("run-ahead with two cores: picture or sound", i);
		}
	}

	// Netplay: the second core joins with the first one's state. Both go on with guesses, and when the
	// input has come they go back and do the frames again.
	struct Core* const both[2] = { &one, &other };
	load(&one, STATE(JOINS), JOINS);
	save(&one, state, JOINS);
	load(&other, state, JOINS);
	int wrong = 0;
	for (int i = JOINS; i + LATE <= frames; i += LATE) {
		for (int p = 0; p < 2; p++) {
			for (int k = 0; k < LATE; k++) {
				wrong += run(both[p], i + k, true) != seen[i + k];
			}
			load(both[p], STATE(i), i);
			for (int k = 0; k < LATE; k++) {
				if (run(both[p], i + k, false) != seen[i + k]) {
					fail(p ? "netplay, second core: picture or sound" : "netplay, first core: picture or sound", i + k);
				}
			}
			save(both[p], state, i);
			if (memcmp(state, STATE(i + LATE), stateSize)) {
				fail(p ? "netplay, second core: state" : "netplay, first core: state", i);
			}
		}
	}
	printf("same %016llx guessed frames that looked wrong %d\n", (unsigned long long) all, wrong);
	now = &one, one.unloadGame();
	now = &other, other.unloadGame();
	free(states), free(state), free(seen);
	return 0;
}
