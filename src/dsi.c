/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 * Licensed under the GNU General Public License, version 2 or (at your option) any later version: see LICENSE. */
#include "dsi.h"

#include "dsidsp.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// The DSi's system control registers, new shared WRAM, I2C with the BPTWL chip, GPIO and the
// small registers, and where its I/O goes ("DSi I/O Map").

static uint32_t read32(const uint8_t* p) {
	return p[0] | (uint32_t) p[1] << 8 | (uint32_t) p[2] << 16 | (uint32_t) p[3] << 24;
}

bool dsiLoadSystem(struct NDS* nds, const uint8_t* bios9, size_t bios9Size, const uint8_t* bios7, size_t bios7Size, const uint8_t* firmware, size_t firmwareSize, const uint8_t* nand, size_t nandSize) {
	// The image ends in no$gba's 40h-byte footer: "DSi eMMC CID/CPU", the CID, the console ID.
	if (!bios9 || bios9Size != SIZE_DSI_BIOS || !bios7 || bios7Size != SIZE_DSI_BIOS || !firmware || firmwareSize < SIZE_DSI_FIRMWARE || !nand || nandSize < 0x40 || memcmp(nand + nandSize - 0x40, "DSi eMMC CID/CPU", 16) != 0) {
		return false;
	}
	struct Dsi* dsi = nds->dsi;
	if (!dsi) {
		dsi = calloc(1, sizeof(*dsi));
		if (!dsi) {
			return false;
		}
		nds->dsi = dsi;
	}
	free(dsi->nand);
	dsi->nand = malloc(nandSize - 0x40);
	if (!dsi->nand) {
		return false;
	}
	memcpy(dsi->nand, nand, nandSize - 0x40);
	dsi->nandSize = (uint32_t) (nandSize - 0x40);
	free(dsi->nandOldSlot);
	dsi->nandOldSlot = NULL;
	dsi->nandOldCount = 0;
	memcpy(dsi->bios9, bios9, SIZE_DSI_BIOS);
	memcpy(dsi->bios7, bios7, SIZE_DSI_BIOS);
	memcpy(dsi->firmware, firmware, SIZE_DSI_FIRMWARE);
	memcpy(dsi->userSettings, firmwareUserSettings(dsi->firmware, SIZE_DSI_FIRMWARE), sizeof(dsi->userSettings));
	const uint8_t* footer = nand + nandSize - 0x40;
	memcpy(dsi->cid, footer + 0x10, 16);
	dsi->consoleId[0] = read32(footer + 0x20);
	dsi->consoleId[1] = read32(footer + 0x24);
	return true;
}

uint32_t dsiMainMask(const struct NDS* nds) {
	return ((nds->dsi->scfgExt9 >> 14) & 3) >= 2 ? SIZE_DSI_MAIN - 1 : SIZE_MAIN - 1;
}

