/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 * Licensed under the GNU General Public License, version 2 or (at your option) any later version: see LICENSE. */
#include "cart.h"

#include "nds.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// The game card, after GBATEK's "DS Cartridges, Encryption, Firmware" chapter. The emulator starts
// games the way the BIOS and firmware leave them (direct boot), so the card is already in its main
// data mode: commands B7 (read) and B8 (chip ID), with KEY2 applied by the console on both sides.

enum {
	CART_IDLE,
	CART_DATA,
	CART_CHIP_ID,
	CART_ZERO,
};

static uint32_t read32(const uint8_t* p) {
	return p[0] | (uint32_t) p[1] << 8 | (uint32_t) p[2] << 16 | (uint32_t) p[3] << 24;
}

static void write32(uint8_t* p, uint32_t value) {
	p[0] = (uint8_t) value;
	p[1] = (uint8_t) (value >> 8);
	p[2] = (uint8_t) (value >> 16);
	p[3] = (uint8_t) (value >> 24);
}

// KEY1: Blowfish with the table from the ARM7 BIOS (0x30..0x1077), keyed by the game code
// ("DS Encryption by Gamecode/Idcode (KEY1)").
struct Key1 {
	uint32_t table[0x1048 / 4];
	uint32_t code[3];
};

static void key1Encrypt(const struct Key1* k, uint32_t* p) {
	uint32_t y = p[0];
	uint32_t x = p[1];
	for (int i = 0; i <= 0xF; ++i) {
		uint32_t z = k->table[i] ^ x;
		x = k->table[0x012 + (z >> 24)];
		x = k->table[0x112 + ((z >> 16) & 0xFF)] + x;
		x = k->table[0x212 + ((z >> 8) & 0xFF)] ^ x;
		x = k->table[0x312 + (z & 0xFF)] + x;
		x = y ^ x;
		y = z;
	}
	p[0] = x ^ k->table[0x10];
	p[1] = y ^ k->table[0x11];
}

static void key1Decrypt(const struct Key1* k, uint32_t* p) {
	uint32_t y = p[0];
	uint32_t x = p[1];
	for (int i = 0x11; i >= 0x02; --i) {
		uint32_t z = k->table[i] ^ x;
		x = k->table[0x012 + (z >> 24)];
		x = k->table[0x112 + ((z >> 16) & 0xFF)] + x;
		x = k->table[0x212 + ((z >> 8) & 0xFF)] ^ x;
		x = k->table[0x312 + (z & 0xFF)] + x;
		x = y ^ x;
		y = z;
	}
	p[0] = x ^ k->table[1];
	p[1] = y ^ k->table[0];
}

static uint32_t bswap32(uint32_t v) {
	return v >> 24 | (v >> 8 & 0xFF00) | (v << 8 & 0xFF0000) | v << 24;
}

static void key1Apply(struct Key1* k, int modulo) {
	key1Encrypt(k, &k->code[1]);
	key1Encrypt(k, &k->code[0]);
	uint32_t scratch[2] = { 0, 0 };
	for (int i = 0; i <= 0x44; i += 4) {
		k->table[i / 4] ^= bswap32(k->code[(i % modulo) / 4]);
	}
	for (int i = 0; i <= 0x1040; i += 8) {
		key1Encrypt(k, scratch);
		k->table[i / 4] = scratch[1];
		k->table[i / 4 + 1] = scratch[0];
	}
}

static void key1Init(struct Key1* k, const uint8_t* bios7, uint32_t idcode, int level, int modulo) {
	for (int i = 0; i < 0x1048 / 4; ++i) {
		k->table[i] = read32(bios7 + 0x30 + i * 4);
	}
	k->code[0] = idcode;
	k->code[1] = idcode / 2;
	k->code[2] = idcode * 2;
	if (level >= 1) {
		key1Apply(k, modulo);
	}
	if (level >= 2) {
		key1Apply(k, modulo);
	}
	k->code[1] *= 2;
	k->code[2] /= 2;
	if (level >= 3) {
		key1Apply(k, modulo);
	}
}

