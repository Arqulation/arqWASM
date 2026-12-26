/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later AND ISC
 *
 * Ported from the runtime of WASM-4 (github.com/aduros/wasm4), copyright (c) Bruno Garcia, whose ISC
 * license is in LICENSE.wasm4. */

// The sound: two pulse channels, a triangle and noise, each with an envelope and a slide. The arithmetic
// is the native runtime's, in the same order, so that the samples are the same; where a game can bring it
// numbers that go wrong differently on each computer, or never end, it is made to come out one way.

#include "w4.h"

#include <math.h>
#include <string.h>

enum { LOUDEST = 0x1333, TRIANGLE_LOUDEST = 0x2000, TRIANGLE_RELEASE = W4_RATE / 1000 };

// To the 16 bits of a sample; what doesn't fit 32 is 0, as x86 has it
static int16_t sample(double v) { return v > -2147483649.0 && v < 2147483648.0 ? (int16_t) (int32_t) v : 0; }

static float rampF(float from, float to, uint64_t time, uint64_t start, uint64_t end) {
	if (time >= end) {
		return to;
	}
	float const t = (float) (time - start) / (float) (end - start);
	return from + t * (to - from);
}

static int ramp(int from, int to, uint64_t time, uint64_t start, uint64_t end) {
	if (time >= end) {
		return to;
	}
	float const t = (float) (time - start) / (float) (end - start);
	return (int) ((float) from + t * (float) (to - from));
}

static int volumeNow(const struct W4Channel* c, uint64_t time) {
	if (time >= c->sustain && c->release - c->sustain > TRIANGLE_RELEASE) {
		return ramp(c->sustainVolume, 0, time, c->sustain, c->release);
	}
	if (time >= c->decay) {
		return c->sustainVolume;
	}
	if (time >= c->attack) {
		return ramp(c->peakVolume, c->sustainVolume, time, c->attack, c->decay);
	}
	return ramp(0, c->peakVolume, time, c->start, c->attack);
}

// Rounds a pulse's edges off, against aliasing
static float smooth(float phase, float step) {
	if (phase < step) {
		float const t = phase / step;
		return t + t - t * t;
	}
	if (phase > 1.f - step) {
		float const t = (phase - (1.f - step)) / step;
		return 1.f - (t + t - t * t);
	}
	return 1.f;
}

// 2 to the power v, worked out here since the libraries' powf differ in the last bit
static float power2(float v) {
	int const whole = (int) floorf(v + 0.5f);
	double const x = ((double) v - whole) * 0.693147180559945309417;
	double sum = 1;
	for (int i = 18; i; i--) {
		sum = 1 + sum * x / i;
	}
	return (float) ldexp(sum, whole);
}

float w4NoteFrequency(uint8_t note, uint8_t bend) {
	return power2(((float) note - 69.0f + (float) bend / 256.0f) / 12.0f) * 440.0f;
}

void w4SoundPower(struct W4Sound* s) {
	memset(s, 0, sizeof(*s));
	s->channels[3].seed = 1;
}

