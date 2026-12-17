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

// The serial EEPROM ("GBA Cart Backup EEPROM"), as arqGBA has it: the bits written since the last
// read (a request: 2 command bits, 6 or 14 address bits, for a write 64 data bits, then a 0), and
// what reads give now (reading: 4 dummy bits, then the 64 bits of the block, the first byte's top
// bit first; otherwise the ready line, low while a write settles).
struct Eeprom {
	uint8_t raw[11];
	uint8_t count;
	uint8_t readLeft;
	uint8_t width;
	uint16_t block;
	// Until when a write settles: the ready line reads low till then.
	int64_t busyUntil;
};

// A write settles in about 7 ms, as arqGBA has it (115000 GBA cycles), in the machine's clock.
enum { EEPROM_SETTLE = 459000 };

// The clock of the CPU that owns the slot (EXMEMCNT bit 7), where it has got to.
static int64_t ownerTime(const struct NDS* nds) {
	int64_t const t = (nds->io9.exmem & 0x80) ? nds->arm7.time : nds->arm9.time;
	return t > nds->now ? t : nds->now;
}

struct GbaWithSolar {
	struct GbaCart cart;
	struct Solar solar;
	struct Eeprom eeprom;
	// Not in states: the frontend's, like the save files it writes.
	uint32_t saveWrites;
};

static void changed(struct GbaCart* gba) {
	((struct GbaWithSolar*) gba)->saveWrites++;
}

uint32_t slot2SaveWrites(const struct NDS* nds) {
	return nds->gba ? ((const struct GbaWithSolar*) nds->gba)->saveWrites : 0;
}

static struct Solar* solarOf(const struct GbaCart* gba) {
	return &((struct GbaWithSolar*) gba)->solar;
}

