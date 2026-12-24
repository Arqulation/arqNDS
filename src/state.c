/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 * Licensed under the GNU General Public License, version 2 or (at your option) any later version: see LICENSE. */
#include "nds.h"

#include "cart.h"
#include "dsi.h"
#include "dsidsp.h"
#include "gpu3d.h"
#include "spu.h"

#include <stdlib.h>
#include <string.h>

// A save state is a header, then the machine's structs as they are in memory (so only a build that
// lays them out the same way can load it: the header's layout check), then its memories:
//   struct NDS; main RAM (4MB, or 16MB in DSi mode); VRAM; the 3D engine; the sound unit; the card,
//   its backup chip and a NAND card's read/write region; in DSi mode, the DSi's registers and
//   memories, then each eMMC sector written since the title started (its number, its 512 bytes); the
//   GBA cartridge's backup; then the sections the header's extras name (states made before a section
//   was added load without it).
// What points somewhere, the loaded BIOSes and files, and the frontend's choices (Fast mode) stay as
// the running machine has them. States are taken between frames, with the drawing threads done.
//
// A state holds the machine alone: what points somewhere in this process, what is kept to save work
// (caches, and the counts that say when they're out of date) and the frontend's bookkeeping go in as
// zeros (clearNds, gpu3dStateSave). So two runs to the same frame make the same bytes, and so does a
// state saved after loading one, as netplay and run-ahead need. A load keeps the running machine's
// caches where what they came from hasn't changed: compiled code, decoded textures.

enum { STATE_VERSION = 1, SECTOR = 512 };

struct StateHeader {
	char magic[8];
	uint32_t version;
	uint32_t layout;
	uint64_t size;
	// The game: its code, header CRC (15Eh) and size; 0 without one.
	uint32_t gameCode;
	uint32_t headerCrc;
	uint32_t romSize;
	// The parts whose size varies.
	uint32_t saveSize;
	uint32_t nandCardSize;
	uint32_t gpu3dSize;
	uint32_t sectors;
	uint8_t dsiMode;
	// Saved in Fast mode, which doesn't keep the CPUs' prefetched instructions.
	uint8_t fast;
	// With a GBA cartridge in the slot: its backup and FLASH state follow.
	uint8_t gbaCart;
	// Sections at the end: bit 0, the sound's history for interpolation (spuHistorySave); bit 1, with
	// a GBA cartridge, its solar sensor (slot2SensorSave); bit 2, in DSi mode once a title has used
	// it, the DSP (dsiDspStateSave); bit 6, once a title has turned it on, the DSP's microphone input;
	// bit 7, once a title has used it, the DSi's own wifi chip.
	uint8_t extras;
};

enum { EXTRA_SOUND_HISTORY = 1, EXTRA_SOLAR = 2, EXTRA_DSP = 4, EXTRA_EEPROM = 8, EXTRA_MEMORY = 16, EXTRA_DSI_MIC = 32, EXTRA_DSP_MIC = 64, EXTRA_DSI_WIFI = 128 };

static uint32_t layout(void) {
	// FNV-1a over the sizes and places of what is copied as it is.
	size_t const sizes[] = {
		sizeof(struct NDS), sizeof(struct ArmCpu), sizeof(struct Cp15), sizeof(struct CpuIo), sizeof(struct Engine2D),
		offsetof(struct NDS, cart), offsetof(struct NDS, dsi), offsetof(struct NDS, codePages),
		sizeof(struct Cart), offsetof(struct Cart, nand), sizeof(struct Dsi), offsetof(struct Dsi, scfgRom),
		offsetof(struct Dsi, sd), offsetof(struct Dsi, tsc), spuStateSize(), SIZE_VRAM, SIZE_DSI_MAIN,
		sizeof(struct GbaCart), offsetof(struct GbaCart, save),
	};
	uint32_t h = 2166136261u;
	for (size_t i = 0; i < sizeof(sizes) / sizeof(sizes[0]); ++i) {
		for (int b = 0; b < 8; ++b) {
			h = (h ^ (uint8_t) ((uint64_t) sizes[i] >> (8 * b))) * 16777619u;
		}
	}
	return h;
}

