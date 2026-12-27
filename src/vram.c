/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 * Licensed under the GNU General Public License, version 2 or (at your option) any later version: see LICENSE. */
#include "nds.h"

#include "gpu3d.h"

#include <string.h>

// VRAM banks A-I and where VRAMCNT puts them ("DS Memory Control - VRAM"). Each area is a list of
// 16K pages, each holding a mask of the banks mapped there; where banks overlap, reads OR them
// together and writes go to all of them. A bank smaller than its area is seen again in places in it
// (bank F or G 32K on; bank H 64K on; bank I in each 32K's second half, or all through the OBJ area),
// and the last place() of a bank is its base for bankOffset.

enum { BANK_A, BANK_B, BANK_C, BANK_D, BANK_E, BANK_F, BANK_G, BANK_H, BANK_I, BANKS };

// Each bank's start in nds->vram (the LCDC order), and its size.
static const uint32_t bankStart[BANKS] = { 0x00000, 0x20000, 0x40000, 0x60000, 0x80000, 0x90000, 0x94000, 0x98000, 0xA0000 };
static const uint32_t bankSize[BANKS] = { 0x20000, 0x20000, 0x20000, 0x20000, 0x10000, 0x4000, 0x4000, 0x8000, 0x4000 };

// Maps a bank into an area at a 16K page.
static void place(struct NDS* nds, uint16_t* pages, int count, int bank, int page) {
	nds->vramBankBase[bank] = page;
	int n = (int) (bankSize[bank] >> 14);
	for (int i = 0; i < n && page + i < count; ++i) {
		pages[page + i] |= (uint16_t) (1u << bank);
	}
}

// Extended palette slots are 8K: maps `slots` of a bank from `slot` on.
static void placeSlots(struct NDS* nds, uint16_t* table, int count, int bank, int slot, int slots) {
	nds->vramBankBase[bank] = slot;
	for (int i = 0; i < slots && slot + i < count; ++i) {
		table[slot + i] |= (uint16_t) (1u << bank);
	}
}

static uint32_t bankOffset(const struct NDS* nds, int bank, uint32_t offset);

// Within a 16K page a bank is contiguous, so a page's pointer and the offset in the page find what
// vramAt finds.
static void pagePointers(const struct NDS* nds, const uint16_t* pages, int count, const uint8_t** out) {
	for (int i = 0; i < count; ++i) {
		uint16_t const mask = pages[i];
		out[i] = mask ? &nds->vram[bankOffset(nds, __builtin_ctz(mask), (uint32_t) i << 14)] : NULL;
	}
}

// Whether a bank's VRAMCNT puts it where a 2D engine reads it: its BGs, OBJs or extended palettes.
static bool mapped2d(int bank, uint8_t c) {
	if (!(c & 0x80)) {
		return false;
	}
	int const mst = c & 7;
	switch (bank) {
	case BANK_A:
	case BANK_B:
		return (mst & 3) == 1 || (mst & 3) == 2;
	case BANK_C:
	case BANK_D:
		return mst == 1 || mst == 4;
	case BANK_E:
		return mst == 1 || mst == 2 || mst == 4;
	case BANK_F:
	case BANK_G:
		return mst == 1 || mst == 2 || mst == 4 || mst == 5;
	default:
		return (mst & 3) != 0 && !(bank == BANK_H && (mst & 3) == 3);
	}
}

// The areas remap works out: the 2D engines', which the drawing threads read, and all the others.
enum { AREAS_2D = 1, AREAS_OTHER = 2 };
static void remap(struct NDS*, int areas);

void vramRemap(struct NDS* nds) {
	video2dSync(nds);
	remap(nds, AREAS_2D | AREAS_OTHER);
}

void vramMap2d(struct NDS* nds) {
	remap(nds, AREAS_2D);
}

