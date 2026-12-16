/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 * Licensed under the GNU General Public License, version 2 or (at your option) any later version: see LICENSE. */
#include "nds.h"

#include <stdlib.h>
#include <string.h>

// The pins written (data low nibble, direction high), the port's control (bit 0: readable), the
// sensor's counter, and the sunlight the frontend gives (ndsSetSunlight), kept after the cartridge.
struct Solar {
	uint8_t gpio;
	uint8_t gpioControl;
	uint8_t solarCounter;
	uint8_t sunlight;
};

struct GbaWithSolar {
	struct GbaCart cart;
	struct Solar solar;
};

static struct Solar* solarOf(const struct GbaCart* gba) {
	return &((struct GbaWithSolar*) gba)->solar;
}

// The GBA slot in DS mode ("DS Cartridge GBA Slot"): ROM at 8000000h-9FFFFFFh, 16 bits wide, and the
// cartridge's own memory at A000000h-A00FFFFh, 8 bits wide. What answers there:
//
// - nothing, or a Rumble Pak: the open bus of ndsGbaSlotRom, and FFh;
// - a GBA cartridge: its ROM (the open bus past its end), and its SRAM or FLASH ("GBA Cart Backup
//   SRAM/FRAM", "GBA Cart Backup Flash ROM"). EEPROM saves aren't reached;
// - the Guitar Grip: F9FFh throughout its ROM area, and its frets in the byte at A000000h. Neither is
//   in GBATEK; both are as the games that use it read them. They find it with the SDK's check for an
//   option pak: header byte BFh's bits 0-4 the device number (25), the same halfword at 0801FFFEh as
//   at 080000BEh, and no GBA cartridge's 96h at 080000B2h. The lines the grip doesn't drive read
//   high, as an empty slot's do, which gives F9FFh. Its frets read low while held: green bit 6, red
//   bit 5, yellow bit 4, blue bit 3.

enum { FLASH_ID = 1, FLASH_ERASE = 2, FLASH_WRITE = 4, FLASH_BANK = 8 };

// The backup the game's library names in the ROM ("SRAM_V113", "FLASH1M_V103", ...), word-aligned.
static int saveType(const uint8_t* rom, uint32_t size) {
	static const struct {
		const char* name;
		int type;
	} names[] = {
		{ "SRAM_", GBA_SAVE_SRAM },
		{ "FLASH_V", GBA_SAVE_FLASH64 },
		{ "FLASH512_V", GBA_SAVE_FLASH64 },
		{ "FLASH1M_V", GBA_SAVE_FLASH128 },
	};
	for (uint32_t at = 0; at + 12 <= size; at += 4) {
		if (rom[at] != 'S' && rom[at] != 'F') {
			continue;
		}
		for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); ++i) {
			if (!memcmp(rom + at, names[i].name, strlen(names[i].name))) {
				return names[i].type;
			}
		}
	}
	return GBA_SAVE_NONE;
}

static uint32_t saveBytes(int type) {
	return type == GBA_SAVE_SRAM ? 0x8000 : type == GBA_SAVE_FLASH64 ? 0x10000 : type == GBA_SAVE_FLASH128 ? 0x20000 : 0;
}

bool ndsSetGbaCart(struct NDS* nds, const uint8_t* rom, size_t size, const uint8_t* save, size_t saveSize) {
	if (!rom || size < 0xC0 || size > 0x2000000) {
		return false;
	}
	struct GbaCart* gba = calloc(1, sizeof(struct GbaWithSolar));
	uint8_t* copy = malloc(size);
	if (!gba || !copy) {
		free(gba);
		free(copy);
		return false;
	}
	memcpy(copy, rom, size);
	gba->rom = copy;
	gba->romSize = (uint32_t) size;
	int type = saveType(copy, gba->romSize);
	// Without the library's name, the save file's size says which.
	if (type == GBA_SAVE_NONE && save) {
		type = saveSize == 0x20000 ? GBA_SAVE_FLASH128 : saveSize == 0x10000 ? GBA_SAVE_FLASH64 : saveSize == 0x8000 ? GBA_SAVE_SRAM : GBA_SAVE_NONE;
	}
	gba->saveType = (uint8_t) type;
	gba->saveSize = saveBytes(type);
	memset(gba->save, 0xFF, sizeof(gba->save));
	if (save && gba->saveSize) {
		memcpy(gba->save, save, saveSize < gba->saveSize ? saveSize : gba->saveSize);
	}
	slot2Eject(nds);
	nds->gba = gba;
	nds->slot2 = NDS_SLOT2_GBA;
	return true;
}

