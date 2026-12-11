/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 * Licensed under the GNU General Public License, version 2 or (at your option) any later version: see LICENSE. */

// The homebrew SD card. Homebrew made for flashcards reaches their SD card through a DLDI driver,
// which the flashcard's maker supplies and a patcher copies into the program's DLDI stub (devkitPro's
// dlditool does it on a PC). Here the game's ROM gets arqNDS's own driver (bios/dldi.S) as it loads,
// and the driver's sector commands (cart.c) read and write an image file of a FAT-formatted card, a
// 512-byte sector at a time. The card isn't part of the console's state: states don't hold it, and
// loading one doesn't undo what was written to it.
#if !defined(_WIN32)
#define _FILE_OFFSET_BITS 64
#define _POSIX_C_SOURCE 200809L
#endif

#include "cart.h"
#include "nds.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#define seek64(file, at) _fseeki64(file, (__int64) (at), SEEK_SET)
#define seekEnd(file) _fseeki64(file, 0, SEEK_END)
#define tell64(file) _ftelli64(file)
#else
#define seek64(file, at) fseeko(file, (off_t) (at), SEEK_SET)
#define seekEnd(file) fseeko(file, 0, SEEK_END)
#define tell64(file) ftello(file)
#endif

struct SdCard {
	FILE* file;
	uint32_t sectors;
};

static uint32_t read32(const uint8_t* p) {
	return (uint32_t) p[0] | (uint32_t) p[1] << 8 | (uint32_t) p[2] << 16 | (uint32_t) p[3] << 24;
}

static void write16(uint8_t* p, uint32_t value) {
	p[0] = (uint8_t) value;
	p[1] = (uint8_t) (value >> 8);
}

static void write32(uint8_t* p, uint32_t value) {
	write16(p, value);
	write16(p + 2, value >> 16);
}

// The DLDI header (devkitPro's): magic number and string, version, the driver's size and the space
// allocated for it (as powers of two), the fix flags, the name, the start and end of the driver and
// of its glue, GOT and bss, then the interface: its type, features and six functions.
enum {
	DLDI_DRIVER_SIZE = 0x0D,
	DLDI_ALLOCATED = 0x0F,
	DLDI_START = 0x40,
	DLDI_STARTUP = 0x68,
	DLDI_CODE = 0x80,
};

static const uint8_t dldiMagic[12] = { 0xED, 0xA5, 0x8D, 0xBF, ' ', 'C', 'h', 'i', 's', 'h', 'm', 0 };

// One stub, `room` bytes from it to its binary's end: the driver goes in where it fits the stub's
// space, moved to where the stub is in memory. The stub keeps its allocated space; arqNDS's driver
// uses no address of its own past its header, so it needs no fix-ups (its fix flags are 0).
static bool patchStub(uint8_t* stub, uint32_t room) {
	uint32_t const size = 1u << ndsDldiDriver[DLDI_DRIVER_SIZE];
	uint8_t const allocated = stub[DLDI_ALLOCATED];
	if (allocated >= 32 || (1u << allocated) < size || room < size) {
		return false;
	}
	uint32_t at = read32(stub + DLDI_START);
	if (!at) {
		at = read32(stub + DLDI_STARTUP) - DLDI_CODE;
	}
	uint32_t const offset = at - read32(ndsDldiDriver + DLDI_START);
	memcpy(stub, ndsDldiDriver, size);
	stub[DLDI_ALLOCATED] = allocated;
	// The driver's start and end, glue, GOT and bss (the empty ones too, as dlditool moves them),
	// and the six functions.
	for (uint32_t i = DLDI_START; i < DLDI_CODE; i += 4) {
		if (i < 0x60 || i >= DLDI_STARTUP) {
			write32(stub + i, read32(stub + i) + offset);
		}
	}
	return true;
}

bool dldiPatch(uint8_t* rom, uint32_t size) {
	// A game card's ARM9 binary starts with the 2K secure area, at 4000h in the ROM, and its entry is
	// past it; a few games carry a DLDI stub from their libraries, which they don't use with a card's
	// driver, so they are left as they are. Homebrew's ARM9 starts at its entry.
	if (size < 0x200 || (read32(rom + 0x20) == 0x4000 && read32(rom + 0x24) - read32(rom + 0x28) >= 0x800)) {
		return false;
	}
	// The binaries (offset at +0, size at +Ch): ARM9 and ARM7, and on DSi cards their DSi parts.
	static const uint16_t entries[4] = { 0x20, 0x30, 0x1C0, 0x1D0 };
	bool patched = false;
	for (int i = 0; i < 4; ++i) {
		if (i >= 2 && !(rom[0x12] & 2)) {
			break;
		}
		uint32_t const from = read32(rom + entries[i]) & ~3u;
		uint32_t const length = read32(rom + entries[i] + 0xC);
		if (from >= size || length > size - from) {
			continue;
		}
		for (uint32_t at = from; at + DLDI_CODE <= from + length; at += 4) {
			if (!memcmp(rom + at, dldiMagic, sizeof(dldiMagic)) && patchStub(rom + at, from + length - at)) {
				patched = true;
			}
		}
	}
	return patched;
}

