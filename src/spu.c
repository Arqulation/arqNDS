/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 * Licensed under the GNU General Public License, version 2 or (at your option) any later version: see LICENSE. */
#include "spu.h"
#include "dsi.h"
#include "dsidsp.h"

#include "nds.h"

#include <stdlib.h>
#include <string.h>

// The sound unit ("DS Sound"): 16 channels of PCM8, PCM16, IMA-ADPCM, PSG or noise, mixed with
// volume and panning, the master volume and bias, and two capture units. Channel timers count at
// half the bus clock; the mixer's output is taken every 1024 bus cycles.

enum { SAMPLE_PERIOD = 2048 };

struct Channel {
	uint32_t control;
	uint32_t source;
	uint16_t timer;
	uint16_t loopStart;
	uint32_t length;
	// Playing: the timer's count, the position in samples (negative while the start is delayed),
	// the current sample, and the ADPCM state with its copy at the loop start.
	uint32_t counter;
	int32_t position;
	int32_t sample;
	int32_t adpcmValue, adpcmIndex;
	int32_t loopValue, loopIndex;
	bool loopSaved;
	uint16_t noise;
	bool active;
};

struct Capture {
	uint8_t control;
	uint32_t dest;
	uint16_t length;
	uint32_t counter;
	uint32_t position;
};

struct Spu {
	struct Channel ch[16];
	struct Capture cap[2];
	uint16_t soundcnt;
	uint16_t bias;
};

// What is heard can be smoothed between a channel's samples (spuSetInterpolation): the output only,
// as captures take the samples as they are, so the game's memory doesn't change. Kept beside struct
// Spu, so states without it still load: each PCM or ADPCM channel's three samples before its current
// one (newest first), which a state keeps in its own section.
struct Heard {
	int mode;
	int32_t history[16][3];
};

struct SpuWithHeard {
	struct Spu spu;
	struct Heard heard;
};

static int format(const struct Channel* c) {
	return (int) ((c->control >> 29) & 3);
}

static struct Heard* heardOf(struct Spu* s) {
	return &((struct SpuWithHeard*) s)->heard;
}

// (1 - cos(pi x)) / 2 for x in 256ths, in 65536ths.
static const int32_t cosineRamp[256] = {
	0, 2, 10, 22, 39, 62, 89, 121, 158, 200, 246, 298, 355, 416, 482, 554,
	630, 710, 796, 887, 982, 1082, 1187, 1297, 1411, 1530, 1654, 1782, 1915, 2053, 2196, 2343,
	2494, 2650, 2811, 2976, 3146, 3320, 3499, 3682, 3869, 4061, 4257, 4457, 4662, 4871, 5084, 5301,
	5522, 5748, 5977, 6211, 6448, 6690, 6935, 7185, 7438, 7695, 7956, 8220, 8489, 8760, 9036, 9315,
	9598, 9884, 10173, 10466, 10762, 11062, 11365, 11671, 11980, 12293, 12608, 12927, 13248, 13573, 13900, 14230,
	14563, 14899, 15237, 15578, 15922, 16268, 16617, 16968, 17321, 17677, 18035, 18395, 18758, 19122, 19489, 19858,
	20228, 20601, 20975, 21351, 21729, 22108, 22489, 22872, 23256, 23641, 24028, 24417, 24806, 25197, 25588, 25981,
	26375, 26770, 27166, 27563, 27960, 28358, 28757, 29156, 29556, 29957, 30357, 30759, 31160, 31562, 31964, 32366,
	32768, 33170, 33572, 33974, 34376, 34777, 35179, 35579, 35980, 36380, 36779, 37178, 37576, 37973, 38370, 38766,
	39161, 39555, 39948, 40339, 40730, 41119, 41508, 41895, 42280, 42664, 43047, 43428, 43807, 44185, 44561, 44935,
	45308, 45678, 46047, 46414, 46778, 47141, 47501, 47859, 48215, 48568, 48919, 49268, 49614, 49958, 50299, 50637,
	50973, 51306, 51636, 51963, 52288, 52609, 52928, 53243, 53556, 53865, 54171, 54474, 54774, 55070, 55363, 55652,
	55938, 56221, 56500, 56776, 57047, 57316, 57580, 57841, 58098, 58351, 58601, 58846, 59088, 59325, 59559, 59788,
	60014, 60235, 60452, 60665, 60874, 61079, 61279, 61475, 61667, 61854, 62037, 62216, 62390, 62560, 62725, 62886,
	63042, 63193, 63340, 63483, 63621, 63754, 63882, 64006, 64125, 64239, 64349, 64454, 64554, 64649, 64740, 64826,
	64906, 64982, 65054, 65120, 65181, 65238, 65290, 65336, 65378, 65415, 65447, 65474, 65497, 65514, 65526, 65534,
};

static const int16_t adpcmTable[89] = {
	0x0007, 0x0008, 0x0009, 0x000A, 0x000B, 0x000C, 0x000D, 0x000E, 0x0010, 0x0011, 0x0013, 0x0015,
	0x0017, 0x0019, 0x001C, 0x001F, 0x0022, 0x0025, 0x0029, 0x002D, 0x0032, 0x0037, 0x003C, 0x0042,
	0x0049, 0x0050, 0x0058, 0x0061, 0x006B, 0x0076, 0x0082, 0x008F, 0x009D, 0x00AD, 0x00BE, 0x00D1,
	0x00E6, 0x00FD, 0x0117, 0x0133, 0x0151, 0x0173, 0x0198, 0x01C1, 0x01EE, 0x0220, 0x0256, 0x0292,
	0x02D4, 0x031C, 0x036C, 0x03C3, 0x0424, 0x048E, 0x0502, 0x0583, 0x0610, 0x06AB, 0x0756, 0x0812,
	0x08E0, 0x09C3, 0x0ABD, 0x0BD0, 0x0CFF, 0x0E4C, 0x0FBA, 0x114C, 0x1307, 0x14EE, 0x1706, 0x1954,
	0x1BDC, 0x1EA5, 0x21B6, 0x2515, 0x28CA, 0x2CDF, 0x315B, 0x364B, 0x3BB9, 0x41B2, 0x4844, 0x4F7E,
	0x5771, 0x602F, 0x69CE, 0x7462, 0x7FFF,
};
static const int8_t indexTable[8] = { -1, -1, -1, -1, 2, 4, 6, 8 };

