/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later AND ISC
 *
 * Ported from the runtime of WASM-4 (github.com/aduros/wasm4), copyright (c) Bruno Garcia, whose ISC
 * license is in LICENSE.wasm4. */

// The drawing calls, on the picture in the game's memory. Its colours are the game's draw colours: 0 draws
// nothing, 1 to 4 a colour of the palette. The build has integers wrap round here (-fwrapv).

#include "w4.h"
#include "font.h"
#include "wasm/wasm.h"

#include <stdlib.h>
#include <string.h>

static int32_t least(int32_t a, int32_t b) { return a < b ? a : b; }
static int32_t most(int32_t a, int32_t b) { return a > b ? a : b; }

// A step of something a game could make endless
static bool step(struct W4* w) { return wasmSpend(w->game, 1); }

static void dot(uint8_t* picture, int colour, int x, int y) {
	uint8_t* const at = picture + ((W4_WIDTH * y + x) >> 2);
	int const shift = (x & 3) << 1;
	*at = (uint8_t) (colour << shift | (*at & ~(3 << shift)));
}

static void dotIfSeen(uint8_t* picture, int colour, int32_t x, int32_t y) {
	if (x >= 0 && x < W4_WIDTH && y >= 0 && y < W4_HEIGHT) {
		dot(picture, colour, x, y);
	}
}

// From startX to before endX, all of it on the screen, or nothing when it ends before it starts
static void row(uint8_t* picture, int colour, int startX, int y, int endX) {
	if (startX >= endX) {
		return;     // (so far apart, perhaps, that their distance doesn't fit)
	}
	while (startX < endX && startX & 3) {
		dot(picture, colour, startX++, y);
	}
	if (endX - startX > 3) {
		int const bytes = (endX - startX) >> 2;
		memset(picture + ((W4_WIDTH * y + startX) >> 2), colour * 0x55, (size_t) bytes);
		startX += bytes * 4;
	}
	while (startX < endX) {
		dot(picture, colour, startX++, y);
	}
}

static void rowIfSeen(uint8_t* picture, int colour, int32_t startX, int32_t y, int32_t endX) {
	if (y >= 0 && y < W4_HEIGHT) {
		row(picture, colour, most(startX, 0), y, least(endX, W4_WIDTH));
	}
}

static uint8_t* picture(struct W4* w) { return w->memory + W4_AT_PICTURE; }
static int drawColour(const struct W4* w, int which) { return w->memory[W4_AT_DRAW_COLORS + which / 2] >> which % 2 * 4 & 15; }

void w4Clear(struct W4* w) { memset(picture(w), 0, W4_PICTURE_SIZE); }

void w4HLine(struct W4* w, int32_t x, int32_t y, int32_t length) {
	int const colour = drawColour(w, 0);
	if (colour) {
		rowIfSeen(picture(w), (colour - 1) & 3, x, y, x + length);
	}
}

void w4VLine(struct W4* w, int32_t x, int32_t y, int32_t length) {
	int const colour = drawColour(w, 0);
	if (y + length <= 0 || x < 0 || x >= W4_WIDTH || !colour) {
		return;
	}
	int32_t const end = least(W4_HEIGHT, y + length);
	for (int32_t yy = most(0, y); yy < end; yy++) {
		dot(picture(w), (colour - 1) & 3, x, yy);
	}
}

void w4Rect(struct W4* w, int32_t x, int32_t y, int32_t width, int32_t height) {
	uint8_t* const p = picture(w);
	int32_t const right = x + width, bottom = y + height;
	int32_t const startX = most(0, x), startY = most(0, y);
	int32_t const endX = most(0, least(right, W4_WIDTH)), endY = most(0, least(bottom, W4_HEIGHT));
	int const fill = drawColour(w, 0), outline = drawColour(w, 1), line = (outline - 1) & 3;
	for (int32_t yy = startY; fill && yy < endY; yy++) {
		row(p, (fill - 1) & 3, startX, yy, endX);
	}
	if (!outline) {
		return;
	}
	for (int32_t yy = startY; yy < endY; yy++) {
		if (x >= 0 && x < W4_WIDTH) {
			dot(p, line, x, yy);
		}
		if (right > 0 && right <= W4_WIDTH) {
			dot(p, line, right - 1, yy);
		}
	}
	if (y >= 0 && y < W4_HEIGHT) {
		row(p, line, startX, y, endX);
	}
	if (bottom > 0 && bottom <= W4_HEIGHT) {
		row(p, line, startX, bottom - 1, endX);
	}
}

