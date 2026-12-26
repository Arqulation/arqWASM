/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef W4INPUT_H
#define W4INPUT_H

// What w4run and w4ref have in common: the same made-up input, and the same hashes.

#include <math.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

struct MadeInput {
	uint8_t pads[4];
	int16_t mouseX, mouseY;
	uint8_t mouseButtons;
};

static inline uint32_t madeNumber(uint32_t v) {
	v ^= v >> 16, v *= 0x7feb352d, v ^= v >> 15, v *= 0x846ca68b;
	return v ^ v >> 16;
}

// Buttons held for a dozen frames at a time, with pauses, and button 1 often enough to get past a title
static inline struct MadeInput madeInput(uint32_t seed, int frame, bool idle) {
	struct MadeInput in = { { 0, 0, 0, 0 }, 0x7fff, 0x7fff, 0 };
	if (idle || frame < 30) {
		return in;
	}
	static const uint8_t ways[8] = { 0, 0x10, 0x20, 0x40, 0x80, 0x20, 0x10, 0x40 };
	for (int i = 0; i < 4; i++) {
		uint32_t const n = madeNumber(seed * 977 + (uint32_t) (frame / 12) * 31 + (uint32_t) i * 7919);
		in.pads[i] = (uint8_t) (ways[n & 7] | (n >> 3 & 3 ? 0 : 0x01) | (n >> 5 & 7 ? 0 : 0x02));
	}
	uint32_t const n = madeNumber(seed * 577 + (uint32_t) (frame / 40)), m = madeNumber(seed * 577 + (uint32_t) (frame / 40) + 1);
	int const part = frame % 40;
	in.mouseX = (int16_t) (((int) (n % 160) * (40 - part) + (int) (m % 160) * part) / 40);
	in.mouseY = (int16_t) (((int) (n / 160 % 160) * (40 - part) + (int) (m / 160 % 160) * part) / 40);
	in.mouseButtons = part > 30 ? 1 : 0;
	return in;
}

#define HASH_START 0xcbf29ce484222325ull
#define HASH_PRIME 0x100000001b3ull

static inline uint64_t hashBytes(uint64_t h, const uint8_t* p, size_t n) {
	for (size_t i = 0; i < n; i++) {
		h = (h ^ p[i]) * HASH_PRIME;
	}
	return h;
}

static inline uint64_t hashPicture(const uint8_t* palette, const uint8_t* picture) {
	uint64_t h = HASH_START;
	for (int i = 0; i < 4; i++) {
		h = hashBytes(h, palette + i * 4, 3);   // (without the byte a colour doesn't use)
	}
	return hashBytes(h, picture, 6400);
}

static inline uint64_t hashSamples(const int16_t* s, size_t n) {
	uint64_t h = HASH_START;
	for (size_t i = 0; i < n; i++) {
		uint8_t const two[2] = { (uint8_t) s[i], (uint8_t) ((uint16_t) s[i] >> 8) };
		h = hashBytes(h, two, 2);
	}
	return h;
}

// For the reference runtime's sound (tests/w4ref.sh puts this file before it): C libraries' powf is a bit off
// for some notes, each in its own way, where this core has the nearest number there is.
#ifdef EXACT_POWF
static inline float exactPowf(float a, float b) { return (float) pow(a, b); }
#define powf exactPowf
#endif

#endif