static uint32_t read32(const uint8_t* p) {
	return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t) p[3] << 24;
}

static void game(const struct NDS* nds, struct StateHeader* h) {
	const struct Cart* cart = nds->cart;
	if (cart) {
		h->gameCode = read32(cart->rom + 0x0C);
		h->headerCrc = (uint32_t) (cart->rom[0x15E] | cart->rom[0x15F] << 8);
		h->romSize = cart->size;
	}
}

static size_t mainBytes(const struct NDS* nds) {
	return nds->dsiMode ? SIZE_DSI_MAIN : SIZE_MAIN;
}

static size_t dsiBytes(void) {
	return sizeof(struct Dsi) - offsetof(struct Dsi, scfgRom);
}

static void clearBytes(uint8_t* at, size_t offset, size_t size) {
	memset(at + offset, 0, size);
}

#define CLEAR(at, type, field) clearBytes(at, offsetof(type, field), sizeof(((type*) 0)->field))

// struct NDS as a state has it (see above): the fields ndsLoadState takes from the running machine.
static void clearNds(uint8_t* at) {
	CLEAR(at, struct NDS, cp15.cachable);
	CLEAR(at, struct NDS, main);
	CLEAR(at, struct NDS, vram);
	CLEAR(at, struct NDS, vramPageBgA);
	CLEAR(at, struct NDS, vramPageBgB);
	CLEAR(at, struct NDS, vramPageObjA);
	CLEAR(at, struct NDS, vramPageObjB);
	CLEAR(at, struct NDS, vramPageTexture);
	CLEAR(at, struct NDS, vramPageTexPalette);
	CLEAR(at, struct NDS, video2dGen);
	CLEAR(at, struct NDS, vramMaps);
	CLEAR(at, struct NDS, video3dFrames);
	CLEAR(at, struct NDS, vramGen);
	CLEAR(at, struct NDS, screenTop);
	CLEAR(at, struct NDS, screenBottom);
	CLEAR(at, struct NDS, cart);
	CLEAR(at, struct NDS, gpu3d);
	CLEAR(at, struct NDS, spu);
	CLEAR(at, struct NDS, audio);
	CLEAR(at, struct NDS, audioCapacity);
	CLEAR(at, struct NDS, audioCount);
	CLEAR(at, struct NDS, dsi);
	CLEAR(at, struct NDS, decoded9);
	CLEAR(at, struct NDS, decoded7);
	CLEAR(at, struct NDS, jit);
	CLEAR(at, struct NDS, jitUntil);
	CLEAR(at, struct NDS, jitExit);
	CLEAR(at, struct NDS, codePages);
	CLEAR(at, struct NDS, cheats);
	CLEAR(at, struct NDS, gba);
	CLEAR(at, struct NDS, sd);
}

// Fast mode: the blocks compiled from code a load changes go, word by word, as writes there would
// take them; the rest stay compiled. `before` and `after` are the memory of code pages from `page` on.
static void dropChanged(struct NDS* nds, int page, const uint8_t* before, const uint8_t* after, size_t size) {
	for (size_t at = 0; at < size; at += 0x1000, ++page) {
		if (!jitPageHasBlocks(nds, page) || !memcmp(before + at, after + at, 0x1000)) {
			continue;
		}
		for (uint32_t offset = 0; offset < 0x1000; offset += 4) {
			if (memcmp(before + at + offset, after + at + offset, 4)) {
				jitInvalidate(nds, page, offset);
			}
		}
	}
}

static uint32_t saveBytes(const struct Cart* cart) {
	return cart && cart->save ? cart->saveSize : 0;
}

static uint32_t nandCardBytes(const struct Cart* cart) {
	return cart && cart->isNand && cart->nand ? cart->nandSize : 0;
}

