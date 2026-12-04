/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 * Licensed under the GNU General Public License, version 2 or (at your option) any later version: see LICENSE. */
#include "spu.h"

#include "nds.h"

#include <stdlib.h>
#include <string.h>

// Placeholder: the sound registers as storage, channels that stop at once, and Wifi as plain RAM,
// until the mixer and the Wifi model are in.

struct Spu {
	uint8_t regs[0x120];
	uint8_t wifi[0x10000];
};

struct Spu* spuCreate(void) {
	return calloc(1, sizeof(struct Spu));
}

void spuDestroy(struct Spu* s) {
	free(s);
}

void spuReset(struct NDS* nds) {
	memset(nds->spu, 0, sizeof(*nds->spu));
}

void spuStart(struct NDS* nds) {
	(void) nds;
}

void spuEvent(struct NDS* nds, int64_t when) {
	(void) nds;
	(void) when;
}

uint32_t spuRead(struct NDS* nds, uint32_t address, int size) {
	uint32_t o = address & 0x1FF;
	if (o >= 0x120) {
		return 0;
	}
	uint32_t v = 0;
	for (int i = 0; i < size; ++i) {
		v |= (uint32_t) nds->spu->regs[(o + i) % 0x120] << (8 * i);
	}
	return v;
}

void spuWrite(struct NDS* nds, uint32_t address, uint32_t value, int size) {
	uint32_t o = address & 0x1FF;
	for (int i = 0; i < size && o + i < 0x120; ++i) {
		nds->spu->regs[o + i] = (uint8_t) (value >> (8 * i));
	}
	// Channels stop at once for now: the busy bit (SOUNDxCNT bit 31) reads 0.
	if (o < 0x100) {
		nds->spu->regs[(o & ~0xFu) + 3] &= 0x7F;
	}
}

uint32_t wifiRead(struct NDS* nds, uint32_t address, int size) {
	uint32_t o = address & 0x7FFF;
	if (o == 0) {
		return 0x1440;
	}
	uint32_t v = 0;
	for (int i = 0; i < size; ++i) {
		v |= (uint32_t) nds->spu->wifi[(o + i) & 0xFFFF] << (8 * i);
	}
	return v;
}

void wifiWrite(struct NDS* nds, uint32_t address, uint32_t value, int size) {
	uint32_t o = address & 0x7FFF;
	for (int i = 0; i < size; ++i) {
		nds->spu->wifi[(o + i) & 0xFFFF] = (uint8_t) (value >> (8 * i));
	}
}