struct Spu* spuCreate(void) {
	return calloc(1, sizeof(struct SpuWithHeard));
}

void spuDestroy(struct Spu* s) {
	free(s);
}

void spuReset(struct NDS* nds) {
	memset(nds->spu, 0, sizeof(*nds->spu));
	memset(heardOf(nds->spu)->history, 0, sizeof(heardOf(nds->spu)->history));
	// The firmware leaves the bias at its usual 200h: games start their sound without setting it.
	nds->spu->bias = 0x200;
}

size_t spuStateSize(void) {
	return sizeof(struct Spu);
}

void spuStateSave(const struct NDS* nds, uint8_t* out) {
	memcpy(out, nds->spu, sizeof(struct Spu));
}

void spuStateLoad(struct NDS* nds, const uint8_t* in) {
	memcpy(nds->spu, in, sizeof(struct Spu));
}

size_t spuHistorySize(void) {
	return sizeof(((struct Heard*) 0)->history);
}

// Zeros without interpolation, so a state is the same bytes whatever was heard before.
void spuHistorySave(const struct NDS* nds, uint8_t* out) {
	const struct Heard* h = heardOf(nds->spu);
	if (h->mode) {
		memcpy(out, h->history, sizeof(h->history));
	} else {
		memset(out, 0, sizeof(h->history));
	}
}

void spuHistoryLoad(struct NDS* nds, const uint8_t* in) {
	struct Heard* h = heardOf(nds->spu);
	if (in) {
		memcpy(h->history, in, sizeof(h->history));
	} else {
		memset(h->history, 0, sizeof(h->history));
	}
}

void spuSetInterpolation(struct NDS* nds, int mode) {
	struct Heard* h = heardOf(nds->spu);
	if (mode != h->mode) {
		memset(h->history, 0, sizeof(h->history));
	}
	h->mode = mode;
}

static void pushHistory(int32_t* history, int32_t sample) {
	history[2] = history[1];
	history[1] = history[0];
	history[0] = sample;
}

// What is heard of a PCM or ADPCM channel whose current sample is `sample` and timer count `counter`:
// Linear and Cosine go from the sample before to this one through its time, Cubic (Catmull-Rom) and
// Gaussian (a cubic B-spline, a smooth four-sample blur) one sample behind, through the two before.
static int32_t interpolate(int mode, const int32_t* history, int32_t sample, uint32_t counter, uint32_t timer) {
	uint32_t const period = 0x10000 - timer;
	int64_t const t = counter <= timer || !period ? 0 : (int64_t) (((uint64_t) (counter - timer) << 16) / period);
	int64_t const p0 = history[2], p1 = history[1], p2 = history[0], p3 = sample;
	int64_t v;
	switch (mode) {
	case SPU_INTERPOLATE_LINEAR:
		v = p2 + (((p3 - p2) * t) >> 16);
		break;
	case SPU_INTERPOLATE_COSINE:
		v = p2 + (((p3 - p2) * cosineRamp[t >> 8 & 255]) >> 16);
		break;
	case SPU_INTERPOLATE_CUBIC: {
		int64_t x = 3 * (p1 - p2) + p3 - p0;
		x = ((x * t) >> 16) + 2 * p0 - 5 * p1 + 4 * p2 - p3;
		x = ((x * t) >> 16) + p2 - p0;
		v = p1 + ((x * t) >> 17);
		break;
	}
	default: {
		// Weights in 65536ths, times 6.
		int64_t const t2 = (t * t) >> 16, t3 = (t2 * t) >> 16, u = 65536 - t;
		int64_t const u3 = (((u * u) >> 16) * u) >> 16;
		int64_t const w0 = u3, w1 = 3 * t3 - 6 * t2 + 4 * 65536, w2 = -3 * t3 + 3 * t2 + 3 * t + 65536, w3 = t3;
		v = (p0 * w0 + p1 * w1 + p2 * w2 + p3 * w3) / (6 * 65536);
		break;
	}
	}
	return (int32_t) (v < -0x8000 ? -0x8000 : v > 0x7FFF ? 0x7FFF : v);
}

// What is heard of channel i now (its sample as it is, but smoothed for PCM and ADPCM with an
// interpolation on).
static int32_t heardSample(struct Spu* s, int i) {
	const struct Channel* c = &s->ch[i];
	const struct Heard* h = heardOf(s);
	if (!h->mode || !c->active || format(c) == 3 || !c->timer) {
		return c->sample;
	}
	return interpolate(h->mode, h->history[i], c->sample, c->counter, c->timer);
}

void spuStart(struct NDS* nds) {
	ndsSchedule(nds, EV_SPU, nds->now + SAMPLE_PERIOD);
}