// The secure area as the BIOS leaves it in memory: decrypted, its ID "encryObj" replaced by
// E7FFDEFFh twice, or its first 2K filled with E7FFDEFFh when the ID doesn't match. A dump that is
// already decrypted keeps its contents.
static void decryptSecureArea(const uint8_t* bios7, uint32_t gameCode, uint8_t* area) {
	static const uint8_t id[8] = { 'e', 'n', 'c', 'r', 'y', 'O', 'b', 'j' };
	if (!memcmp(area, id, 8)) {
		write32(area, 0xE7FFDEFF);
		write32(area + 4, 0xE7FFDEFF);
		return;
	}
	if (read32(area) == 0xE7FFDEFF && read32(area + 4) == 0xE7FFDEFF) {
		return;
	}
	struct Key1 k;
	uint32_t words[0x800 / 4];
	for (int i = 0; i < 0x800 / 4; ++i) {
		words[i] = read32(area + i * 4);
	}
	key1Init(&k, bios7, gameCode, 2, 8);
	key1Decrypt(&k, words);
	key1Init(&k, bios7, gameCode, 3, 8);
	for (int i = 0; i < 0x800 / 4; i += 2) {
		key1Decrypt(&k, &words[i]);
	}
	uint8_t check[8];
	write32(check, words[0]);
	write32(check + 4, words[1]);
	if (!memcmp(check, id, 8)) {
		words[0] = words[1] = 0xE7FFDEFF;
	} else {
		for (int i = 0; i < 0x800 / 4; ++i) {
			words[i] = 0xE7FFDEFF;
		}
	}
	for (int i = 0; i < 0x800 / 4; ++i) {
		write32(area + i * 4, words[i]);
	}
}

bool cartLoad(struct NDS* nds, const uint8_t* rom, uint32_t size) {
	if (size < 0x200) {
		return false;
	}
	cartUnload(nds);
	struct Cart* cart = calloc(1, sizeof(*cart));
	if (!cart) {
		return false;
	}
	uint32_t mirror = 0x20000;
	while (mirror < size) {
		mirror <<= 1;
	}
	cart->rom = malloc(mirror);
	if (!cart->rom) {
		free(cart);
		return false;
	}
	memcpy(cart->rom, rom, size);
	// A trimmed image reads as the FFh padding the rest of a chip holds.
	memset(cart->rom + size, 0xFF, mirror - size);
	cart->size = size;
	cart->mirrorMask = mirror - 1;
	memcpy(cart->gameCode, rom + 0xC, 4);
	cart->infrared = cart->gameCode[0] == 'I';
	// A Macronix ID: (size in MB - 1), or for 256 MB and up (100h - size / 256 MB); bit 31 for the
	// 128 MB and bigger chips of the newer protocol ("DS Cartridge Protocol", 1st Get ROM Chip ID).
	uint32_t megabytes = mirror >> 20;
	uint32_t sizeByte = megabytes == 0 ? 0 : megabytes <= 128 ? megabytes - 1 : 0x100 - megabytes / 256;
	cart->chipId = 0xC2 | sizeByte << 8 | (megabytes >= 128 ? 0x80000000u : 0);
	cart->saveType = SAVE_UNKNOWN;
	nds->cart = cart;
	return true;
}

void cartUnload(struct NDS* nds) {
	if (nds->cart) {
		free(nds->cart->rom);
		free(nds->cart->save);
		free(nds->cart);
		nds->cart = NULL;
	}
}