void slot2Eject(struct NDS* nds) {
	if (nds->gba) {
		free(nds->gba->rom);
		free(nds->gba);
		nds->gba = NULL;
	}
	nds->slot2 = NDS_SLOT2_EMPTY;
}

void ndsSetSlot2(struct NDS* nds, int device) {
	if (device == NDS_SLOT2_GBA) {
		return;
	}
	slot2Eject(nds);
	nds->slot2 = (uint8_t) device;
}

void ndsSetGuitarFrets(struct NDS* nds, unsigned frets) {
	nds->guitarFrets = (uint8_t) (frets & 0xF);
}

// The solar sensor ("GBA Cart Solar Sensor"), on the GPIO port at 80000C4h-80000C9h of the carts
// that have it: the ones whose game code is U3I, U32 or U33 (and A3I, a sample). Pin 0 clocks a
// counter, pin 1 resets it, and pin 3 reads 1 once the counter reaches the light's level: about
// E8h in the dark, down to about 50h in full sun.
static bool hasSensor(const struct GbaCart* gba) {
	const uint8_t* c = gba->rom + 0xAC;
	return (c[0] == 'U' && c[1] == '3' && (c[2] == 'I' || c[2] == '2' || c[2] == '3')) || (c[0] == 'A' && c[1] == '3' && c[2] == 'I');
}

static uint8_t solarThreshold(const struct Solar* gba) {
	int const level = gba->sunlight > 10 ? 10 : gba->sunlight;
	return (uint8_t) (0xE8 - level * (0xE8 - 0x50) / 10);
}

static uint16_t gpioRead(const struct GbaCart* cart, uint32_t offset) {
	const struct Solar* gba = solarOf(cart);
	switch (offset) {
	case 0xC4: {
		uint8_t const dir = gba->gpio >> 4;
		uint8_t const flag = gba->solarCounter >= solarThreshold(gba) ? 8 : 0;
		// Output pins read what was written; input pins what drives them.
		return (uint16_t) ((gba->gpio & dir & 0xF) | (flag & ~dir & 8));
	}
	case 0xC6:
		return gba->gpio >> 4;
	default:
		return gba->gpioControl & 1;
	}
}

static void gpioWrite(struct GbaCart* cart, uint32_t offset, uint16_t value) {
	struct Solar* gba = solarOf(cart);
	switch (offset) {
	case 0xC4: {
		uint8_t const dir = gba->gpio >> 4;
		uint8_t const was = gba->gpio & 0xF;
		uint8_t const pins = (uint8_t) ((was & ~dir) | (value & dir)) & 0xF;
		gba->gpio = (uint8_t) ((gba->gpio & 0xF0) | pins);
		if (pins & 2) {
			gba->solarCounter = 0;
		} else if ((pins & 1) && !(was & 1) && gba->solarCounter < 0xFF) {
			gba->solarCounter++;
		}
		break;
	}
	case 0xC6:
		gba->gpio = (uint8_t) ((gba->gpio & 0x0F) | (value & 0xF) << 4);
		break;
	case 0xC8:
		gba->gpioControl = (uint8_t) (value & 1);
		break;
	}
}

