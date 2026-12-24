/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 * Licensed under the GNU General Public License, version 2 or (at your option) any later version: see LICENSE. */
#include "dsi.h"
#include "online.h"

#include "cart.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

// Starting a DSi title as the launcher leaves it: the title installed on the eMMC (its .app and
// save files, for the SDK to open), its four binaries loaded and modcrypt undone, and the
// registers and RAM ("DSi BIOS RAM", "DSi SD/MMC Device List") set up.

static uint32_t read32(const uint8_t* p) {
	return p[0] | (uint32_t) p[1] << 8 | (uint32_t) p[2] << 16 | (uint32_t) p[3] << 24;
}

static uint16_t read16(const uint8_t* p) {
	return (uint16_t) (p[0] | p[1] << 8);
}

static void write32(uint8_t* p, uint32_t v) {
	for (int i = 0; i < 4; ++i) {
		p[i] = (uint8_t) (v >> (8 * i));
	}
}

static void write16(uint8_t* p, uint16_t v) {
	p[0] = (uint8_t) v;
	p[1] = (uint8_t) (v >> 8);
}

// eMMC encryption for the MBR and partitions: AES-CTR, IV = SHA1(CID) + address/10h, the key from
// the console ID ("DSi SD/MMC Internal NAND Layout").
struct Nand {
	struct Dsi* dsi;
	struct AesKey key;
	uint8_t iv[16];
};

static void nandKeyX(const struct Dsi* dsi, uint8_t x[16]) {
	write32(x, dsi->consoleId[0]);
	write32(x + 4, dsi->consoleId[0] ^ 0x24EE6906);
	write32(x + 8, dsi->consoleId[1] ^ 0xE65B601D);
	write32(x + 12, dsi->consoleId[1]);
}

static void nandKeyY(uint8_t y[16]) {
	write32(y, 0x0AB9DC76);
	write32(y + 4, 0xBD4DC4D3);
	write32(y + 8, 0x202DDD1D);
	write32(y + 12, 0xE1A00005);
}

static void nandOpen(struct Nand* n, struct Dsi* dsi) {
	uint8_t x[16], y[16], key[16], digest[20];
	n->dsi = dsi;
	nandKeyX(dsi, x);
	nandKeyY(y);
	dsiAesScramble(key, x, y);
	dsiAesSetKey(&n->key, key);
	sha1(dsi->cid, 16, digest);
	memcpy(n->iv, digest, 16);
}

static void nandCrypt(const struct Nand* n, uint32_t offset, uint8_t* data, uint32_t length) {
	uint8_t ctr[16];
	memcpy(ctr, n->iv, 16);
	dsiAesCtrIncrement(ctr, offset / 16);
	dsiAesCtr(&n->key, ctr, data, length);
}

static bool nandRead(const struct Nand* n, uint32_t offset, uint8_t* data, uint32_t length) {
	if (offset + length > n->dsi->nandSize || offset + length < offset) {
		return false;
	}
	memcpy(data, n->dsi->nand + offset, length);
	nandCrypt(n, offset, data, length);
	return true;
}

static bool nandWrite(const struct Nand* n, uint32_t offset, const uint8_t* data, uint32_t length) {
	if (offset + length > n->dsi->nandSize || offset + length < offset) {
		return false;
	}
	uint8_t* to = n->dsi->nand + offset;
	memcpy(to, data, length);
	nandCrypt(n, offset, to, length);
	return true;
}

// FAT16 on the first partition ("DSi SD/MMC Filesystem (FAT)"), enough to find and install files:
// 8.3 names, the root directory and cluster chains.
struct Fat {
	struct Nand nand;
	uint32_t base;
	uint32_t clusterBytes;
	uint32_t fatOffset;
	uint32_t fatBytes;
	int fatCount;
	uint32_t rootOffset;
	uint32_t rootBytes;
	uint32_t dataOffset;
	uint32_t clusters;
	uint8_t* table;
	uint16_t date;
	uint16_t time;
};

static bool fatOpen(struct Fat* f, struct Dsi* dsi, int64_t now) {
	memset(f, 0, sizeof(*f));
	nandOpen(&f->nand, dsi);
	uint8_t sector[0x200];
	if (!nandRead(&f->nand, 0, sector, 0x200) || sector[0x1FE] != 0x55 || sector[0x1FF] != 0xAA) {
		return false;
	}
	f->base = read32(sector + 0x1BE + 8) * 0x200;
	if (!nandRead(&f->nand, f->base, sector, 0x200) || sector[0x1FE] != 0x55) {
		return false;
	}
	uint32_t const bps = read16(sector + 0x0B);
	uint32_t const spc = sector[0x0D];
	uint32_t const reserved = read16(sector + 0x0E);
	uint32_t const roots = read16(sector + 0x11);
	uint32_t const spf = read16(sector + 0x16);
	uint32_t total = read16(sector + 0x13);
	if (!total) {
		total = read32(sector + 0x20);
	}
	if (bps != 0x200 || !spc || !spf) {
		return false;
	}
	f->fatCount = sector[0x10];
	f->clusterBytes = bps * spc;
	f->fatOffset = f->base + reserved * bps;
	f->fatBytes = spf * bps;
	f->rootOffset = f->fatOffset + (uint32_t) f->fatCount * f->fatBytes;
	f->rootBytes = roots * 32;
	f->dataOffset = f->rootOffset + f->rootBytes;
	f->clusters = (total - (f->dataOffset - f->base) / bps) / spc + 2;
	if (f->clusters > f->fatBytes / 2) {
		f->clusters = f->fatBytes / 2;
	}
	f->table = malloc(f->fatBytes);
	if (!f->table || !nandRead(&f->nand, f->fatOffset, f->table, f->fatBytes)) {
		free(f->table);
		return false;
	}
	// Timestamps for what gets written: the emulated clock's date.
	time_t t = (time_t) now;
	struct tm tm;
	gmtime_r(&t, &tm);
	f->date = (uint16_t) ((tm.tm_year - 80) << 9 | (tm.tm_mon + 1) << 5 | tm.tm_mday);
	f->time = (uint16_t) (tm.tm_hour << 11 | tm.tm_min << 5 | tm.tm_sec / 2);
	return true;
}