static void start(struct Spu* s, int i) {
	struct Channel* c = &s->ch[i];
	c->active = true;
	c->counter = c->timer;
	c->sample = 0;
	c->loopSaved = false;
	c->noise = 0x7FFF;
	memset(heardOf(s)->history[i], 0, sizeof(heardOf(s)->history[i]));
	// Delayed starts: PSG/noise 1 sample, PCM 3, ADPCM 11 (3 plus the header's 8).
	switch (format(c)) {
	case 3:
		c->position = -1;
		break;
	case 2:
		c->position = -11;
		break;
	default:
		c->position = -3;
		break;
	}
}

// The total samples before the end in one-shot mode, or the end of the loop.
static int32_t totalSamples(const struct Channel* c) {
	uint32_t words = (uint32_t) c->loopStart + c->length;
	switch (format(c)) {
	case 0:
		return (int32_t) (words * 4);
	case 1:
		return (int32_t) (words * 2);
	default:
		return (int32_t) ((words - 1) * 8);
	}
}

static int32_t loopSamples(const struct Channel* c) {
	switch (format(c)) {
	case 0:
		return (int32_t) c->loopStart * 4;
	case 1:
		return (int32_t) c->loopStart * 2;
	default:
		return c->loopStart ? (int32_t) (c->loopStart - 1) * 8 : 0;
	}
}

// Moves a channel on by one sample.
// Sample data, from main RAM directly (where it nearly always is), else through the ARM7's bus.
static uint32_t sampleData(struct NDS* nds, uint32_t address, int size) {
	if ((address >> 24) == 0x02) {
		const uint8_t* p = &nds->main[address & nds->mainMask & ~(uint32_t) (size - 1)];
		return size == 1 ? p[0] : size == 2 ? (uint32_t) (p[0] | p[1] << 8) : p[0] | (uint32_t) p[1] << 8 | (uint32_t) p[2] << 16 | (uint32_t) p[3] << 24;
	}
	return ndsRead7(nds, address, size);
}

// One ADPCM nibble: the value and index on, and the value as the sample. Without branches on the
// bits, which no predictor guesses: the table's steps are positive, so the divisions are shifts,
// and only the side the value moves towards is clamped.
static inline void adpcmNibble(int32_t* value, int32_t* index, int data) {
	int32_t const t = adpcmTable[*index];
	int32_t const diff = (t >> 3) + ((t >> 2) & -(data & 1)) + ((t >> 1) & -((data >> 1) & 1)) + (t & -((data >> 2) & 1));
	bool const down = data & 8;
	int32_t const low = down ? -0x7FFF : INT32_MIN, high = down ? INT32_MAX : 0x7FFF;
	int32_t const v = *value + (down ? -diff : diff);
	*value = v < low ? low : v > high ? high : v;
	int32_t const next = *index + indexTable[data & 7];
	*index = next < 0 ? 0 : next > 88 ? 88 : next;
}

static inline void adpcmStep(struct Channel* c, int data) {
	adpcmNibble(&c->adpcmValue, &c->adpcmIndex, data);
	c->sample = c->adpcmValue;
}

static void runChannel(struct NDS* nds, int i, uint32_t ticks);

static void nextSample(struct NDS* nds, int i) {
	struct Spu* s = nds->spu;
	struct Channel* c = &s->ch[i];
	int const fmt = format(c);
	if (fmt == 3) {
		c->position++;
		if (c->position < 0) {
			return;
		}
		if (i >= 8 && i <= 13) {
			int duty = (int) ((c->control >> 24) & 7);
			int step = c->position & 7;
			c->sample = (duty != 7 && step >= 7 - duty) ? 0x7FFF : -0x7FFF;
		} else if (i >= 14) {
			bool carry = c->noise & 1;
			c->noise >>= 1;
			if (carry) {
				c->noise ^= 0x6000;
				c->sample = -0x7FFF;
			} else {
				c->sample = 0x7FFF;
			}
		} else {
			c->sample = 0;
		}
		return;
	}
	c->position++;
	if (fmt == 2 && c->position == 0) {
		uint32_t header = sampleData(nds, c->source, 4);
		c->adpcmValue = (int16_t) header;
		c->adpcmIndex = (int32_t) ((header >> 16) & 0x7F);
		if (c->adpcmIndex > 88) {
			c->adpcmIndex = 88;
		}
	}
	if (c->position < 0) {
		return;
	}
	int32_t const total = totalSamples(c);
	int const repeat = (int) ((c->control >> 27) & 3);
	if (c->position >= total) {
		if (repeat == 1) {
			c->position = loopSamples(c);
			if (fmt == 2 && c->loopSaved) {
				c->adpcmValue = c->loopValue;
				c->adpcmIndex = c->loopIndex;
			}
		} else {
			// One-shot: the busy bit clears, the last sample stays only with Hold.
			c->control &= ~0x80000000u;
			c->active = false;
			if (!(c->control & 0x8000)) {
				c->sample = 0;
			}
			return;
		}
	}
	switch (fmt) {
	case 0:
		c->sample = (int8_t) sampleData(nds, c->source + (uint32_t) c->position, 1) << 8;
		break;
	case 1:
		c->sample = (int16_t) sampleData(nds, c->source + (uint32_t) c->position * 2, 2);
		break;
	case 2: {
		if (repeat == 1 && c->position == loopSamples(c) && !c->loopSaved) {
			c->loopValue = c->adpcmValue;
			c->loopIndex = c->adpcmIndex;
			c->loopSaved = true;
		}
		uint8_t byte = (uint8_t) sampleData(nds, c->source + 4 + (uint32_t) c->position / 2, 1);
		adpcmStep(c, (byte >> ((c->position & 1) * 4)) & 0xF);
		break;
	}
	}
}