// New shared WRAM ("DSi New Shared WRAM"): banks A0-3 (64K), B0-7 and C0-7 (32K) go to slots of
// the ARM9 or the ARM7 (MBK1-5); each CPU then places the slots of A, B and C in its 3xxxxxxh area
// (MBK6-8), A over B over C. A slot with no bank of that CPU there reads as zeroes.
static void mapSide(struct Dsi* dsi, int32_t* map, const uint32_t local[3], int cpu) {
	for (int i = 0; i < NWRAM_PAGES; ++i) {
		map[i] = NWRAM_NONE;
	}
	for (int area = 2; area >= 0; --area) {
		uint32_t const v = local[area];
		uint32_t start, end, slotSize, slots;
		int first, count;
		if (area == 0) {
			start = ((v >> 4) & 0xFF) << 16;
			end = ((v >> 20) & 0x1FF) << 16;
			slotSize = 0x10000;
			static const uint32_t sizes[4] = { 1, 1, 2, 4 };
			slots = sizes[(v >> 12) & 3];
			first = 0;
			count = 4;
		} else {
			start = ((v >> 3) & 0x1FF) << 15;
			end = ((v >> 19) & 0x3FF) << 15;
			slotSize = 0x8000;
			slots = 1u << ((v >> 12) & 3);
			first = area == 1 ? 4 : 12;
			count = 8;
		}
		if (end > 0x1000000) {
			end = 0x1000000;
		}
		for (uint32_t at = start; at < end; at += 0x8000) {
			uint32_t const slot = (at / slotSize) & (slots - 1);
			int32_t page = NWRAM_ZERO;
			for (int b = 0; b < count; ++b) {
				uint8_t const r = dsi->mbkBank[first + b];
				int const master = area == 0 ? (r & 1) : (r & 3);
				uint32_t const offset = area == 0 ? (r >> 2) & 3 : (r >> 2) & 7;
				if ((r & 0x80) && master == cpu && offset == slot) {
					uint32_t const base = area == 0 ? (uint32_t) b << 16 : (area == 1 ? 0x40000u : 0x80000u) + ((uint32_t) b << 15);
					page = (int32_t) (base + (at & (slotSize - 1)));
					break;
				}
			}
			map[at >> 15] = page;
		}
	}
}

void dsiRemapWram(struct Dsi* dsi) {
	mapSide(dsi, dsi->map9, dsi->mbk9Local, 0);
	mapSide(dsi, dsi->map7, dsi->mbk7Local, 1);
}

bool dsiWram9Mapped(const struct NDS* nds, uint32_t address) {
	return nds->dsi->map9[(address >> 15) & (NWRAM_PAGES - 1)] != NWRAM_NONE;
}

bool dsiWram7Mapped(const struct NDS* nds, uint32_t address) {
	return nds->dsi->map7[(address >> 15) & (NWRAM_PAGES - 1)] != NWRAM_NONE;
}

uint8_t* dsiWram9(struct NDS* nds, uint32_t address) {
	int32_t const page = nds->dsi->map9[(address >> 15) & (NWRAM_PAGES - 1)];
	return page >= 0 ? &nds->dsi->nwram[page + (address & 0x7FFF)] : NULL;
}

uint8_t* dsiWram7(struct NDS* nds, uint32_t address) {
	int32_t const page = nds->dsi->map7[(address >> 15) & (NWRAM_PAGES - 1)];
	return page >= 0 ? &nds->dsi->nwram[page + (address & 0x7FFF)] : NULL;
}

void dsiNandWriting(struct Dsi* dsi, uint32_t offset, uint32_t length) {
	++dsi->nandWrites;
	uint32_t const sectors = dsi->nandSize / 512;
	if (!dsi->nandOldSlot) {
		dsi->nandOldSlot = calloc(sectors, sizeof(uint32_t));
		if (!dsi->nandOldSlot) {
			return;
		}
	}
	for (uint32_t sector = offset / 512; sector < sectors && sector * 512 < offset + length; ++sector) {
		if (dsi->nandOldSlot[sector]) {
			continue;
		}
		if (dsi->nandOldCount == dsi->nandOldCapacity) {
			uint32_t const capacity = dsi->nandOldCapacity ? dsi->nandOldCapacity * 2 : 256;
			uint8_t* old = realloc(dsi->nandOld, (size_t) capacity * 512);
			if (!old) {
				return;
			}
			dsi->nandOld = old;
			uint32_t* which = realloc(dsi->nandOldSector, capacity * sizeof(uint32_t));
			if (!which) {
				return;
			}
			dsi->nandOldSector = which;
			dsi->nandOldCapacity = capacity;
		}
		memcpy(dsi->nandOld + (size_t) dsi->nandOldCount * 512, dsi->nand + (size_t) sector * 512, 512);
		dsi->nandOldSector[dsi->nandOldCount] = sector;
		dsi->nandOldSlot[sector] = ++dsi->nandOldCount;
	}
}