// A midpoint ellipse: along the edge of one quarter, with the other three mirrored
bool w4Oval(struct W4* w, int32_t x, int32_t y, int32_t width, int32_t height) {
	uint8_t* const p = picture(w);
	int const fill = drawColour(w, 0), outline = drawColour(w, 1);
	if (outline == 15) {
		return true;
	}
	int const line = (outline - 1) & 3, inside = (fill - 1) & 3;
	int32_t a = width - 1, b1 = (height - 1) % 2;   // (b1 makes up for what halving an even height loses)
	int32_t const b = height - 1;
	int32_t north = y + height / 2, south = north - b1, west = x, east = x + width - 1;
	int32_t const a2 = a * a, b2 = b * b;
	int32_t dx = 4 * (1 - a) * b2, dy = 4 * (b1 + 1) * a2;
	int32_t error = dx + dy + b1 * a2;
	a = 8 * a2;
	b1 = 8 * b2;
	do {
		if (!step(w)) {
			return false;
		}
		dotIfSeen(p, line, east, north);
		dotIfSeen(p, line, west, north);
		dotIfSeen(p, line, west, south);
		dotIfSeen(p, line, east, south);
		if (fill && east - (west + 1) > 0) {
			rowIfSeen(p, inside, west + 1, north, east);
			rowIfSeen(p, inside, west + 1, south, east);
		}
		int32_t const twice = 2 * error;
		if (twice <= dy) {
			north++;
			south--;
			dy += a;
			error += dy;
		}
		if (twice >= dx || twice > dy) {
			west++;
			east--;
			dx += b1;
			error += dx;
		}
	} while (west <= east);
	// A long thin one's top and bottom, which the edge didn't reach
	while (north - south < height) {
		if (!step(w)) {
			return false;
		}
		dotIfSeen(p, line, west - 1, north);
		dotIfSeen(p, line, east + 1, north);
		north++;
		dotIfSeen(p, line, west - 1, south);
		dotIfSeen(p, line, east + 1, south);
		south--;
	}
	return true;
}

bool w4Line(struct W4* w, int32_t x1, int32_t y1, int32_t x2, int32_t y2) {
	int const colour = drawColour(w, 0);
	if (!colour) {
		return true;
	}
	if (y1 > y2) {
		int32_t const x = x1, y = y1;
		x1 = x2, y1 = y2;
		x2 = x, y2 = y;
	}
	int32_t const dx = abs(x2 - x1), dy = y2 - y1, way = x1 < x2 ? 1 : -1;
	int32_t error = (dx > dy ? dx : -dy) / 2;
	for (;;) {
		dotIfSeen(picture(w), (colour - 1) & 3, x1, y1);
		if (x1 == x2 && y1 == y2) {
			return true;
		}
		if (!step(w)) {
			return false;
		}
		int32_t const before = error;
		if (before > -dx) {
			error -= dy;
			x1 += way;
		}
		if (before < dy) {
			error += dx;
			y1++;
		}
	}
}

// Draws from size bytes at source; what a sprite has outside them is colour 0. (The runtime for browsers
// does that too; the native one ends the game.)
static void blit(struct W4* w, const uint8_t* source, int64_t size, int64_t at, const struct W4Sprite* s) {
	uint8_t* const p = picture(w);
	unsigned const colours = w->memory[W4_AT_DRAW_COLORS] | (unsigned) w->memory[W4_AT_DRAW_COLORS + 1] << 8;
	bool const rotate = s->flags & W4_ROTATE, flipY = s->flags & W4_FLIP_Y, flipX = !(s->flags & W4_FLIP_X) == rotate;
	int const wide = s->flags & W4_TWO_BITS ? 1 : 0;    // (log2 of the bits a dot has)
	int64_t const acrossAt = rotate ? s->y : s->x, downAt = rotate ? s->x : s->y;
	int64_t const startX = acrossAt < 0 ? -acrossAt : 0, startY = downAt < 0 ? -downAt : 0;
	int64_t const endX = s->width < 160 - acrossAt ? s->width : 160 - acrossAt, endY = s->height < 160 - downAt ? s->height : 160 - downAt;
	for (int64_t y = startY; y < endY; y++) {
		int32_t const sourceY = s->sourceY + (int32_t) (flipY ? s->height - y - 1 : y);
		for (int64_t x = startX; x < endX; x++) {
			int32_t const sourceX = s->sourceX + (int32_t) (flipX ? s->width - x - 1 : x);
			int32_t const index = sourceY * s->stride + sourceX;
			int64_t const from = at + (index >> (3 - wide));
			int const byte = from >= 0 && from < size ? source[from] : 0;
			int const value = wide ? byte >> (6 - ((index & 3) << 1)) & 3 : byte >> (7 - (index & 7)) & 1;
			int const colour = colours >> (value << 2) & 15;
			if (colour) {
				dot(p, (colour - 1) & 3, (int) (rotate ? s->x + y : s->x + x), (int) (rotate ? s->y + x : s->y + y));
			}
		}
	}
}

void w4Blit(struct W4* w, const struct W4Sprite* s) { blit(w, w->memory, W4_MEMORY, s->at, s); }

// Length is in bytes, or -1 for up to a zero, which ends any text; a letter is a byte, or two
bool w4Text(struct W4* w, uint32_t text, int32_t length, int letterSize, int32_t x, int32_t y) {
	int32_t across = x;
	for (uint64_t at = text; length && at + (uint32_t) letterSize <= W4_MEMORY; at += (uint32_t) letterSize) {
		unsigned const letter = w->memory[at] | (letterSize == 2 ? (unsigned) w->memory[at + 1] << 8 : 0);
		if (!letter) {
			break;
		}
		if (!wasmSpend(w->game, 8)) {
			return false;
		}
		if (letter == '\n') {
			y += 8;
			across = x;
		} else {
			if (letter >= 32 && letter <= 255) {
				struct W4Sprite const s = { .x = across, .y = y, .width = 8, .height = 8, .stride = 8 };
				blit(w, font, sizeof(font), (int64_t) (letter - 32) * 8, &s);
			}
			across += 8;
		}
		if (length > 0) {
			length = length > letterSize ? length - letterSize : 0;
		}
	}
	return true;
}
