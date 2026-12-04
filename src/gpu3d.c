/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 * Licensed under the GNU General Public License, version 2 or (at your option) any later version: see LICENSE. */
#include "gpu3d.h"

#include "nds.h"

#include <stdlib.h>
#include <string.h>

// Placeholder: the 3D engine accepts commands and draws nothing, until the geometry engine and
// rasterizer are in.

struct Gpu3D {
	uint32_t line[256];
	uint32_t gxstat;
};

struct Gpu3D* gpu3dCreate(void) {
	return calloc(1, sizeof(struct Gpu3D));
}

void gpu3dDestroy(struct Gpu3D* g) {
	free(g);
}

void gpu3dReset(struct NDS* nds) {
	memset(nds->gpu3d, 0, sizeof(*nds->gpu3d));
}

uint32_t gpu3dRead(struct NDS* nds, uint32_t address, int size) {
	(void) size;
	if ((address & 0xFFC) == 0x600) {
		// GXSTAT: FIFO empty, less than half full.
		uint32_t v = (1u << 25) | (1u << 26);
		return (address & 2) ? v >> 16 : v & 0xFFFF;
	}
	(void) nds;
	return 0;
}

void gpu3dWrite(struct NDS* nds, uint32_t address, uint32_t value, int size) {
	(void) nds;
	(void) address;
	(void) value;
	(void) size;
}

void gpu3dVBlank(struct NDS* nds) {
	(void) nds;
}

void gpu3dRender(struct NDS* nds) {
	(void) nds;
}

void gpu3dEvent(struct NDS* nds) {
	(void) nds;
}

void gpu3dCheckDma(struct NDS* nds) {
	dmaTrigger(nds, true, 7);
}

const uint32_t* gpu3dLine(struct NDS* nds, int line) {
	(void) line;
	return nds->gpu3d->line;
}
