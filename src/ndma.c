/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 * Licensed under the GNU General Public License, version 2 or (at your option) any later version: see LICENSE. */
#include "dsi.h"

#include "gpu3d.h"

// The DSi's new DMA ("DSi New DMA (NDMA)"): four channels per CPU, 32-bit units. A start moves
// one logical block (NDMAxWCNT words, at most what is left of the total); "start immediately"
// moves one block and stops, hardware starts repeat until the total or forever.
//
// A start that comes while a transfer runs (an AES FIFO filling, an SD/MMC block arriving) is
// noted and run after it, so long chains don't nest.

int arm9BusCycles(uint32_t address, int size, bool seq);
int arm7BusCycles(uint32_t address, int size, bool seq);

uint32_t ndmaRead(struct NDS* nds, bool arm9, uint32_t offset) {
	struct Dsi* dsi = nds->dsi;
	if (offset == 0x100) {
		return dsi->ndmaGlobal[arm9 ? 0 : 1];
	}
	uint32_t const r = (offset - 0x104) % 0x1C;
	const struct Ndma* n = &dsi->ndma[arm9 ? 0 : 1][(offset - 0x104) / 0x1C];
	switch (r) {
	case 0x00:
		return n->source;
	case 0x04:
		return n->dest;
	case 0x08:
		return n->total;
	case 0x0C:
		return n->block;
	case 0x10:
		return n->interval;
	case 0x14:
		return n->fill;
	default:
		return n->control;
	}
}

static void runAll(struct NDS* nds);

void ndmaWrite(struct NDS* nds, bool arm9, uint32_t offset, uint32_t value, uint32_t mask) {
	struct Dsi* dsi = nds->dsi;
	int const side = arm9 ? 0 : 1;
	if (offset == 0x100) {
		uint32_t const writable = mask & 0x800F0000;
		dsi->ndmaGlobal[side] = (dsi->ndmaGlobal[side] & ~writable) | (value & writable);
		return;
	}
	int const ch = (int) (offset - 0x104) / 0x1C;
	uint32_t const r = (offset - 0x104) % 0x1C;
	struct Ndma* n = &dsi->ndma[side][ch];
	static const uint32_t writable[7] = { 0xFFFFFFFC, 0xFFFFFFFC, 0x0FFFFFFF, 0x00FFFFFF, 0x0003FFFF, 0xFFFFFFFF, 0xFF0FFC00 };
	uint32_t* regs[7] = { &n->source, &n->dest, &n->total, &n->block, &n->interval, &n->fill, &n->control };
	uint32_t const m = mask & writable[r / 4];
	uint32_t const was = n->control;
	*regs[r / 4] = (*regs[r / 4] & ~m) | (value & m);
	if (r == 0x18 && !(was & 0x80000000u) && (n->control & 0x80000000u)) {
		n->nowSource = n->source;
		n->nowDest = n->dest;
		n->totalLeft = n->total ? n->total : 0x10000000;
		int const mode = (int) ((n->control >> 24) & 0x1F);
		if (mode >= 0x10) {
			nds->dsi->ndmaPending[side][ch] = true;
			runAll(nds);
		} else if (arm9 && mode == 0x0A) {
			gpu3dCheckDma(nds);
		} else if (ndmaRequestLevel(nds, arm9, mode)) {
			// The device is already asking (a FIFO full or empty).
			nds->dsi->ndmaPending[side][ch] = true;
			runAll(nds);
		}
	} else if (r == 0x18 && !(n->control & 0x80000000u)) {
		dsi->ndmaPending[side][ch] = false;
	}
}

static uint32_t step(uint32_t address, int update) {
	switch (update) {
	case 0:
		return address + 4;
	case 1:
		return address - 4;
	default:
		return address;
	}
}

