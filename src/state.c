/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 * Licensed under the GNU General Public License, version 2 or (at your option) any later version: see LICENSE. */
#include "nds.h"

#include "cart.h"
#include "dsi.h"
#include "gpu3d.h"
#include "spu.h"

#include <stdlib.h>
#include <string.h>

// A save state is a header, then the machine's structs as they are in memory (so only a build that
// lays them out the same way can load it: the header's layout check), then its memories:
//   struct NDS; main RAM (4MB, or 16MB in DSi mode); VRAM; the 3D engine; the sound unit; the card,
//   its backup chip and a NAND card's read/write region; in DSi mode, the DSi's registers and
//   memories, then each eMMC sector written since the title started (its number, its 512 bytes).
// What points somewhere, the loaded BIOSes and files, and the frontend's choices (Fast mode) stay as
// the running machine has them. States are taken between frames, with the drawing threads done.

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
	uint8_t pad[2];
};

static uint32_t layout(void) {
	// FNV-1a over the sizes and places of what is copied as it is.
	size_t const sizes[] = {
		sizeof(struct NDS), sizeof(struct ArmCpu), sizeof(struct Cp15), sizeof(struct CpuIo), sizeof(struct Engine2D),
		offsetof(struct NDS, cart), offsetof(struct NDS, dsi), offsetof(struct NDS, codePages),
		sizeof(struct Cart), offsetof(struct Cart, nand), sizeof(struct Dsi), offsetof(struct Dsi, scfgRom),
		offsetof(struct Dsi, sd), offsetof(struct Dsi, tsc), spuStateSize(), SIZE_VRAM, SIZE_DSI_MAIN,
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
	h->size = sizeof(*h) + bodySize(h, nds->cart != NULL);
}

size_t ndsStateSize(struct NDS* nds) {
	video2dSync(nds);
	struct StateHeader h;
	header(nds, &h);
	return (size_t) h.size;
}

bool ndsSaveState(struct NDS* nds, uint8_t* out, size_t capacity) {
	video2dSync(nds);
	struct StateHeader h;
	header(nds, &h);
	if (capacity < h.size) {
		return false;
	}
	uint8_t* at = out;
	memcpy(at, &h, sizeof(h));
	at += sizeof(h);
	memcpy(at, nds, sizeof(*nds));
	at += sizeof(*nds);
	memcpy(at, nds->main, mainBytes(nds));
	at += mainBytes(nds);
	memcpy(at, nds->vram, SIZE_VRAM);
	at += SIZE_VRAM;
	gpu3dStateSave(nds, at);
	at += h.gpu3dSize;
	spuStateSave(nds, at);
	at += spuStateSize();
	if (nds->cart) {
		const struct Cart* cart = nds->cart;
		memcpy(at, cart, sizeof(*cart));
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
	    || (!cart && h.saveSize) || h.saveSize > 0x10000000u) {
		return false;
	}
	const uint8_t* const body = state + sizeof(h);
	const uint8_t* const gpu3dAt = body + sizeof(struct NDS) + mainBytes(nds) + SIZE_VRAM;
	const uint8_t* const spuAt = gpu3dAt + h.gpu3dSize;
	const uint8_t* const cartAt = spuAt + spuStateSize();
	const uint8_t* const dsiAt = cartAt + (cart ? sizeof(struct Cart) + h.saveSize + h.nandCardSize : 0);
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
	nds->rumblePak = live->rumblePak;
	memcpy(nds->userSettings, live->userSettings, sizeof(nds->userSettings));
	nds->jitUntil = 0;
	nds->jitExit = false;
	memcpy(nds->bios9, live->bios9, sizeof(nds->bios9));
	memcpy(nds->bios7, live->bios7, sizeof(nds->bios7));
	free(live);
	const uint8_t* at = body + sizeof(*nds);
	memcpy(nds->main, at, mainBytes(nds));
	at += mainBytes(nds);
	memcpy(nds->vram, at, SIZE_VRAM);
	spuStateLoad(nds, spuAt);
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
	// The CPUs' flags and banked registers put right, should the state be a crafted one (a state saved
	// here is left as it was); then what is worked out from the registers, worked out again, and what
	// was kept from running code before, dropped.
	arm9Loaded(nds);
	arm7Loaded(nds);
	vramRemap(nds);
	cp15Refresh(nds);
	video2dForget(nds);
	if (nds->jit) {
		jitFlush(nds);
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