static void fatClose(struct Fat* f) {
	for (int i = 0; i < f->fatCount; ++i) {
		nandWrite(&f->nand, f->fatOffset + (uint32_t) i * f->fatBytes, f->table, f->fatBytes);
	}
	free(f->table);
	f->table = NULL;
}

static uint16_t fatNext(const struct Fat* f, uint16_t c) {
	return read16(f->table + c * 2);
}

static uint32_t clusterOffset(const struct Fat* f, uint16_t c) {
	return f->dataOffset + (uint32_t) (c - 2) * f->clusterBytes;
}

static bool validCluster(const struct Fat* f, uint16_t c) {
	return c >= 2 && c < f->clusters;
}

// A directory as one buffer (the root, or a cluster chain).
static uint8_t* dirLoad(struct Fat* f, uint16_t first, uint32_t* length) {
	if (!first) {
		uint8_t* buffer = malloc(f->rootBytes);
		if (buffer && nandRead(&f->nand, f->rootOffset, buffer, f->rootBytes)) {
			*length = f->rootBytes;
			return buffer;
		}
		free(buffer);
		return NULL;
	}
	uint32_t count = 0;
	for (uint16_t c = first; validCluster(f, c) && count < f->clusters; c = fatNext(f, c)) {
		++count;
	}
	uint8_t* buffer = malloc((size_t) count * f->clusterBytes);
	if (!buffer) {
		return NULL;
	}
	uint32_t at = 0;
	for (uint16_t c = first; validCluster(f, c) && at < count * f->clusterBytes; c = fatNext(f, c)) {
		nandRead(&f->nand, clusterOffset(f, c), buffer + at, f->clusterBytes);
		at += f->clusterBytes;
	}
	*length = at;
	return buffer;
}

static void dirStore(struct Fat* f, uint16_t first, const uint8_t* buffer, uint32_t length) {
	if (!first) {
		nandWrite(&f->nand, f->rootOffset, buffer, f->rootBytes);
		return;
	}
	uint32_t at = 0;
	for (uint16_t c = first; validCluster(f, c) && at < length; c = fatNext(f, c)) {
		nandWrite(&f->nand, clusterOffset(f, c), buffer + at, f->clusterBytes);
		at += f->clusterBytes;
	}
}

static int dirFind(const uint8_t* buffer, uint32_t length, const char name[11]) {
	for (uint32_t at = 0; at + 32 <= length; at += 32) {
		uint8_t const first = buffer[at];
		if (first == 0) {
			break;
		}
		if (first == 0xE5 || buffer[at + 11] == 0x0F) {
			continue;
		}
		if (!memcmp(buffer + at, name, 11)) {
			return (int) at;
		}
	}
	return -1;
}

// Allocates a chain of `count` clusters; 0 when the disk is full.
static uint16_t allocChain(struct Fat* f, uint32_t count) {
	uint32_t found = 0;
	for (uint16_t c = 2; c < f->clusters && found < count; ++c) {
		if (!fatNext(f, c)) {
			++found;
		}
	}
	if (found < count) {
		return 0;
	}
	uint16_t first = 0, last = 0;
	for (uint16_t c = 2; c < f->clusters && count; ++c) {
		if (fatNext(f, c)) {
			continue;
		}
		if (last) {
			write16(f->table + last * 2, c);
		} else {
			first = c;
		}
		write16(f->table + c * 2, 0xFFFF);
		last = c;
		--count;
	}
	return first;
}

static void freeChain(struct Fat* f, uint16_t first) {
	uint32_t guard = 0;
	for (uint16_t c = first; validCluster(f, c) && guard++ < f->clusters;) {
		uint16_t const next = fatNext(f, c);
		write16(f->table + c * 2, 0);
		c = next;
	}
}

static void writeChain(struct Fat* f, uint16_t first, const uint8_t* data, uint32_t size) {
	uint8_t* block = calloc(1, f->clusterBytes);
	if (!block) {
		return;
	}
	uint32_t at = 0;
	for (uint16_t c = first; validCluster(f, c); c = fatNext(f, c)) {
		uint32_t const n = size - at < f->clusterBytes ? size - at : f->clusterBytes;
		memset(block, 0, f->clusterBytes);
		if (data && n) {
			memcpy(block, data + at, n);
		}
		nandWrite(&f->nand, clusterOffset(f, c), block, f->clusterBytes);
		at += n;
	}
	free(block);
}

static void makeEntry(const struct Fat* f, uint8_t* e, const char name[11], uint8_t attributes, uint16_t cluster, uint32_t size) {
	memset(e, 0, 32);
	memcpy(e, name, 11);
	e[11] = attributes;
	write16(e + 14, f->time);
	write16(e + 16, f->date);
	write16(e + 18, f->date);
	write16(e + 22, f->time);
	write16(e + 24, f->date);
	write16(e + 26, cluster);
	write32(e + 28, size);
}