void dsiNandMark(struct Dsi* dsi) {
	for (uint32_t i = 0; i < dsi->nandOldCount; ++i) {
		dsi->nandOldSlot[dsi->nandOldSector[i]] = 0;
	}
	dsi->nandOldCount = 0;
}

void dsiReset(struct NDS* nds) {
	struct Dsi* dsi = nds->dsi;
	// Everything after the loaded files goes back to power-up.
	size_t const keep = offsetof(struct Dsi, scfgRom);
	memset((uint8_t*) dsi + keep, 0, sizeof(*dsi) - keep);
	dsi->scfgClock9 = 0x0084;
	dsi->scfgExt9 = 0x8307F100;
	dsi->scfgExt7 = 0x93FFFB06;
	dsi->scfgCard = 0x0011;
	dsi->cardInsertDelay = 0x1988;
	dsi->cardPowerOffDelay = 0x264C;
	// The BPTWL chip ("DSi I2C Device 4Ah"): reserved registers read 5Ah.
	memset(dsi->bptwl, 0x5A, sizeof(dsi->bptwl));
	static const uint8_t used[] = { 0x01, 0x02, 0x10, 0x11, 0x12, 0x20, 0x21, 0x30, 0x31, 0x40, 0x41, 0x60, 0x61, 0x62, 0x63, 0x70, 0x71, 0x72, 0x73, 0x74, 0x75, 0x76, 0x77 };
	for (size_t i = 0; i < sizeof(used); ++i) {
		dsi->bptwl[used[i]] = 0;
	}
	dsi->bptwl[0x00] = 0x33;
	dsi->bptwl[0x02] = 0x50;
	dsi->bptwl[0x20] = 0x0F;
	dsi->bptwl[0x21] = 0x07;
	dsi->bptwl[0x40] = 0x1F;
	dsi->bptwl[0x41] = 0x03;
	dsi->bptwl[0x61] = 0x01;
	dsi->bptwl[0x80] = 0x10;
	dsi->bptwl[0x81] = 0x64;
	aptinaReset(&dsi->aptina[0]);
	aptinaReset(&dsi->aptina[1]);
	dsi->gpioDirection = 0x80;
	dsi->gpioOut = 0x80;
	sdmmcReset(&dsi->sd);
	dsiRemapWram(dsi);
	if (nds->dsiMode) {
		nds->mainMask = dsiMainMask(nds);
	}
}

// The camera at an I2C device number (7Ah internal, 78h external), or -1. The cameras answer only
// while CAM_MCNT bit5 lets them out of reset.
static int cameraDevice(const struct Dsi* dsi, uint8_t device) {
	if (!(dsi->camera.mcnt & 0x20)) {
		return -1;
	}
	return (device & 0xFE) == 0x7A ? 0 : (device & 0xFE) == 0x78 ? 1 : -1;
}

