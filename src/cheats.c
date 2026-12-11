/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 * Licensed under the GNU General Public License, version 2 or (at your option) any later version: see LICENSE. */
#include "nds.h"

#include <stdlib.h>
#include <string.h>

// Cheats: Action Replay DS codes (GBATEK "DS Cart Cheat Action Replay DS"). Each is lines of two
// 32-bit words, the code and its operand. They run once a frame as the VBlank starts (line 192, in
// the machine's own time, so a run with cheats is as repeatable as one without), through the ARM7's
// view of memory, as the cartridge's automatic hook does: main RAM, the ARM7's WRAM and I/O, no TCM.
//
// Where GBATEK says nothing, the choices here:
// - Each cheat runs on its own, from offset, data register, conditions and loop all clear, so one
//   cheat's IF left open doesn't hold back the next one.
// - The conditions are a stack, one bit per IF (set when false). Codes run while none is set; an
//   IF met while they don't run (C5 too) still counts a level, so its ENDIF closes it and not the
//   one outside. D0, D1 and D2 always run, as GBATEK says.
// - NEXT (D1, D2) with no loop running does nothing but D2's flush.
// - An E code's data lines are passed over whether it runs or not.
// - C4 points offset at the code itself, at the cartridge's default code list address (23FE564h);
//   reads and writes through offset there reach the cheat's own lines (not saved in states).
// - C5's counters (16 bits) are kept in the machine (cheatCounter), so states, run-ahead and netplay
//   see them; past the first NDS_CHEAT_COUNTERS C5 codes, a C5 reads as false.
// - A frame runs at most CHEAT_STEPS lines and copied words, so a loop counted near 2^32 doesn't hang.

enum { CHEAT_BASE = 0x023FE564, CHEAT_STEPS = 1 << 20 };

struct Cheat {
	unsigned index;
	bool enabled;
	// The lines, 8 bytes each in the cartridge's order (code then operand, little-endian).
	uint8_t* lines;
	int count;
	// Per line, its C5 counter's number in cheatCounter, or -1.
	int16_t* counter;
};

struct Cheats {
	struct Cheat* list;
	int count;
};

static uint32_t get32(const uint8_t* p) {
	return (uint32_t) p[0] | (uint32_t) p[1] << 8 | (uint32_t) p[2] << 16 | (uint32_t) p[3] << 24;
}

static void put32(uint8_t* p, uint32_t value) {
	p[0] = (uint8_t) value;
	p[1] = (uint8_t) (value >> 8);
	p[2] = (uint8_t) (value >> 16);
	p[3] = (uint8_t) (value >> 24);
}

// How many data lines the E code on line i takes, at most what's left.
static int dataLines(const struct Cheat* c, int i) {
	uint32_t const bytes = get32(c->lines + i * 8 + 4);
	uint32_t const lines = bytes / 8 + (bytes % 8 != 0);
	uint32_t const left = (uint32_t) (c->count - i - 1);
	return (int) (lines < left ? lines : left);
}

// The C5 codes, numbered in order across the cheats as they run.
static void numberCounters(struct Cheats* cheats) {
	int next = 0;
	for (int k = 0; k < cheats->count; ++k) {
		struct Cheat* c = &cheats->list[k];
		for (int i = 0; i < c->count; ++i) {
			uint32_t const code = get32(c->lines + i * 8);
			c->counter[i] = -1;
			if (code >> 24 == 0xC5) {
				c->counter[i] = (int16_t) (next < NDS_CHEAT_COUNTERS ? next++ : -1);
			} else if (code >> 28 == 0xE) {
				i += dataLines(c, i);
			}
		}
	}
}

// Reads hex words from text: runs of 8 hex digits (or 16, two words), anything else between them.
// Returns how many, or -1 when a run has another length.
static int parse(const char* text, uint32_t* out, int room) {
	int count = 0;
	for (const char* p = text; *p;) {
		size_t run = 0;
		while (p[run] && strchr("0123456789abcdefABCDEF", p[run])) {
			++run;
		}
		if (!run) {
			++p;
			continue;
		}
		if (run != 8 && run != 16) {
			return -1;
		}
		for (size_t w = 0; w < run; w += 8, ++count) {
			if (count < room) {
				char digits[9];
				memcpy(digits, p + w, 8);
				digits[8] = 0;
				out[count] = (uint32_t) strtoul(digits, NULL, 16);
			}
		}
		p += run;
	}
	return count;
}