// channelBatch for PSG and noise (nextSample's format 3), which never stop by themselves.
static void psgBatch(struct Channel* c, int i, int count, int32_t* out) {
	uint32_t const timer = c->timer;
	uint32_t counter = c->counter;
	int32_t position = c->position, sample = c->sample;
	uint32_t noise = c->noise;
	int const duty = (int) ((c->control >> 24) & 7);
	for (int n = 0; n < count; ++n) {
		if (c->active) {
			counter += 512;
			while (counter >= 0x10000) {
				counter = counter - 0x10000 + timer;
				position++;
				if (position < 0) {
					continue;
				}
				if (i >= 8 && i <= 13) {
					sample = (duty != 7 && (position & 7) >= 7 - duty) ? 0x7FFF : -0x7FFF;
				} else if (i >= 14) {
					bool const carry = noise & 1;
					noise >>= 1;
					if (carry) {
						noise ^= 0x6000;
						sample = -0x7FFF;
					} else {
						sample = 0x7FFF;
					}
				} else {
					sample = 0;
				}
			}
			counter &= 0xFFFF;
		}
		out[n] = sample;
	}
	c->counter = counter;
	c->position = position;
	c->sample = sample;
	c->noise = noise;
}

// channelBatch for PCM and ADPCM (format fmt, a constant in each copy), with the channel's state in
// locals between the samples nextSample makes.
static inline __attribute__((always_inline)) void pcmBatch(struct NDS* nds, struct Channel* c, int i, int fmt, int count, int32_t* out, int32_t* heard) {
	struct Heard* const h = heardOf(nds->spu);
	int const mode = heard ? h->mode : 0;
	int32_t* const history = h->history[i];
	int32_t const total = totalSamples(c);
	int const repeat = (int) ((c->control >> 27) & 3);
	int32_t loopAt = fmt == 2 && repeat == 1 && !c->loopSaved ? loopSamples(c) : -1;
	uint32_t const timer = c->timer, source = c->source, mask = nds->mainMask;
	const uint8_t* const main = nds->main;
	uint32_t counter = c->counter;
	int32_t position = c->position, sample = c->sample, value = c->adpcmValue, index = c->adpcmIndex;
	bool active = c->active;
	for (int n = 0; n < count; ++n) {
		if (active) {
			counter += 512;
			while (counter >= 0x10000) {
				counter = counter - 0x10000 + timer;
				if (mode) {
					pushHistory(history, sample);
				}
				int32_t const p = position + 1;
				uint32_t const address = fmt == 0 ? source + (uint32_t) p : fmt == 1 ? source + (uint32_t) p * 2 : source + 4 + (uint32_t) p / 2;
				if (p <= 0 || p >= total || p == loopAt || (address >> 24) != 0x02) {
					c->position = position;
					c->sample = sample;
					c->adpcmValue = value;
					c->adpcmIndex = index;
					nextSample(nds, i);
					position = c->position;
					sample = c->sample;
					value = c->adpcmValue;
					index = c->adpcmIndex;
					active = c->active;
					loopAt = fmt == 2 && repeat == 1 && !c->loopSaved ? loopSamples(c) : -1;
					if (!active) {
						break;
					}
					continue;
				}
				position = p;
				if (fmt == 0) {
					sample = (int8_t) main[address & mask] << 8;
				} else if (fmt == 1) {
					const uint8_t* const q = &main[address & mask & ~1u];
					sample = (int16_t) (q[0] | q[1] << 8);
				} else {
					adpcmNibble(&value, &index, (main[address & mask] >> ((p & 1) * 4)) & 0xF);
					sample = value;
				}
			}
			counter &= 0xFFFF;
		}
		out[n] = sample;
		if (heard) {
			heard[n] = mode && active ? interpolate(mode, history, sample, counter, timer) : sample;
		}
	}
	c->counter = counter;
	c->position = position;
	c->sample = sample;
	c->adpcmValue = value;
	c->adpcmIndex = index;
}

// A channel's next `count` samples, each after 512 more timer ticks, into out: runChannel's and
// nextSample's work with what stays the same through the batch worked out once. PCM and ADPCM
// samples read from main RAM, away from the delayed start, the end and ADPCM's loop point, are made
// here; the rest go through nextSample.
// With heard (and an interpolation on), what is heard of each goes there.
static void channelBatch(struct NDS* nds, int i, int count, int32_t* out, int32_t* heard) {
	struct Channel* c = &nds->spu->ch[i];
	int const fmt = format(c);
	if (c->timer == 0 || fmt == 3) {
		if (c->timer == 0) {
			for (int n = 0; n < count; ++n) {
				out[n] = c->sample;
			}
		} else {
			psgBatch(c, i, count, out);
		}
		if (heard) {
			memcpy(heard, out, (size_t) count * sizeof(*out));
		}
		return;
	}
	if (fmt == 0) {
		pcmBatch(nds, c, i, 0, count, out, heard);
	} else if (fmt == 1) {
		pcmBatch(nds, c, i, 1, count, out, heard);
	} else {
		pcmBatch(nds, c, i, 2, count, out, heard);
	}
}

// Runs a channel's timer for `ticks` half-bus-clock ticks.
static void runChannel(struct NDS* nds, int i, uint32_t ticks) {
	struct Channel* c = &nds->spu->ch[i];
	if (!c->active || c->timer == 0) {
		return;
	}
	uint32_t counter = c->counter + ticks;
	struct Heard* const h = heardOf(nds->spu);
	while (counter >= 0x10000 && c->active) {
		counter = counter - 0x10000 + c->timer;
		if (h->mode && format(c) != 3) {
			pushHistory(h->history[i], c->sample);
		}
		nextSample(nds, i);
	}
	c->counter = counter & 0xFFFF;
}

