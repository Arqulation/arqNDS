/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 * Licensed under the GNU General Public License, version 2 or (at your option) any later version: see LICENSE. */
#ifndef ARQ_NDS_CART_H
#define ARQ_NDS_CART_H

#include <stdbool.h>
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
	bool selected;
	uint8_t saveCommand;
	uint8_t saveStatus;
	uint32_t saveAddress;
	int saveStep;
	// Detection: the PC that sent the command, and how many bytes it has sent since chip select.
	uint32_t detectPc;
	uint8_t pending[8];
	int pendingCount;
	// Infrared carts (game code "I..."): the first byte after chip select picks the save chip (00h)
	// or the infrared port; irStep counts the bytes of an infrared command.
	bool infrared;
	int irMode;
	int irStep;
};

bool cartLoad(struct NDS*, const uint8_t* rom, uint32_t size);
void cartUnload(struct NDS*);
// Copies the boot code into memory and sets up what the BIOS and firmware leave behind.
void cartDirectBoot(struct NDS*);

// The slot's registers, for whichever CPU EXMEMCNT gives it to.
uint32_t cartRead(struct NDS*, uint32_t address, int size);
void cartWrite(struct NDS*, uint32_t address, uint32_t value, int size, uint32_t pc);
uint32_t cartReadData(struct NDS*);
void cartEvent(struct NDS*);

#endif