void vramSetControl(struct NDS* nds, int bank, uint8_t value) {
	uint8_t const old = nds->vramControl[bank];
	if (old == value) {
		return;
	}
	// A bank that goes between the 3D engine, the LCDC area and the ARM7 leaves the 2D engines' areas
	// as they are, so their lines needn't be waited for: only those that read or write the banks
	// themselves. (The lines may wait for the 3D engine's frame, so that is a long wait.)
	int areas = AREAS_OTHER;
	if (!mapped2d(bank, old) && !mapped2d(bank, value)) {
		video2dSyncBanks(nds);
	} else {
		// A game that shows the 3D on both screens captures it to one of banks A-D while a 2D engine
		// shows the other, and swaps them each frame. The drawing threads change their areas when the
		// lines before are drawn. Not where the 3D engine or the ARM7 gets the bank, which wouldn't wait
		// for those lines; and a smaller bank's start (vramBankBase) differs between areas within its
		// size, where for A-D it's always a multiple of it.
		bool const lcdc = !(value & 0x80) || !(value & (bank <= BANK_B ? 3 : 7));
		if (bank > BANK_D || !(lcdc || mapped2d(bank, value)) || !video2dMapLater(nds)) {
			video2dSync(nds);
			areas |= AREAS_2D;
		}
	}
	nds->vramControl[bank] = value;
	remap(nds, areas);
}

