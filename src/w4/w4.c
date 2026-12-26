/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 * Licensed under the GNU General Public License, version 2 or (at your option) any later version: see LICENSE. */
#include "w4.h"

#include <string.h>

// The game's memory is little-endian, whatever the computer is
static void put16(uint8_t* p, uint32_t v) {
	p[0] = (uint8_t) v;
	p[1] = (uint8_t) (v >> 8);
}

static void put32(uint8_t* p, uint32_t v) {
	put16(p, v);
	put16(p + 2, v >> 16);
}

static uint32_t get32(const uint8_t* p) {
	return p[0] | (uint32_t) p[1] << 8 | (uint32_t) p[2] << 16 | (uint32_t) p[3] << 24;
}

void w4Power(struct W4* w) {
	static const uint32_t palette[4] = { 0xe0f8cf, 0x86c06c, 0x306850, 0x071821 };
	memset(w->s.memory, 0, sizeof(w->s.memory));
	for (int i = 0; i < 4; i++) {
		put32(w->s.memory + W4_AT_PALETTE + i * 4, palette[i]);
	}
	put16(w->s.memory + W4_AT_DRAW_COLORS, 0x1203);
	memset(w->samples, 0, sizeof(w->samples));
}

static void giveInput(struct W4* w) {
	uint8_t* const m = w->s.memory;
	memcpy(m + W4_AT_PADS, w->input.pads, W4_PLAYERS);
	put16(m + W4_AT_MOUSE_X, (uint16_t) w->input.mouseX);
	put16(m + W4_AT_MOUSE_Y, (uint16_t) w->input.mouseY);
	m[W4_AT_MOUSE_BUTTONS] = w->input.mouseButtons;
}

static void showPicture(struct W4* w) {
	uint32_t colours[4];
	for (int i = 0; i < 4; i++) {
		colours[i] = get32(w->s.memory + W4_AT_PALETTE + i * 4) & 0xffffff;
	}
	uint32_t* out = w->picture;
	for (int i = 0; i < W4_PICTURE_SIZE; i++) {
		uint8_t const four = w->s.memory[W4_AT_PICTURE + i];
		*out++ = colours[four & 3];
		*out++ = colours[four >> 2 & 3];
		*out++ = colours[four >> 4 & 3];
		*out++ = colours[four >> 6];
	}
}

void w4RunFrame(struct W4* w) {
	giveInput(w);
	// (The game's update() goes here, once there is an engine to run it)
	showPicture(w);
}

// --- States: a header, then the memory, the disk's size and the disk

static const uint8_t stateHeader[8] = { 'a', 'r', 'q', 'W', '4', 0, 0, 1 };

size_t w4StateSize(void) { return sizeof(stateHeader) + W4_MEMORY + 4 + W4_DISK; }

void w4SaveState(const struct W4* w, uint8_t* out) {
	memcpy(out, stateHeader, sizeof(stateHeader));
	out += sizeof(stateHeader);
	memcpy(out, w->s.memory, W4_MEMORY);
	put32(out + W4_MEMORY, w->s.diskSize);
	memcpy(out + W4_MEMORY + 4, w->s.disk, W4_DISK);
}

bool w4LoadState(struct W4* w, const uint8_t* in, size_t size) {
	if (size < w4StateSize() || memcmp(in, stateHeader, sizeof(stateHeader))) {
		return false;
	}
	in += sizeof(stateHeader);
	uint32_t const diskSize = get32(in + W4_MEMORY);
	if (diskSize > W4_DISK) {
		return false;
	}
	memcpy(w->s.memory, in, W4_MEMORY);
	w->s.diskSize = diskSize;
	memcpy(w->s.disk, in + W4_MEMORY + 4, W4_DISK);
	return true;
}