// Adds an entry to a directory, growing a subdirectory by a cluster if it is full.
static bool dirAdd(struct Fat* f, uint16_t dir, const uint8_t entry[32]) {
	uint32_t length;
	uint8_t* buffer = dirLoad(f, dir, &length);
	if (!buffer) {
		return false;
	}
	for (uint32_t at = 0; at + 32 <= length; at += 32) {
		if (buffer[at] == 0 || buffer[at] == 0xE5) {
			memcpy(buffer + at, entry, 32);
			dirStore(f, dir, buffer, length);
			free(buffer);
			return true;
		}
	}
	free(buffer);
	if (!dir) {
		return false;
	}
	uint16_t last = dir;
	while (validCluster(f, fatNext(f, last))) {
		last = fatNext(f, last);
	}
	uint16_t const extra = allocChain(f, 1);
	if (!extra) {
		return false;
	}
	write16(f->table + last * 2, extra);
	uint8_t* block = calloc(1, f->clusterBytes);
	if (!block) {
		return false;
	}
	memcpy(block, entry, 32);
	nandWrite(&f->nand, clusterOffset(f, extra), block, f->clusterBytes);
	free(block);
	return true;
}

static uint16_t ensureDir(struct Fat* f, uint16_t parent, const char name[11]) {
	uint32_t length;
	uint8_t* buffer = dirLoad(f, parent, &length);
	if (!buffer) {
		return 0;
	}
	int const at = dirFind(buffer, length, name);
	if (at >= 0) {
		uint16_t const c = read16(buffer + at + 26);
		bool const isDir = buffer[at + 11] & 0x10;
		free(buffer);
		return isDir ? c : 0;
	}
	free(buffer);
	uint16_t const c = allocChain(f, 1);
	if (!c) {
		return 0;
	}
	uint8_t* block = calloc(1, f->clusterBytes);
	if (!block) {
		return 0;
	}
	makeEntry(f, block, ".          ", 0x10, c, 0);
	makeEntry(f, block + 32, "..         ", 0x10, parent, 0);
	nandWrite(&f->nand, clusterOffset(f, c), block, f->clusterBytes);
	free(block);
	uint8_t entry[32];
	makeEntry(f, entry, name, 0x10, c, 0);
	return dirAdd(f, parent, entry) ? c : 0;
}

static uint16_t findDir(struct Fat* f, uint16_t parent, const char name[11]) {
	uint32_t length;
	uint8_t* buffer = dirLoad(f, parent, &length);
	if (!buffer) {
		return 0;
	}
	int const at = dirFind(buffer, length, name);
	uint16_t const c = at >= 0 && (buffer[at + 11] & 0x10) ? read16(buffer + at + 26) : 0;
	free(buffer);
	return c;
}

static bool findFile(struct Fat* f, uint16_t dir, const char name[11], uint16_t* cluster, uint32_t* size) {
	uint32_t length;
	uint8_t* buffer = dirLoad(f, dir, &length);
	if (!buffer) {
		return false;
	}
	int const at = dirFind(buffer, length, name);
	if (at >= 0 && !(buffer[at + 11] & 0x10)) {
		*cluster = read16(buffer + at + 26);
		*size = read32(buffer + at + 28);
		free(buffer);
		return true;
	}
	free(buffer);
	return false;
}

static uint8_t* readFile(struct Fat* f, uint16_t dir, const char name[11], uint32_t* size) {
	uint16_t c;
	if (!findFile(f, dir, name, &c, size)) {
		return NULL;
	}
	uint8_t* data = malloc(*size ? *size : 1);
	if (!data) {
		return NULL;
	}
	uint8_t* block = malloc(f->clusterBytes);
	uint32_t at = 0;
	for (; block && validCluster(f, c) && at < *size; c = fatNext(f, c)) {
		uint32_t const n = *size - at < f->clusterBytes ? *size - at : f->clusterBytes;
		nandRead(&f->nand, clusterOffset(f, c), block, f->clusterBytes);
		memcpy(data + at, block, n);
		at += n;
	}
	free(block);
	if (at < *size) {
		free(data);
		return NULL;
	}
	return data;
}

// Writes a file, replacing one of the same name. With data NULL the file is zero-filled.
static bool putFile(struct Fat* f, uint16_t dir, const char name[11], const uint8_t* data, uint32_t size) {
	uint32_t length;
	uint8_t* buffer = dirLoad(f, dir, &length);
	if (!buffer) {
		return false;
	}
	int const at = dirFind(buffer, length, name);
	if (at >= 0) {
		freeChain(f, read16(buffer + at + 26));
	}
	uint32_t const count = (size + f->clusterBytes - 1) / f->clusterBytes;
	uint16_t const first = count ? allocChain(f, count) : 0;
	if (count && !first) {
		free(buffer);
		return false;
	}
	writeChain(f, first, data, size);
	uint8_t entry[32];
	makeEntry(f, entry, name, 0x20, first, size);
	bool ok = true;
	if (at >= 0) {
		memcpy(buffer + at, entry, 32);
		dirStore(f, dir, buffer, length);
	} else {
		ok = dirAdd(f, dir, entry);
	}
	free(buffer);
	return ok;
}

static void name83(char out[11], const char* base, const char* extension) {
	memset(out, ' ', 11);
	for (int i = 0; i < 8 && base[i]; ++i) {
		out[i] = base[i];
	}
	for (int i = 0; i < 3 && extension[i]; ++i) {
		out[8 + i] = extension[i];
	}
}