// 7-bit volume and pan settings 0..126, 127 mean N = 0..126, 128.
static int32_t factor7(uint32_t v) {
	v &= 0x7F;
	return v == 127 ? 128 : (int32_t) v;
}

static void output(struct NDS* nds, int64_t mixL, int64_t mixR, const int64_t* left, const int64_t* right);

// The captures' part of a sample: the mixer (clipped to 16.8) or channel 0/2 (left and right hold at
// least channels 0-3), written on channel 1's or 3's timer.
static void captureSample(struct NDS* nds, int64_t mixL, int64_t mixR, const int64_t* left, const int64_t* right) {
	struct Spu* s = nds->spu;
	for (int x = 0; x < 2; ++x) {
		struct Capture* cp = &s->cap[x];
		if (!(cp->control & 0x80)) {
			continue;
		}
		int64_t in;
		if (cp->control & 2) {
			int a = x * 2;
			in = (x ? right[a] : left[a]);
			if (cp->control & 1) {
				in += x ? right[a + 1] : left[a + 1];
				// The addition's overflow bug: the result is cut to 16 bits.
				in = (int16_t) (in >> 8) * 256;
			} else if ((x ? right[a] : left[a]) < 0 && (x ? right[a + 1] : left[a + 1]) < 0) {
				in = -0x8000 * 256;
			}
		} else {
			in = x ? mixR : mixL;
			in = in < -0x800000 ? -0x800000 : in > 0x7FFFFF ? 0x7FFFFF : in;
		}
		// The capture runs on channel 1's or 3's timer.
		struct Channel* timer = &s->ch[x * 2 + 1];
		uint32_t counter = cp->counter + 512;
		while (counter >= 0x10000) {
			counter = counter - 0x10000 + timer->timer;
			uint32_t words = cp->length ? cp->length : 1;
			// The fraction goes; with its top bit set the value rounds towards zero.
			int const fraction = (cp->control & 8) ? 16 : 8;
			int64_t whole = in >> fraction;
			if (in < 0 && ((in >> (fraction - 1)) & 1)) {
				whole += 1;
			}
			if (cp->control & 8) {
				ndsWrite7(nds, cp->dest + cp->position, (uint32_t) whole & 0xFF, 1);
				cp->position += 1;
			} else {
				ndsWrite7(nds, cp->dest + cp->position, (uint32_t) whole & 0xFFFF, 2);
				cp->position += 2;
			}
			if (cp->position >= words * 4) {
				cp->position = 0;
				if (cp->control & 4) {
					cp->control &= ~0x80;
					break;
				}
			}
		}
		cp->counter = counter & 0xFFFF;
	}
}

// Fast mode makes its samples eight at a time.
enum { FAST_SAMPLES = 8 };

// One sample: the channels on by 1024 bus cycles, mixed, captured and output. The channels in
// `batched` were run ahead, their sample here being made[i][n] (0 once stopped without Hold).
static void mixSampleWith(struct NDS* nds, unsigned batched, int32_t (*made)[FAST_SAMPLES], int32_t (*heardMade)[FAST_SAMPLES], int n) {
	struct Spu* s = nds->spu;
	// Half the bus clock over 1024 bus cycles.
	for (int i = 0; i < 16; ++i) {
		if (s->ch[i].active && !(batched >> i & 1)) {
			runChannel(nds, i, 512);
		}
	}
	// Each channel through its volume, divider and panning, to 16.8 bits ("Channel/Mixer
	// Bit-Widths"); a stopped channel without Hold gives nothing.
	static const int shifts[4] = { 0, 1, 2, 4 };
	int64_t left[16] = { 0 }, right[16] = { 0 };
	// With an interpolation on, what is heard alongside, for the output.
	bool const smooth = heardOf(s)->mode != 0;
	int64_t heardLeft[16] = { 0 }, heardRight[16] = { 0 };
	unsigned heard = 0;
	for (int i = 0; i < 16; ++i) {
		struct Channel* c = &s->ch[i];
		bool const ahead = batched >> i & 1;
		if (!ahead && !c->active && !(c->control & 0x8000)) {
			continue;
		}
		heard |= 1u << i;
		// 16.4 after the divider, 16.11 after the volume, 16.18 after panning, 16.8 kept.
		int const shift = shifts[(c->control >> 8) & 3];
		int64_t const volume = factor7(c->control);
		int32_t const pan = factor7(c->control >> 16);
		int64_t const v = (((int64_t) (ahead ? made[i][n] : c->sample) << 4) >> shift) * volume;
		left[i] = (v * (128 - pan)) >> 10;
		right[i] = (v * pan) >> 10;
		if (smooth) {
			int64_t const hv = (((int64_t) (ahead ? heardMade[i][n] : heardSample(s, i)) << 4) >> shift) * volume;
			heardLeft[i] = (hv * (128 - pan)) >> 10;
			heardRight[i] = (hv * pan) >> 10;
		}
	}
	// Channels 1 and 3 can be left out of the mixer.
	if (s->soundcnt & 0x1000) {
		heard &= ~2u;
	}
	if (s->soundcnt & 0x2000) {
		heard &= ~8u;
	}
	int64_t mixL = 0, mixR = 0, heardL = 0, heardR = 0;
	for (; heard; heard &= heard - 1) {
		int const i = __builtin_ctz(heard);
		mixL += left[i];
		mixR += right[i];
		heardL += heardLeft[i];
		heardR += heardRight[i];
	}
	captureSample(nds, mixL, mixR, left, right);
	if (smooth) {
		output(nds, heardL, heardR, heardLeft, heardRight);
	} else {
		output(nds, mixL, mixR, left, right);
	}
}