void cartDirectBoot(struct NDS* nds) {
	struct Cart* cart = nds->cart;
	const uint8_t* h = cart->rom;
	uint32_t const rom9 = read32(h + 0x20), ram9 = read32(h + 0x28), size9 = read32(h + 0x2C);
	uint32_t const rom7 = read32(h + 0x30), ram7 = read32(h + 0x38), size7 = read32(h + 0x3C);
	// The ARM9 code, with its secure area decrypted.
	for (uint32_t i = 0; i < size9; i += 4) {
		uint32_t at = rom9 + i;
		uint32_t value = read32(cart->rom + (at & cart->mirrorMask));
		ndsWrite9(nds, ram9 + i, value, 4);
	}
	if (rom9 >= 0x4000 && rom9 < 0x8000) {
		uint8_t area[0x800];
		uint32_t const start = 0x4000 - rom9 + ram9;
		bool whole = rom9 == 0x4000;
		if (whole) {
			for (int i = 0; i < 0x800; i += 4) {
				write32(area + i, ndsRead9(nds, start + i, 4));
			}
			decryptSecureArea(nds->bios7, read32(h + 0xC), area);
			for (int i = 0; i < 0x800; i += 4) {
				ndsWrite9(nds, start + i, read32(area + i), 4);
			}
		}
	}
	for (uint32_t i = 0; i < size7; i += 4) {
		uint32_t at = rom7 + i;
		ndsWrite7(nds, ram7 + i, read32(cart->rom + (at & cart->mirrorMask)), 4);
	}
	// The header at 27FFE00h, and what the BIOS and firmware leave around it ("BIOS RAM Usage").
	for (int i = 0; i < 0x170; i += 4) {
		ndsWrite9(nds, 0x027FFE00 + i, read32(h + i), 4);
	}
	ndsWrite9(nds, 0x027FF800, cart->chipId, 4);
	ndsWrite9(nds, 0x027FF804, cart->chipId, 4);
	ndsWrite9(nds, 0x027FF808, read32(h + 0x15C) >> 16 | (uint32_t) (h[0x6C] | h[0x6D] << 8) << 16, 4);
	ndsWrite9(nds, 0x027FF810, 0x0000FFFF, 4);
	ndsWrite9(nds, 0x027FF850, 0x5835, 2);
	ndsWrite9(nds, 0x027FF880, 7, 4);
	ndsWrite9(nds, 0x027FF884, 6, 4);
	ndsWrite9(nds, 0x027FFC00, cart->chipId, 4);
	ndsWrite9(nds, 0x027FFC04, cart->chipId, 4);
	ndsWrite9(nds, 0x027FFC08, read32(h + 0x15C) >> 16 | (uint32_t) (h[0x6C] | h[0x6D] << 8) << 16, 4);
	ndsWrite9(nds, 0x027FFC10, 0x5835, 2);
	ndsWrite9(nds, 0x027FFC40, 1, 2);
	ndsWrite9(nds, 0x027FFE24, read32(h + 0x24), 4);
	ndsWrite9(nds, 0x027FFE34, read32(h + 0x34), 4);
	// The card is left in its main data mode, at the header's data transfer setting.
	cart->romControl = (read32(h + 0x60) & ~0x80800000u) | 0x20000000;
	cart->auxSpiControl = 0;
}

// The ROM as command B7 reads it: 0..7FFFh is not readable and redirects to 8000h + (addr AND
// 1FFh), and the rest mirrors beyond the chip.
static uint32_t romWord(const struct Cart* cart, uint32_t address) {
	address &= cart->mirrorMask;
	if (address < 0x8000) {
		address = 0x8000 + (address & 0x1FF);
	}
	return read32(cart->rom + (address & cart->mirrorMask & ~3u));
}

// Bus cycles per byte at the transfer's clock rate, in ARM9 cycles.
static int64_t clockCycles(const struct Cart* cart) {
	return (cart->romControl & (1u << 27)) ? 16 : 10;
}

static void startTransfer(struct NDS* nds, struct Cart* cart) {
	static const uint32_t blocks[8] = { 0, 0x200, 0x400, 0x800, 0x1000, 0x2000, 0x4000, 4 };
	cart->left = blocks[(cart->romControl >> 24) & 7];
	cart->moved = 0;
	cart->romControl &= ~(1u << 23);
	switch (cart->command[0]) {
	case 0xB7:
		cart->kind = CART_DATA;
		cart->address = (uint32_t) cart->command[1] << 24 | cart->command[2] << 16 | cart->command[3] << 8 | cart->command[4];
		break;
	case 0xB8:
		cart->kind = CART_CHIP_ID;
		break;
	default:
		cart->kind = CART_ZERO;
		break;
	}
	if (getenv("NDS_CARTLOG")) {
		fprintf(stderr, "cart cmd %02x %02x%02x%02x%02x len %x romctrl %08x frame %u now %lld\n", cart->command[0], cart->command[1], cart->command[2], cart->command[3], cart->command[4], cart->left, cart->romControl, nds->frame, (long long) nds->now);
	}
	uint32_t const gap1 = cart->romControl & 0x1FFF;
	if (!cart->left) {
		ndsSchedule(nds, EV_CART, nds->now + (8 + gap1) * clockCycles(cart));
		return;
	}
	ndsSchedule(nds, EV_CART, nds->now + (8 + gap1 + 4) * clockCycles(cart));
}

static bool cartOwner9(const struct NDS* nds) {
	return !(nds->io9.exmem & (1u << 11));
}

