/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

// w4ref <game.wasm> <frames> [seed=N] [idle] [ppm=PREFIX@FRAME]: a game on WASM-4's own native runtime, with
// w4run's input and hashes, for comparing the two. Built with the runtime's sources, which stay outside this
// repository (tests/w4ref.sh).

#include "apu.h"
#include "runtime.h"
#include "wasm.h"
#include "window.h"
#include "w4input.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static uint32_t palette[4];
static uint8_t picture[6400];

void w4_windowComposite(const uint32_t* colours, const uint8_t* framebuffer) {
	memcpy(palette, colours, sizeof(palette));
	memcpy(picture, framebuffer, sizeof(picture));
}

int main(int argc, char** argv) {
	uint32_t seed = 1;
	bool idle = false;
	char* prefix = NULL;
	int at = -1;
	for (int i = 3; i < argc; i++) {
		seed = !strncmp(argv[i], "seed=", 5) ? (uint32_t) atoi(argv[i] + 5) : seed;
		idle |= !strcmp(argv[i], "idle");
		if (!strncmp(argv[i], "ppm=", 4)) {
			prefix = argv[i] + 4;
			char* const mark = strrchr(prefix, '@');
			at = atoi(mark + 1);
			*mark = 0;
		}
	}
	FILE* const f = fopen(argv[1], "rb");
	uint8_t* const game = malloc(0x1000000);
	size_t const size = f ? fread(game, 1, 0x1000000, f) : 0;
	static w4_Disk disk;
	uint8_t* const memory = w4_wasmInit();
	w4_runtimeInit(memory, &disk);
	w4_wasmLoadModule(game, (int) size);
	double all = 0;
	for (int frame = 0; frame < atoi(argv[2]); frame++) {
		struct MadeInput const in = madeInput(seed, frame, idle);
		for (int i = 0; i < 4; i++) {
			w4_runtimeSetGamepad(i, in.pads[i]);
		}
		w4_runtimeSetMouse(in.mouseX, in.mouseY, in.mouseButtons);
		static int16_t samples[735 * 2];
		struct timespec from, to;
		clock_gettime(CLOCK_MONOTONIC, &from);
		w4_runtimeUpdate();
		w4_apuWriteSamples(samples, 735);
		clock_gettime(CLOCK_MONOTONIC, &to);
		all += (double) (to.tv_sec - from.tv_sec) * 1e6 + (double) (to.tv_nsec - from.tv_nsec) / 1e3;
		// (On its own stream, as games' traces go to the standard output)
		fprintf(stderr, "%d %016llx %016llx\n", frame, (unsigned long long) hashPicture((uint8_t*) palette, picture), (unsigned long long) hashSamples(samples, 735 * 2));
		if (frame == at) {
			char path[4096];
			snprintf(path, sizeof(path), "%s-%05d.ppm", prefix, frame);
			FILE* const p = fopen(path, "wb");
			fprintf(p, "P6\n160 160\n255\n");
			for (int i = 0; i < 25600; i++) {
				uint32_t const c = palette[picture[i / 4] >> i % 4 * 2 & 3];
				fputc(c >> 16 & 255, p), fputc(c >> 8 & 255, p), fputc(c & 255, p);
			}
			fclose(p);
		}
	}
	printf("\naverage %.1f us\n", all / atoi(argv[2]));
	return 0;
}
