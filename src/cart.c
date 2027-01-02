/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 * Licensed under the GNU General Public License, version 2 or (at your option) any later version: see LICENSE. */
#include "cart.h"

#include "nds.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#if !defined(_WIN32)
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

// The game card, after GBATEK's "DS Cartridges, Encryption, Firmware" chapter. The emulator starts
// games the way the BIOS and firmware leave them (direct boot), so the card is already in its main
// data mode: commands B7 (read) and B8 (chip ID), with KEY2 applied by the console on both sides.

enum {
	CART_IDLE,
	CART_DATA,
	CART_CHIP_ID,
	CART_ZERO,
	CART_CONSTANT,
	CART_NAND_RW,
	CART_NAND_WRITE,
	CART_NAND_BB,
	CART_NAND_ID,
	CART_SD_READ,
	CART_SD_WRITE,
	CART_HEADER,
	CART_SECURE,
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
bool cartDecryptSecureArea(const uint8_t* bios7, uint32_t gameCode, uint8_t* area) {
	static const uint8_t id[8] = { 'e', 'n', 'c', 'r', 'y', 'O', 'b', 'j' };
	if (!memcmp(area, id, 8)) {
		write32(area, 0xE7FFDEFF);
		write32(area + 4, 0xE7FFDEFF);
		return true;
	}
	if (read32(area) == 0xE7FFDEFF && read32(area + 4) == 0xE7FFDEFF) {
		return true;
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
	bool const good = !memcmp(check, id, 8);
	if (good) {
		words[0] = words[1] = 0xE7FFDEFF;
	} else {
		for (int i = 0; i < 0x800 / 4; ++i) {
			words[i] = 0xE7FFDEFF;
		}
	}
	for (int i = 0; i < 0x800 / 4; ++i) {
		write32(area + i * 4, words[i]);
	}
	return good;
}

// Whether the 2K at 4000h is as built, as homebrew has it, rather than a game card's KEY1
// ciphertext: the game code "####" of homebrew tools, or a quarter of its words zero or unconditional
// ARM code (top digit Eh). Of ciphertext, one word in 16 has that digit and next to none is zero.
bool cartPlainSecureArea(const uint8_t* rom) {
	if (!memcmp(rom + 0xC, "####", 4)) {
		return true;
	}
	int plain = 0;
	for (int i = 0x4000; i < 0x4800; i += 4) {
		uint32_t const word = read32(rom + i);
		plain += !word || word >> 28 == 0xE;
	}
	return plain >= 0x800 / 4 / 4;
}

// The secure area as the card holds it, for a dump that has it decrypted: "encryObj" back in its first
// 8 bytes, and the KEY1 encryption cartDecryptSecureArea undoes, applied in reverse.
static void encryptSecureArea(const uint8_t* bios7, uint32_t gameCode, uint8_t* area) {
	if (read32(area) != 0xE7FFDEFF || read32(area + 4) != 0xE7FFDEFF) {
		return;
	}
	memcpy(area, "encryObj", 8);
	struct Key1 k;
	uint32_t words[0x800 / 4];
	for (int i = 0; i < 0x800 / 4; ++i) {
		words[i] = read32(area + i * 4);
	}
	key1Init(&k, bios7, gameCode, 3, 8);
	for (int i = 0; i < 0x800 / 4; i += 2) {
		key1Encrypt(&k, &words[i]);
	}
	key1Init(&k, bios7, gameCode, 2, 8);
	key1Encrypt(&k, words);
	for (int i = 0; i < 0x800 / 4; ++i) {
		write32(area + i * 4, words[i]);
	}
}

bool cartMenuCanStart(const struct NDS* nds) {
	const struct Cart* cart = nds->cart;
	if (read32(cart->rom + 0x20) != 0x4000 || cart->size < 0x8000) {
		return false;
	}
	// The firmware also refuses a header whose CRC16 (15Eh, over 0-15Dh) doesn't match, as a changed
	// game's may not.
	uint16_t crc = 0xFFFF;
	for (int i = 0; i < 0x15E; ++i) {
		crc ^= cart->rom[i];
		for (int bit = 0; bit < 8; ++bit) {
			crc = (crc & 1) ? (uint16_t) ((crc >> 1) ^ 0xA001) : (uint16_t) (crc >> 1);
		}
	}
	if (crc != (cart->rom[0x15E] | cart->rom[0x15F] << 8)) {
		return false;
	}
	uint8_t area[0x800];
	memcpy(area, cart->rom + 0x4000, sizeof(area));
	return cartDecryptSecureArea(nds->bios7, read32(cart->rom + 0xC), area);
}

void cartPowerOn(struct NDS* nds) {
	struct Cart* cart = nds->cart;
	cart->protocol = CART_PROTOCOL_RAW;
	cart->romControl = 0;
	cart->auxSpiControl = 0;
	// The firmware reads the secure area encrypted, as the card has it: the emulator's copy of a
	// decrypted dump gets it back (direct boot decrypts either).
	if (read32(cart->rom + 0x20) == 0x4000 && cart->size >= 0x4800) {
		encryptSecureArea(nds->bios7, read32(cart->rom + 0xC), cart->rom + 0x4000);
	}
}

// Before the data mode ("DS Cartridge Protocol"): the raw mode's commands, and the KEY1 mode's,
// which come encrypted with KEY1 at level 2. False for a command of the data mode.
static bool earlyCommand(struct NDS* nds, struct Cart* cart) {
	if (cart->protocol == CART_PROTOCOL_DATA) {
		return false;
	}
	uint8_t c[8];
	memcpy(c, cart->command, 8);
	if (cart->protocol == CART_PROTOCOL_KEY1) {
		// The eight command bytes, the first the most significant, as two words for Blowfish.
		uint32_t w[2] = { (uint32_t) c[4] << 24 | c[5] << 16 | c[6] << 8 | c[7], (uint32_t) c[0] << 24 | c[1] << 16 | c[2] << 8 | c[3] };
		struct Key1 k;
		key1Init(&k, nds->bios7, read32(cart->rom + 0xC), 2, 8);
		key1Decrypt(&k, w);
		for (int i = 0; i < 4; ++i) {
			c[i] = (uint8_t) (w[1] >> (24 - 8 * i));
			c[4 + i] = (uint8_t) (w[0] >> (24 - 8 * i));
		}
	}
	if (ndsDebug.cartLog) {
		fprintf(stderr, "cart %s cmd %02x%02x%02x%02x%02x%02x%02x%02x len %x\n", cart->protocol == CART_PROTOCOL_KEY1 ? "key1" : "raw", c[0], c[1], c[2], c[3], c[4], c[5], c[6], c[7], cart->left);
	}
	cart->kind = CART_CONSTANT;
	cart->word = 0xFFFFFFFF;
	if (cart->protocol == CART_PROTOCOL_RAW) {
		switch (c[0]) {
		case 0x00:
			cart->kind = CART_HEADER;
			break;
		case 0x90:
			cart->kind = CART_CHIP_ID;
			break;
		case 0x3C:
			cart->protocol = CART_PROTOCOL_KEY1;
			break;
		}
	} else {
		switch (c[0] >> 4) {
		case 0x1:
			cart->kind = CART_CHIP_ID;
			break;
		case 0x2:
			// A 4K block of the secure area, numbered by the next four nibbles.
			cart->kind = CART_SECURE;
			cart->address = (uint32_t) ((c[0] & 0xF) << 12 | c[1] << 4 | c[2] >> 4) << 12;
			break;
		case 0xA:
			cart->protocol = CART_PROTOCOL_DATA;
			break;
		}
	}
	return true;
}

// What the header says that boot follows fits the image ("DS Cartridge Header"): the ARM9 and ARM7
// binaries (offset at 20h and 30h, size at 2Ch and 3Ch) lie inside it. A DSi-only title (unit code
// 3) has the whole DSi header (1000h bytes), its ARM9i and ARM7i binaries inside (1C0h and 1D0h, 1CCh
// and 1DCh), and public and private saves (238h, 23Ch) of at most DSI_SAVE_MOST, as they're made on
// the eMMC at that size (the largest in the DSiware set is under 12 MB).
enum { DSI_SAVE_MOST = 32 << 20 };

static bool inside(const uint8_t* rom, uint32_t size, uint32_t offsetAt, uint32_t sizeAt) {
	return (uint64_t) read32(rom + offsetAt) + read32(rom + sizeAt) <= size;
}

static bool headerFits(const uint8_t* rom, uint32_t size) {
	if (size < 0x200 || !inside(rom, size, 0x20, 0x2C) || !inside(rom, size, 0x30, 0x3C)) {
		return false;
	}
	if (rom[0x12] != 3) {
		return true;
	}
	return size >= 0x1000 && inside(rom, size, 0x1C0, 0x1CC) && inside(rom, size, 0x1D0, 0x1DC) && read32(rom + 0x238) <= DSI_SAVE_MOST
	    && read32(rom + 0x23C) <= DSI_SAVE_MOST;
}

// A DS can't read a card's DSi area: an image dumped on one has the same 1000h bytes over and over
// there, and a trimmed one ends before it.
bool cartDsiPartMissing(const uint8_t* rom, uint32_t size) {
	enum { BLOCK = 0x1000 };
	if (size < BLOCK || !inside(rom, size, 0x1C0, 0x1CC) || !inside(rom, size, 0x1D0, 0x1DC)) {
		return true;
	}
	uint32_t const at = read32(rom + 0x1C0), length = read32(rom + 0x1CC);
	return length > BLOCK && !memcmp(rom + at, rom + at + BLOCK, length - BLOCK);
}

// The ROM is kept in a mapping of its chip's size (the next power of two): a game's file is mapped
// there, so that only what the game reads is in memory, and can go again. What is past its end is
// never touched: cartWord reads it as FFh.
static uint32_t chipSize(uint32_t size) {
	uint32_t mirror = 0x20000;
	while (mirror < size) {
		mirror <<= 1;
	}
	return mirror;
}

#if defined(_WIN32)
// Windows can't map a file over a part of another mapping: the game is copied, as ever.
static uint8_t* mapChip(uint32_t size) {
	return malloc(chipSize(size));
}

uint8_t* cartMapFile(const char* path, size_t* size) {
	(void) path, (void) size;
	return NULL;
}

void cartUnmap(uint8_t* rom, size_t size) {
	(void) size;
	free(rom);
}
#else
static uint8_t* mapChip(uint32_t size) {
	void* const chip = mmap(NULL, chipSize(size), PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
	return chip == MAP_FAILED ? NULL : chip;
}

uint8_t* cartMapFile(const char* path, size_t* size) {
	int const fd = open(path, O_RDONLY | O_CLOEXEC);
	if (fd < 0) {
		return NULL;
	}
	struct stat st;
	uint8_t* chip = NULL;
	if (!fstat(fd, &st) && S_ISREG(st.st_mode) && st.st_size >= 0x200 && st.st_size <= 0x20000000) {
		chip = mapChip((uint32_t) st.st_size);
		// Private: what the emulator writes (the secure area, the DLDI driver) stays in memory.
		if (chip && mmap(chip, (size_t) st.st_size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_FIXED, fd, 0) == MAP_FAILED) {
			munmap(chip, chipSize((uint32_t) st.st_size));
			chip = NULL;
		}
		*size = (size_t) st.st_size;
	}
	close(fd);
	return chip;
}

void cartUnmap(uint8_t* rom, size_t size) {
	if (rom) {
		munmap(rom, chipSize((uint32_t) size));
	}
}
#endif

static uint32_t cartWord(const struct Cart* cart, uint32_t at) {
	at &= cart->mirrorMask;
	if ((uint64_t) at + 4 <= cart->size) {
		return read32(cart->rom + at);
	}
	uint32_t word = 0;
	for (uint32_t i = 0; i < 4; ++i) {
		word |= (uint32_t) (at + i < cart->size ? cart->rom[at + i] : 0xFF) << (8 * i);
	}
	return word;
}

bool cartLoad(struct NDS* nds, const uint8_t* rom, uint32_t size) {
	if (!headerFits(rom, size)) {
		return false;
	}
	uint8_t* const chip = mapChip(size);
	if (!chip) {
		return false;
	}
	memcpy(chip, rom, size);
	return cartLoadMapped(nds, chip, size);
}

bool cartLoadMapped(struct NDS* nds, uint8_t* rom, uint32_t size) {
	if (!headerFits(rom, size)) {
		cartUnmap(rom, size);
		return false;
	}
	cartUnload(nds);
	struct Cart* cart = calloc(1, sizeof(*cart));
	if (!cart) {
		cartUnmap(rom, size);
		return false;
	}
	uint32_t const mirror = chipSize(size);
	cart->rom = rom;
	cart->dldi = dldiPatch(cart->rom, size);
	// A trimmed image reads as the FFh padding the rest of a chip holds (cartWord).
	cart->size = size;
	cart->mirrorMask = mirror - 1;
	memcpy(cart->gameCode, rom + 0xC, 4);
	cart->infrared = cart->gameCode[0] == 'I';
	// The NAND carts (128 MB Samsung NAND, ID bit 27 set): the header gives the end of their ROM area
	// and the start of their read/write area at 94h and 96h, in 20000h-byte units on the DS and
	// 80000h-byte units on DSi cartridges ("DS Cartridge Header"); other cards leave them zero. DSi
	// ones also take commands B5h and D6h (ID bit 29).
	uint32_t const nandUnit = (rom[0x12] & 2) ? 0x80000 : 0x20000;
	bool const nandHeader = rom[0x94] | rom[0x95] | rom[0x96] | rom[0x97];
	if (nandHeader || !memcmp(cart->gameCode, "UXB", 3) || !memcmp(cart->gameCode, "UOR", 3)) {
		cart->isNand = true;
		cart->chipId = 0xEC | 0x7F << 8 | (cart->gameCode[1] == 'X' ? 1u : 0u) << 16 | 0x88u << 24 | ((rom[0x12] & 2) ? 0x20000000u : 0);
		// (Past the chip's end, as in a prototype's FFFFh, the RW region is empty.)
		uint64_t const rwAt = (uint64_t) (rom[0x96] | rom[0x97] << 8) * nandUnit;
		uint32_t rwStart = rwAt < 0x07A00000 ? (uint32_t) rwAt : 0x07A00000;
		if (!rwStart) {
			// The oldest NAND title leaves the header's region entries zero; its RW region is 8MB below
			// the reserved region at 7A00000h.
			rwStart = 0x07200000;
		}
		cart->rwStart = rwStart;
		cart->nandSize = 0x07A00000 > rwStart ? 0x07A00000 - rwStart : 0;
		cart->nand = malloc(cart->nandSize ? cart->nandSize : 1);
		if (cart->nand) {
			for (uint32_t i = 0; i < cart->nandSize; ++i) {
				uint32_t at = rwStart + i;
				cart->nand[i] = at < size ? rom[at] : 0xFF;
			}
		}
		cart->nandStatus = 0x20;
		// The 94h reply carries a 16-byte cart identity at 18h, and the last 800h bytes of the RW region
		// start with a 28h-byte record that games need non-blank. A dump can't hold that record (the RW
		// region reads FFh in ROM mode), so one made-up identity fills both.
		static const uint8_t identity[16] = { 0x41, 0x52, 0x51, 0x4E, 0x44, 0x53, 0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08, 0x09 };
		memcpy(cart->nandId, identity, sizeof identity);
		if (cart->nand && cart->nandSize >= 0x800) {
			memcpy(cart->nand + cart->nandSize - 0x800, identity, sizeof identity);
		}
	}
	// A Macronix ID: (size in MB - 1), or for 256 MB and up (100h - size / 256 MB); bit 31 for the
	// 128 MB and bigger chips of the newer protocol ("DS Cartridge Protocol", 1st Get ROM Chip ID).
	uint32_t megabytes = mirror >> 20;
	uint32_t sizeByte = megabytes == 0 ? 0 : megabytes <= 128 ? megabytes - 1 : 0x100 - megabytes / 256;
	if (!cart->isNand) {
		cart->chipId = 0xC2 | sizeByte << 8 | (megabytes >= 128 ? 0x80000000u : 0);
	}
	// DSi cartridges (unit code bit 1, DSi-enhanced or DSi-only) set the ID's DSi flag, bit 30.
	if (rom[0x12] & 2) {
		cart->chipId |= 0x40000000u;
	}
	cart->saveType = SAVE_UNKNOWN;
	nds->cart = cart;
	return true;
}

void cartUnload(struct NDS* nds) {
	if (nds->cart) {
		cartUnmap(nds->cart->rom, nds->cart->size);
		free(nds->cart->save);
		free(nds->cart->nand);
		free(nds->cart->dsiSave[0]);
		free(nds->cart->dsiSave[1]);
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
		uint32_t value = cartWord(cart, at);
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
			// Homebrew's stays as it was built, unless it does decrypt.
			if (cartDecryptSecureArea(nds->bios7, read32(h + 0xC), area) || !cartPlainSecureArea(h)) {
				for (int i = 0; i < 0x800; i += 4) {
					ndsWrite9(nds, start + i, read32(area + i), 4);
				}
			}
		}
	}
	for (uint32_t i = 0; i < size7; i += 4) {
		uint32_t at = rom7 + i;
		ndsWrite7(nds, ram7 + i, cartWord(cart, at), 4);
	}
	// The header at 27FFE00h, and what the BIOS and firmware leave around it ("BIOS RAM Usage").
	for (int i = 0; i < 0x170; i += 4) {
		ndsWrite9(nds, 0x027FFE00 + i, read32(h + i), 4);
	}
	cartBootInfo(nds, 0x027FF000);
	ndsWrite9(nds, 0x027FFE24, read32(h + 0x24), 4);
	ndsWrite9(nds, 0x027FFE34, read32(h + 0x34), 4);
}

void cartBootInfo(struct NDS* nds, uint32_t base) {
	struct Cart* cart = nds->cart;
	const uint8_t* h = cart->rom;
	ndsWrite9(nds, base + 0x800, cart->chipId, 4);
	ndsWrite9(nds, base + 0x804, cart->chipId, 4);
	ndsWrite9(nds, base + 0x808, read32(h + 0x15C) >> 16 | (uint32_t) (h[0x6C] | h[0x6D] << 8) << 16, 4);
	ndsWrite9(nds, base + 0x810, 0x0000FFFF, 4);
	ndsWrite9(nds, base + 0x850, 0x5835, 2);
	ndsWrite9(nds, base + 0x880, 7, 4);
	ndsWrite9(nds, base + 0x884, 6, 4);
	ndsWrite9(nds, base + 0xC00, cart->chipId, 4);
	ndsWrite9(nds, base + 0xC04, cart->chipId, 4);
	ndsWrite9(nds, base + 0xC08, read32(h + 0x15C) >> 16 | (uint32_t) (h[0x6C] | h[0x6D] << 8) << 16, 4);
	ndsWrite9(nds, base + 0xC10, 0x5835, 2);
	// The boot indicator: started from the card.
	ndsWrite9(nds, base + 0xC40, 1, 2);
	// The card is left in its main data mode, at the header's data transfer setting.
	cart->romControl = (read32(h + 0x60) & ~0x80800000u) | 0x20000000;
	cart->auxSpiControl = 0;
	cart->protocol = CART_PROTOCOL_DATA;
}

bool cartDsiWare(const struct Cart* cart) {
	// Unit code 03h (DSi only), and a title ID whose file type (header 234h) isn't 00h, the game card.
	return cart->rom[0x12] == 3 && cart->rom[0x234] != 0;
}

// The ROM as command B7 reads it: 0..7FFFh is not readable and redirects to 8000h + (addr AND
// 1FFh), and the rest mirrors beyond the chip.
static uint32_t romWord(const struct Cart* cart, uint32_t address) {
	address &= cart->mirrorMask;
	if (address < 0x8000) {
		address = 0x8000 + (address & 0x1FF);
	}
	return cartWord(cart, address & ~3u);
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
	cart->address = (uint32_t) cart->command[1] << 24 | cart->command[2] << 16 | cart->command[3] << 8 | cart->command[4];
	switch (earlyCommand(nds, cart) ? 0x100 : cart->command[0]) {
	case 0x100:
		break;
	case 0xB7:
		cart->kind = CART_DATA;
		if (cart->isNand && cart->nandRwMode) {
			cart->kind = CART_NAND_RW;
		}
		break;
	case 0xB8:
		cart->kind = CART_CHIP_ID;
		break;
	case 0xC0:
	case 0xC1:
		cart->kind = CART_ZERO;
		if (cart->dldi) {
			// arqNDS's DLDI driver: a sector of the SD card, numbered by the command's next four bytes.
			cart->kind = cart->command[0] == 0xC0 ? CART_SD_READ : CART_SD_WRITE;
			if (cart->kind == CART_SD_READ) {
				sdRead(nds, cart->address, cart->sdSector);
			}
		}
		break;
	default:
		cart->kind = CART_ZERO;
		if (!cart->isNand) {
			break;
		}
		switch (cart->command[0]) {
		case 0xB2:
			if (cart->address >= cart->rwStart) {
				cart->nandRwMode = true;
				cart->nandWindow = cart->address & ~0x1FFFFu;
			}
			break;
		case 0x8B:
			cart->nandRwMode = false;
			break;
		case 0x85:
			if (cart->nandRwMode) {
				cart->nandStatus |= 0x10;
			}
			break;
		case 0x87:
			cart->nandStatus &= ~0x10;
			break;
		case 0x81:
			cart->kind = CART_NAND_WRITE;
			if (cart->nandBufferFill == 0) {
				cart->nandBufferAddress = cart->address;
			}
			break;
		case 0x82:
			// The write buffer goes to the NAND, and write enable clears.
			if (cart->nandBufferValid && (cart->nandStatus & 0x10)) {
				uint32_t at = (cart->nandBufferAddress & ~0x7FFu) - cart->rwStart;
				for (uint32_t i = 0; i < 0x800 && at + i < cart->nandSize; ++i) {
					cart->nand[at + i] = cart->nandBuffer[i];
				}
				cart->saveDirty = true;
				cart->saveWrites++;
			}
			cart->nandStatus &= ~0x10;
			break;
		case 0x84:
			cart->nandBufferValid = false;
			cart->nandBufferFill = 0;
			break;
		case 0xD6:
			cart->kind = CART_CONSTANT;
			cart->word = cart->nandStatus * 0x01010101u;
			break;
		case 0x94:
			cart->kind = CART_NAND_ID;
			break;
		case 0xB0:
			cart->kind = CART_CONSTANT;
			cart->word = 0x01010101;
			break;
		case 0x0B:
			cart->kind = CART_DATA;
			cart->address = 0;
			break;
		case 0xBB:
			cart->kind = CART_NAND_BB;
			break;
		}
		break;
	}
	if (ndsDebug.cartLog) {
		fprintf(stderr, "cart cmd %02x %02x%02x%02x%02x len %x romctrl %08x frame %u pc9 %08x\n", cart->command[0], cart->command[1], cart->command[2], cart->command[3], cart->command[4], cart->left, cart->romControl, nds->frame, nds->arm9.r[15]);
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
	case CART_SECURE: {
		// A block of the secure area, as it is, without the data mode's redirect below 8000h.
		uint32_t at = cart->address | ((cart->moved) & 0xFFF);
		cart->word = cartWord(cart, at & ~3u);
		break;
	}
	case CART_HEADER:
		// The header, repeated every 1000h bytes.
		cart->word = cartWord(cart, cart->moved & 0xFFC);
		break;
	case CART_CHIP_ID:
		cart->word = cart->chipId;
		break;
	case CART_CONSTANT:
		break;
	case CART_NAND_RW: {
		// Reads stay within the selected 128K window; past the RW space, FFh.
		uint32_t at = cart->nandWindow | ((cart->address + cart->moved) & 0x1FFFF);
		uint32_t off = at - cart->rwStart;
		cart->word = 0;
		for (int i = 0; i < 4; ++i) {
			uint8_t b = off + (uint32_t) i < cart->nandSize ? cart->nand[off + (uint32_t) i] : 0xFF;
			cart->word |= (uint32_t) b << (8 * i);
		}
		break;
	}
	case CART_NAND_BB:
		// "1X 04 09 20 04, plus zeroes".
		cart->word = cart->moved == 0 ? 0x20090417u : cart->moved == 4 ? 0x04 : 0;
		break;
	case CART_NAND_ID:
		cart->word = 0;
		if (cart->moved >= 0x18 && cart->moved < 0x28) {
			memcpy(&cart->word, cart->nandId + (cart->moved - 0x18), 4);
		}
		break;
	case CART_SD_READ:
		cart->word = read32(cart->sdSector + (cart->moved & 0x1FC));
		break;
	case CART_NAND_WRITE:
	case CART_SD_WRITE:
		// The cart wants the next word.
		break;
	default:
		cart->word = 0;
		break;
	}
	if (cart->kind == CART_DATA && cart->isNand && cart->address + cart->moved >= cart->rwStart && cart->command[0] == 0xB7) {
		// The RW space reads FFh in ROM mode.
		cart->word = 0xFFFFFFFF;
	}
	cart->romControl |= 1u << 23;
	if (cartOwner9(nds)) {
		dmaTrigger(nds, true, 5);
	} else {
		dmaTrigger(nds, false, 2);
	}
}

void cartWriteData(struct NDS* nds, uint32_t value) {
	struct Cart* cart = nds->cart;
	if (!cart || !(cart->romControl & (1u << 23))) {
		return;
	}
	if (cart->kind == CART_SD_WRITE) {
		write32(cart->sdSector + (cart->moved & 0x1FC), value);
		if ((cart->moved & 0x1FF) == 0x1FC) {
			sdWrite(nds, cart->address + (cart->moved >> 9), cart->sdSector);
		}
		cartReadData(nds);
		return;
	}
	if (cart->kind != CART_NAND_WRITE) {
		return;
	}
	if (cart->nandBufferFill + 4 <= 0x800) {
		for (int i = 0; i < 4; ++i) {
			cart->nandBuffer[cart->nandBufferFill++] = (uint8_t) (value >> (8 * i));
		}
	}
	if (cart->nandBufferFill >= 0x800) {
		cart->nandBufferValid = true;
		cart->nandBufferFill = 0;
	}
	cartReadData(nds);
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

// FLASH is emulated at 512K until a game writes past that (1M and 8M chips exist), as save files
// of unknown chips are sized by what the game uses.
static void saveGrow(struct Cart* cart, uint32_t address) {
	if (cart->saveType != SAVE_FLASH || cart->saveFixed || address < cart->saveSize || address >= (8u << 20)) {
		return;
	}
	uint32_t size = cart->saveSize;
	while (size <= address) {
		size <<= 1;
	}
	uint8_t* bigger = realloc(cart->save, size);
	if (!bigger) {
		return;
	}
	memset(bigger + cart->saveSize, 0xFF, size - cart->saveSize);
	cart->save = bigger;
	cart->saveSize = size;
}

static void saveUse(struct Cart* cart, uint32_t end) {
	if (end > cart->saveUsed) {
		cart->saveUsed = end;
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
		// The 128K EEPROM has FLASH's 24-bit addresses but no ID.
		if (cart->saveType != SAVE_FLASH || cart->saveSize < (256u << 10)) {
			return 0xFF;
		}
		cart->saveAskedId = true;
		{
			// An ST serial FLASH: 20h, 40h, then the size as a power of two (12h for 256K).
			uint8_t sizeBits = 0;
			while ((1u << sizeBits) < cart->saveSize) {
				++sizeBits;
			}
			uint8_t const id[3] = { 0x20, 0x40, sizeBits };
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
				saveGrow(cart, cart->saveAddress);
				uint32_t base = cart->saveAddress & (cart->saveSize - 1) & ~(length - 1);
				memset(cart->save + base, 0xFF, length);
				saveUse(cart, base + length);
				cart->saveDirty = true;
				cart->saveWrites++;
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
	if ((command == 0x02 || command == 0x0A) && (cart->saveStatus & 2)) {
		saveGrow(cart, cart->saveAddress);
	}
	uint32_t const at = cart->saveAddress & (cart->saveSize - 1);
	if (command == 0x03 || command == 0x0B) {
		cart->saveAddress++;
		saveUse(cart, at + 1);
		return cart->save[at];
	}
	if (cart->saveStatus & 2) {
		// Writes go within the page; a FLASH program over unerased data is taken as a plain write,
		// which is what a game that erased first gets either way.
		uint32_t page = cart->saveType == SAVE_EEPROM_TINY ? 16 : cart->saveType == SAVE_EEPROM ? 128 : 256;
		uint32_t base = cart->saveAddress & ~(page - 1) & (cart->saveSize - 1);
		uint32_t offset = (cart->saveAddress - (cart->saveAddress & ~(page - 1)));
		cart->save[base + (offset & (page - 1))] = value;
		saveUse(cart, base + (offset & (page - 1)) + 1);
		cart->saveAddress = (cart->saveAddress & ~(page - 1)) | ((offset + 1) & (page - 1));
		cart->saveDirty = true;
		cart->saveWrites++;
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
		// 0Ah and 0Bh, the write and read of the upper 256 bytes, are only the 0.5K EEPROM's. Some
		// libraries read a first data byte from the command's own code, so a 0.5K EEPROM's first
		// read can look like a 16-bit address; a game that then sends one of them has the small
		// chip, taken as that while nothing has been written to the chip or loaded into it.
		if (cart->saveStep == 0 && (value == 0x0A || value == 0x0B) && cart->saveType == SAVE_EEPROM && !cart->saveFixed &&
		    cart->saveWrites == 0) {
			uint8_t const status = cart->saveStatus;
			saveSetType(cart, SAVE_EEPROM_TINY);
			cart->saveStatus = status;
			cart->saveUsed = 0;
		}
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
	// No save chip has a command 00h: a game that starts with it and keeps the chip selected is
	// talking to the save chip through an infrared cart's port, whatever its game code.
	if (!cart->infrared && cart->spiBytes == 0 && value == 0x00 && (cart->auxSpiControl & (1u << 6))) {
		cart->infrared = true;
	}
	++cart->spiBytes;
	cart->auxSpiData = cart->infrared ? infraredByte(cart, value, pc) : saveTransfer(cart, value, pc);
	if (ndsDebug.saveLog) {
		fprintf(stderr, "save %08x: out %02x in %02x hold %d type %d\n", pc, value, cart->auxSpiData, !!(cart->auxSpiControl & 0x40), cart->saveType);
	}
	if (!(cart->auxSpiControl & (1u << 6))) {
		cart->irStep = 0;
		cart->spiBytes = 0;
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
	// ROMCTRL and AUXSPICNT, which games poll, straight from their registers.
	uint32_t const at = address & 0xFFF;
	if (at == 0x1A4 && size == 4) {
		// In Fast mode, a read while the next word is on its way waits for it, as a bus stall
		// would, and the word comes then, instead of the CPU going round its loop until the
		// event does.
		if (nds->fast && (cart->romControl & (1u << 31)) && !(cart->romControl & (1u << 23))) {
			struct ArmCpu* cpu = cartOwner9(nds) ? &nds->arm9 : &nds->arm7;
			int64_t const ready = nds->events[EV_CART];
			if (ready != INT64_MAX) {
				if (cpu->time < ready) {
					cpu->time = ready;
				}
				ndsUnschedule(nds, EV_CART);
				cartEvent(nds);
			}
		}
		return cart->romControl;
	}
	if (at == 0x1A0 && size == 2) {
		return cart->auxSpiControl;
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

bool cartSetSave(struct Cart* cart, const uint8_t* data, uint32_t size) {
	if (cart->isNand) {
		if (size != cart->nandSize) {
			return false;
		}
		memcpy(cart->nand, data, size);
		cart->saveFixed = true;
		return true;
	}
	// The chips of "DS Cartridge Backup": 0.5K EEPROM, 8K-64K EEPROM or FRAM (16-bit addresses),
	// the 128K EEPROM and FLASH up to 8M (24-bit addresses).
	enum SaveType type;
	if (size == 512) {
		type = SAVE_EEPROM_TINY;
	} else if (size >= (8u << 10) && size <= (64u << 10)) {
		type = SAVE_EEPROM;
	} else if (size >= (128u << 10) && size <= (8u << 20)) {
		type = SAVE_FLASH;
	} else {
		return false;
	}
	if (size & (size - 1)) {
		return false;
	}
	uint8_t* save = malloc(size);
	if (!save) {
		return false;
	}
	memcpy(save, data, size);
	free(cart->save);
	cart->save = save;
	cart->saveType = type;
	cart->saveSize = size;
	cart->saveUsed = size;
	cart->saveFixed = true;
	return true;
}

const uint8_t* cartGetSave(const struct Cart* cart, uint32_t* size) {
	if (cart->isNand) {
		*size = cart->nandSize;
		return cart->saveFixed || cart->saveDirty ? cart->nand : NULL;
	}
	if (!cart->save || (!cart->saveFixed && !cart->saveDirty)) {
		return NULL;
	}
	if (cart->saveFixed) {
		*size = cart->saveSize;
		return cart->save;
	}
	// The smallest chip of the type that holds what the game used.
	uint32_t n = cart->saveType == SAVE_EEPROM_TINY ? 512 : cart->saveType == SAVE_EEPROM ? 8u << 10 : cart->saveAskedId ? 256u << 10 : 128u << 10;
	while (n < cart->saveUsed && n < cart->saveSize) {
		n <<= 1;
	}
	*size = n;
	return cart->save;
}