// A word is ready, or the transfer has ended.
void cartEvent(struct NDS* nds) {
	struct Cart* cart = nds->cart;
	if (!cart || !(cart->romControl & (1u << 31))) {
		return;
	}
	if (!cart->left) {
		cart->romControl &= ~((1u << 31) | (1u << 23));
		if (cart->auxSpiControl & (1u << 14)) {
			if (cartOwner9(nds)) {
				ndsRequestIrq9(nds, IRQ_CART_DONE);
			} else {
				ndsRequestIrq7(nds, IRQ_CART_DONE);
			}
		}
		return;
	}
	switch (cart->kind) {
	case CART_DATA: {
		// The stream wraps within its 4K block.
		uint32_t at = (cart->address & ~0xFFFu) | ((cart->address + cart->moved) & 0xFFF);
		cart->word = romWord(cart, at);
		break;
	}
	case CART_CHIP_ID:
		cart->word = cart->chipId;
		break;
	default:
		cart->word = 0;
		break;
	}
	cart->romControl |= 1u << 23;
	if (cartOwner9(nds)) {
		dmaTrigger(nds, true, 5);
	} else {
		dmaTrigger(nds, false, 2);
	}
}

uint32_t cartReadData(struct NDS* nds) {
	struct Cart* cart = nds->cart;
	if (!cart || !(cart->romControl & (1u << 23))) {
		return cart ? cart->word : 0;
	}
	uint32_t value = cart->word;
	cart->romControl &= ~(1u << 23);
	cart->moved += 4;
	cart->left -= 4;
	int64_t next = 4 * clockCycles(cart);
	if (cart->left && !(cart->moved & 0x1FF)) {
		next += ((cart->romControl >> 16) & 0x3F) * clockCycles(cart);
	}
	ndsSchedule(nds, EV_CART, nds->now + (cart->left ? next : 0));
	return value;
}

// The backup chip.

static uint32_t saveSizeFor(enum SaveType type) {
	switch (type) {
	case SAVE_EEPROM_TINY:
		return 512;
	case SAVE_EEPROM:
		return 64 << 10;
	case SAVE_FLASH:
		return 512 << 10;
	default:
		return 0;
	}
}

static void saveSetType(struct Cart* cart, enum SaveType type) {
	cart->saveType = type;
	cart->saveSize = saveSizeFor(type);
	free(cart->save);
	cart->save = cart->saveSize ? malloc(cart->saveSize) : NULL;
	if (cart->save) {
		memset(cart->save, 0xFF, cart->saveSize);
	}
}

static int addressBytes(enum SaveType type) {
	return type == SAVE_EEPROM_TINY ? 1 : type == SAVE_EEPROM ? 2 : 3;
}

// One byte through the chip once its type is known: returns the byte it sends back.
static uint8_t saveByte(struct Cart* cart, uint8_t value) {
	if (cart->saveStep == 0) {
		cart->saveCommand = value;
		cart->saveAddress = 0;
		cart->saveStep = 1;
		switch (value) {
		case 0x06:
			cart->saveStatus |= 2;
			break;
		case 0x04:
			cart->saveStatus &= ~2;
			break;
		}
		return 0xFF;
	}
	int const step = cart->saveStep++;
	uint8_t const command = cart->saveCommand;
	int const width = addressBytes(cart->saveType);
	switch (command) {
	case 0x05:
		return cart->saveType == SAVE_EEPROM_TINY ? (cart->saveStatus | 0xF0) : cart->saveStatus;
	case 0x01:
		if (step == 1) {
			cart->saveStatus = (cart->saveStatus & 0x03) | (value & 0x8C);
		}
		return 0xFF;
	case 0x9F:
		if (cart->saveType != SAVE_FLASH) {
			return 0xFF;
		}
		{
			// An ST serial FLASH of the size emulated.
			uint8_t const id[3] = { 0x20, 0x40, (uint8_t) (cart->saveSize >= (1u << 20) ? 0x14 : cart->saveSize >= (512u << 10) ? 0x13 : 0x12) };
			return step <= 3 ? id[step - 1] : 0xFF;
		}
	case 0x03:
	case 0x0B:
	case 0x02:
	case 0x0A:
		break;
	case 0xD8:
	case 0xDB:
		if (cart->saveType == SAVE_FLASH && step <= 3) {
			cart->saveAddress = cart->saveAddress << 8 | value;
			if (step == 3 && (cart->saveStatus & 2)) {
				uint32_t length = command == 0xD8 ? 0x10000 : 0x100;
				uint32_t base = cart->saveAddress & (cart->saveSize - 1) & ~(length - 1);
				memset(cart->save + base, 0xFF, length);
				cart->saveDirty = true;
			}
		}
		return 0xFF;
	default:
		return 0xFF;
	}
	if (step <= width) {
		cart->saveAddress = cart->saveAddress << 8 | value;
		if (step == width && cart->saveType == SAVE_EEPROM_TINY && (command & 0x08)) {
			cart->saveAddress |= 0x100;
		}
		return 0xFF;
	}
	// FLASH's fast read has a dummy byte after the address.
	if (command == 0x0B && cart->saveType == SAVE_FLASH && step == width + 1) {
		return 0xFF;
	}
	uint32_t const at = cart->saveAddress & (cart->saveSize - 1);
	if (command == 0x03 || command == 0x0B) {
		cart->saveAddress++;
		return cart->save[at];
	}
	if (cart->saveStatus & 2) {
		// Writes go within the page; a FLASH program over unerased data is taken as a plain write,
		// which is what a game that erased first gets either way.
		uint32_t page = cart->saveType == SAVE_EEPROM_TINY ? 16 : cart->saveType == SAVE_EEPROM ? 128 : 256;
		uint32_t base = cart->saveAddress & ~(page - 1) & (cart->saveSize - 1);
		uint32_t offset = (cart->saveAddress - (cart->saveAddress & ~(page - 1)));
		cart->save[base + (offset & (page - 1))] = value;
		cart->saveAddress = (cart->saveAddress & ~(page - 1)) | ((offset + 1) & (page - 1));
		cart->saveDirty = true;
	}
	return 0xFF;
}