// The size of everything after the header, for the header's counts.
static uint64_t bodySize(const struct StateHeader* h, bool cart) {
	uint64_t size = sizeof(struct NDS) + (h->dsiMode ? SIZE_DSI_MAIN : SIZE_MAIN) + SIZE_VRAM + h->gpu3dSize + spuStateSize();
	if (cart) {
		size += sizeof(struct Cart) + (uint64_t) h->saveSize + h->nandCardSize;
	}
	if (h->dsiMode) {
		size += dsiBytes() + (uint64_t) h->sectors * (4 + SECTOR);
	}
	if (h->gbaCart) {
		size += slot2StateBytes();
	}
	if (h->extras & EXTRA_SOUND_HISTORY) {
		size += spuHistorySize();
	}
	if (h->extras & EXTRA_SOLAR) {
		size += slot2SensorBytes();
	}
	if (h->extras & EXTRA_DSP) {
		size += sizeof(struct DsiDsp);
	}
	if (h->extras & EXTRA_EEPROM) {
		size += slot2EepromBytes();
	}
	if (h->extras & EXTRA_MEMORY) {
		size += SLOT2_MEMORY_SIZE;
	}
	if (h->extras & EXTRA_DSI_MIC) {
		size += dsiMicStateSize();
	}
	if (h->extras & EXTRA_DSP_MIC) {
		size += dsiDspMicStateRoom();
	}
	if (h->extras & EXTRA_DSI_WIFI) {
		size += dsiWifiStateRoom();
	}
	return size;
}

static void header(struct NDS* nds, struct StateHeader* h) {
	memset(h, 0, sizeof(*h));
	memcpy(h->magic, "arqNDS", 7);
	h->version = STATE_VERSION;
	h->layout = layout();
	game(nds, h);
	h->saveSize = saveBytes(nds->cart);
	h->nandCardSize = nandCardBytes(nds->cart);
	h->gpu3dSize = (uint32_t) gpu3dStateSize(nds);
	h->sectors = nds->dsiMode ? nds->dsi->nandOldCount : 0;
	h->dsiMode = nds->dsiMode;
	h->fast = nds->jit != NULL;
	h->gbaCart = nds->gba != NULL;
	h->extras = EXTRA_SOUND_HISTORY | (nds->gba ? EXTRA_SOLAR : 0) | (nds->dsiMode && dsiDspStateSize(nds) ? EXTRA_DSP : 0)
	    | (slot2HasEeprom(nds) ? EXTRA_EEPROM : 0) | (nds->slot2 == NDS_SLOT2_MEMORY && nds->gba ? EXTRA_MEMORY : 0)
	    | (nds->dsiMode ? EXTRA_DSI_MIC : 0) | (nds->dsiMode && dsiDspMicStateSize(nds) ? EXTRA_DSP_MIC : 0)
	    | (nds->dsiMode && dsiWifiStateSize(nds) ? EXTRA_DSI_WIFI : 0);
	h->size = sizeof(*h) + bodySize(h, nds->cart != NULL);
}

size_t ndsStateSize(struct NDS* nds) {
	video2dSync(nds);
	struct StateHeader h;
	header(nds, &h);
	return (size_t) h.size;
}

size_t ndsStateRoom(struct NDS* nds) {
	video2dSync(nds);
	struct StateHeader h;
	header(nds, &h);
	h.gpu3dSize = (uint32_t) gpu3dStateRoom();
	// A backup chip not yet known, or FLASH without a save file, can still grow (cart.c): to 512K.
	const struct Cart* cart = nds->cart;
	if (cart && !cart->isNand && !cart->saveFixed && h.saveSize < (512u << 10)) {
		h.saveSize = 512u << 10;
	}
	// A DSi title's eMMC sectors: room for 2048 more to be written.
	if (h.dsiMode) {
		h.sectors += 2048;
		// And the DSP and the wifi chip, which a title can start using at any time.
		h.extras |= EXTRA_DSP | EXTRA_DSP_MIC | EXTRA_DSI_WIFI;
	}
	return sizeof(h) + (size_t) bodySize(&h, cart != NULL);
}