// I2C ("DSi I2C I/O Ports"): a byte moves when I2C_CNT bit7 is set, at once here. The first byte
// after a start is the device number with the direction in bit0 (4Ah/4Bh for the BPTWL chip); for
// the BPTWL chip the next written byte is the register index, which then counts up with each data
// byte.
static void i2cTransfer(struct NDS* nds) {
	struct Dsi* dsi = nds->dsi;
	uint8_t const control = dsi->i2cControl;
	bool ack = false;
	if (control & 2) {
		dsi->i2cDevice = dsi->i2cData;
		dsi->i2cHaveIndex = false;
		int const camera = cameraDevice(dsi, dsi->i2cDevice);
		ack = (dsi->i2cDevice & 0xFE) == 0x4A || camera >= 0;
		if (camera >= 0) {
			aptinaTransfer(nds, camera, dsi->i2cDevice, dsi->i2cDevice & 1, true);
		}
	} else if (cameraDevice(dsi, dsi->i2cDevice) >= 0) {
		ack = true;
		uint8_t const out = aptinaTransfer(nds, cameraDevice(dsi, dsi->i2cDevice), dsi->i2cData, control & 0x20, false);
		if (control & 0x20) {
			dsi->i2cData = out;
		}
	} else if ((dsi->i2cDevice & 0xFE) == 0x4A) {
		ack = true;
		if (control & 0x20) {
			uint8_t const index = dsi->i2cIndex++;
			dsi->i2cData = dsi->bptwl[index];
			if (index == 0x10) {
				// The power button events clear when read.
				dsi->bptwl[0x10] &= ~0x09;
			}
		} else if (!dsi->i2cHaveIndex) {
			dsi->i2cIndex = dsi->i2cData;
			dsi->i2cHaveIndex = true;
		} else {
			uint8_t const index = dsi->i2cIndex++;
			uint8_t value = dsi->i2cData;
			switch (index) {
			case 0x40:
				value = value > 0x1F ? 0x1F : value;
				dsi->bptwl[index] = value;
				break;
			case 0x41:
				value = value > 0x04 ? 0x04 : value;
				dsi->bptwl[index] = value;
				break;
			case 0x11:
			case 0x12:
			case 0x21:
			case 0x30:
			case 0x31:
			case 0x60:
			case 0x63:
			case 0x70:
			case 0x71:
			case 0x72:
			case 0x73:
			case 0x74:
			case 0x75:
			case 0x76:
			case 0x80:
			case 0x81:
				dsi->bptwl[index] = value;
				break;
			default:
				break;
			}
		}
	} else if (control & 0x20) {
		// No such device: the bus floats high.
		dsi->i2cData = 0xFF;
	}
	// For reads the CPU gives the ack bit; for writes the device answers it.
	if (!(control & 0x20)) {
		dsi->i2cControl = (uint8_t) ((control & ~0x10) | (ack ? 0x10 : 0));
	}
	dsi->i2cControl &= 0x7F;
	if (control & 0x40) {
		ndsRequestIrq7Ext(nds, IRQ2_I2C);
	}
}

// GPIO ("DSi GPIO Registers"): inputs read 1 but for the headphone pin (none connected); pins set as
// outputs read their output ANDed with the input.
static uint8_t gpioIn(const struct Dsi* dsi) {
	uint8_t const external = 0xD7;
	return (uint8_t) ((external & ~dsi->gpioDirection) | (dsi->gpioOut & external & dsi->gpioDirection));
}

// The SCFG and MBK block (4004000h-4004063h), on both sides; with SCFG_EXT bit31 off it is gone.
static uint32_t scfgRead(struct NDS* nds, bool arm9, uint32_t a) {
	struct Dsi* dsi = nds->dsi;
	if (!((arm9 ? dsi->scfgExt9 : dsi->scfgExt7) & 0x80000000u)) {
		return 0;
	}
	if (a >= 0x40 && a < 0x54) {
		return dsi->mbkBank[a - 0x40];
	}
	if (a >= 0x54 && a < 0x60) {
		const uint32_t* local = arm9 ? dsi->mbk9Local : dsi->mbk7Local;
		return (uint8_t) (local[(a - 0x54) / 4] >> ((a & 3) * 8));
	}
	if (a >= 0x60 && a < 0x64) {
		return (uint8_t) (dsi->mbkProtect >> ((a & 3) * 8));
	}
	switch (a & ~1u) {
	case 0x00:
		return arm9 ? (dsi->scfgRom & 3u) : (dsi->scfgRom & 0x0703u);
	case 0x04:
		return arm9 ? (uint32_t) ((dsi->scfgClock9 & ~0x80) | (dsi->scfgClock7 & 0x80)) : dsi->scfgClock7;
	case 0x06:
		return arm9 ? dsi->scfgReset9 : dsi->scfgJtag;
	case 0x08:
		return arm9 ? (dsi->scfgExt9 & 0x8007F19F) | (dsi->scfgExt7 & 0x03000000) : (dsi->scfgExt7 & 0x93FF0F07) | (dsi->scfgExt9 & 0xF080);
	case 0x0A:
		return (arm9 ? (dsi->scfgExt9 & 0x8007F19F) | (dsi->scfgExt7 & 0x03000000) : (dsi->scfgExt7 & 0x93FF0F07) | (dsi->scfgExt9 & 0xF080)) >> 16;
	case 0x10:
		return dsi->scfgCard;
	case 0x12:
		return arm9 ? 0 : dsi->cardInsertDelay;
	case 0x14:
		return arm9 ? 0 : dsi->cardPowerOffDelay;
	case 0x20:
		return arm9 ? 0 : dsi->scfgWireless;
	}
	return 0;
}