// The GBA slot in DS mode ("DS Cartridge GBA Slot"): ROM at 8000000h-9FFFFFFh, 16 bits wide, and the
// cartridge's own memory at A000000h-A00FFFFh, 8 bits wide. What answers there:
//
// - nothing, or a Rumble Pak: the open bus of ndsGbaSlotRom, and FFh;
// - a GBA cartridge: its ROM (the open bus past its end), and its SRAM or FLASH ("GBA Cart Backup
//   SRAM/FRAM", "GBA Cart Backup Flash ROM"), or its serial EEPROM in the ROM area's upper half;
// - the Memory Expansion Pak, the Paddle and the Piano (memoryHalf, paddleByte, pianoHalf);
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
		{ "EEPROM_V", GBA_SAVE_EEPROM },
	};
	for (uint32_t at = 0; at + 12 <= size; at += 4) {
		if (rom[at] != 'S' && rom[at] != 'F' && rom[at] != 'E') {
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

static struct Eeprom* eepromOf(const struct GbaCart* gba) {
	return &((struct GbaWithSolar*) gba)->eeprom;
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
		type = saveSize == 0x20000 ? GBA_SAVE_FLASH128 : saveSize == 0x10000 ? GBA_SAVE_FLASH64 : saveSize == 0x8000 ? GBA_SAVE_SRAM
		    : saveSize == 0x200 || saveSize == 0x2000 ? GBA_SAVE_EEPROM : GBA_SAVE_NONE;
	}
	gba->saveType = (uint8_t) type;
	gba->saveSize = saveBytes(type);
	// The EEPROM's size (512 bytes with 6 address bits, 8K with 14) comes from its save file, or from
	// the game's first request (eepromRead).
	if (type == GBA_SAVE_EEPROM && save && (saveSize == 0x200 || saveSize == 0x2000)) {
		gba->saveSize = (uint32_t) saveSize;
	}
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
	if (device == NDS_SLOT2_MEMORY) {
		struct GbaCart* pak = calloc(1, sizeof(struct GbaWithSolar));
		uint8_t* ram = malloc(SLOT2_MEMORY_SIZE);
		if (!pak || !ram) {
			free(pak);
			free(ram);
			return;
		}
		memset(ram, 0xFF, SLOT2_MEMORY_SIZE);
		pak->rom = ram;
		pak->romSize = SLOT2_MEMORY_SIZE;
		nds->gba = pak;
	}
	nds->slot2 = (uint8_t) device;
}

void ndsMovePaddle(struct NDS* nds, int steps) {
	if (movieHolds()) {
		return;
	}
	nds->paddle = (uint16_t) ((nds->paddle + steps) & 0xFFF);
}

void ndsSetPianoKeys(struct NDS* nds, unsigned keys) {
	if (movieHolds()) {
		return;
	}
	nds->pianoKeys = (uint16_t) (keys & 0x1FFF);
}

// The Memory Expansion Pak (the web browser's 8MB, "DS Memory Expansions"): RAM at 9000000h-97FFFFFh,
// written while unlocked by 1 (0 locks it) at 8240000h. What the SDK's option pak check reads, as
// DeSmuME's and melonDS's notes have it: its header's B0h-BFh, 7FFFh at 801FFFCh and 0 at 8240002h;
// elsewhere nothing drives the bus.
static uint16_t memoryHalf(const struct NDS* nds, uint32_t offset) {
	static const uint8_t header[16] = { 0xFF, 0xFF, 0x96, 0x00, 0x00, 0x24, 0x24, 0x24, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0x7F };
	if (offset >= 0xB0 && offset < 0xC0) {
		return (uint16_t) (header[offset - 0xB0] | header[offset - 0xB0 + 1] << 8);
	}
	if (offset == 0x1FFFC) {
		return 0x7FFF;
	}
	if (offset == 0x240002) {
		return 0;
	}
	if (offset >= 0x1000000 && offset < 0x1000000 + SLOT2_MEMORY_SIZE && nds->gba) {
		const uint8_t* at = nds->gba->rom + (offset - 0x1000000);
		return (uint16_t) (at[0] | at[1] << 8);
	}
	return 0xFFFF;
}

static void memoryWrite(struct NDS* nds, uint32_t address, uint32_t value, int size) {
	uint32_t const offset = address & 0x1FFFFFF;
	if ((offset & ~1u) == 0x240000 && size > 1) {
		uint16_t const v = (uint16_t) value;
		if (v <= 1) {
			nds->memoryUnlocked = (uint8_t) v;
		}
		return;
	}
	if (!nds->memoryUnlocked || !nds->gba || offset < 0x1000000 || offset >= 0x1000000 + SLOT2_MEMORY_SIZE) {
		return;
	}
	uint8_t* at = nds->gba->rom + (offset - 0x1000000);
	for (int i = 0; i < size; ++i) {
		at[i] = (uint8_t) (value >> (8 * i));
	}
}

// The Paddle (from DeSmuME's notes): EFFFh throughout its ROM area; its position's low byte at
// A000000h and top four bits at A000001h, 0 at the other addresses there. A write anywhere in its ROM
// area recalibrates it to 0.
static uint8_t paddleByte(const struct NDS* nds, uint32_t address) {
	uint32_t const offset = address & 0xFFFF;
	return offset == 0 ? (uint8_t) nds->paddle : offset == 1 ? (uint8_t) (nds->paddle >> 8 & 0xF) : 0;
}

// The Piano (from DeSmuME's notes): E7FFh throughout its ROM area but at 9FFFFFEh, where its keys
// read low while held: C, C#, D, D#, E, F, F#, G in bits 0-7, G#, A, A# in bits 8-10, B in 13, the
// high C in 14; bits 11 and 12 read 0, as the ID's do.
static uint16_t pianoHalf(const struct NDS* nds, uint32_t offset) {
	if (offset != 0x1FFFFFE) {
		return 0xE7FF;
	}
	unsigned const k = nds->pianoKeys;
	uint16_t const held = (uint16_t) ((k & 0x7FF) | (k & 0x800) << 2 | (k & 0x1000) << 2);
	return (uint16_t) (~held & 0xE7FF);
}

void ndsSetGuitarFrets(struct NDS* nds, unsigned frets) {
	if (movieHolds()) {
		return;
	}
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

int slot2Sunlight(const struct NDS* nds) {
	return nds->gba ? solarOf(nds->gba)->sunlight : 0;
}

void ndsSetSunlight(struct NDS* nds, int level) {
	if (movieHolds()) {
		return;
	}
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
		memset(eepromOf(gba), 0, sizeof(struct Eeprom));
		if (nds->slot2 == NDS_SLOT2_MEMORY) {
			memset(gba->rom, 0xFF, SLOT2_MEMORY_SIZE);
		}
	}
	nds->memoryUnlocked = 0;
	nds->paddle = 0;
}

// Where the EEPROM answers: the upper half of the cartridge's 32MB (D000000h on a GBA), or its last
// 256 bytes on a cartridge bigger than 16MB.
static bool eepromAt(const struct GbaCart* gba, uint32_t offset) {
	return gba->saveType == GBA_SAVE_EEPROM && offset >= (gba->romSize > 0x1000000 ? 0x1FFFF00u : 0x1000000u);
}

static int rawBit(const struct Eeprom* e, int i) {
	return e->raw[i >> 3] >> (7 - (i & 7)) & 1;
}

static unsigned rawBits(const struct Eeprom* e, int from, int n) {
	unsigned v = 0;
	for (int i = 0; i < n; ++i) {
		v = v << 1 | (unsigned) rawBit(e, from + i);
	}
	return v;
}

// A read ends the request written before it: its length says which it was, and the first one says
// the chip's size where the save file didn't (9 or 73 bits: 6 address bits; 17 or 81: 14).
static void eepromRequest(const struct NDS* nds, struct GbaCart* gba) {
	struct Eeprom* e = eepromOf(gba);
	int const n = e->count;
	e->count = 0;
	int width = gba->saveSize == 0x2000 ? 14 : gba->saveSize == 0x200 ? 6 : 0;
	if (!width) {
		width = n == 9 || n == 73 ? 6 : n == 17 || n == 81 ? 14 : 0;
		if (!width) {
			return;
		}
		gba->saveSize = width == 14 ? 0x2000 : 0x200;
	}
	unsigned const command = rawBits(e, 0, 2);
	unsigned const block = rawBits(e, 2, width) & ((gba->saveSize >> 3) - 1);
	if (command == 3 && n == 2 + width + 1) {
		e->block = (uint16_t) block;
		e->readLeft = 68;
	} else if (command == 2 && n == 2 + width + 64 + 1) {
		uint8_t* const at = gba->save + block * 8;
		bool differs = false;
		for (int i = 0; i < 8; ++i) {
			uint8_t const b = (uint8_t) rawBits(e, 2 + width + i * 8, 8);
			differs |= at[i] != b;
			at[i] = b;
		}
		if (differs) {
			changed(gba);
		}
		e->readLeft = 0;
		e->busyUntil = ownerTime(nds) + EEPROM_SETTLE;
	}
}

static uint16_t eepromRead(const struct NDS* nds, const struct GbaCart* cart) {
	struct GbaCart* gba = (struct GbaCart*) cart;
	struct Eeprom* e = eepromOf(gba);
	if (e->count) {
		eepromRequest(nds, gba);
	}
	if (!e->readLeft) {
		// Outside a read, the ready line: low while a write settles.
		return ownerTime(nds) < e->busyUntil ? 0 : 1;
	}
	int const i = 68 - e->readLeft--;
	if (i < 4) {
		return 0;
	}
	int const bit = i - 4;
	return gba->save[e->block * 8 + (bit >> 3)] >> (7 - (bit & 7)) & 1;
}

static void eepromWrite(struct GbaCart* gba, uint16_t value) {
	struct Eeprom* e = eepromOf(gba);
	if (e->count < 88) {
		uint8_t const mask = (uint8_t) (0x80 >> (e->count & 7));
		e->raw[e->count >> 3] = (uint8_t) ((value & 1) ? e->raw[e->count >> 3] | mask : e->raw[e->count >> 3] & ~mask);
		e->count++;
	}
	e->readLeft = 0;
}

static uint8_t ramByte(const struct NDS* nds, uint32_t address) {
	if (nds->slot2 == NDS_SLOT2_PADDLE) {
		return paddleByte(nds, address);
	}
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
		// IDs as arqGBA gives them: a Panasonic chip (1B32h) for 64K, a Sanyo one (1362h) for 128K.
		if ((gba->flashMode & FLASH_ID) && offset < 2) {
			if (gba->saveType == GBA_SAVE_FLASH64) {
				return offset ? 0x1B : 0x32;
			}
			return offset ? 0x13 : 0x62;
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
	case NDS_SLOT2_PADDLE:
		return 0xEFFF;
	case NDS_SLOT2_PIANO:
		return pianoHalf(nds, address & 0x1FFFFFE);
	case NDS_SLOT2_MEMORY:
		return memoryHalf(nds, address & 0x1FFFFFE);
	case NDS_SLOT2_GBA: {
		const struct GbaCart* gba = nds->gba;
		uint32_t const offset = address & 0x1FFFFFE;
		if (gba && eepromAt(gba, offset)) {
			return eepromRead(nds, gba);
		}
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
		if (gba->save[base | offset] != value) {
			gba->save[base | offset] = value;
			changed(gba);
		}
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
		changed(gba);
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
			changed(gba);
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
	if (nds->slot2 == NDS_SLOT2_PADDLE) {
		if ((address >> 24) < 0x0A) {
			nds->paddle = 0;
		}
		return;
	}
	if (nds->slot2 == NDS_SLOT2_MEMORY) {
		if ((address >> 24) < 0x0A) {
			memoryWrite(nds, address, value, size);
		}
		return;
	}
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
		if (nds->slot2 == NDS_SLOT2_GBA && cart && eepromAt(cart, offset)) {
			if (size > 1) {
				eepromWrite(cart, (uint16_t) value);
				if (size == 4) {
					eepromWrite(cart, (uint16_t) (value >> 16));
				}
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
		if (gba->save[offset & 0x7FFF] != byte) {
			gba->save[offset & 0x7FFF] = byte;
			changed(gba);
		}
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

bool slot2HasEeprom(const struct NDS* nds) {
	return nds->gba && nds->gba->saveType == GBA_SAVE_EEPROM;
}

size_t slot2EepromBytes(void) {
	return sizeof(struct Eeprom);
}

void slot2EepromSave(const struct NDS* nds, uint8_t* out) {
	memcpy(out, eepromOf(nds->gba), sizeof(struct Eeprom));
}

void slot2EepromLoad(struct NDS* nds, const uint8_t* in) {
	if (in) {
		memcpy(eepromOf(nds->gba), in, sizeof(struct Eeprom));
	} else {
		memset(eepromOf(nds->gba), 0, sizeof(struct Eeprom));
	}
}

void slot2MemorySave(const struct NDS* nds, uint8_t* out) {
	memcpy(out, nds->gba->rom, SLOT2_MEMORY_SIZE);
}

void slot2MemoryLoad(struct NDS* nds, const uint8_t* in) {
	memcpy(nds->gba->rom, in, SLOT2_MEMORY_SIZE);
}