static void saveDeselect(struct Cart* cart) {
	if (cart->saveCommand == 0x02 || cart->saveCommand == 0x0A || cart->saveCommand == 0x01 || cart->saveCommand == 0xD8 || cart->saveCommand == 0xDB) {
		if (cart->saveStep > 1) {
			cart->saveStatus &= ~2;
		}
	}
	cart->selected = false;
	cart->saveStep = 0;
}

// Bytes sent before the chip's type is known are held until the address width shows; GBATEK's
// "Detection (in emulators)": the game's library sends the command and the address from one place
// and the data from another, so the bytes from the command's PC give the address width. Commands
// without an address work the same on every type, and are answered as they come.
static bool addressed(uint8_t command) {
	return command == 0x03 || command == 0x0B || command == 0x02 || command == 0x0A;
}

static uint8_t saveTransfer(struct Cart* cart, uint8_t value, uint32_t pc) {
	if (!cart->selected) {
		cart->selected = true;
		cart->saveStep = 0;
		cart->detectPc = pc;
		cart->pendingCount = 0;
	}
	if (cart->saveType != SAVE_UNKNOWN) {
		return saveByte(cart, value);
	}
	// Only FLASH answers RDID ("DS Cartridge Backup", Detection): a game that asks for the ID first
	// has FLASH.
	if (cart->pendingCount == 0 && cart->saveStep == 0 && value == 0x9F) {
		uint8_t const status = cart->saveStatus;
		saveSetType(cart, SAVE_FLASH);
		cart->saveStatus = status;
		return saveByte(cart, value);
	}
	if (cart->pendingCount == 0 && cart->saveStep == 0 && !addressed(value)) {
		cart->saveType = SAVE_EEPROM;
		uint8_t out = saveByte(cart, value);
		cart->saveType = SAVE_UNKNOWN;
		return out;
	}
	if (cart->saveStep > 0) {
		cart->saveType = SAVE_EEPROM;
		uint8_t out = saveByte(cart, value);
		cart->saveType = SAVE_UNKNOWN;
		return out;
	}
	if (pc == cart->detectPc && cart->pendingCount < (int) sizeof(cart->pending)) {
		cart->pending[cart->pendingCount++] = value;
		return 0xFF;
	}
	int width = cart->pendingCount - 1;
	uint8_t const status = cart->saveStatus;
	saveSetType(cart, width <= 1 ? SAVE_EEPROM_TINY : width == 2 ? SAVE_EEPROM : SAVE_FLASH);
	cart->saveStatus = status;
	for (int i = 0; i < cart->pendingCount; ++i) {
		saveByte(cart, cart->pending[i]);
	}
	cart->pendingCount = 0;
	return saveByte(cart, value);
}