static void scfgWrite16(struct NDS* nds, bool arm9, uint32_t a, uint16_t v, uint16_t mask) {
	struct Dsi* dsi = nds->dsi;
	switch (a) {
	case 0x00:
		if (!arm9) {
			// Set-once bits.
			dsi->scfgRom |= v & mask & 0x0703;
		}
		return;
	case 0x04:
		if (arm9) {
			dsi->scfgClock9 = (uint16_t) ((dsi->scfgClock9 & ~(mask & 0x0107)) | (v & mask & 0x0107));
		} else {
			dsi->scfgClock7 = (uint16_t) ((dsi->scfgClock7 & ~(mask & 0x0187)) | (v & mask & 0x0187));
		}
		return;
	case 0x06:
		if (arm9) {
			dsi->scfgReset9 = (uint16_t) ((dsi->scfgReset9 & ~(mask & 1)) | (v & mask & 1));
		} else {
			dsi->scfgJtag = (uint16_t) ((dsi->scfgJtag & ~(mask & 0x0103)) | (v & mask & 0x0103));
		}
		return;
	case 0x08:
	case 0x0A: {
		int const shift = (a & 2) * 8;
		uint32_t const m = (uint32_t) mask << shift;
		uint32_t const value = (uint32_t) v << shift;
		if (arm9) {
			uint32_t const writable = m & 0x8007F19F;
			dsi->scfgExt9 = (dsi->scfgExt9 & ~writable) | (value & writable);
			nds->mainMask = dsiMainMask(nds);
		} else {
			uint32_t const writable = m & 0x93FF0F07;
			dsi->scfgExt7 = (dsi->scfgExt7 & ~writable) | (value & writable);
		}
		return;
	}
	case 0x10:
		if (!arm9) {
			// Slot power: "request off" (3) finishes at once here; the slot is empty.
			uint16_t state = (uint16_t) ((v >> 2) & 3);
			if (mask & 0x0C) {
				if (state == 3) {
					state = 0;
				}
				dsi->scfgCard = (uint16_t) ((dsi->scfgCard & ~0x0C) | state << 2);
			}
			if (mask & 0x8000) {
				dsi->scfgCard = (uint16_t) ((dsi->scfgCard & ~0x8000) | (v & 0x8000));
			}
		}
		return;
	case 0x12:
		if (!arm9) {
			dsi->cardInsertDelay = (uint16_t) ((dsi->cardInsertDelay & ~mask) | (v & mask));
		}
		return;
	case 0x14:
		if (!arm9) {
			dsi->cardPowerOffDelay = (uint16_t) ((dsi->cardPowerOffDelay & ~mask) | (v & mask));
		}
		return;
	case 0x20:
		if (!arm9) {
			dsi->scfgWireless = (uint16_t) ((dsi->scfgWireless & ~(mask & 1)) | (v & mask & 1));
		}
		return;
	}
}