// Works out areas from VRAMCNT. Without AREAS_2D the drawing threads may be reading the 2D engines'
// areas: those, and where their banks start, aren't touched.
static void remap(struct NDS* nds, int areas) {
	// The 3D renderer reads its own copy of the texture pages (gpu3d.c's texVramCopy), so a frame being
	// drawn, or waiting to be, isn't waited for.
	if (areas & AREAS_2D) {
		nds->video2dGen[0]++;
		nds->video2dGen[1]++;
		memset(nds->vramBgA, 0, sizeof(nds->vramBgA));
		memset(nds->vramBgB, 0, sizeof(nds->vramBgB));
		memset(nds->vramObjA, 0, sizeof(nds->vramObjA));
		memset(nds->vramObjB, 0, sizeof(nds->vramObjB));
		memset(nds->vramBgExtA, 0, sizeof(nds->vramBgExtA));
		memset(nds->vramBgExtB, 0, sizeof(nds->vramBgExtB));
		nds->vramObjExtA = 0;
		nds->vramObjExtB = 0;
	}
	if (areas & AREAS_OTHER) {
		nds->vramMaps++;
		memset(nds->vramLcdc, 0, sizeof(nds->vramLcdc));
		memset(nds->vramArm7, 0, sizeof(nds->vramArm7));
		memset(nds->vramTexture, 0, sizeof(nds->vramTexture));
		memset(nds->vramTexPalette, 0, sizeof(nds->vramTexPalette));
	}
	static const int lcdcPage[BANKS] = { 0, 8, 16, 24, 32, 36, 37, 38, 40 };
	for (int bank = 0; bank < BANKS; ++bank) {
		uint8_t c = nds->vramControl[bank];
		if (!(c & 0x80) || !(areas & (mapped2d(bank, c) ? AREAS_2D : AREAS_OTHER))) {
			continue;
		}
		int mst = c & 7;
		int ofs = (c >> 3) & 3;
		switch (bank) {
		case BANK_A:
		case BANK_B:
			switch (mst & 3) {
			case 0:
				place(nds, nds->vramLcdc, 41, bank, lcdcPage[bank]);
				break;
			case 1:
				place(nds, nds->vramBgA, 32, bank, 8 * ofs);
				break;
			case 2:
				place(nds, nds->vramObjA, 16, bank, 8 * (ofs & 1));
				break;
			case 3:
				place(nds, nds->vramTexture, 32, bank, 8 * ofs);
				break;
			}
			break;
		case BANK_C:
		case BANK_D:
			switch (mst) {
			case 0:
				place(nds, nds->vramLcdc, 41, bank, lcdcPage[bank]);
				break;
			case 1:
				place(nds, nds->vramBgA, 32, bank, 8 * ofs);
				break;
			case 2:
				place(nds, nds->vramArm7, 16, bank, 8 * (ofs & 1));
				break;
			case 3:
				place(nds, nds->vramTexture, 32, bank, 8 * ofs);
				break;
			case 4:
				if (bank == BANK_C) {
					place(nds, nds->vramBgB, 8, bank, 0);
				} else {
					place(nds, nds->vramObjB, 8, bank, 0);
				}
				break;
			}
			break;
		case BANK_E:
			switch (mst) {
			case 0:
				place(nds, nds->vramLcdc, 41, bank, lcdcPage[bank]);
				break;
			case 1:
				place(nds, nds->vramBgA, 32, bank, 0);
				break;
			case 2:
				place(nds, nds->vramObjA, 16, bank, 0);
				break;
			case 3:
				place(nds, nds->vramTexPalette, 8, bank, 0);
				break;
			case 4:
				// Only its lower 32K: four 8K slots.
				placeSlots(nds, nds->vramBgExtA, 4, bank, 0, 4);
				break;
			}
			break;
		case BANK_F:
		case BANK_G: {
			int page = (ofs & 1) + 4 * (ofs >> 1);
			switch (mst) {
			case 0:
				place(nds, nds->vramLcdc, 41, bank, lcdcPage[bank]);
				break;
			case 1:
				// Seen again 32K on.
				place(nds, nds->vramBgA, 32, bank, page + 2);
				place(nds, nds->vramBgA, 32, bank, page);
				break;
			case 2:
				place(nds, nds->vramObjA, 16, bank, page + 2);
				place(nds, nds->vramObjA, 16, bank, page);
				break;
			case 3:
				place(nds, nds->vramTexPalette, 8, bank, page);
				break;
			case 4:
				placeSlots(nds, nds->vramBgExtA, 4, bank, (ofs & 1) * 2, 2);
				break;
			case 5:
				nds->vramObjExtA |= (uint16_t) (1u << bank);
				nds->vramBankBase[bank] = 0;
				break;
			}
			break;
		}
		case BANK_H:
			switch (mst & 3) {
			case 0:
				place(nds, nds->vramLcdc, 41, bank, lcdcPage[bank]);
				break;
			case 1:
				// Seen again 64K on, where games put their tiles with a character base of 64K.
				place(nds, nds->vramBgB, 8, bank, 4);
				place(nds, nds->vramBgB, 8, bank, 0);
				break;
			case 2:
				placeSlots(nds, nds->vramBgExtB, 4, bank, 0, 4);
				break;
			}
			break;
		case BANK_I:
			switch (mst & 3) {
			case 0:
				place(nds, nds->vramLcdc, 41, bank, lcdcPage[bank]);
				break;
			case 1:
				// In the second 16K of each 32K: seen at 32K, 48K, 96K and 112K.
				place(nds, nds->vramBgB, 8, bank, 7);
				place(nds, nds->vramBgB, 8, bank, 6);
				place(nds, nds->vramBgB, 8, bank, 3);
				place(nds, nds->vramBgB, 8, bank, 2);
				break;
			case 2:
				// All through the area.
				for (int page = 7; page >= 0; --page) {
					place(nds, nds->vramObjB, 8, bank, page);
				}
				break;
			case 3:
				nds->vramObjExtB |= (uint16_t) (1u << bank);
				nds->vramBankBase[bank] = 0;
				break;
			}
			break;
		}
	}
	if (areas & AREAS_2D) {
		pagePointers(nds, nds->vramBgA, 32, nds->vramPageBgA);
		pagePointers(nds, nds->vramBgB, 8, nds->vramPageBgB);
		pagePointers(nds, nds->vramObjA, 16, nds->vramPageObjA);
		pagePointers(nds, nds->vramObjB, 8, nds->vramPageObjB);
	}
	if (areas & AREAS_OTHER) {
		pagePointers(nds, nds->vramTexture, 32, nds->vramPageTexture);
		pagePointers(nds, nds->vramTexPalette, 8, nds->vramPageTexPalette);
		if (nds->jit) {
			jitMemoryChanged(nds);
		}
	}
}

