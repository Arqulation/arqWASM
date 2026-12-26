/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

// w4calls <seconds> [seed]: random drawing calls and tones on this core and on WASM-4's native runtime, whose
// sources stay outside this repository (tests/w4ref.sh builds both programs). Stops at the first difference.

#include "w4/w4.h"
#include "wasm/internal.h"
#include "apu.h"
#include "framebuffer.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static uint64_t seed = 88172645463325252ull;
static uint32_t any(uint32_t n) {
	seed ^= seed << 13, seed ^= seed >> 7, seed ^= seed << 17;
	return (uint32_t) (seed >> 20) % n;
}
static int place(void) { return any(8) ? (int) any(200) - 20 : (int) any(2000) - 1000; }
static int length(void) { return any(8) ? (int) any(40) : (int) any(500) - 100; }

int main(int argc, char** argv) {
	static const uint8_t empty[] = { 0, 'a', 's', 'm', 1, 0, 0, 0 };
	static struct W4 w;
	static uint8_t memory[0x10000];
	time_t const until = time(NULL) + (argc > 1 ? atoi(argv[1]) : 10);
	seed += argc > 2 ? strtoull(argv[2], NULL, 10) * 0x9e3779b97f4a7c15 : 0;
	if (!w4Load(&w, empty, sizeof(empty))) {
		return 2;
	}
	w4Power(&w);
	w4_apuInit();
	w4_framebufferInit(memory + 0x14, memory + 0xa0);
	for (int i = 0x19a0; i < 0x10000; i++) {
		w.memory[i] = memory[i] = (uint8_t) any(256);
	}
	long calls = 0, tones = 0;
	while (time(NULL) < until) {
		w.game->fuel = INT64_MAX;     // (which a call to the game would bring)
		for (int i = 0; i < 1000; i++, calls++) {
			int const what = (int) any(9), x = place(), y = place(), a = length(), b = length(), c = place(), d = place();
			w.memory[0x14] = memory[0x14] = (uint8_t) any(256);
			w.memory[0x15] = memory[0x15] = (uint8_t) any(256);
			uint32_t const at = 0x4000 + any(0x4000), flags = any(16);
			int const sourceX = (int) any(32), sourceY = (int) any(32), stride = (int) any(100);
			switch (what) {
			case 0: w4HLine(&w, x, y, a); w4_framebufferHLine(x, y, a); break;
			case 1: w4VLine(&w, x, y, a); w4_framebufferVLine(x, y, a); break;
			case 2: w4Rect(&w, x, y, a, b); w4_framebufferRect(x, y, a, b); break;
			case 3: w4Line(&w, x, y, c, d); w4_framebufferLine(x, y, c, d); break;
			case 4: w4Oval(&w, x, y, a, b); w4_framebufferOval(x, y, a, b); break;
			case 5: w4Text(&w, at, (int) (flags * 4), 1, x, y); w4_framebufferTextUtf8(memory + at, (int) (flags * 4), x, y); break;
			case 6: w4Text(&w, at & ~1u, (int) (flags * 4), 2, x, y); w4_framebufferTextUtf16((uint16_t*) (void*) (memory + (at & ~1u)), (int) (flags * 4), x, y); break;
			case 7: w4Text(&w, at, -1, 1, x, y); w4_framebufferText(memory + at, x, y); break;
			case 8: {
				struct W4Sprite const s = { at, x, y, a, b, sourceX, sourceY, stride, flags };
				w4Blit(&w, &s);
				w4_framebufferBlit(memory + at, x, y, a, b, sourceX, sourceY, stride, flags & 1, flags & 2, flags & 4, flags & 8);
				break;
			}
			}
			if (memcmp(w.memory + 0x14, memory + 0x14, 2) || memcmp(w.memory + 0x20, memory + 0x20, 0x1b00)) {
				printf("DIFFERENT after call %ld: kind %d x %d y %d a %d b %d c %d d %d flags %u\n", calls, what, x, y, a, b, c, d, flags);
				return 1;
			}
		}
		for (int frame = 0; frame < 60; frame++) {
			for (uint32_t n = any(3); n; n--, tones++) {
				bool const notes = any(2);
				uint32_t const f = notes ? any(120) | any(256) << 8 | (any(2) ? any(120) << 16 : 0) : any(12000) | (any(2) ? any(12000) << 16 : 0);
				uint32_t const lasts = any(30) | (any(2) ? any(30) << 8 : 0) | (any(2) ? any(20) << 16 : 0) | (any(2) ? any(20) << 24 : 0);
				uint32_t const volume = any(120) | (any(2) ? any(120) << 8 : 0), kind = any(64) | (notes ? 64 : 0);
				w4Tone(&w.sound, f, lasts, volume, kind);
				w4_apuTone((int) f, (int) lasts, (int) volume, (int) kind);
			}
			static int16_t ours[1470], theirs[1470];
			w.sound.ticks++;
			w4_apuTick();
			w4Samples(&w.sound, ours, 735);
			w4_apuWriteSamples(theirs, 735);
			for (int i = 0; i < 1470; i++) {
				if (ours[i] != theirs[i]) {
					printf("DIFFERENT sound after %ld tones: sample %d is %d, not %d\n", tones, i, ours[i], theirs[i]);
					return 1;
				}
			}
		}
	}
	printf("%ld drawing calls and %ld tones, all the same\n", calls, tones);
	return 0;
}