static void runBlock(struct NDS* nds, int side, int ch) {
	struct Dsi* dsi = nds->dsi;
	struct Ndma* n = &dsi->ndma[side][ch];
	uint32_t const c = n->control;
	if (!(c & 0x80000000u)) {
		return;
	}
	bool const arm9 = side == 0;
	int const mode = (int) ((c >> 24) & 0x1F);
	bool const immediate = mode >= 0x10;
	bool const forever = !immediate && (c & (1u << 29));
	uint32_t words = n->block ? n->block : 0x01000000;
	if (!forever && !immediate && words > n->totalLeft) {
		words = n->totalLeft;
	}
	int const destUpdate = (int) ((c >> 10) & 3);
	int const sourceUpdate = (int) ((c >> 13) & 3);
	int64_t cost = 0;
	for (uint32_t i = 0; i < words; ++i) {
		uint32_t value;
		if (sourceUpdate == 3) {
			value = n->fill;
		} else if (arm9) {
			value = ndsBusRead9(nds, n->nowSource, 4);
			cost += arm9BusCycles(n->nowSource, 4, i > 0);
		} else {
			value = ndsRead7(nds, n->nowSource, 4);
			cost += 2 * arm7BusCycles(n->nowSource, 4, i > 0);
		}
		if (arm9) {
			ndsBusWrite9(nds, n->nowDest, value, 4);
			cost += arm9BusCycles(n->nowDest, 4, i > 0);
		} else {
			ndsWrite7(nds, n->nowDest, value, 4);
			cost += 2 * arm7BusCycles(n->nowDest, 4, i > 0);
		}
		if (sourceUpdate != 3) {
			n->nowSource = step(n->nowSource, sourceUpdate);
		}
		n->nowDest = step(n->nowDest, destUpdate);
	}
	struct ArmCpu* cpu = arm9 ? &nds->arm9 : &nds->arm7;
	if (cpu->time < nds->now) {
		cpu->time = nds->now;
	}
	cpu->time += cost + 4;
	// Reload at the end of each logical block.
	if (c & (1u << 12)) {
		n->nowDest = n->dest;
	}
	if (c & (1u << 15)) {
		n->nowSource = n->source;
	}
	bool done = immediate;
	if (!immediate && !forever) {
		n->totalLeft -= words;
		done = n->totalLeft == 0;
	}
	if (done) {
		n->control &= ~0x80000000u;
	}
	if ((c & (1u << 30)) && (done || forever)) {
		if (arm9) {
			ndsRequestIrq9(nds, (uint32_t) IRQ_NDMA0 << ch);
		} else {
			ndsRequestIrq7(nds, (uint32_t) IRQ_NDMA0 << ch);
		}
	}
}

static void runAll(struct NDS* nds) {
	struct Dsi* dsi = nds->dsi;
	if (dsi->ndmaRunning) {
		return;
	}
	dsi->ndmaRunning = true;
	bool any = true;
	while (any) {
		any = false;
		for (int side = 0; side < 2; ++side) {
			for (int ch = 0; ch < 4; ++ch) {
				if (dsi->ndmaPending[side][ch]) {
					dsi->ndmaPending[side][ch] = false;
					runBlock(nds, side, ch);
					any = true;
				}
			}
		}
	}
	dsi->ndmaRunning = false;
}

bool ndmaRequestLevel(struct NDS* nds, bool arm9, int mode) {
	if (arm9) {
		return mode == 0x0B && cameraDataRequest(nds);
	}
	switch (mode) {
	case 0x08:
		return sdmmcDataRequest(&nds->dsi->sd);
	case 0x09:
		return dsiWifiDataRequest(nds);
	case 0x0C:
		return dsiMicDataRequest(nds);
	case 0x0A:
		return aesDataRequest(nds, false);
	case 0x0B:
		return aesDataRequest(nds, true);
	default:
		return false;
	}
}

void ndmaTrigger(struct NDS* nds, bool arm9, int mode) {
	if (!nds->dsiMode) {
		return;
	}
	int const side = arm9 ? 0 : 1;
	bool any = false;
	for (int ch = 0; ch < 4; ++ch) {
		uint32_t const c = nds->dsi->ndma[side][ch].control;
		if ((c & 0x80000000u) && (int) ((c >> 24) & 0x1F) == mode) {
			nds->dsi->ndmaPending[side][ch] = true;
			any = true;
		}
	}
	if (any) {
		runAll(nds);
	}
}