void w4Tone(struct W4Sound* s, uint32_t frequency, uint32_t duration, uint32_t volume, uint32_t flags) {
	int const which = flags & 3;
	struct W4Channel* const c = &s->channels[which];
	uint32_t const from = frequency & 0xffff, to = frequency >> 16;
	uint32_t const sustain = duration & 0xff, release = duration >> 8 & 0xff, decay = duration >> 16 & 0xff, attack = duration >> 24;
	int const sustainVolume = (volume & 0xff) < 100 ? (int) (volume & 0xff) : 100;
	int const peakVolume = (volume >> 8 & 0xff) < 100 ? (int) (volume >> 8 & 0xff) : 100;
	int const loudest = which == 2 ? TRIANGLE_LOUDEST : LOUDEST;

	// The wave starts anew unless the channel is still playing
	if (s->time > c->release && s->ticks != c->endTick) {
		c->phase = which == 2 ? 0.25f : 0;
	}
	bool const notes = flags & 0x40;
	c->from = notes ? w4NoteFrequency((uint8_t) from, (uint8_t) (from >> 8)) : (float) from;
	c->to = !to ? 0 : notes ? w4NoteFrequency((uint8_t) to, (uint8_t) (to >> 8)) : (float) to;
	c->start = s->time;
	c->attack = c->start + W4_RATE * attack / 60;
	c->decay = c->attack + W4_RATE * decay / 60;
	c->sustain = c->decay + W4_RATE * sustain / 60;
	c->release = c->sustain + W4_RATE * release / 60;
	c->endTick = s->ticks + attack + decay + sustain + release;
	c->sustainVolume = (int16_t) (loudest * sustainVolume / 100);
	c->peakVolume = (int16_t) (peakVolume ? loudest * peakVolume / 100 : loudest);
	c->pan = flags >> 4 & 3;
	if (which < 2) {
		static const float duties[4] = { 0.125f, 0.25f, 0.5f, 0.25f };
		c->duty = duties[flags >> 2 & 3];
	} else if (which == 2 && !release) {
		c->release += TRIANGLE_RELEASE;     // (against a pop where it stops)
	}
}

static uint16_t nextSeed(uint16_t seed) {
	seed ^= seed >> 7;
	seed ^= (uint16_t) (seed << 9);
	seed ^= seed >> 13;
	return seed;
}

// The noise so many steps on. It goes round all 65535 seeds but 0, so many steps are looked up in a list
// of them in their order, as a high frequency asks for thousands a sample.
static void noise(struct W4Channel* c, uint32_t steps) {
	static uint16_t order[65535], place[65536];
	if (steps < 32) {
		for (; steps; steps--) {
			c->seed = nextSeed(c->seed);
		}
	} else {
		if (!order[0]) {
			uint16_t seed = 1;
			for (uint32_t i = 0; i < 65535; i++) {
				order[i] = seed;
				place[seed] = (uint16_t) i;
				seed = nextSeed(seed);
			}
		}
		c->seed = order[(place[c->seed] + steps) % 65535];
	}
	c->random = (int16_t) (2 * (c->seed & 1) - 1);
}

static int16_t channelSample(struct W4Channel* c, int which, uint64_t time) {
	float const frequency = c->to > 0 ? rampF(c->from, c->to, time, c->start, c->release) : c->from;
	int const volume = volumeNow(c, time);
	if (which == 3) {
		c->phase += frequency * frequency / (1000000.f / 44100 * W4_RATE);
		if (c->phase > 0) {
			// (The runtime takes 1 off until it is 0 or less, which from 2 to the 24th on it never is)
			if (c->phase < 0x1000000) {
				float const steps = ceilf(c->phase);
				c->phase -= steps;
				noise(c, (uint32_t) steps);
			} else {
				c->phase = 0;
			}
		}
		return (int16_t) (volume * c->random);
	}
	float const step = frequency / W4_RATE;
	c->phase += step;
	if (c->phase >= 1) {
		c->phase--;
	}
	if (which == 2) {
		return sample(volume * (2 * fabs((double) (2 * c->phase - 1)) - 1));
	}
	bool const high = c->phase < c->duty;
	float const length = high ? c->duty : 1.f - c->duty;
	float const phase = (high ? c->phase : c->phase - c->duty) / length;
	return sample((float) (high ? volume : -volume) * smooth(phase, step / length));
}

void w4Samples(struct W4Sound* s, int16_t* out, int frames) {
	for (; frames; frames--, s->time++) {
		int left = 0, right = 0;
		for (int i = 0; i < 4; i++) {
			struct W4Channel* const c = &s->channels[i];
			if (s->time < c->release || s->ticks == c->endTick) {
				int const v = channelSample(c, i, s->time);
				left += c->pan != 2 ? v : 0;
				right += c->pan != 1 ? v : 0;
			}
		}
		*out++ = (int16_t) left;
		*out++ = (int16_t) right;
	}
}