void ndsSetSunlight(struct NDS* nds, int level) {
	if (nds->gba) {
		solarOf(nds->gba)->sunlight = (uint8_t) (level < 0 ? 0 : level > 10 ? 10 : level);
	}
}

// The GBA cartridge's backup as a reset finds it: no command under way, the first bank.
void slot2Reset(struct NDS* nds) {
	struct GbaCart* gba = nds->gba;
	if (gba) {
		gba->flashStep = 0;
		gba->flashMode = 0;
		gba->bank = 0;
		struct Solar* const solar = solarOf(gba);
		solar->gpio = 0;
		solar->gpioControl = 0;
		solar->solarCounter = 0;
	}
}

static uint8_t ramByte(const struct NDS* nds, uint32_t address) {
	if (nds->slot2 == NDS_SLOT2_GUITAR) {
		unsigned const f = nds->guitarFrets;
		return (uint8_t) ~((f & 1) << 6 | (f & 2) << 4 | (f & 4) << 2 | (f & 8));
	}
	const struct GbaCart* gba = nds->gba;
	if (nds->slot2 != NDS_SLOT2_GBA || !gba) {
		return 0xFF;
	}
	uint32_t const offset = address & 0xFFFF;
	switch (gba->saveType) {
	case GBA_SAVE_SRAM:
		return gba->save[offset & 0x7FFF];
	case GBA_SAVE_FLASH64:
	case GBA_SAVE_FLASH128:
		// IDs as a Panasonic chip (1B32h) and a Macronix one (09C2h) give them.
		if ((gba->flashMode & FLASH_ID) && offset < 2) {
			if (gba->saveType == GBA_SAVE_FLASH64) {
				return offset ? 0x1B : 0x32;
			}
			return offset ? 0x09 : 0xC2;
		}
		return gba->save[(uint32_t) gba->bank << 16 | offset];
	default:
		return 0xFF;
	}
}

static uint16_t romHalf(const struct NDS* nds, uint32_t address, uint16_t exmem) {
	switch (nds->slot2) {
	case NDS_SLOT2_GUITAR:
		return 0xF9FF;
	case NDS_SLOT2_GBA: {
		const struct GbaCart* gba = nds->gba;
		uint32_t const offset = address & 0x1FFFFFE;
		if (gba && offset >= 0xC4 && offset <= 0xC8 && (solarOf(gba)->gpioControl & 1) && hasSensor(gba)) {
			return gpioRead(gba, offset);
		}
		if (gba && offset + 1 < gba->romSize) {
			return (uint16_t) (gba->rom[offset] | gba->rom[offset + 1] << 8);
		}
		return ndsGbaSlotRom(nds, address, exmem);
	}
	default:
		return ndsGbaSlotRom(nds, address, exmem);
	}
}

uint32_t slot2Read(const struct NDS* nds, uint32_t address, int size, uint16_t exmem) {
	if ((address >> 24) >= 0x0A) {
		// An 8-bit bus: the byte on every lane.
		uint32_t const b = ramByte(nds, address);
		return size == 4 ? b * 0x01010101u : size == 2 ? b * 0x0101u : b;
	}
	uint16_t const half = romHalf(nds, address & ~1u, exmem);
	if (size == 4) {
		return half | (uint32_t) romHalf(nds, (address & ~1u) + 2, exmem) << 16;
	}
	return size == 2 ? half : (address & 1) ? half >> 8 : half & 0xFF;
}