// A new save file comes formatted, as the DSi software formats one (FAT12, the layout the
// titles' own formatter writes): 512-byte sectors and clusters, two FATs, 32 root entries, and a
// CHS geometry around the cube root of the sector count that sets the volume size. The drive
// number is the device's letter (G for private.sav, H for public.sav) counted from A.
static void formatSave(uint8_t* image, uint32_t size, uint8_t drive) {
	memset(image, 0, size);
	uint32_t const sectors = size / 0x200;
	if (sectors < 8) {
		return;
	}
	uint32_t c = 1;
	while ((c + 1) * (c + 1) * (c + 1) <= sectors) {
		++c;
	}
	uint32_t perTrack = c, heads = c;
	if (c * c * (c + 1) <= sectors) {
		perTrack = c + 1;
	}
	if (c * (c + 1) * (c + 1) <= sectors) {
		heads = c + 1;
	}
	uint32_t const total = c * heads * perTrack;
	uint32_t perCluster = 1;
	uint32_t fatSectors = 1;
	for (;;) {
		uint32_t const clusters = (total - 1 - 2 * fatSectors - 2) / perCluster;
		if (clusters > 4084 && perCluster < 128) {
			perCluster *= 2;
			continue;
		}
		uint32_t const need = ((clusters + 2) * 3 / 2 + 0x1FF) / 0x200;
		if (need <= fatSectors) {
			break;
		}
		fatSectors = need;
	}
	static const uint8_t start[3] = { 0xE9, 0x00, 0x00 };
	memcpy(image, start, 3);
	memcpy(image + 3, "E       ", 8);
	write16(image + 0x0B, 0x200);
	image[0x0D] = (uint8_t) perCluster;
	write16(image + 0x0E, 1);
	image[0x10] = 2;
	write16(image + 0x11, 32);
	write16(image + 0x13, (uint16_t) total);
	image[0x15] = 0xF8;
	write16(image + 0x16, (uint16_t) fatSectors);
	write16(image + 0x18, (uint16_t) perTrack);
	write16(image + 0x1A, (uint16_t) heads);
	image[0x24] = drive;
	image[0x26] = 0x29;
	write32(image + 0x27, 0x12345678);
	memcpy(image + 0x2B, "V          ", 11);
	image[0x1FE] = 0x55;
	image[0x1FF] = 0xAA;
	for (uint32_t f = 0; f < 2; ++f) {
		uint8_t* fat = image + 0x200 * (1 + f * fatSectors);
		fat[0] = 0xF8;
		fat[1] = 0xFF;
		fat[2] = 0xFF;
	}
}

// The title's folder from its ID at header 230h, made when missing if create is set.
static uint16_t titleDir(struct Fat* f, const uint8_t* h, bool create) {
	uint16_t (*const step)(struct Fat*, uint16_t, const char[11]) = create ? ensureDir : findDir;
	char name[11], hex[9];
	name83(name, "TITLE", "");
	uint16_t const titles = step(f, 0, name);
	snprintf(hex, sizeof(hex), "%08X", read32(h + 0x234));
	name83(name, hex, "");
	uint16_t const high = titles ? step(f, titles, name) : 0;
	snprintf(hex, sizeof(hex), "%08X", read32(h + 0x230));
	name83(name, hex, "");
	return high ? step(f, high, name) : 0;
}

// The title on the eMMC: TITLE\000300tt\4ggggggg\CONTENT\<app> and DATA\PUBLIC.SAV, PRIVATE.SAV
// ("DSi SD/MMC DSiware Files on Internal eMMC Storage"). An installed title keeps its saves; the
// .app becomes the one being run.
static bool installTitle(struct Fat* f, struct Cart* cart, char appName[13]) {
	const uint8_t* h = cart->rom;
	char name[11];
	uint16_t const title = titleDir(f, h, true);
	name83(name, "CONTENT", "");
	uint16_t const content = title ? ensureDir(f, title, name) : 0;
	name83(name, "DATA", "");
	uint16_t const data = title ? ensureDir(f, title, name) : 0;
	if (!content || !data) {
		return false;
	}
	// Keep the name of an installed .app.
	char app[11];
	name83(app, "00000000", "APP");
	uint32_t length;
	uint8_t* listing = dirLoad(f, content, &length);
	if (listing) {
		for (uint32_t at = 0; at + 32 <= length && listing[at]; at += 32) {
			if (listing[at] != 0xE5 && listing[at + 11] != 0x0F && !(listing[at + 11] & 0x10) && !memcmp(listing + at + 8, "APP", 3)) {
				memcpy(app, listing + at, 11);
				break;
			}
		}
		free(listing);
	}
	if (!putFile(f, content, app, cart->rom, cart->size)) {
		return false;
	}
	for (int i = 0; i < 8; ++i) {
		appName[i] = (char) (app[i] >= 'A' && app[i] <= 'Z' ? app[i] + 32 : app[i]);
	}
	memcpy(appName + 8, ".app", 5);
	static const char* const saves[2] = { "PUBLIC", "PRIVATE" };
	for (int i = 0; i < 2; ++i) {
		uint32_t const size = read32(h + 0x238 + (uint32_t) i * 4);
		if (!size) {
			continue;
		}
		name83(name, saves[i], "SAV");
		// A save file given for the title replaces the one on the eMMC, once.
		if (cart->dsiSave[i]) {
			bool const ok = putFile(f, data, name, cart->dsiSave[i], size);
			free(cart->dsiSave[i]);
			cart->dsiSave[i] = NULL;
			if (!ok) {
				return false;
			}
			continue;
		}
		uint16_t c;
		uint32_t have;
		if (findFile(f, data, name, &c, &have) && have == size) {
			continue;
		}
		uint8_t* image = malloc(size);
		if (!image) {
			return false;
		}
		formatSave(image, size, i == 0 ? 7 : 6);
		bool const ok = putFile(f, data, name, image, size);
		free(image);
		if (!ok) {
			return false;
		}
	}
	return true;
}