bool ndsHasDldi(const struct NDS* nds) {
	return nds->cart && nds->cart->dldi;
}

// A blank card: FAT32 without a partition table, 256 MB in 2K clusters, as FAT32's specification lays
// it out (boot sector, FSInfo, their backups at 6 and 7, two FATs, the root directory at cluster 2
// with the volume's label in it, as in the boot sector).
// The rest of the file is zeros, which the file system can leave unwritten.
static bool format(FILE* file) {
	uint32_t const total = 256u << 11;
	uint32_t const perCluster = 4;
	uint32_t const reserved = 32;
	uint32_t fatSectors = 1;
	uint32_t clusters;
	for (;;) {
		clusters = (total - reserved - 2 * fatSectors) / perCluster;
		uint32_t const need = ((clusters + 2) * 4 + 511) / 512;
		if (need <= fatSectors) {
			break;
		}
		fatSectors = need;
	}
	uint8_t boot[512] = { 0xEB, 0x58, 0x90, 'A', 'R', 'Q', 'N', 'D', 'S', ' ', ' ' };
	write16(boot + 0x0B, 512);
	boot[0x0D] = (uint8_t) perCluster;
	write16(boot + 0x0E, reserved);
	boot[0x10] = 2;
	boot[0x15] = 0xF8;
	write16(boot + 0x18, 63);
	write16(boot + 0x1A, 255);
	write32(boot + 0x20, total);
	write32(boot + 0x24, fatSectors);
	write32(boot + 0x2C, 2);
	write16(boot + 0x30, 1);
	write16(boot + 0x32, 6);
	boot[0x40] = 0x80;
	boot[0x42] = 0x29;
	write32(boot + 0x43, 0x41524453);
	memcpy(boot + 0x47, "ARQNDS SD  FAT32   ", 19);
	boot[0x1FE] = 0x55;
	boot[0x1FF] = 0xAA;
	uint8_t info[512] = { 0 };
	write32(info, 0x41615252);
	write32(info + 0x1E4, 0x61417272);
	write32(info + 0x1E8, clusters - 1);
	write32(info + 0x1EC, 3);
	info[0x1FE] = 0x55;
	info[0x1FF] = 0xAA;
	uint8_t fat[512] = { 0 };
	write32(fat, 0x0FFFFFF8);
	write32(fat + 4, 0x0FFFFFFF);
	write32(fat + 8, 0x0FFFFFFF);
	uint8_t root[512] = { 'A', 'R', 'Q', 'N', 'D', 'S', ' ', 'S', 'D', ' ', ' ', 0x08 };
	static const uint8_t zero[512];
	bool ok = true;
	for (uint32_t sector = 0; ok && sector < reserved + 2 * fatSectors + perCluster; ++sector) {
		const uint8_t* data = zero;
		if (sector == 0 || sector == 6) {
			data = boot;
		} else if (sector == 1 || sector == 7) {
			data = info;
		} else if (sector == reserved || sector == reserved + fatSectors) {
			data = fat;
		} else if (sector == reserved + 2 * fatSectors) {
			data = root;
		}
		ok = fwrite(data, 1, 512, file) == 512;
	}
	// The last byte, which makes the file the card's size.
	return ok && !seek64(file, (uint64_t) total * 512 - 1) && fwrite(zero, 1, 1, file) == 1 && !fflush(file);
}

bool ndsInsertSd(struct NDS* nds, const char* path) {
	ndsEjectSd(nds);
	FILE* file = fopen(path, "r+b");
	if (!file) {
		file = fopen(path, "w+b");
		if (file && !format(file)) {
			fclose(file);
			remove(path);
			file = NULL;
		}
	}
	if (!file) {
		return false;
	}
	int64_t const bytes = seekEnd(file) ? -1 : (int64_t) tell64(file);
	struct SdCard* sd = bytes >= 512 ? calloc(1, sizeof(*sd)) : NULL;
	if (!sd) {
		fclose(file);
		return false;
	}
	sd->file = file;
	sd->sectors = bytes / 512 > UINT32_MAX ? UINT32_MAX : (uint32_t) (bytes / 512);
	nds->sd = sd;
	return true;
}

void ndsEjectSd(struct NDS* nds) {
	if (nds->sd) {
		fclose(nds->sd->file);
		free(nds->sd);
		nds->sd = NULL;
	}
}

// Past the card's end, or without a card, sectors read as zeros and writes go nowhere.
void sdRead(struct NDS* nds, uint32_t sector, uint8_t* out) {
	memset(out, 0, 512);
	struct SdCard* sd = nds->sd;
	if (sd && sector < sd->sectors && !seek64(sd->file, (uint64_t) sector * 512)) {
		if (fread(out, 1, 512, sd->file) != 512) {
			clearerr(sd->file);
		}
	}
}

void sdWrite(struct NDS* nds, uint32_t sector, const uint8_t* data) {
	struct SdCard* sd = nds->sd;
	if (sd && sector < sd->sectors && !seek64(sd->file, (uint64_t) sector * 512)) {
		if (fwrite(data, 1, 512, sd->file) != 512 || fflush(sd->file)) {
			clearerr(sd->file);
		}
	}
}