int vramArm7CodePage(const struct NDS* nds, uint32_t address) {
	uint16_t const mask = nds->vramArm7[(address & 0x3FFFF) >> 14];
	if (mask != 1u << BANK_C && mask != 1u << BANK_D) {
		return -1;
	}
	return (int) ((bankOffset(nds, __builtin_ctz(mask), address & 0x3FFFF) - bankStart[BANK_C]) >> 12);
}

// Where `offset` in an area falls in a bank that is mapped there.
static uint32_t bankOffset(const struct NDS* nds, int bank, uint32_t offset) {
	uint32_t within = offset - ((uint32_t) nds->vramBankBase[bank] << 14);
	return bankStart[bank] + (within & (bankSize[bank] - 1));
}

static uint32_t loadSized(const uint8_t* p, int size) {
	return size == 4 ? (p[0] | (uint32_t) p[1] << 8 | (uint32_t) p[2] << 16 | (uint32_t) p[3] << 24) : size == 2 ? (uint32_t) (p[0] | p[1] << 8) : *p;
}

uint32_t vramRead(const struct NDS* nds, const uint16_t* pages, uint32_t offset, int size) {
	uint16_t mask = pages[offset >> 14];
	uint32_t value = 0;
	while (mask) {
		int bank = __builtin_ctz(mask);
		mask &= mask - 1;
		value |= loadSized(&nds->vram[bankOffset(nds, bank, offset)], size);
	}
	return value;
}

void vramWrite(struct NDS* nds, const uint16_t* pages, uint32_t offset, uint32_t value, int size) {
	// A bank mapped to an engine's BGs or OBJs is read only by that engine's drawing threads.
	bool const bg = pages == nds->vramBgA || pages == nds->vramBgB;
	if (bg || pages == nds->vramObjA || pages == nds->vramObjB) {
		video2dWrite(nds, pages == nds->vramBgB || pages == nds->vramObjB, bg ? VIDEO2D_BG : VIDEO2D_OBJ, offset, value, size);
		return;
	}
	// The LCDC area or the ARM7's: no 2D engine's area has these banks.
	video2dSyncBanks(nds);
	vramStore(nds, pages, offset, value, size, -1);
}

void vramStore(struct NDS* nds, const uint16_t* pages, uint32_t offset, uint32_t value, int size, int engine) {
	uint16_t mask = pages[offset >> 14];
	while (mask) {
		int bank = __builtin_ctz(mask);
		mask &= mask - 1;
		uint32_t const at = bankOffset(nds, bank, offset);
		uint8_t* p = &nds->vram[at];
		if (loadSized(p, size) != (size == 4 ? value : value & (size == 2 ? 0xFFFFu : 0xFFu))) {
			nds->vramGen[at >> 14]++;
			if (engine >= 0) {
				nds->video2dGen[engine]++;
			}
		}
		p[0] = (uint8_t) value;
		if (size > 1) {
			p[1] = (uint8_t) (value >> 8);
		}
		if (size == 4) {
			p[2] = (uint8_t) (value >> 16);
			p[3] = (uint8_t) (value >> 24);
		}
	}
}

const uint8_t* vramAt(const struct NDS* nds, const uint16_t* pages, uint32_t offset) {
	uint16_t mask = pages[offset >> 14];
	if (!mask) {
		return NULL;
	}
	return &nds->vram[bankOffset(nds, __builtin_ctz(mask), offset)];
}

// An 8K extended palette slot, or NULL when no bank is mapped there.
const uint8_t* vramSlot(const struct NDS* nds, uint16_t mask, int slot) {
	if (!mask) {
		return NULL;
	}
	int bank = __builtin_ctz(mask);
	uint32_t within = ((uint32_t) (slot - nds->vramBankBase[bank]) * 0x2000) & (bankSize[bank] - 1);
	return &nds->vram[bankStart[bank] + within];
}