static void mixSample(struct NDS* nds) {
	mixSampleWith(nds, 0, NULL, NULL, 0);
}

// Whether a channel may read what a running capture writes: its data and a capture's buffer in main
// RAM overlap (anywhere else counts as overlapping).
static bool readsCapture(const struct NDS* nds, const struct Channel* c) {
	const struct Spu* s = nds->spu;
	if (format(c) == 3) {
		return false;
	}
	uint32_t const mask = nds->mainMask;
	uint32_t const from = c->source & mask, bytes = 4 * ((uint32_t) c->loopStart + c->length);
	for (int x = 0; x < 2; ++x) {
		const struct Capture* cp = &s->cap[x];
		if (!(cp->control & 0x80)) {
			continue;
		}
		if ((c->source >> 24) != 0x02 || (cp->dest >> 24) != 0x02 || bytes > mask) {
			return true;
		}
		uint32_t const to = cp->dest & mask, length = 4 * (uint32_t) (cp->length ? cp->length : 1);
		// Both ranges, wrapping in main RAM, against each other.
		if (((to - from) & mask) < bytes || ((from - to) & mask) < length) {
			return true;
		}
	}
	return false;
}

// Fast mode's eight samples while a capture runs: the channels that can't read its buffer are run
// ahead (channelBatch), the rest sample by sample between the captures' writes.
static void mixBatchCapture(struct NDS* nds) {
	struct Spu* s = nds->spu;
	int32_t made[16][FAST_SAMPLES], heardMade[16][FAST_SAMPLES];
	bool const smooth = heardOf(s)->mode != 0;
	unsigned batched = 0;
	for (int i = 0; i < 16; ++i) {
		struct Channel* c = &s->ch[i];
		if ((c->active || (c->control & 0x8000)) && !readsCapture(nds, c)) {
			channelBatch(nds, i, FAST_SAMPLES, made[i], smooth ? heardMade[i] : NULL);
			batched |= 1u << i;
		}
	}
	// A capture writing anywhere but main RAM could reach the sound registers between samples.
	for (int x = 0; x < 2; ++x) {
		if ((s->cap[x].control & 0x80) && (s->cap[x].dest >> 24) != 0x02) {
			for (int n = 0; n < FAST_SAMPLES; ++n) {
				mixSampleWith(nds, batched, made, heardMade, n);
			}
			return;
		}
	}
	// The channels run ahead go through mixSampleWith's arithmetic for all eight samples at once;
	// the rest join them sample by sample.
	static const int shifts[4] = { 0, 1, 2, 4 };
	int64_t mixL[FAST_SAMPLES] = { 0 }, mixR[FAST_SAMPLES] = { 0 };
	// Channels 0-3, which the captures and the output can take as they are.
	int64_t left[FAST_SAMPLES][4] = { { 0 } }, right[FAST_SAMPLES][4] = { { 0 } };
	// What is heard, with an interpolation on, for the output.
	int64_t heardL[FAST_SAMPLES] = { 0 }, heardR[FAST_SAMPLES] = { 0 };
	int64_t heardLeft[FAST_SAMPLES][4] = { { 0 } }, heardRight[FAST_SAMPLES][4] = { { 0 } };
	for (unsigned rest = batched; rest; rest &= rest - 1) {
		int const i = __builtin_ctz(rest);
		struct Channel* c = &s->ch[i];
		int const shift = shifts[(c->control >> 8) & 3];
		int64_t const volume = factor7(c->control);
		int32_t const pan = factor7(c->control >> 16);
		bool const mixed = !(i == 1 && (s->soundcnt & 0x1000)) && !(i == 3 && (s->soundcnt & 0x2000));
		for (int n = 0; n < FAST_SAMPLES; ++n) {
			int64_t const v = (((int64_t) made[i][n] << 4) >> shift) * volume;
			int64_t const l = (v * (128 - pan)) >> 10, r = (v * pan) >> 10;
			if (mixed) {
				mixL[n] += l;
				mixR[n] += r;
			}
			if (i < 4) {
				left[n][i] = l;
				right[n][i] = r;
			}
			if (smooth) {
				int64_t const hv = (((int64_t) heardMade[i][n] << 4) >> shift) * volume;
				int64_t const hl = (hv * (128 - pan)) >> 10, hr = (hv * pan) >> 10;
				if (mixed) {
					heardL[n] += hl;
					heardR[n] += hr;
				}
				if (i < 4) {
					heardLeft[n][i] = hl;
					heardRight[n][i] = hr;
				}
			}
		}
	}
	for (int n = 0; n < FAST_SAMPLES; ++n) {
		for (int i = 0; i < 16; ++i) {
			struct Channel* c = &s->ch[i];
			if (batched >> i & 1) {
				continue;
			}
			if (c->active) {
				runChannel(nds, i, 512);
			}
			if (!c->active && !(c->control & 0x8000)) {
				continue;
			}
			int const shift = shifts[(c->control >> 8) & 3];
			int64_t const volume = factor7(c->control);
			int64_t const v = (((int64_t) c->sample << 4) >> shift) * volume;
			int32_t const pan = factor7(c->control >> 16);
			int64_t const l = (v * (128 - pan)) >> 10, r = (v * pan) >> 10;
			bool const mixed = !(i == 1 && (s->soundcnt & 0x1000)) && !(i == 3 && (s->soundcnt & 0x2000));
			if (mixed) {
				mixL[n] += l;
				mixR[n] += r;
			}
			if (i < 4) {
				left[n][i] = l;
				right[n][i] = r;
			}
			if (smooth) {
				int64_t const hv = (((int64_t) heardSample(s, i) << 4) >> shift) * volume;
				int64_t const hl = (hv * (128 - pan)) >> 10, hr = (hv * pan) >> 10;
				if (mixed) {
					heardL[n] += hl;
					heardR[n] += hr;
				}
				if (i < 4) {
					heardLeft[n][i] = hl;
					heardRight[n][i] = hr;
				}
			}
		}
		captureSample(nds, mixL[n], mixR[n], left[n], right[n]);
		if (smooth) {
			output(nds, heardL[n], heardR[n], heardLeft[n], heardRight[n]);
		} else {
			output(nds, mixL[n], mixR[n], left[n], right[n]);
		}
	}
}

