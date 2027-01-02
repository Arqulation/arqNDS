/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 * Licensed under the GNU General Public License, version 2 or (at your option) any later version: see LICENSE. */
#ifndef ARQ_NDS_CART_H
#define ARQ_NDS_CART_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

struct NDS;

enum SaveType {
	SAVE_UNKNOWN,
	SAVE_NONE,
	// 0.5K EEPROM: 8 address bits, the ninth in the command.
	SAVE_EEPROM_TINY,
	// 8K or 64K EEPROM, or FRAM: 16 address bits.
	SAVE_EEPROM,
	// FLASH (or 128K EEPROM): 24 address bits.
	SAVE_FLASH,
};

// The game card in the DS slot: its ROM, its command protocol, and the backup chip on its SPI bus.
struct Cart {
	uint8_t* rom;
	uint32_t size;
	// ROM addresses past the end mirror, within the next power of two.
	uint32_t mirrorMask;
	uint32_t chipId;
	char gameCode[5];

	// ROM transfers.
	uint16_t auxSpiControl;
	uint8_t auxSpiData;
	uint32_t romControl;
	uint8_t command[8];
	uint32_t seed0Lo, seed1Lo;
	uint16_t seed0Hi, seed1Hi;
	// The transfer under way: what is left to read, where it reads, and the word ready to be read.
	uint32_t left;
	uint32_t address;
	uint32_t word;
	uint32_t moved;
	int kind;

	// The backup chip.
	enum SaveType saveType;
	uint8_t* save;
	uint32_t saveSize;
	bool saveDirty;
	// Counts writes to the save, for a frontend to see when to write its file (ndsSaveWrites).
	uint32_t saveWrites;
	// For the size of the save file: the end of the highest address used, whether the game asked
	// for the FLASH ID, and whether the size came from a loaded save file.
	uint32_t saveUsed;
	bool saveAskedId;
	bool saveFixed;
	bool selected;
	uint8_t saveCommand;
	uint8_t saveStatus;
	// The card's command protocol (CART_PROTOCOL_...): its main data mode unless the console was
	// powered on (ndsPowerOn), when the firmware takes it from raw through KEY1. In padding, so a
	// state's layout is as before; states made before it have 0, the data mode.
	uint8_t protocol;
	uint32_t saveAddress;
	int saveStep;
	// Detection: the PC that sent the command, and how many bytes it has sent since chip select.
	uint32_t detectPc;
	uint8_t pending[8];
	int pendingCount;
	// NAND carts ("DS Cartridge NAND"): the read/write region from rwStart on (kept in nand, which
	// starts as the dump's), the 128K window selected, the 800h-byte write buffer and the status.
	bool isNand;
	bool nandRwMode;
	uint32_t nandWindow;
	uint32_t rwStart;
	uint8_t* nand;
	uint32_t nandSize;
	uint8_t nandBuffer[0x800];
	uint32_t nandBufferAddress;
	int nandBufferFill;
	bool nandBufferValid;
	uint8_t nandStatus;
	uint8_t nandId[16];
	// Infrared carts (game code "I...", or a first byte 00h): the first byte after chip select picks
	// the save chip (00h) or the infrared port; irStep counts the bytes of an infrared command.
	bool infrared;
	int irMode;
	int irStep;
	// Bytes sent since chip select, to find infrared carts by their 00h prefix.
	int spiBytes;
	// A DSiware title's public.sav and private.sav from save files (of the header's sizes), put on
	// the eMMC at the next boot.
	uint8_t* dsiSave[2];
	// Homebrew with arqNDS's DLDI driver (sd.c): its commands C0h and C1h read and write a sector of
	// the SD card, which goes through sdSector.
	bool dldi;
	uint8_t sdSector[512];
};

bool cartLoad(struct NDS*, const uint8_t* rom, uint32_t size);
// A game's file without a copy of it in memory: cartMapFile maps it (NULL when it can't), and
// cartLoadMapped takes the mapping, also when it fails. cartUnmap is for one not handed over.
uint8_t* cartMapFile(const char* path, size_t* size);
bool cartLoadMapped(struct NDS*, uint8_t* rom, uint32_t size);
void cartUnmap(uint8_t* rom, size_t size);
void cartUnload(struct NDS*);
// Copies the boot code into memory and sets up what the BIOS and firmware leave behind.
void cartDirectBoot(struct NDS*);
// The card as the console's power-on finds it: in its raw mode, for the firmware to start.
enum { CART_PROTOCOL_DATA, CART_PROTOCOL_RAW, CART_PROTOCOL_KEY1 };
void cartPowerOn(struct NDS*);
// Whether the console's menu can start the card: a secure area at 4000h that decrypts, which
// homebrew made to be started directly hasn't, and a header that passes its CRC.
bool cartMenuCanStart(const struct NDS*);
// What the firmware or the DSi launcher leaves about a card it started, at base + 800h-887h and
// base + C00h-C41h (base 27FF000h on the DS, 2FFF000h in DSi mode), and the card in its data mode.
void cartBootInfo(struct NDS*, uint32_t base);
// A DSi title installed on the eMMC rather than on a game card: its saves are public.sav and
// private.sav, not a backup chip.
bool cartDsiWare(const struct Cart*);
// Whether the 2K at ROM 4000h of an image (at least 4800h long) is plain, as homebrew's is.
bool cartPlainSecureArea(const uint8_t* rom);
// Whether a DSi-enhanced game's image lacks what the DSi runs of it (its ARM9i binary).
bool cartDsiPartMissing(const uint8_t* rom, uint32_t size);
// Decrypts a secure area (the 2K at ROM 4000h) with KEY1; false when "encryObj" doesn't come out.
bool cartDecryptSecureArea(const uint8_t* bios7, uint32_t gameCode, uint8_t* area);
// The backup chip's contents, or a NAND card's read/write region. A save file's size picks the
// chip; cartGetSave gives NULL while there is nothing to save.
bool cartSetSave(struct Cart*, const uint8_t* data, uint32_t size);
const uint8_t* cartGetSave(const struct Cart*, uint32_t* size);

// The slot's registers, for whichever CPU EXMEMCNT gives it to.
uint32_t cartRead(struct NDS*, uint32_t address, int size);
void cartWrite(struct NDS*, uint32_t address, uint32_t value, int size, uint32_t pc);
uint32_t cartReadData(struct NDS*);
// A word from the CPU or DMA for a transfer in the write direction (NAND carts).
void cartWriteData(struct NDS*, uint32_t value);
void cartEvent(struct NDS*);

#endif
