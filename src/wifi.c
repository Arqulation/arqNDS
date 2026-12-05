/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 * Licensed under the GNU General Public License, version 2 or (at your option) any later version: see LICENSE. */
#include "nds.h"
#include "spu.h"

// Wifi, so far its registers as plain storage and the chip ID ("DS Wifi I/O Map", W_ID 1440h on the
// original DS); nothing is sent or received.

static uint8_t wifi[0x8000];

uint32_t wifiRead(struct NDS* nds, uint32_t address, int size) {
	(void) nds;
	uint32_t const o = address & 0x7FFF;
	if (o == 0) {
		return 0x1440;
	}
	uint32_t v = 0;
	for (int i = 0; i < size; ++i) {
		v |= (uint32_t) wifi[(o + (uint32_t) i) & 0x7FFF] << (8 * i);
	}
	return v;
}

void wifiWrite(struct NDS* nds, uint32_t address, uint32_t value, int size) {
	(void) nds;
	uint32_t const o = address & 0x7FFF;
	for (int i = 0; i < size; ++i) {
		wifi[(o + (uint32_t) i) & 0x7FFF] = (uint8_t) (value >> (8 * i));
	}
}