// Output selection (the mixer, or channels 1 and 3 as they are), master volume, bias and clipping
// to 10 bits, as a sample of the frontend's audio.
static void output(struct NDS* nds, int64_t mixL, int64_t mixR, const int64_t* left, const int64_t* right) {
	struct Spu* s = nds->spu;
	int64_t outs[2];
	for (int side = 0; side < 2; ++side) {
		int sel = (s->soundcnt >> (side ? 10 : 8)) & 3;
		int64_t mix = side ? mixR : mixL;
		const int64_t* chans = side ? right : left;
		switch (sel) {
		case 1:
			mix = chans[1];
			break;
		case 2:
			mix = chans[3];
			break;
		case 3:
			mix = chans[1] + chans[3];
			break;
		}
		int64_t v = 0;
		// Master volume N/128/64 makes 14.21; the fraction is dropped.
		if (s->soundcnt & 0x8000) {
			v = (mix * factor7(s->soundcnt)) >> 21;
		}
		v += s->bias & 0x3FF;
		outs[side] = v < 0 ? 0 : v > 0x3FF ? 0x3FF : v;
	}
	// Less the bias, as the speaker and headphones are AC-coupled: games lower it to 0 before they sleep
	// (so the speaker doesn't click) and raise it when they wake, which is silence either way.
	int64_t const bias = s->bias & 0x3FF;
	int32_t left16 = (int32_t) (outs[0] - bias) << 6;
	int32_t right16 = (int32_t) (outs[1] - bias) << 6;
	// On the DSi, SNDEXCNT mixes this sound with the DSP's in eighths, and mutes or stops the output
	// ("DSi Microphone and SoundExt").
	if (nds->dsiMode) {
		uint16_t const ext = nds->dsi->soundExt;
		int32_t const ratio = (ext & 0xF) > 8 ? 8 : ext & 0xF;
		int32_t dspLeft, dspRight;
		dsiDspSample(nds, &dspLeft, &dspRight);
		if (!(ext & 0x8000) || (ext & 0x4000)) {
			left16 = right16 = 0;
		} else {
			int32_t const l = (left16 * ratio + dspLeft * (8 - ratio)) / 8, r = (right16 * ratio + dspRight * (8 - ratio)) / 8;
			left16 = l < -32768 ? -32768 : l > 32767 ? 32767 : l;
			right16 = r < -32768 ? -32768 : r > 32767 ? 32767 : r;
		}
	}
	if (nds->audioCount < nds->audioCapacity) {
		nds->audio[nds->audioCount * 2] = (int16_t) left16;
		nds->audio[nds->audioCount * 2 + 1] = (int16_t) right16;
		nds->audioCount++;
	}
}

// The eight samples while no capture runs: nothing writes memory as they are made, so each channel's
// eight come in turn, and then the mixes, with mixSample's arithmetic.
static void mixBatch(struct NDS* nds) {
	struct Spu* s = nds->spu;
	static const int shifts[4] = { 0, 1, 2, 4 };
	int64_t mixL[FAST_SAMPLES] = { 0 }, mixR[FAST_SAMPLES] = { 0 };
	// Channels 1 and 3, which the output can take as they are.
	int64_t left[FAST_SAMPLES][4] = { { 0 } }, right[FAST_SAMPLES][4] = { { 0 } };
	for (int i = 0; i < 16; ++i) {
		struct Channel* c = &s->ch[i];
		// A stopped channel without Hold gives nothing, and stays stopped.
		if (!c->active && !(c->control & 0x8000)) {
			continue;
		}
		int const shift = shifts[(c->control >> 8) & 3];
		int64_t const volume = factor7(c->control);
		int32_t const pan = factor7(c->control >> 16);
		bool const mixed = !(i == 1 && (s->soundcnt & 0x1000)) && !(i == 3 && (s->soundcnt & 0x2000));
		// A channel that stops without Hold has made 0 since. With no capture running, only what is
		// heard counts.
		int32_t samples[FAST_SAMPLES], heard[FAST_SAMPLES];
		bool const smooth = heardOf(s)->mode != 0;
		channelBatch(nds, i, FAST_SAMPLES, smooth ? heard : samples, smooth ? samples : NULL);
		for (int n = 0; n < FAST_SAMPLES; ++n) {
			int64_t const v = (((int64_t) samples[n] << 4) >> shift) * volume;
			int64_t const l = (v * (128 - pan)) >> 10, r = (v * pan) >> 10;
			if (mixed) {
				mixL[n] += l;
				mixR[n] += r;
			}
			if (i == 1 || i == 3) {
				left[n][i] = l;
				right[n][i] = r;
			}
		}
	}
	for (int n = 0; n < FAST_SAMPLES; ++n) {
		output(nds, mixL[n], mixR[n], left[n], right[n]);
	}
}