bool ndsSaveState(struct NDS* nds, uint8_t* out, size_t capacity) {
	video2dSync(nds);
	gpu3dStateBegin(nds);
	struct StateHeader h;
	header(nds, &h);
	if (capacity < h.size) {
		return false;
	}
	uint8_t* at = out;
	memcpy(at, &h, sizeof(h));
	at += sizeof(h);
	memcpy(at, nds, sizeof(*nds));
	clearNds(at);
	at += sizeof(*nds);
	memcpy(at, nds->main, mainBytes(nds));
	at += mainBytes(nds);
	memcpy(at, nds->vram, SIZE_VRAM);
	at += SIZE_VRAM;
	// The 3D engine last, as the frame it draws may still be drawing.
	uint8_t* const gpu3dAt = at;
	at += h.gpu3dSize;
	spuStateSave(nds, at);
	at += spuStateSize();
	if (nds->cart) {
		const struct Cart* cart = nds->cart;
		memcpy(at, cart, sizeof(*cart));
		CLEAR(at, struct Cart, rom);
		CLEAR(at, struct Cart, save);
		CLEAR(at, struct Cart, nand);
		CLEAR(at, struct Cart, dsiSave);
		at += sizeof(*cart);
		if (h.saveSize) {
			memcpy(at, cart->save, h.saveSize);
			at += h.saveSize;
		}
		if (h.nandCardSize) {
			memcpy(at, cart->nand, h.nandCardSize);
			at += h.nandCardSize;
		}
	}
	if (nds->dsiMode) {
		const struct Dsi* dsi = nds->dsi;
		memcpy(at, (const uint8_t*) dsi + offsetof(struct Dsi, scfgRom), dsiBytes());
		at += dsiBytes();
		for (uint32_t i = 0; i < h.sectors; ++i) {
			uint32_t const sector = dsi->nandOldSector[i];
			memcpy(at, &sector, 4);
			memcpy(at + 4, dsi->nand + (size_t) sector * SECTOR, SECTOR);
			at += 4 + SECTOR;
		}
	}
	if (nds->gba) {
		memcpy(at, nds->gba->save, slot2StateBytes());
		at += slot2StateBytes();
	}
	spuHistorySave(nds, at);
	at += spuHistorySize();
	if (nds->gba) {
		slot2SensorSave(nds, at);
		at += slot2SensorBytes();
	}
	if (h.extras & EXTRA_DSP) {
		dsiDspStateSave(nds, at);
		at += sizeof(struct DsiDsp);
	}
	if (h.extras & EXTRA_EEPROM) {
		slot2EepromSave(nds, at);
		at += slot2EepromBytes();
	}
	if (h.extras & EXTRA_MEMORY) {
		slot2MemorySave(nds, at);
		at += SLOT2_MEMORY_SIZE;
	}
	if (h.extras & EXTRA_DSI_MIC) {
		dsiMicStateSave(nds, at);
		at += dsiMicStateSize();
	}
	if (h.extras & EXTRA_DSP_MIC) {
		dsiDspMicStateSave(nds, at);
		at += dsiDspMicStateRoom();
	}
	if (h.extras & EXTRA_DSI_WIFI) {
		dsiWifiStateSave(nds, at);
		at += dsiWifiStateRoom();
	}
	gpu3dStateSave(nds, gpu3dAt);
	return true;
}

// The eMMC as the state has it: every sector written since the title started goes back to what it
// held then, then the state's written sectors go in (kept as written since, from their old contents).
static void loadSectors(struct Dsi* dsi, const uint8_t* at, uint32_t count) {
	for (uint32_t i = 0; i < dsi->nandOldCount; ++i) {
		memcpy(dsi->nand + (size_t) dsi->nandOldSector[i] * SECTOR, dsi->nandOld + (size_t) i * SECTOR, SECTOR);
	}
	for (uint32_t i = 0; i < count; ++i, at += 4 + SECTOR) {
		uint32_t sector;
		memcpy(&sector, at, 4);
		dsiNandWriting(dsi, sector * SECTOR, SECTOR);
		memcpy(dsi->nand + (size_t) sector * SECTOR, at + 4, SECTOR);
	}
}