// The newer intact copy of a pair of system files by their update counter at 081h.
static uint8_t* systemFile(struct Fat* f, const char* dirName, const char* base0, const char* base1, uint32_t* size) {
	char name[11];
	name83(name, dirName, "");
	uint32_t length;
	uint8_t* root = dirLoad(f, 0, &length);
	if (!root) {
		return NULL;
	}
	int const at = dirFind(root, length, name);
	uint16_t const dir = at >= 0 ? read16(root + at + 26) : 0;
	free(root);
	if (at < 0) {
		return NULL;
	}
	name83(name, base0, "DAT");
	uint32_t size0 = 0, size1 = 0;
	uint8_t* a = readFile(f, dir, name, &size0);
	uint8_t* b = NULL;
	if (base1) {
		name83(name, base1, "DAT");
		b = readFile(f, dir, name, &size1);
	}
	if (a && b && size1 > 0x81 && size0 > 0x81 && (uint8_t) (b[0x81] - a[0x81]) < 0x40 && b[0x81] != a[0x81]) {
		free(a);
		*size = size1;
		return b;
	}
	if (!a) {
		*size = size1;
		return b;
	}
	free(b);
	*size = size0;
	return a;
}

static void put8(struct NDS* nds, uint32_t address, uint8_t value) {
	nds->main[address & nds->mainMask] = value;
}

static void putBytes(struct NDS* nds, uint32_t address, const uint8_t* data, uint32_t length) {
	for (uint32_t i = 0; i < length; ++i) {
		put8(nds, address + i, data[i]);
	}
}

static void put32(struct NDS* nds, uint32_t address, uint32_t value) {
	for (int i = 0; i < 4; ++i) {
		put8(nds, address + (uint32_t) i, (uint8_t) (value >> (8 * i)));
	}
}

static uint8_t bcd(int v) {
	return (uint8_t) ((v / 10) << 4 | (v % 10));
}

// The user settings (DS Firmware User Settings), the newer of the two copies.
static const uint8_t* userSettings(struct NDS* nds) {
	const uint8_t* a = firmwareUserSettings(nds->dsi->firmware, SIZE_DSI_FIRMWARE);
	const uint8_t* b = a + 0x100;
	uint16_t const ca = (uint16_t) (a[0x70] | a[0x71] << 8);
	uint16_t const cb = (uint16_t) (b[0x70] | b[0x71] << 8);
	return ((uint16_t) (cb - ca) & 0x7F) == 1 ? b : a;
}

// The language a DSi title starts with (ndsSetLanguage), or NDS_LANGUAGE_AUTO for the console's own.
// With NDS_LANGUAGE_AUTO the console keeps its own unless the title is made only for other regions
// ("DSi Cartridge Header" 1B0h) and none of them offers that language: then the title gets the first
// region's language. What a region offers is its consoles' mask of languages (HWINFO_S 088h).
static int titleLanguage(const struct NDS* nds, const uint8_t* h, int region, int language) {
	if (nds->language != NDS_LANGUAGE_AUTO) {
		return nds->language;
	}
	// Japan, the USA, Europe, Australia, China, Korea. Europe's (3Eh) and China's (42h) are GBATEK's,
	// the USA's a US console's; Japan's and Australia's are taken as their one language, and Korea's
	// isn't known.
	static const uint8_t offered[6] = { 0x01, 0x26, 0x3E, 0x02, 0x42, 0x00 };
	static const int8_t own[6] = {
		NDS_LANGUAGE_JAPANESE, NDS_LANGUAGE_ENGLISH, NDS_LANGUAGE_ENGLISH, NDS_LANGUAGE_ENGLISH, NDS_LANGUAGE_CHINESE, NDS_LANGUAGE_AUTO,
	};
	uint32_t const regions = read32(h + 0x1B0);
	if (region < 0 || region > 5 || language < 0 || language > 7 || (regions >> region & 1)) {
		return NDS_LANGUAGE_AUTO;
	}
	for (int r = 0; r < 6; ++r) {
		if ((regions >> r & 1) && (offered[r] >> language & 1)) {
			return NDS_LANGUAGE_AUTO;
		}
	}
	for (int r = 0; r < 6; ++r) {
		if (regions >> r & 1) {
			return own[r];
		}
	}
	return NDS_LANGUAGE_AUTO;
}

static void modcrypt(struct NDS* nds, const uint8_t* h) {
	if (!(h[0x1C] & 2)) {
		return;
	}
	uint8_t key[16];
	if ((h[0x1C] & 4) || (h[0x1BF] & 0x80)) {
		memcpy(key, h, 16);
	} else {
		uint8_t x[16], y[16];
		memcpy(x, "Nintendo", 8);
		memcpy(x + 8, h + 0x0C, 4);
		for (int i = 0; i < 4; ++i) {
			x[12 + i] = h[0x0F - i];
		}
		memcpy(y, h + 0x350, 16);
		dsiAesScramble(key, x, y);
	}
	struct AesKey k;
	dsiAesSetKey(&k, key);
	// The binaries as loaded from the card; a modcrypt region covers card bytes, and is undone on the
	// parts of it the binaries brought into memory ("DSi Cartridge Header": region 1 is usually the
	// first 16K of the ARM9i, so it can end inside a binary).
	struct Area {
		uint32_t rom, size, ram;
		bool arm9;
	} const areas[4] = {
		{ read32(h + 0x20), read32(h + 0x2C), read32(h + 0x28), true },
		{ read32(h + 0x30), read32(h + 0x3C), read32(h + 0x38), false },
		{ read32(h + 0x1C0), read32(h + 0x1CC), read32(h + 0x1C8), true },
		{ read32(h + 0x1D0), read32(h + 0x1DC), read32(h + 0x1D8), false },
	};
	for (int r = 0; r < 2; ++r) {
		uint32_t const start = read32(h + 0x220 + (uint32_t) r * 8);
		uint32_t const size = read32(h + 0x224 + (uint32_t) r * 8);
		if (!size || size > 0x01000000u || start + size < start) {
			continue;
		}
		uint8_t* buffer = calloc(1, size);
		if (!buffer) {
			return;
		}
		for (int i = 0; i < 4; ++i) {
			const struct Area* a = &areas[i];
			uint32_t const lo = a->rom > start ? a->rom : start;
			uint32_t const hi = a->rom + a->size < start + size ? a->rom + a->size : start + size;
			for (uint32_t at = lo; at < hi; ++at) {
				uint32_t const address = a->ram + (at - a->rom);
				buffer[at - start] = (uint8_t) (a->arm9 ? ndsRead9(nds, address, 1) : ndsRead7(nds, address, 1));
			}
		}
		uint8_t ctr[16];
		memcpy(ctr, h + (r == 0 ? 0x300 : 0x314), 16);
		dsiAesCtr(&k, ctr, buffer, size);
		for (int i = 0; i < 4; ++i) {
			const struct Area* a = &areas[i];
			uint32_t const lo = a->rom > start ? a->rom : start;
			uint32_t const hi = a->rom + a->size < start + size ? a->rom + a->size : start + size;
			for (uint32_t at = lo; at < hi; ++at) {
				uint32_t const address = a->ram + (at - a->rom);
				if (a->arm9) {
					ndsWrite9(nds, address, buffer[at - start], 1);
				} else {
					ndsWrite7(nds, address, buffer[at - start], 1);
				}
			}
		}
		free(buffer);
	}
}