void spuEvent(struct NDS* nds, int64_t when) {
	struct Spu* s = nds->spu;
	int const samples = nds->fast ? FAST_SAMPLES : 1;
	ndsSchedule(nds, EV_SPU, when + (int64_t) samples * SAMPLE_PERIOD);
	if (nds->fast) {
		if ((s->cap[0].control | s->cap[1].control) & 0x80) {
			mixBatchCapture(nds);
		} else {
			mixBatch(nds);
		}
		return;
	}
	for (int i = 0; i < samples; ++i) {
		mixSample(nds);
	}
}

uint32_t spuRead(struct NDS* nds, uint32_t address, int size) {
	struct Spu* s = nds->spu;
	uint32_t const o = address & 0x1FF;
	uint32_t v = 0;
	if (o < 0x100) {
		struct Channel* c = &s->ch[o >> 4];
		// Only SOUNDxCNT reads back; the other channel registers are write-only.
		if ((o & 0xC) == 0) {
			v = c->control;
		}
		v >>= (o & 3) * 8;
	} else if (o >= 0x100 && o < 0x104) {
		v = (uint32_t) s->soundcnt >> ((o & 3) * 8);
	} else if (o >= 0x104 && o < 0x108) {
		v = (uint32_t) s->bias >> ((o & 3) * 8);
	} else if (o == 0x108 || o == 0x109) {
		v = s->cap[o - 0x108].control;
		if (size > 1 && o == 0x108) {
			v |= (uint32_t) s->cap[1].control << 8;
		}
	} else if (o >= 0x110 && o < 0x114) {
		v = s->cap[0].dest >> ((o & 3) * 8);
	} else if (o >= 0x118 && o < 0x11C) {
		v = s->cap[1].dest >> ((o & 3) * 8);
	}
	return size == 4 ? v : size == 2 ? v & 0xFFFF : v & 0xFF;
}

static void writeByte(struct NDS* nds, uint32_t o, uint8_t b) {
	struct Spu* s = nds->spu;
	if (o < 0x100) {
		int const i = (int) (o >> 4);
		struct Channel* c = &s->ch[i];
		uint32_t const r = o & 0xF;
		int const shift = (int) (r & 3) * 8;
		if (r < 4) {
			uint32_t old = c->control;
			uint32_t mask = 0xFFu << shift;
			c->control = (c->control & ~mask) | ((uint32_t) b << shift);
			c->control &= 0xFF7F837F;
			if (!(old & 0x80000000u) && (c->control & 0x80000000u)) {
				start(s, i);
			} else if (!(c->control & 0x80000000u)) {
				c->active = false;
			}
		} else if (r < 8) {
			c->source = ((c->source & ~(0xFFu << shift)) | ((uint32_t) b << shift)) & 0x07FFFFFC;
		} else if (r < 10) {
			c->timer = (uint16_t) ((c->timer & ~(0xFF << shift)) | b << shift);
		} else if (r < 12) {
			int sh = (int) (r - 10) * 8;
			c->loopStart = (uint16_t) ((c->loopStart & ~(0xFF << sh)) | b << sh);
		} else {
			c->length = ((c->length & ~(0xFFu << shift)) | ((uint32_t) b << shift)) & 0x3FFFFF;
		}
		return;
	}
	switch (o) {
	case 0x100:
		s->soundcnt = (uint16_t) ((s->soundcnt & 0xFF00) | (b & 0x7F));
		break;
	case 0x101:
		s->soundcnt = (uint16_t) ((s->soundcnt & 0x00FF) | ((b & 0xBF) << 8));
		break;
	case 0x104:
		s->bias = (uint16_t) ((s->bias & 0x300) | b);
		break;
	case 0x105:
		s->bias = (uint16_t) ((s->bias & 0xFF) | ((b & 3) << 8));
		break;
	case 0x108:
	case 0x109: {
		struct Capture* cp = &s->cap[o - 0x108];
		bool was = cp->control & 0x80;
		cp->control = b & 0x8F;
		if (!was && (cp->control & 0x80)) {
			cp->position = 0;
			cp->counter = s->ch[(o - 0x108) * 2 + 1].timer;
		}
		break;
	}
	default:
		if (o >= 0x110 && o < 0x114) {
			int sh = (int) (o & 3) * 8;
			s->cap[0].dest = ((s->cap[0].dest & ~(0xFFu << sh)) | ((uint32_t) b << sh)) & 0x07FFFFFC;
		} else if (o >= 0x118 && o < 0x11C) {
			int sh = (int) (o & 3) * 8;
			s->cap[1].dest = ((s->cap[1].dest & ~(0xFFu << sh)) | ((uint32_t) b << sh)) & 0x07FFFFFC;
		} else if (o == 0x114 || o == 0x115) {
			int sh = (int) (o & 1) * 8;
			s->cap[0].length = (uint16_t) ((s->cap[0].length & ~(0xFF << sh)) | b << sh);
		} else if (o == 0x11C || o == 0x11D) {
			int sh = (int) (o & 1) * 8;
			s->cap[1].length = (uint16_t) ((s->cap[1].length & ~(0xFF << sh)) | b << sh);
		}
		break;
	}
}

void spuWrite(struct NDS* nds, uint32_t address, uint32_t value, int size) {
	uint32_t const o = address & 0x1FF;
	// The start bit is in SOUNDxCNT's top byte; it acts after the rest of the word is in.
	for (int i = 0; i < size; ++i) {
		writeByte(nds, o + (uint32_t) i, (uint8_t) (value >> (8 * i)));
	}
}