bool ndsLoadState(struct NDS* nds, const uint8_t* state, size_t size) {
	struct StateHeader h;
	if (size < sizeof(h)) {
		return false;
	}
	memcpy(&h, state, sizeof(h));
	struct StateHeader now;
	memset(&now, 0, sizeof(now));
	game(nds, &now);
	struct Cart* cart = nds->cart;
	if (memcmp(h.magic, "arqNDS", 7) || h.version != STATE_VERSION || h.layout != layout() || h.size > size
	    || h.size != sizeof(h) + bodySize(&h, cart != NULL) || h.gameCode != now.gameCode || h.headerCrc != now.headerCrc
	    || h.romSize != now.romSize || h.dsiMode != nds->dsiMode || h.nandCardSize != nandCardBytes(cart)
	    || (!cart && h.saveSize) || h.saveSize > 0x10000000u || h.gbaCart != (nds->gba != NULL) || (h.extras & ~(EXTRA_SOUND_HISTORY | EXTRA_SOLAR | EXTRA_DSP | EXTRA_EEPROM | EXTRA_MEMORY | EXTRA_DSI_MIC | EXTRA_DSP_MIC | EXTRA_DSI_WIFI))
	    || ((h.extras & EXTRA_SOLAR) && !h.gbaCart) || ((h.extras & EXTRA_DSP) && !h.dsiMode) || ((h.extras & EXTRA_EEPROM) && !h.gbaCart)
	    || !(h.extras & EXTRA_MEMORY) != !(nds->slot2 == NDS_SLOT2_MEMORY && nds->gba) || ((h.extras & EXTRA_DSI_MIC) && !h.dsiMode)
	    || ((h.extras & EXTRA_DSP_MIC) && !(h.extras & EXTRA_DSP)) || ((h.extras & EXTRA_DSI_WIFI) && !h.dsiMode)) {
		return false;
	}
	const uint8_t* const body = state + sizeof(h);
	const uint8_t* const gpu3dAt = body + sizeof(struct NDS) + mainBytes(nds) + SIZE_VRAM;
	const uint8_t* const spuAt = gpu3dAt + h.gpu3dSize;
	const uint8_t* const cartAt = spuAt + spuStateSize();
	const uint8_t* const dsiAt = cartAt + (cart ? sizeof(struct Cart) + h.saveSize + h.nandCardSize : 0);
	const uint8_t* const gbaAt = dsiAt + (h.dsiMode ? dsiBytes() + (size_t) h.sectors * (4 + SECTOR) : 0);
	const uint8_t* const historyAt = gbaAt + (h.gbaCart ? slot2StateBytes() : 0);
	const uint8_t* const solarAt = historyAt + ((h.extras & EXTRA_SOUND_HISTORY) ? spuHistorySize() : 0);
	const uint8_t* const dspAt = solarAt + ((h.extras & EXTRA_SOLAR) ? slot2SensorBytes() : 0);
	const uint8_t* const eepromAt = dspAt + ((h.extras & EXTRA_DSP) ? sizeof(struct DsiDsp) : 0);
	const uint8_t* const memoryAt = eepromAt + ((h.extras & EXTRA_EEPROM) ? slot2EepromBytes() : 0);
	const uint8_t* const micAt = memoryAt + ((h.extras & EXTRA_MEMORY) ? SLOT2_MEMORY_SIZE : 0);
	const uint8_t* const dspMicAt = micAt + ((h.extras & EXTRA_DSI_MIC) ? dsiMicStateSize() : 0);
	const uint8_t* const dsiWifiAt = dspMicAt + ((h.extras & EXTRA_DSP_MIC) ? dsiDspMicStateRoom() : 0);
	if (h.dsiMode) {
		uint32_t const sectors = nds->dsi->nandSize / SECTOR;
		for (uint32_t i = 0; i < h.sectors; ++i) {
			uint32_t sector;
			memcpy(&sector, dsiAt + dsiBytes() + (size_t) i * (4 + SECTOR), 4);
			if (sector >= sectors) {
				return false;
			}
		}
	}
	// The backup chip can have been found to be another size since the state was made.
	uint8_t* save = cart ? cart->save : NULL;
	if (cart && h.saveSize != saveBytes(cart)) {
		save = h.saveSize ? malloc(h.saveSize) : NULL;
		if (h.saveSize && !save) {
			return false;
		}
	}
	struct NDS* live = malloc(sizeof(*live));
	if (!live) {
		if (cart && save != cart->save) {
			free(save);
		}
		return false;
	}
	// The 3D engine checks its part before it takes it; nothing has changed before this.
	if (!gpu3dStateLoad(nds, gpu3dAt, h.gpu3dSize)) {
		free(live);
		if (cart && save != cart->save) {
			free(save);
		}
		return false;
	}
	video2dSync(nds);
	memcpy(live, nds, sizeof(*live));
	memcpy(nds, body, sizeof(*nds));
	nds->main = live->main;
	nds->vram = live->vram;
	nds->screenTop = live->screenTop;
	nds->screenBottom = live->screenBottom;
	nds->cp15.cachable = live->cp15.cachable;
	nds->cart = live->cart;
	nds->gpu3d = live->gpu3d;
	nds->spu = live->spu;
	nds->audio = live->audio;
	nds->audioCapacity = live->audioCapacity;
	nds->audioCount = 0;
	nds->dsi = live->dsi;
	nds->decoded9 = live->decoded9;
	nds->decoded7 = live->decoded7;
	nds->jit = live->jit;
	nds->fast = live->fast;
	nds->fastSlice = live->fastSlice;
	nds->language = live->language;
	nds->owner = live->owner;
	nds->slot2 = live->slot2;
	nds->gba = live->gba;
	nds->sd = live->sd;
	nds->cheats = live->cheats;
	memcpy(nds->userSettings, live->userSettings, sizeof(nds->userSettings));
	nds->jitUntil = 0;
	nds->jitExit = false;
	memcpy(nds->bios9, live->bios9, sizeof(nds->bios9));
	memcpy(nds->bios7, live->bios7, sizeof(nds->bios7));
	// The caches' counts and the compiled code go on from the running machine's.
	memcpy(nds->codePages, live->codePages, sizeof(nds->codePages));
	memcpy(nds->video2dGen, live->video2dGen, sizeof(nds->video2dGen));
	nds->vramMaps = live->vramMaps;
	// (The 3D frame in the state is another than the one drawn last.)
	nds->video3dFrames = live->video3dFrames + 1;
	memcpy(nds->vramGen, live->vramGen, sizeof(nds->vramGen));
	if (nds->jit) {
		dropChanged(nds, CODE_SHARED, live->sharedWram, nds->sharedWram, SIZE_SHARED_WRAM);
		dropChanged(nds, CODE_WRAM7, live->arm7Wram, nds->arm7Wram, SIZE_ARM7_WRAM);
		dropChanged(nds, CODE_ITCM, live->itcm, nds->itcm, SIZE_ITCM);
	}
	free(live);
	const uint8_t* at = body + sizeof(*nds);
	if (nds->jit) {
		dropChanged(nds, CODE_MAIN, nds->main, at, mainBytes(nds));
	}
	memcpy(nds->main, at, mainBytes(nds));
	at += mainBytes(nds);
	// VRAM banks C and D, where the ARM7 can run code from (CODE_VRAM7).
	if (nds->jit) {
		dropChanged(nds, CODE_VRAM7, nds->vram + 0x40000, at + 0x40000, 0x40000);
	}
	// Decoded textures and 2D lines are kept by the generation of their 16K of VRAM, which goes up
	// where the state changes it.
	for (size_t page = 0; page < SIZE_VRAM >> 14; ++page) {
		if (memcmp(nds->vram + (page << 14), at + (page << 14), 1u << 14)) {
			memcpy(nds->vram + (page << 14), at + (page << 14), 1u << 14);
			nds->vramGen[page]++;
		}
	}
	spuStateLoad(nds, spuAt);
	spuHistoryLoad(nds, (h.extras & EXTRA_SOUND_HISTORY) ? historyAt : NULL);
	if (nds->gba) {
		slot2SensorLoad(nds, (h.extras & EXTRA_SOLAR) ? solarAt : NULL);
		slot2EepromLoad(nds, (h.extras & EXTRA_EEPROM) ? eepromAt : NULL);
		if (h.extras & EXTRA_MEMORY) {
			slot2MemoryLoad(nds, memoryAt);
		}
	}
	if (nds->dsiMode) {
		dsiDspStateLoad(nds, (h.extras & EXTRA_DSP) ? dspAt : NULL);
		dsiMicStateLoad(nds, (h.extras & EXTRA_DSI_MIC) ? micAt : NULL);
		dsiDspMicStateLoad(nds, (h.extras & EXTRA_DSP_MIC) ? dspMicAt : NULL);
		dsiWifiStateLoad(nds, (h.extras & EXTRA_DSI_WIFI) ? dsiWifiAt : NULL);
	} else {
		ndsUnschedule(nds, EV_DSIWIFI);
	}
	if (cart) {
		uint8_t* rom = cart->rom;
		uint8_t* nand = cart->nand;
		uint8_t* dsiSave[2] = { cart->dsiSave[0], cart->dsiSave[1] };
		if (save != cart->save) {
			free(cart->save);
		}
		memcpy(cart, cartAt, sizeof(*cart));
		cart->rom = rom;
		cart->nand = nand;
		cart->dsiSave[0] = dsiSave[0];
		cart->dsiSave[1] = dsiSave[1];
		cart->save = save;
		cart->saveSize = h.saveSize;
		if (h.saveSize) {
			memcpy(save, cartAt + sizeof(*cart), h.saveSize);
		}
		if (h.nandCardSize) {
			memcpy(nand, cartAt + sizeof(*cart) + h.saveSize, h.nandCardSize);
		}
	}
	if (h.dsiMode) {
		memcpy((uint8_t*) nds->dsi + offsetof(struct Dsi, scfgRom), dsiAt, dsiBytes());
		loadSectors(nds->dsi, dsiAt + dsiBytes(), h.sectors);
	}
	if (nds->gba) {
		memcpy(nds->gba->save, gbaAt, slot2StateBytes());
	}
	// The CPUs' flags and banked registers put right, should the state be a crafted one (a state saved
	// here is left as it was); then what is worked out from the registers, worked out again, and what
	// was kept from running code before, dropped.
	arm9Loaded(nds);
	arm7Loaded(nds);
	vramRemap(nds);
	cp15Refresh(nds);
	video2dForget(nds);
	if (nds->jit) {
		// All compiled code goes if the state maps memory otherwise.
		jitMemoryChanged(nds);
		nds->jitExit = false;
	} else if (h.fast) {
		arm9Refetch(nds);
		arm7Refetch(nds);
	}
	return true;
}

bool ndsSwitchFast(struct NDS* nds, bool fast) {
	if (nds->fast == fast) {
		return true;
	}
	size_t const size = ndsStateSize(nds);
	uint8_t* state = malloc(size);
	if (!state || !ndsSaveState(nds, state, size)) {
		free(state);
		return false;
	}
	ndsSetFast(nds, fast);
	if (fast && !nds->jit) {
		jitCreate(nds);
	} else if (!fast && nds->jit) {
		jitDestroy(nds);
	}
	bool ok = ndsLoadState(nds, state, size);
	if (!ok) {
		// It came from this machine a moment ago, so this doesn't happen; if it does, back as it was.
		ndsSetFast(nds, !fast);
		if (nds->fast && !nds->jit) {
			jitCreate(nds);
		} else if (!nds->fast && nds->jit) {
			jitDestroy(nds);
		}
		ndsLoadState(nds, state, size);
	}
	free(state);
	return ok;
}