static void scfgWrite8(struct NDS* nds, bool arm9, uint32_t a, uint8_t v) {
	struct Dsi* dsi = nds->dsi;
	if (!((arm9 ? dsi->scfgExt9 : dsi->scfgExt7) & 0x80000000u)) {
		return;
	}
	if (a >= 0x40 && a < 0x54) {
		// MBK1-5 are written from the ARM9 side, unless MBK9 locks the slot.
		unsigned const bank = a - 0x40;
		unsigned const lockBit = bank < 4 ? bank : bank + 4;
		if (arm9 && !(dsi->mbkProtect & (1u << lockBit))) {
			dsi->mbkBank[bank] = bank < 4 ? (uint8_t) (v & 0x8D) : (uint8_t) (v & 0x9F);
			dsiRemapWram(dsi);
		}
		return;
	}
	if (a >= 0x54 && a < 0x60) {
		static const uint32_t masks[3] = { 0x1FF03FF0, 0x3FF83FF8, 0x3FF83FF8 };
		uint32_t* local = arm9 ? dsi->mbk9Local : dsi->mbk7Local;
		int const r = (int) (a - 0x54) / 4;
		int const shift = (int) (a & 3) * 8;
		uint32_t const m = (0xFFu << shift) & masks[r];
		local[r] = (local[r] & ~m) | (((uint32_t) v << shift) & m);
		dsiRemapWram(dsi);
		return;
	}
	if (a >= 0x60 && a < 0x64) {
		if (!arm9) {
			int const shift = (int) (a & 3) * 8;
			uint32_t const m = (0xFFu << shift) & 0x00FFFF0F;
			dsi->mbkProtect = (dsi->mbkProtect & ~m) | (((uint32_t) v << shift) & m);
		}
		return;
	}
	uint16_t const half = (uint16_t) (v << ((a & 1) * 8));
	scfgWrite16(nds, arm9, a & ~1u, half, (uint16_t) (0xFF << ((a & 1) * 8)));
}

// Splits any access into bytes or halfwords for the small register blocks.
static uint32_t readBytes(struct NDS* nds, bool arm9, uint32_t a, int size, uint32_t (*one)(struct NDS*, bool, uint32_t)) {
	uint32_t value = 0;
	for (int i = 0; i < size; ++i) {
		value |= (one(nds, arm9, a + (uint32_t) i) & 0xFF) << (8 * i);
	}
	return value;
}

static uint32_t scfgByte(struct NDS* nds, bool arm9, uint32_t a) {
	if (a >= 0x40) {
		return scfgRead(nds, arm9, a);
	}
	return (scfgRead(nds, arm9, a & ~1u) >> ((a & 1) * 8)) & 0xFF;
}

static uint32_t otherByte7(struct NDS* nds, bool arm9, uint32_t a) {
	(void) arm9;
	struct Dsi* dsi = nds->dsi;
	switch (a) {
	case 0x500:
		return dsi->i2cData;
	case 0x501:
		return dsi->i2cControl;
	case 0xC00:
		return gpioIn(dsi);
	case 0xC01:
		return dsi->gpioDirection;
	case 0xC02:
		return dsi->gpioEdge;
	case 0xC03:
		return dsi->gpioIrqEnable;
	case 0xC04:
		return dsi->gpioWifi & 0xFF;
	case 0xC05:
		return dsi->gpioWifi >> 8;
	}
	if (a >= 0xD00 && a < 0xD08) {
		// The console ID, until SCFG_ROM bit10 hides it.
		if (dsi->scfgRom & 0x400) {
			return 0;
		}
		return (dsi->consoleId[(a - 0xD00) / 4] >> ((a & 3) * 8)) & 0xFF;
	}
	return 0;
}

bool dsiIo9Read(struct NDS* nds, uint32_t address, int size, uint32_t* value) {
	struct Dsi* dsi = nds->dsi;
	uint32_t const a = address & 0xFFF;
	address &= ~(uint32_t) (size - 1);
	if (a < 0x64) {
		*value = readBytes(nds, true, a & ~(uint32_t) (size - 1), size, scfgByte);
		return true;
	}
	if (a >= 0x100 && a < 0x174) {
		*value = (dsi->scfgExt9 & (1u << 16)) ? ndmaRead(nds, true, a & ~3u) >> ((a & 3) * 8) : 0;
		if (size < 4) {
			*value &= size == 2 ? 0xFFFF : 0xFF;
		}
		return true;
	}
	if (a >= 0x200 && a < 0x218) {
		*value = (dsi->scfgExt9 & (1u << 17)) ? cameraRead(nds, a, size) : 0;
		return true;
	}
	if (a >= 0x300 && a < 0x340) {
		*value = dsiDspRead(nds, address, size);
		return true;
	}
	*value = 0;
	return true;
}

