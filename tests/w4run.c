/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

// w4run <game.wasm> <frames> [options]: runs a game without a frontend, on made-up input (w4input.h).
//   hashes        a line for each frame: its number and the hashes of its picture and its sound
//   states        saves and loads a state all the time and checks that the game goes on the same
//   ppm=PREFIX    pictures at a tenth, a half and the end, as PREFIX-FRAME.ppm
//   interpret     without the recompiler
//   seed=N        other input; idle for none

#include "w4/w4.h"
#include "w4input.h"
#include "wasm/wasm.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static uint8_t* readFile(const char* path, size_t* size) {
	FILE* const f = fopen(path, "rb");
	uint8_t* const data = malloc(0x1000000);
	*size = f ? fread(data, 1, 0x1000000, f) : 0;
	if (f) {
		fclose(f);
	}
	return data;
}

static void ppm(const struct W4* w, const char* prefix, int frame) {
	char path[4096];
	snprintf(path, sizeof(path), "%s-%05d.ppm", prefix, frame);
	FILE* const f = fopen(path, "wb");
	if (f) {
		fprintf(f, "P6\n%d %d\n255\n", W4_WIDTH, W4_HEIGHT);
		for (int i = 0; i < W4_WIDTH * W4_HEIGHT; i++) {
			fputc(w->picture[i] >> 16 & 255, f), fputc(w->picture[i] >> 8 & 255, f), fputc(w->picture[i] & 255, f);
		}
		fclose(f);
	}
}

int main(int argc, char** argv) {
	if (argc < 3) {
		fprintf(stderr, "w4run <game.wasm> <frames> [hashes] [states] [ppm=PREFIX] [seed=N] [idle]\n");
		return 2;
	}
	int const frames = atoi(argv[2]);
	bool hashes = false, states = false, idle = false;
	const char* prefix = NULL;
	uint32_t seed = 1;
	static struct W4 w;
	bool interpret = false;
	for (int i = 3; i < argc; i++) {
		hashes |= !strcmp(argv[i], "hashes");
		states |= !strcmp(argv[i], "states");
		idle |= !strcmp(argv[i], "idle");
		interpret |= !strcmp(argv[i], "interpret");
		prefix = !strncmp(argv[i], "ppm=", 4) ? argv[i] + 4 : prefix;
		seed = !strncmp(argv[i], "seed=", 5) ? (uint32_t) atoi(argv[i] + 5) : seed;
	}
	size_t size;
	uint8_t* const game = readFile(argv[1], &size);
	struct timespec loading;
	clock_gettime(CLOCK_MONOTONIC, &loading);
	if (!w4Load(&w, game, size)) {
		printf("REFUSED %s\n", w.why);
		return 1;
	}
	free(game);
	struct timespec loaded;
	clock_gettime(CLOCK_MONOTONIC, &loaded);
	w4Interpret(&w, interpret);
	bool const compiled = wasmCompiled(w.game);
	w4Power(&w);
	size_t const stateSize = w4StateSize(&w);
	uint8_t* const state = malloc(stateSize), * const after = malloc(stateSize), * const again = malloc(stateSize);
	uint64_t whole = HASH_START, sound = HASH_START, slowest = 0, all = 0;
	int different = 0, colours = 0;
	for (int frame = 0; frame < frames; frame++) {
		struct MadeInput const in = madeInput(seed, frame, idle);
		memcpy(w.input.pads, in.pads, 4);
		w.input.mouseX = in.mouseX, w.input.mouseY = in.mouseY, w.input.mouseButtons = in.mouseButtons;
		if (states) {
			w4SaveState(&w, state);
		}
		struct timespec from, to;
		clock_gettime(CLOCK_MONOTONIC, &from);
		w4RunFrame(&w);
		clock_gettime(CLOCK_MONOTONIC, &to);
		uint64_t const took = (uint64_t) ((to.tv_sec - from.tv_sec) * 1000000000ll + to.tv_nsec - from.tv_nsec);
		slowest = took > slowest ? took : slowest;
		all += took;
		uint64_t const picture = hashPicture(w.memory + W4_AT_PALETTE, w.memory + W4_AT_PICTURE), samples = hashSamples(w.samples, W4_FRAME_SAMPLES * 2);
		whole = (whole ^ picture) * HASH_PRIME;
		sound = (sound ^ samples) * HASH_PRIME;
		if (hashes) {
			printf("%d %016llx %016llx\n", frame, (unsigned long long) picture, (unsigned long long) samples);
		}
		if (states) {
			// Back, and the frame once more: everything must come out the same
			w4SaveState(&w, after);
			memset(w.memory, 0x55, sizeof(w.memory));
			bool same = w4LoadState(&w, state, stateSize);
			w4RunFrame(&w);
			w4SaveState(&w, again);
			same = same && !memcmp(after, again, stateSize) && samples == hashSamples(w.samples, W4_FRAME_SAMPLES * 2);
			different += !same;
		}
		if (prefix && (frame == frames / 10 || frame == frames / 2 || frame == frames - 1)) {
			ppm(&w, prefix, frame);
		}
		int seen = 0;
		for (int i = 0; i < W4_PICTURE_SIZE; i++) {
			for (int k = 0; k < 8; k += 2) {
				seen |= 1 << (w.memory[W4_AT_PICTURE + i] >> k & 3);
			}
		}
		colours |= seen;
	}
	printf("%s picture %016llx sound %016llx colours %x state %zu average %.1f us slowest %.1f us fuel %lld %s in %.1f ms%s", w.stopped ? "STOPPED" : "ok", (unsigned long long) whole,
		(unsigned long long) sound, colours, stateSize, (double) all / frames / 1000, (double) slowest / 1000, (long long) w.most, compiled ? "compiled" : "interpreted",
		(double) (loaded.tv_sec - loading.tv_sec) * 1e3 + (double) (loaded.tv_nsec - loading.tv_nsec) / 1e6, states ? different ? " STATES DIFFER" : " states same" : "");
	printf(w.stopped ? " (%s)\n" : "\n", w.why);
	w4Unload(&w);
	free(state), free(after), free(again);
	return w.stopped || different;
}