void ndsCheatsClear(struct NDS* nds) {
	struct Cheats* cheats = nds->cheats;
	if (!cheats) {
		return;
	}
	for (int k = 0; k < cheats->count; ++k) {
		free(cheats->list[k].lines);
		free(cheats->list[k].counter);
	}
	free(cheats->list);
	free(cheats);
	nds->cheats = NULL;
}

bool ndsCheatSet(struct NDS* nds, unsigned index, bool enabled, const char* code) {
	int const words = code ? parse(code, NULL, 0) : 0;
	if (words < 0 || words % 2) {
		return false;
	}
	if (!nds->cheats) {
		nds->cheats = calloc(1, sizeof(struct Cheats));
		if (!nds->cheats) {
			return false;
		}
	}
	struct Cheats* cheats = nds->cheats;
	// In order of index, replacing one given before.
	int at = 0;
	while (at < cheats->count && cheats->list[at].index < index) {
		++at;
	}
	struct Cheat c = { .index = index, .enabled = enabled, .count = words / 2 };
	uint32_t* parsed = malloc((size_t) (words ? words : 1) * sizeof(uint32_t));
	c.lines = malloc((size_t) (words ? words : 1) * 4);
	c.counter = malloc((size_t) (c.count ? c.count : 1) * sizeof(int16_t));
	if (!parsed || !c.lines || !c.counter) {
		free(parsed);
		free(c.lines);
		free(c.counter);
		return false;
	}
	parse(code ? code : "", parsed, words);
	for (int w = 0; w < words; ++w) {
		put32(c.lines + w * 4, parsed[w]);
	}
	free(parsed);
	if (at < cheats->count && cheats->list[at].index == index) {
		free(cheats->list[at].lines);
		free(cheats->list[at].counter);
	} else {
		struct Cheat* list = realloc(cheats->list, (size_t) (cheats->count + 1) * sizeof(struct Cheat));
		if (!list) {
			free(c.lines);
			free(c.counter);
			return false;
		}
		cheats->list = list;
		memmove(&list[at + 1], &list[at], (size_t) (cheats->count - at) * sizeof(struct Cheat));
		cheats->count++;
	}
	cheats->list[at] = c;
	numberCounters(cheats);
	return true;
}

// One cheat's run: its registers, and whether C4 has put its own lines at CHEAT_BASE.
struct Run {
	struct NDS* nds;
	struct Cheat* c;
	bool mapped;
};

static uint8_t* ownLine(struct Run* r, uint32_t address, int size) {
	uint32_t const at = (address & ~(uint32_t) (size - 1)) - CHEAT_BASE;
	return r->mapped && at < (uint32_t) r->c->count * 8 && at + (uint32_t) size <= (uint32_t) r->c->count * 8 ? r->c->lines + at : NULL;
}

static uint32_t load(struct Run* r, uint32_t address, int size) {
	uint8_t* p = ownLine(r, address, size);
	if (!p) {
		return ndsRead7(r->nds, address, size);
	}
	uint32_t const word = size == 4 ? get32(p) : size == 2 ? (uint32_t) (p[0] | p[1] << 8) : p[0];
	return word;
}

static void store(struct Run* r, uint32_t address, uint32_t value, int size) {
	uint8_t* p = ownLine(r, address, size);
	if (!p) {
		ndsWrite7(r->nds, address, value, size);
		return;
	}
	for (int b = 0; b < size; ++b) {
		p[b] = (uint8_t) (value >> (8 * b));
	}
}