bool dsiIo9Write(struct NDS* nds, uint32_t address, uint32_t value, int size) {
	struct Dsi* dsi = nds->dsi;
	uint32_t const a = address & 0xFFF & ~(uint32_t) (size - 1);
	if (a < 0x64) {
		for (int i = 0; i < size; ++i) {
			scfgWrite8(nds, true, a + (uint32_t) i, (uint8_t) (value >> (8 * i)));
		}
		return true;
	}
	if (a >= 0x100 && a < 0x174) {
		if (dsi->scfgExt9 & (1u << 16)) {
			uint32_t const shift = (a & 3) * 8;
			uint32_t const mask = (size == 4 ? 0xFFFFFFFFu : size == 2 ? 0xFFFFu : 0xFFu) << shift;
			ndmaWrite(nds, true, a & ~3u, value << shift, mask);
		}
		return true;
	}
	if (a >= 0x200 && a < 0x218) {
		if (dsi->scfgExt9 & (1u << 17)) {
			cameraWrite(nds, a, value, size);
		}
		return true;
	}
	if (a >= 0x300 && a < 0x340) {
		dsiDspWrite(nds, address, value, size);
		return true;
	}
	return true;
}

bool dsiIo7Read(struct NDS* nds, uint32_t address, int size, uint32_t* value) {
	struct Dsi* dsi = nds->dsi;
	uint32_t const a = address & 0xFFF & ~(uint32_t) (size - 1);
	uint32_t const ext = dsi->scfgExt7;
	*value = 0;
	if (a < 0x64) {
		*value = readBytes(nds, false, a, size, scfgByte);
	} else if (a >= 0x100 && a < 0x174) {
		if (ext & (1u << 16)) {
			*value = ndmaRead(nds, false, a & ~3u) >> ((a & 3) * 8);
		}
	} else if (a >= 0x400 && a < 0x500) {
		if (ext & (1u << 17)) {
			*value = aesRead(nds, address, size);
		}
	} else if (a >= 0x500 && a < 0x502) {
		if (ext & (1u << 22)) {
			*value = readBytes(nds, false, a, size, otherByte7);
		}
	} else if (a >= 0x600 && a < 0x608) {
		if (ext & (1u << 20)) {
			*value = a < 0x604 ? dsiMicControl(nds) : dsiMicReadData(nds) >> ((a & 2) * 8);
		}
	} else if (a >= 0x700 && a < 0x702) {
		if (ext & (1u << 21)) {
			*value = dsi->soundExt;
		}
	} else if (a >= 0x800 && a < 0xA00) {
		if (ext & (1u << 18)) {
			*value = sdmmcRead(nds, &dsi->sd, address, size);
		}
	} else if (a >= 0xA00 && a < 0xC00) {
		if (ext & (1u << 19)) {
			*value = dsiWifiRead(nds, address, size);
		}
	} else if (a >= 0xC00 && a < 0xC06) {
		if (ext & (1u << 23)) {
			*value = readBytes(nds, false, a, size, otherByte7);
		}
	} else if (a >= 0xD00 && a < 0xD0A) {
		*value = readBytes(nds, false, a, size, otherByte7);
	}
	if (size < 4) {
		*value &= size == 2 ? 0xFFFF : 0xFF;
	}
	if (ndsDebug.dsiLog) {
		fprintf(stderr, "dsi7 read  %08x (%d) = %08x pc %08x frame %u\n", address, size, *value, nds->arm7.r[15], nds->frame);
	}
	return true;
}