static void loadArea(struct NDS* nds, const struct Cart* cart, uint32_t rom, uint32_t size, uint32_t ram, bool arm9) {
	for (uint32_t i = 0; i < size; ++i) {
		uint32_t const at = rom + i;
		uint8_t const b = at < cart->size ? cart->rom[at] : 0;
		if (arm9) {
			ndsWrite9(nds, ram + i, b, 1);
		} else {
			ndsWrite7(nds, ram + i, b, 1);
		}
	}
}

static void deviceEntry(uint8_t* e, char letter, uint8_t flags, uint8_t access, const char* name, const char* path) {
	memset(e, 0, 0x54);
	e[0] = (uint8_t) letter;
	e[1] = flags;
	e[2] = access;
	memcpy(e + 4, name, strlen(name) < 16 ? strlen(name) : 16);
	memcpy(e + 0x14, path, strlen(path) < 0x40 ? strlen(path) : 0x40);
}

// Titles go online only with the wifi switched on and the network services agreement accepted in the
// console's settings (2000400h, "DSi System Settings Data Files": bits 3 and 24, and the agreement's
// version at +10h). Turning online play on does both, in the running console's copy alone.
void dsiAllowNetwork(struct NDS* nds) {
	uint32_t const at = 0x02000400;
	uint32_t const flags = ndsRead9(nds, at, 4);
	// (Not when a title has put something else there.)
	if (ndsRead9(nds, 0x02FFFDFC, 4) == at && !(flags & ~0x0100001Fu)) {
		put32(nds, at, flags | 0x01000008);
		if (!ndsRead9(nds, at + 0x10, 1)) {
			put8(nds, at + 0x10, 1);
		}
	}
}