static void run(struct NDS* nds, struct Cheat* c, int* steps) {
	struct Run r = { nds, c, false };
	uint32_t offset = 0, data = 0, flags = 0, loopFlags = 0, loopLeft = 0;
	int loopStart = -1;
	for (int i = 0; i < c->count && *steps > 0; ++i, --*steps) {
		uint32_t const code = get32(c->lines + i * 8), value = get32(c->lines + i * 8 + 4);
		uint32_t const type = code >> 28, x = code & 0x0FFFFFFF, sub = code >> 24;
		bool const isIf = (type >= 3 && type <= 0xA) || sub == 0xC5;
		// ENDIF, NEXT and NEXT with FLUSH run whatever the conditions.
		if (sub == 0xD0) {
			flags >>= 1;
			continue;
		}
		if (sub == 0xD1 || sub == 0xD2) {
			if (loopStart >= 0 && loopLeft) {
				loopLeft--;
				flags = loopFlags;
				i = loopStart - 1;
				continue;
			}
			if (loopStart >= 0) {
				flags = loopFlags;
				loopStart = -1;
			}
			if (sub == 0xD2) {
				offset = data = flags = 0;
			}
			continue;
		}
		if (flags) {
			if (isIf) {
				flags = flags << 1 | 1;
			} else if (type == 0xE) {
				i += dataLines(c, i);
			}
			continue;
		}
		if (type >= 3 && type <= 6) {
			uint32_t const word = load(&r, x ? x : offset, 4);
			bool const yes = type == 3 ? value > word : type == 4 ? value < word : type == 5 ? value == word : value != word;
			flags = flags << 1 | !yes;
			continue;
		}
		if (type >= 7 && type <= 0xA) {
			uint32_t const half = ~(value >> 16) & load(&r, x ? x : offset, 2) & 0xFFFF, y = value & 0xFFFF;
			bool const yes = type == 7 ? y > half : type == 8 ? y < half : type == 9 ? y == half : y != half;
			flags = flags << 1 | !yes;
			continue;
		}
		switch (type) {
		case 0:
			store(&r, x + offset, value, 4);
			break;
		case 1:
			store(&r, x + offset, value & 0xFFFF, 2);
			break;
		case 2:
			store(&r, x + offset, value & 0xFF, 1);
			break;
		case 0xB:
			offset = load(&r, x + offset, 4);
			break;
		case 0xC:
			if (sub == 0xC0) {
				// FOR: Y+1 times; it ends any loop before it, and keeps the conditions for NEXT.
				loopStart = i + 1;
				loopLeft = value;
				loopFlags = flags;
			} else if (sub == 0xC4) {
				offset = CHEAT_BASE + (uint32_t) i * 8;
				r.mapped = true;
			} else if (sub == 0xC5) {
				int const n = c->counter[i];
				bool yes = false;
				if (n >= 0) {
					uint16_t const count = ++nds->cheatCounter[n];
					yes = (count & (value & 0xFFFF)) == value >> 16;
				}
				flags = flags << 1 | !yes;
			} else if (sub == 0xC6) {
				store(&r, value, offset, 4);
			}
			break;
		case 0xD:
			switch (sub) {
			case 0xD3:
				offset = value;
				break;
			case 0xD4:
				data += value;
				break;
			case 0xD5:
				data = value;
				break;
			case 0xD6:
				store(&r, value + offset, data, 4);
				offset += 4;
				break;
			case 0xD7:
				store(&r, value + offset, data & 0xFFFF, 2);
				offset += 2;
				break;
			case 0xD8:
				store(&r, value + offset, data & 0xFF, 1);
				offset += 1;
				break;
			case 0xD9:
				data = load(&r, value + offset, 4);
				break;
			case 0xDA:
				data = load(&r, value + offset, 2);
				break;
			case 0xDB:
				data = load(&r, value + offset, 1);
				break;
			case 0xDC:
				offset += value;
				break;
			}
			break;
		case 0xE: {
			// Y bytes from the lines after it to [X+offset]: words while four are left, then bytes.
			int const lines = dataLines(c, i);
			uint32_t const room = (uint32_t) lines * 8, bytes = value < room ? value : room;
			const uint8_t* from = c->lines + (i + 1) * 8;
			uint32_t at = 0;
			for (; at + 4 <= bytes && *steps > 0; at += 4, --*steps) {
				store(&r, x + offset + at, get32(from + at), 4);
			}
			for (; at < bytes && *steps > 0; ++at) {
				store(&r, x + offset + at, from[at], 1);
			}
			i += lines;
			break;
		}
		case 0xF: {
			// Y bytes from [offset] to [X], the same way.
			uint32_t at = 0;
			for (; at + 4 <= value && *steps > 0; at += 4, --*steps) {
				store(&r, x + at, load(&r, offset + at, 4), 4);
			}
			for (; at < value && *steps > 0; ++at) {
				store(&r, x + at, load(&r, offset + at, 1), 1);
			}
			break;
		}
		}
	}
}

void cheatsRun(struct NDS* nds) {
	struct Cheats* cheats = nds->cheats;
	int steps = CHEAT_STEPS;
	for (int k = 0; k < cheats->count && steps > 0; ++k) {
		if (cheats->list[k].enabled && cheats->list[k].count) {
			run(nds, &cheats->list[k], &steps);
		}
	}
}