bool dsiIo7Write(struct NDS* nds, uint32_t address, uint32_t value, int size) {
	struct Dsi* dsi = nds->dsi;
	if (ndsDebug.dsiLog) {
		fprintf(stderr, "dsi7 write %08x (%d) = %08x pc %08x frame %u\n", address, size, value, nds->arm7.r[15], nds->frame);
	}
	uint32_t const a = address & 0xFFF & ~(uint32_t) (size - 1);
	uint32_t const ext = dsi->scfgExt7;
	if (a < 0x64) {
		for (int i = 0; i < size; ++i) {
			scfgWrite8(nds, false, a + (uint32_t) i, (uint8_t) (value >> (8 * i)));
		}
	} else if (a >= 0x100 && a < 0x174) {
		if (ext & (1u << 16)) {
			uint32_t const shift = (a & 3) * 8;
			uint32_t const mask = (size == 4 ? 0xFFFFFFFFu : size == 2 ? 0xFFFFu : 0xFFu) << shift;
			ndmaWrite(nds, false, a & ~3u, value << shift, mask);
		}
	} else if (a >= 0x400 && a < 0x500) {
		if (ext & (1u << 17)) {
			aesWrite(nds, address, value, size);
		}
	} else if (a >= 0x500 && a < 0x502) {
		if (ext & (1u << 22)) {
			for (int i = 0; i < size; ++i) {
				uint8_t const b = (uint8_t) (value >> (8 * i));
				if (a + (uint32_t) i == 0x500) {
					dsi->i2cData = b;
				} else if (a + (uint32_t) i == 0x501) {
					dsi->i2cControl = b & 0xF7;
					if (b & 0x80) {
						i2cTransfer(nds);
					}
				}
			}
		}
	} else if (a >= 0x600 && a < 0x604) {
		if (ext & (1u << 20)) {
			uint32_t v = value;
			if (size == 1) {
				v = a == 0x601 ? (dsi->micControl & 0x00FF) | (value & 0xFF) << 8 : (dsi->micControl & 0xFF00) | (value & 0xFF);
			}
			dsiMicWriteControl(nds, (uint16_t) v);
		}
	} else if (a >= 0x700 && a < 0x702) {
		if (ext & (1u << 21)) {
			uint16_t v = (uint16_t) value;
			uint16_t writable = 0xC00F;
			if (!(dsi->soundExt & 0x8000)) {
				writable |= 0x2000;
			}
			if (size == 1 && a == 0x701) {
				v = (uint16_t) (v << 8);
				writable &= 0xFF00;
			} else if (size == 1) {
				writable &= 0x00FF;
			}
			dsi->soundExt = (uint16_t) ((dsi->soundExt & ~writable) | (v & writable));
			dsiMicUpdate(nds);
		}
	} else if (a >= 0x800 && a < 0xA00) {
		if (ext & (1u << 18)) {
			sdmmcWrite(nds, &dsi->sd, address, value, size);
		}
	} else if (a >= 0xA00 && a < 0xC00) {
		if (ext & (1u << 19)) {
			dsiWifiWrite(nds, address, value, size);
		}
	} else if (a >= 0xC00 && a < 0xC06) {
		if (ext & (1u << 23)) {
			for (int i = 0; i < size; ++i) {
				uint8_t const b = (uint8_t) (value >> (8 * i));
				switch (a + (uint32_t) i) {
				case 0xC00:
					dsi->gpioOut = b & 0xF7;
					break;
				case 0xC01:
					dsi->gpioDirection = b & 0xF7;
					break;
				case 0xC02:
					dsi->gpioEdge = b & 0xF7;
					break;
				case 0xC03:
					dsi->gpioIrqEnable = b & 0xF7;
					break;
				case 0xC04:
					dsi->gpioWifi = (uint16_t) ((dsi->gpioWifi & 0xFF00) | (b & 1));
					break;
				case 0xC05:
					dsi->gpioWifi = (uint16_t) ((dsi->gpioWifi & 0x00FF) | (b & 1) << 8);
					break;
				}
			}
		}
	}
	return true;
}