static void flashWrite(struct GbaCart* gba, uint32_t offset, uint8_t value) {
	uint32_t const base = (uint32_t) gba->bank << 16;
	if (gba->flashMode & FLASH_WRITE) {
		gba->save[base | offset] = value;
		gba->flashMode &= (uint8_t) ~FLASH_WRITE;
		return;
	}
	if ((gba->flashMode & FLASH_BANK) && offset == 0) {
		gba->bank = gba->saveType == GBA_SAVE_FLASH128 ? (uint8_t) (value & 1) : 0;
		gba->flashMode &= (uint8_t) ~FLASH_BANK;
		return;
	}
	if (gba->flashStep == 0 && offset == 0x5555 && value == 0xAA) {
		gba->flashStep = 1;
		return;
	}
	if (gba->flashStep == 1 && offset == 0x2AAA && value == 0x55) {
		gba->flashStep = 2;
		return;
	}
	if (gba->flashStep != 2) {
		gba->flashStep = 0;
		return;
	}
	gba->flashStep = 0;
	if ((gba->flashMode & FLASH_ERASE) && value == 0x30 && !(offset & 0x0FFF)) {
		memset(gba->save + (base | offset), 0xFF, 0x1000);
		gba->flashMode &= (uint8_t) ~FLASH_ERASE;
		return;
	}
	if (offset != 0x5555) {
		return;
	}
	switch (value) {
	case 0x90:
		gba->flashMode |= FLASH_ID;
		break;
	case 0xF0:
		gba->flashMode &= (uint8_t) ~FLASH_ID;
		break;
	case 0x80:
		gba->flashMode |= FLASH_ERASE;
		break;
	case 0x10:
		if (gba->flashMode & FLASH_ERASE) {
			memset(gba->save, 0xFF, gba->saveSize);
			gba->flashMode &= (uint8_t) ~FLASH_ERASE;
		}
		break;
	case 0xA0:
		gba->flashMode |= FLASH_WRITE;
		break;
	case 0xB0:
		gba->flashMode |= FLASH_BANK;
		break;
	}
}

void slot2Write(struct NDS* nds, uint32_t address, uint32_t value, int size) {
	if ((address >> 24) < 0x0A) {
		struct GbaCart* const cart = nds->gba;
		uint32_t const offset = address & 0x1FFFFFE;
		if (nds->slot2 == NDS_SLOT2_GBA && cart && offset >= 0xC4 && offset <= 0xC8 && hasSensor(cart)) {
			gpioWrite(cart, offset, (uint16_t) (size == 1 && (address & 1) ? value >> 8 : value));
			if (size == 4 && offset + 2 <= 0xC8) {
				gpioWrite(cart, offset + 2, (uint16_t) (value >> 16));
			}
			return;
		}
		if (size > 1) {
			ndsGbaSlotWrite(nds, value);
			if (size == 4) {
				ndsGbaSlotWrite(nds, value >> 16);
			}
		}
		return;
	}
	struct GbaCart* gba = nds->gba;
	if (nds->slot2 != NDS_SLOT2_GBA || !gba) {
		return;
	}
	// The byte on the address's lane reaches the 8-bit bus.
	uint8_t const byte = (uint8_t) (value >> (8 * (address & (uint32_t) (size - 1))));
	uint32_t const offset = address & 0xFFFF;
	switch (gba->saveType) {
	case GBA_SAVE_SRAM:
		gba->save[offset & 0x7FFF] = byte;
		break;
	case GBA_SAVE_FLASH64:
	case GBA_SAVE_FLASH128:
		flashWrite(gba, offset, byte);
		break;
	}
}

size_t slot2StateBytes(void) {
	return sizeof(struct GbaCart) - offsetof(struct GbaCart, save);
}

size_t slot2SensorBytes(void) {
	return sizeof(struct Solar);
}

void slot2SensorSave(const struct NDS* nds, uint8_t* out) {
	memcpy(out, solarOf(nds->gba), sizeof(struct Solar));
}

void slot2SensorLoad(struct NDS* nds, const uint8_t* in) {
	struct Solar* const solar = solarOf(nds->gba);
	uint8_t const sunlight = solar->sunlight;
	if (in) {
		memcpy(solar, in, sizeof(struct Solar));
	} else {
		memset(solar, 0, sizeof(struct Solar));
	}
	// The sunlight is the frontend's, as the buttons are.
	solar->sunlight = sunlight;
}