void dsiDirectBoot(struct NDS* nds) {
	struct Dsi* dsi = nds->dsi;
	struct Cart* cart = nds->cart;
	const uint8_t* h = cart->rom;
	int64_t const now = nds->rtcBase;

	// The launcher's system control setup: SCFG_EXT9 for DSi titles, SCFG_EXT7 with the header's
	// bits 0,1,2,10,18,31, the BIOSes' upper halves and the console ID locked away, the WRAM banks
	// as the header asks.
	uint32_t const fromHeader = 0x80040407;
	dsi->scfgExt9 = 0x8307F100;
	dsi->scfgExt7 = (0x13FFFB06 & ~fromHeader) | (read32(h + 0x1B8) & fromHeader);
	dsi->scfgRom = 0x0501;
	dsi->scfgClock9 = 0x0085;
	dsi->scfgClock7 = 0x0187;
	memcpy(dsi->mbkBank, h + 0x180, 20);
	for (int i = 0; i < 3; ++i) {
		dsi->mbk9Local[i] = read32(h + 0x194 + (uint32_t) i * 4);
		dsi->mbk7Local[i] = read32(h + 0x1A0 + (uint32_t) i * 4);
	}
	dsi->mbkProtect = read32(h + 0x1AC) & 0x00FFFF0F;
	dsiRemapWram(dsi);
	nds->wramControl = h[0x1AF] & 3;
	nds->mainMask = dsiMainMask(nds);
	nds->biosProtect = 0x20;
	dsi->soundExt = 0x8008;
	dsi->tscDsiMode = h[0x1BF] & 1;

	// A DSiware title goes on the eMMC; a game card stays in the slot.
	bool const card = !cartDsiWare(cart);
	char appName[13] = "00000000.app";
	struct Fat fat;
	bool const haveFat = fatOpen(&fat, dsi, now);
	if (haveFat && !card && !installTitle(&fat, cart, appName)) {
		fprintf(stderr, "arqNDS: the title couldn't be installed on the eMMC\n");
	}

	// The four binaries, the secure area decrypted, modcrypt undone.
	loadArea(nds, cart, read32(h + 0x20), read32(h + 0x2C), read32(h + 0x28), true);
	if (read32(h + 0x20) == 0x4000) {
		uint8_t area[0x800];
		uint32_t const ram9 = read32(h + 0x28);
		for (int i = 0; i < 0x800; ++i) {
			area[i] = (uint8_t) ndsRead9(nds, ram9 + (uint32_t) i, 1);
		}
		if (!cartDecryptSecureArea(nds->bios7, read32(h + 0xC), area)) {
			fprintf(stderr, "arqNDS: the secure area didn't decrypt\n");
		}
		for (int i = 0; i < 0x800; ++i) {
			ndsWrite9(nds, ram9 + (uint32_t) i, area[i], 1);
		}
	}
	loadArea(nds, cart, read32(h + 0x30), read32(h + 0x3C), read32(h + 0x38), false);
	loadArea(nds, cart, read32(h + 0x1C0), read32(h + 0x1CC), read32(h + 0x1C8), true);
	loadArea(nds, cart, read32(h + 0x1D0), read32(h + 0x1DC), read32(h + 0x1D8), false);
	modcrypt(nds, h);

	// Headers: the DSi header at 2FFE000h, the short one at 2FFFE00h. A game card is left powered
	// on in slot 1 (SCFG_MC: inserted, power state 2) with its chip ID and the boot indicator 1 as
	// for a DS card; a DSiware title has the slot empty and the indicator 3.
	putBytes(nds, 0x02FFE000, h, 0x1000);
	putBytes(nds, 0x02FFFE00, h, 0x160);
	static const uint8_t gbaHeader[12] = { 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0x00, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF };
	putBytes(nds, 0x02FFFC30, gbaHeader, 12);
	if (card) {
		cartBootInfo(nds, 0x02FFF000);
		dsi->scfgCard = 0x0018;
	} else {
		put8(nds, 0x02FFFC40, 3);
	}

	// eMMC information at 2FFD7BCh: CID, CSD, OCR, SCR, RCA 1, MMC, the card in "tran" state, the
	// controller settings, device 1.
	static const uint8_t csd[16] = { 0x40, 0x40, 0x96, 0xE9, 0x7F, 0xDB, 0xF6, 0xDF, 0x01, 0x59, 0x0F, 0x2A, 0x01, 0x26, 0x90, 0x00 };
	static const uint8_t ocrScr[12] = { 0x80, 0x80, 0xFF, 0x80, 0x00, 0x04, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00 };
	putBytes(nds, 0x02FFD7BC, dsi->cid, 16);
	putBytes(nds, 0x02FFD7CC, csd, 16);
	putBytes(nds, 0x02FFD7DC, ocrScr, 12);
	put32(nds, 0x02FFD7E8, 0x00010001);
	put32(nds, 0x02FFD7F4, 0x00000900);
	put32(nds, 0x02FFD7F8, 0x40E00100);
	put32(nds, 0x02FFD7FC, 0x00010000);
	dsi->sd.state = 4;
	dsi->sd.rca = 1;
	dsi->sd.portSelect = 0x0201;
	dsi->sd.clockControl = 0x0100;
	dsi->sd.cardOption = 0x40E0;
	dsi->sd.blockLength = 0x200;

	// The title list: this title, with its save flags.
	uint32_t const pub = read32(h + 0x238), prv = read32(h + 0x23C);
	put8(nds, 0x02FFD800, 1);
	put8(nds, 0x02FFD810, pub ? 1 : 0);
	put8(nds, 0x02FFD820, prv ? 1 : 0);
	put8(nds, 0x02FFD830, 1);
	put8(nds, 0x02FFD840, 1);
	putBytes(nds, 0x02FFD850, h + 0x230, 8);

	// System settings and hardware info from the eMMC, with the console's language and region.
	int language = NDS_LANGUAGE_AUTO, region = -1;
	if (haveFat) {
		uint32_t size;
		uint8_t* cfg = systemFile(&fat, "SHARED1", "TWLCFG0", "TWLCFG1", &size);
		if (cfg && size >= 0x1B0) {
			putBytes(nds, 0x02000400, cfg + 0x88, 0x128);
			for (uint32_t i = 0x20; i < 0x30; ++i) {
				put8(nds, 0x02000400 + i, 0);
			}
			language = cfg[0x8E];
		}
		free(cfg);
		uint8_t* hw = systemFile(&fat, "SYS", "HWINFO_S", NULL, &size);
		if (hw && size >= 0xA0) {
			putBytes(nds, 0x02FFFD68, hw + 0x88, 0x18);
			region = hw[0x90];
		}
		free(hw);
		hw = systemFile(&fat, "SYS", "HWINFO_N", NULL, &size);
		if (hw && size >= 0x9C) {
			putBytes(nds, 0x02000600, hw + 0x88, 0x14);
		}
		free(hw);
		fatClose(&fat);
	}

	// User settings, Wifi address and channels from the SPI FLASH. A language for the title goes into
	// the user settings, the system settings and the console's languages.
	uint8_t* const user = firmwareUserSettings(dsi->firmware, SIZE_DSI_FIRMWARE);
	memcpy(user, dsi->userSettings, sizeof(dsi->userSettings));
	language = titleLanguage(nds, h, region, language);
	if (language != NDS_LANGUAGE_AUTO) {
		firmwareSetLanguage(user, language);
		put8(nds, 0x02000406, (uint8_t) language);
		put8(nds, 0x02FFFD68, (uint8_t) (ndsRead9(nds, 0x02FFFD68, 1) | 1u << language));
	}
	// The owner's details given (ndsSetOwner) go there too, and into the system settings' copy
	// ("DSi System Settings Data Files", TWLCFG 0CCh-0E5h): the color at +44h, the birthday at
	// +46h, the nickname (UCS-2, 10 characters and its end) at +48h.
	firmwareSetOwner(user, &nds->owner);
	if (haveFat) {
		const struct NdsOwner* o = &nds->owner;
		if (o->color >= 0 && o->color <= 15) {
			put8(nds, 0x02000444, (uint8_t) o->color);
		}
		if (o->month && o->day && user[0x03] == o->month && user[0x04] == o->day) {
			put8(nds, 0x02000446, (uint8_t) o->month);
			put8(nds, 0x02000447, (uint8_t) o->day);
		}
		uint16_t name[10];
		int const length = ownerName(o->name, name);
		for (int c = 0; length && c < 11; ++c) {
			put8(nds, 0x02000448 + c * 2, (uint8_t) (c < length ? name[c] : 0));
			put8(nds, 0x02000449 + c * 2, (uint8_t) (c < length ? name[c] >> 8 : 0));
		}
	}
	putBytes(nds, 0x02FFFC80, userSettings(nds), 0x70);
	// The wifi chip's kind (firmware [1FDh]: 1 AR6002, 2 AR6013) and, as the launcher's firmware upload
	// leaves them, where its variables and memory are, after a CRC16 of these.
	bool const newer = dsi->firmware[0x1FD] != 1;
	put8(nds, 0x020005E0, dsi->firmware[0x1FD]);
	put8(nds, 0x020005E2, newer ? 0xCA : 0x7E);
	put8(nds, 0x020005E3, newer ? 0x5B : 0xB5);
	put32(nds, 0x020005E4, newer ? 0x00520000 : 0x00500400);
	put32(nds, 0x020005E8, newer ? 0x00520000 : 0x00500000);
	put32(nds, 0x020005EC, newer ? 0x00020000 : 0x0002E000);
	putBytes(nds, 0x02FFFCF4, dsi->firmware + 0x36, 6);
	put8(nds, 0x02FFFCFA, 0x41);
	put8(nds, 0x02FFFCFB, 0x10);

	// The RTC at boot, SCFG copies, the cold boot flag, the pointer to the settings.
	time_t t = (time_t) now;
	struct tm tm;
	gmtime_r(&t, &tm);
	put8(nds, 0x02FFFDE8, bcd(tm.tm_year % 100));
	put8(nds, 0x02FFFDE9, bcd(tm.tm_mon + 1));
	put8(nds, 0x02FFFDEA, bcd(tm.tm_mday));
	put8(nds, 0x02FFFDEB, (uint8_t) ((tm.tm_wday + 6) % 7));
	put8(nds, 0x02FFFDEC, bcd(tm.tm_hour));
	put8(nds, 0x02FFFDED, bcd(tm.tm_min));
	put8(nds, 0x02FFFDEE, bcd(tm.tm_sec));
	put32(nds, 0x02FFFDF0, dsi->scfgExt7);
	put8(nds, 0x02FFFDFA, 0x80);
	put8(nds, 0x02FFFDFB, 0x01);
	put32(nds, 0x02FFFDFC, 0x02000400);
	if (onlineOn(nds)) {
		dsiAllowNetwork(nds);
	}
	ndsWrite7(nds, 0x0380FFC4, dsi->scfgExt7, 4);
	ndsWrite7(nds, 0x0380FFC8, 0xF0C4, 2);
	put8(nds, 0x02FFFDF4, 0xC4);
	put8(nds, 0x02FFFDF5, 0xF0);

	// The device list ("DSi SD/MMC Device List") for the ARM7, at the header's address.
	uint8_t list[0x400];
	memset(list, 0, sizeof(list));
	char path[0x40], tid[20];
	snprintf(tid, sizeof(tid), "%08x/%08x", read32(h + 0x234), read32(h + 0x230));
	int n = 0;
	bool const nand = read32(h + 0x1B4) & 0x10;
	if (nand) {
		deviceEntry(list + 0x54 * n++, 'A', 0x81, 0x00, "nand", "/");
		deviceEntry(list + 0x54 * n++, 'B', 0xA1, 0x00, "nand2", "/");
		snprintf(path, sizeof(path), "nand:/title/%s/content", tid);
		deviceEntry(list + 0x54 * n++, 'C', 0x11, 0x04, "content", path);
		deviceEntry(list + 0x54 * n++, 'D', 0x11, 0x04, "shared1", "nand:/shared1");
		deviceEntry(list + 0x54 * n++, 'E', 0x11, 0x06, "shared2", "nand:/shared2");
		deviceEntry(list + 0x54 * n++, 'F', 0x31, 0x06, "photo", "nand2:/photo");
		if (prv) {
			snprintf(path, sizeof(path), "nand:/title/%s/data/private.sav", tid);
			deviceEntry(list + 0x54 * n++, 'G', 0x09, 0x06, "dataPrv", path);
		}
		if (pub) {
			snprintf(path, sizeof(path), "nand:/title/%s/data/public.sav", tid);
			deviceEntry(list + 0x54 * n++, 'H', 0x09, 0x06, "dataPub", path);
		}
	}
	snprintf((char*) list + 0x3C0, 0x40, "nand:/title/%s/content/%s", tid, appName);
	uint32_t const listAt = read32(h + 0x1D4);
	for (uint32_t i = 0; i < 0x400; i += 4) {
		ndsWrite7(nds, listAt + i, read32(list + i), 4);
	}

	// AES: the eMMC key in slot 3 for titles with NAND access; the launcher clears the others.
	if (nand) {
		uint8_t x[16], y[16];
		nandKeyX(dsi, x);
		nandKeyY(y);
		aesSetKeyBytes(nds, 3, 1, x);
		aesSetKeyBytes(nds, 3, 2, y);
	}

	nds->io9.exmem = 0x6000;
	nds->io7.exmem = 0x6000;
}

uint8_t* dsiTitleSave(struct NDS* nds, int which, uint32_t* size) {
	struct Fat f;
	if (!fatOpen(&f, nds->dsi, nds->rtcBase)) {
		return NULL;
	}
	char name[11];
	uint16_t const title = titleDir(&f, nds->cart->rom, false);
	name83(name, "DATA", "");
	uint16_t const data = title ? findDir(&f, title, name) : 0;
	name83(name, which ? "PRIVATE" : "PUBLIC", "SAV");
	uint8_t* save = data ? readFile(&f, data, name, size) : NULL;
	free(f.table);
	return save;
}