// The infrared cart's command byte ("DS Cart Infrared Cartridge SPI Commands"): 00h passes the rest
// to the save chip; RX returns no packet, TX and the memory commands are taken and ignored, 08h
// answers the version AAh.
static uint8_t infraredByte(struct Cart* cart, uint8_t value, uint32_t pc) {
	if (cart->irStep == 0) {
		cart->irMode = value;
		cart->irStep = 1;
		return 0xFF;
	}
	if (cart->irMode == 0) {
		return saveTransfer(cart, value, pc);
	}
	int const step = cart->irStep++;
	switch (cart->irMode) {
	case 0x08:
		return step == 1 ? 0xAA : 0;
	default:
		return 0;
	}
}

static void auxSpiWrite(struct NDS* nds, struct Cart* cart, uint8_t value, uint32_t pc) {
	if (!(cart->auxSpiControl & (1u << 15)) || !(cart->auxSpiControl & (1u << 13))) {
		return;
	}
	cart->auxSpiData = cart->infrared ? infraredByte(cart, value, pc) : saveTransfer(cart, value, pc);
	if (getenv("NDS_SAVELOG")) {
		fprintf(stderr, "save %08x: out %02x in %02x hold %d type %d\n", pc, value, cart->auxSpiData, !!(cart->auxSpiControl & 0x40), cart->saveType);
	}
	if (!(cart->auxSpiControl & (1u << 6))) {
		cart->irStep = 0;
		cart->pendingCount = 0;
		if (cart->saveType == SAVE_UNKNOWN) {
			cart->selected = false;
			cart->saveStep = 0;
		} else {
			saveDeselect(cart);
		}
	}
	(void) nds;
}

static bool ownedBy(const struct NDS* nds, bool arm9) {
	return cartOwner9(nds) == arm9;
}

uint32_t cartRead(struct NDS* nds, uint32_t address, int size) {
	struct Cart* cart = nds->cart;
	if (!cart) {
		return 0;
	}
	uint8_t regs[0x1C];
	write32(regs + 0x00, cart->auxSpiControl | (uint32_t) cart->auxSpiData << 16);
	write32(regs + 0x04, cart->romControl);
	memcpy(regs + 0x08, cart->command, 8);
	write32(regs + 0x10, 0);
	write32(regs + 0x14, 0);
	write32(regs + 0x18, 0);
	uint32_t offset = (address & 0xFFF) - 0x1A0;
	uint32_t value = 0;
	for (int i = 0; i < size; ++i) {
		if (offset + i < sizeof(regs)) {
			value |= (uint32_t) regs[offset + i] << (8 * i);
		}
	}
	return value;
	(void) ownedBy;
}

void cartWrite(struct NDS* nds, uint32_t address, uint32_t value, int size, uint32_t pc) {
	struct Cart* cart = nds->cart;
	if (!cart) {
		return;
	}
	for (int i = 0; i < size; ++i) {
		uint32_t at = (address & 0xFFF) + i;
		uint8_t byte = (uint8_t) (value >> (8 * i));
		switch (at) {
		case 0x1A0:
			cart->auxSpiControl = (cart->auxSpiControl & 0xFF80) | (byte & 0x43);
			break;
		case 0x1A1:
			cart->auxSpiControl = (cart->auxSpiControl & 0x00FF) | (uint16_t) ((byte & 0xE0) << 8);
			if (!(cart->auxSpiControl & (1u << 15)) && cart->selected) {
				saveDeselect(cart);
			}
			break;
		case 0x1A2:
			auxSpiWrite(nds, cart, byte, pc);
			break;
		case 0x1A4:
		case 0x1A5:
		case 0x1A6:
		case 0x1A7: {
			int shift = 8 * (int) (at - 0x1A4);
			uint32_t mask = 0xFFu << shift;
			// Bit 23 is read-only, bit 29 can't be cleared, bit 15 applies the seed and reads 0.
			uint32_t next = (cart->romControl & ~mask) | ((uint32_t) byte << shift);
			next = (next & ~(1u << 23)) | (cart->romControl & (1u << 23));
			next &= ~(1u << 15);
			next |= cart->romControl & (1u << 29);
			bool start = at == 0x1A7 && (byte & 0x80) && !(cart->romControl & (1u << 31));
			cart->romControl = next;
			if (start && (cart->auxSpiControl & (1u << 15))) {
				startTransfer(nds, cart);
			} else if (start) {
				cart->romControl &= ~(1u << 31);
			}
			break;
		}
		default:
			if (at >= 0x1A8 && at < 0x1B0) {
				cart->command[at - 0x1A8] = byte;
			}
			break;
		}
	}
}
