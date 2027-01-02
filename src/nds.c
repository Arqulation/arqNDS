/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 * Licensed under the GNU General Public License, version 2 or (at your option) any later version: see LICENSE. */
// sched_getaffinity and CPU_COUNT.
#if defined(__linux__) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE
#endif
#include "nds.h"
#include "script.h"

#include "arm.h"

#include "cart.h"
#include "dsi.h"
#include "dsidsp.h"
#include "gpu3d.h"
#include "spu.h"

#include <pthread.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

// The machine: both CPUs run in turn for short slices of time, and the events between them (video
// lines, timers, DMA, the card, sound) happen at the slice edges.

// How far one CPU may run ahead of the other: 32 bus cycles.
enum { SLICE = 64 };

// Slots start with an address no instruction has, so the first use of each decodes.
static struct Inst* ndsDecodeSlots(void) {
	struct Inst* slots = calloc(DECODE_SLOTS, sizeof(struct Inst));
	for (int i = 0; slots && i < DECODE_SLOTS; ++i) {
		slots[i].address = 1;
	}
	return slots;
}

bool ndsTracing;
uint8_t ndsStepHooks;

void ndsStepHooksRun(struct NDS* nds, const struct ArmCpu* cpu, int which) {
	if (ndsStepHooks & NDS_STEP_TRACE) {
		ndsTrace(nds, cpu, which);
	}
	if (ndsStepHooks & NDS_STEP_DEBUG) {
		debugStep(nds, cpu, which);
	}
}
struct NdsDebug ndsDebug;

struct NDS* ndsCreate(void) {
	ndsTracing = getenv("NDS_TRACE9") || getenv("NDS_TRACE7");
	if (ndsTracing) {
		ndsStepHooks |= NDS_STEP_TRACE;
	}
	ndsDebug.cartLog = getenv("NDS_CARTLOG");
	ndsDebug.saveLog = getenv("NDS_SAVELOG");
	ndsDebug.dsiLog = getenv("NDS_DSILOG");
	ndsDebug.ipcLog = getenv("NDS_IPCLOG");
	ndsDebug.spiLog = getenv("NDS_SPILOG");
	ndsDebug.wifiLog = getenv("NDS_WIFILOG");
	ndsDebug.noObj = getenv("NDS_NO_OBJ");
	struct NDS* nds = calloc(1, sizeof(*nds));
	if (!nds) {
		return NULL;
	}
	nds->main = calloc(1, SIZE_DSI_MAIN);
	nds->vram = calloc(1, SIZE_VRAM);
	nds->screenTop = calloc(2 * NDS_WIDTH * NDS_HEIGHT, sizeof(uint32_t));
	nds->screenBottom = calloc(2 * NDS_WIDTH * NDS_HEIGHT, sizeof(uint32_t));
	nds->cp15.cachable = calloc(1, CP15_CACHABLE_SIZE);
	nds->gpu3d = gpu3dCreate();
	nds->spu = spuCreate();
	nds->decoded9 = ndsDecodeSlots();
	nds->decoded7 = ndsDecodeSlots();
	nds->audioCapacity = 4096;
	nds->language = NDS_LANGUAGE_AUTO;
	nds->owner.color = -1;
	nds->audio = calloc((size_t) nds->audioCapacity * 2, sizeof(int16_t));
	if (!nds->decoded9 || !nds->decoded7 || !nds->main || !nds->vram || !nds->screenTop || !nds->screenBottom || !nds->cp15.cachable || !nds->gpu3d || !nds->spu || !nds->audio) {
		ndsDestroy(nds);
		return NULL;
	}
	return nds;
}

void ndsDestroy(struct NDS* nds) {
	if (!nds) {
		return;
	}
	video2dSync(nds);
	video2dStop();
	jitDestroy(nds);
	cartUnload(nds);
	slot2Eject(nds);
	ndsEjectSd(nds);
	gpu3dDestroy(nds->gpu3d);
	spuDestroy(nds->spu);
	dsiDspDestroy(nds);
	dsiMicDestroy(nds);
	dsiWifiDestroy(nds);
	if (nds->dsi) {
		free(nds->dsi->nand);
		free(nds->dsi->nandOldSlot);
		free(nds->dsi->nandOldSector);
		free(nds->dsi->nandOld);
		free(nds->dsi->cameraImage[0]);
		free(nds->dsi->cameraImage[1]);
		free(nds->dsi);
	}
	ndsCheatsClear(nds);
	free(nds->decoded9);
	free(nds->decoded7);
	free(nds->main);
	free(nds->vram);
	free(nds->screenTop);
	free(nds->screenBottom);
	free(nds->cp15.cachable);
	free(nds->audio);
	free(nds);
}

bool ndsLoadSystem(struct NDS* nds, const uint8_t* bios9, size_t bios9Size, const uint8_t* bios7, size_t bios7Size, const uint8_t* firmware, size_t firmwareSize) {
	if ((bios9 && bios9Size != SIZE_BIOS9) || (bios7 && bios7Size != SIZE_BIOS7) || (firmware && firmwareSize < SIZE_FIRMWARE)) {
		return false;
	}
	memcpy(nds->bios9, bios9 ? bios9 : ndsOpenBios9, SIZE_BIOS9);
	memcpy(nds->bios7, bios7 ? bios7 : ndsOpenBios7, SIZE_BIOS7);
	if (firmware) {
		memcpy(nds->firmware, firmware, SIZE_FIRMWARE);
	} else {
		firmwareMake(nds->firmware);
	}
	memcpy(nds->userSettings, firmwareUserSettings(nds->firmware, SIZE_FIRMWARE), sizeof(nds->userSettings));
	return true;
}

bool ndsLoadGame(struct NDS* nds, const uint8_t* rom, size_t size) {
	if (!memcmp(nds->bios7, ndsOpenBios7, SIZE_BIOS7) && ndsNeedsBios7(rom, size)) {
		return false;
	}
	return size <= 0x80000000u && cartLoad(nds, rom, (uint32_t) size);
}

bool ndsLoadGameMapped(struct NDS* nds, uint8_t* rom, size_t size) {
	if (!memcmp(nds->bios7, ndsOpenBios7, SIZE_BIOS7) && ndsNeedsBios7(rom, size)) {
		cartUnmap(rom, size);
		return false;
	}
	return cartLoadMapped(nds, rom, (uint32_t) size);
}

// A DS card's secure area (its first 2K at 4000h, where the ARM9 binary starts there) as dumped from
// the card, KEY1-encrypted: not yet "encryObj", nor E7FFDEFFh twice as a decrypted dump has it, nor
// homebrew's, which never was encrypted (cartPlainSecureArea).
bool ndsNeedsBios7(const uint8_t* rom, size_t size) {
	if (size < 0x4800 || rom[0x12] == 3) {
		return false;
	}
	uint32_t const rom9 = rom[0x20] | rom[0x21] << 8 | rom[0x22] << 16 | (uint32_t) rom[0x23] << 24;
	static const uint8_t decrypted[8] = { 0xFF, 0xDE, 0xFF, 0xE7, 0xFF, 0xDE, 0xFF, 0xE7 };
	return rom9 == 0x4000 && memcmp(rom + 0x4000, "encryObj", 8) && memcmp(rom + 0x4000, decrypted, 8)
	       && !cartPlainSecureArea(rom);
}

static bool dsiTitle(const struct NDS* nds) {
	return nds->cart && cartDsiWare(nds->cart);
}

bool ndsSetSave(struct NDS* nds, int which, const uint8_t* data, size_t size) {
	struct Cart* cart = nds->cart;
	if (!cart || size > 0x10000000u || (which != NDS_SAVE_GAME && which != NDS_SAVE_PRIVATE)) {
		return false;
	}
	if (dsiTitle(nds)) {
		const uint8_t* h = cart->rom + 0x238 + which * 4;
		if (!size || size != (uint32_t) (h[0] | h[1] << 8 | h[2] << 16 | (uint32_t) h[3] << 24)) {
			return false;
		}
		uint8_t* copy = malloc(size);
		if (!copy) {
			return false;
		}
		memcpy(copy, data, size);
		free(cart->dsiSave[which]);
		cart->dsiSave[which] = copy;
		return true;
	}
	return which == NDS_SAVE_GAME && cartSetSave(cart, data, (uint32_t) size);
}

uint8_t* ndsGetSave(struct NDS* nds, int which, size_t* size) {
	if (which == NDS_SAVE_GBA) {
		const struct GbaCart* gba = nds->gba;
		uint8_t* copy = gba && gba->saveSize ? malloc(gba->saveSize) : NULL;
		if (copy) {
			memcpy(copy, gba->save, gba->saveSize);
		}
		*size = copy ? gba->saveSize : 0;
		return copy;
	}
	if (!nds->cart || (which != NDS_SAVE_GAME && which != NDS_SAVE_PRIVATE)) {
		return NULL;
	}
	uint32_t n = 0;
	if (dsiTitle(nds)) {
		uint8_t* data = nds->dsiMode ? dsiTitleSave(nds, which, &n) : NULL;
		*size = n;
		return data;
	}
	const uint8_t* save = which == NDS_SAVE_GAME ? cartGetSave(nds->cart, &n) : NULL;
	uint8_t* copy = save ? malloc(n) : NULL;
	if (copy) {
		memcpy(copy, save, n);
	}
	*size = n;
	return copy;
}

uint32_t ndsSaveWrites(const struct NDS* nds) {
	return (nds->cart ? nds->cart->saveWrites : 0) + (nds->dsi ? nds->dsi->nandWrites : 0) + slot2SaveWrites(nds);
}

static void nextEvent(struct NDS* nds) {
	int64_t next = INT64_MAX;
	for (int i = 0; i < EV_COUNT; ++i) {
		if (nds->events[i] < next) {
			next = nds->events[i];
		}
	}
	nds->nextEvent = next;
}

void ndsSchedule(struct NDS* nds, enum Event event, int64_t when) {
	int64_t const old = nds->events[event];
	nds->events[event] = when;
	if (when < nds->nextEvent) {
		nds->nextEvent = when;
	} else if (old == nds->nextEvent && when > old) {
		// The earliest event moved later: another may now be first.
		nextEvent(nds);
	}
}

void ndsUnschedule(struct NDS* nds, enum Event event) {
	nds->events[event] = INT64_MAX;
	nextEvent(nds);
}

bool ndsIrqLine9(const struct NDS* nds) {
	return (nds->io9.ime & 1) && (nds->io9.ie & nds->io9.irqFlags);
}

bool ndsIrqPending7(const struct NDS* nds) {
	return (nds->io7.ie & nds->io7.irqFlags) || (nds->ie2 & nds->irqFlags2);
}

static bool irqPending7(const struct NDS* nds) {
	return (nds->io7.ie & nds->io7.irqFlags) || (nds->ie2 & nds->irqFlags2);
}

bool ndsIrqLine7(const struct NDS* nds) {
	return (nds->io7.ime & 1) && irqPending7(nds);
}

// The ARM9's CP15 wait ends on an enabled interrupt only with IME on ("DS Power Control"); the
// ARM7's HALTCNT doesn't look at IME.
static void wake(struct NDS* nds) {
	if (nds->arm9.halted && ndsIrqLine9(nds)) {
		nds->arm9.halted = false;
	}
	if (nds->arm7.halted && irqPending7(nds)) {
		nds->arm7.halted = false;
	}
}

void ndsRequestIrq9(struct NDS* nds, uint32_t flags) {
	nds->io9.irqFlags |= flags;
	wake(nds);
}

void ndsRequestIrq7(struct NDS* nds, uint32_t flags) {
	nds->io7.irqFlags |= flags;
	wake(nds);
}

void ndsRequestIrq7Ext(struct NDS* nds, uint32_t flags2) {
	nds->irqFlags2 |= flags2;
	wake(nds);
}

// The firmware's user settings, with the language and owner asked for, and for a direct boot at
// 27FFC80h the newer of the two copies by update counter ("DS Firmware User Settings").
static void userSettings(struct NDS* nds, bool toMemory) {
	uint8_t* const a = firmwareUserSettings(nds->firmware, SIZE_FIRMWARE);
	memcpy(a, nds->userSettings, sizeof(nds->userSettings));
	if (nds->language != NDS_LANGUAGE_AUTO) {
		firmwareSetLanguage(a, nds->language);
	}
	firmwareSetOwner(a, &nds->owner);
	if (!toMemory) {
		return;
	}
	const uint8_t* b = a + 0x100;
	uint16_t ca = a[0x70] | a[0x71] << 8;
	uint16_t cb = b[0x70] | b[0x71] << 8;
	const uint8_t* newest = ((uint16_t) (cb - ca) & 0x7F) == 1 ? b : a;
	if (((uint16_t) (ca - cb) & 0x7F) == 1) {
		newest = a;
	}
	for (int i = 0; i < 0x70; ++i) {
		ndsWrite9(nds, 0x027FFC80 + i, newest[i], 1);
	}
}

static void reset(struct NDS* nds, bool powerOn);

void ndsReset(struct NDS* nds) {
	reset(nds, false);
}

bool ndsPowerOn(struct NDS* nds) {
	bool const can = memcmp(nds->bios7, ndsOpenBios7, SIZE_BIOS7) && memcmp(nds->bios9, ndsOpenBios9, SIZE_BIOS9) && !dsiTitle(nds)
	                 && (!nds->cart || cartMenuCanStart(nds));
	reset(nds, can);
	return can;
}

static void reset(struct NDS* nds, bool powerOn) {
	// The drawing and geometry threads read the console, so they finish before it is cleared.
	video2dSync(nds);
	gpu3dSync(nds);
	gpu3dSyncGeometry(nds);
	struct Cart* cart = nds->cart;
	nds->cart = NULL;
	uint8_t* main = nds->main;
	uint8_t* vram = nds->vram;
	uint32_t* top = nds->screenTop;
	uint32_t* bottom = nds->screenBottom;
	uint8_t* cachable = nds->cp15.cachable;
	struct Gpu3D* gpu3d = nds->gpu3d;
	struct Spu* spu = nds->spu;
	int16_t* audio = nds->audio;
	int audioCapacity = nds->audioCapacity;
	int64_t rtcBase = nds->rtcBase;
	struct Dsi* dsi = nds->dsi;
	struct Inst* decoded9 = nds->decoded9;
	struct Inst* decoded7 = nds->decoded7;
	struct Jit* jit = nds->jit;
	bool fast = nds->fast;
	int fastSlice = nds->fastSlice;
	int language = nds->language;
	struct NdsOwner owner = nds->owner;
	uint8_t slot2 = nds->slot2;
	struct GbaCart* gba = nds->gba;
	struct SdCard* sd = nds->sd;
	struct Cheats* cheats = nds->cheats;
	uint8_t settings[sizeof(nds->userSettings)];
	memcpy(settings, nds->userSettings, sizeof(settings));
	uint8_t bios9[SIZE_BIOS9];
	uint8_t bios7[SIZE_BIOS7];
	memcpy(bios9, nds->bios9, sizeof(bios9));
	memcpy(bios7, nds->bios7, sizeof(bios7));
	uint8_t* firmware = malloc(SIZE_FIRMWARE);
	if (firmware) {
		memcpy(firmware, nds->firmware, SIZE_FIRMWARE);
	}
	memset(nds, 0, sizeof(*nds));
	nds->cart = cart;
	nds->main = main;
	nds->vram = vram;
	nds->screenTop = top;
	nds->screenBottom = bottom;
	nds->cp15.cachable = cachable;
	nds->gpu3d = gpu3d;
	nds->spu = spu;
	nds->audio = audio;
	nds->audioCapacity = audioCapacity;
	nds->rtcBase = rtcBase;
	nds->dsi = dsi;
	nds->decoded9 = decoded9;
	nds->decoded7 = decoded7;
	nds->jit = jit;
	nds->fast = fast;
	nds->fastSlice = fastSlice;
	nds->language = language;
	nds->owner = owner;
	nds->slot2 = slot2;
	nds->gba = gba;
	nds->sd = sd;
	slot2Reset(nds);
	nds->cheats = cheats;
	memcpy(nds->userSettings, settings, sizeof(settings));
	if (nds->fast && !nds->jit) {
		jitCreate(nds);
	} else if (!nds->fast && nds->jit) {
		jitDestroy(nds);
	}
	if (nds->jit) {
		jitFlush(nds);
	}
	memcpy(nds->bios9, bios9, sizeof(bios9));
	memcpy(nds->bios7, bios7, sizeof(bios7));
	if (firmware) {
		memcpy(nds->firmware, firmware, SIZE_FIRMWARE);
		free(firmware);
	}
	memset(nds->main, 0, SIZE_DSI_MAIN);
	nds->mainMask = SIZE_MAIN - 1;
	// DSi titles (unit code 03h), and DSi-enhanced games (02h), run in DSi mode when the DSi files
	// are there: a frontend gives them to a DSi-enhanced game only when it is to run as on a DSi.
	nds->dsiMode = !powerOn && nds->dsi && nds->cart && (nds->cart->rom[0x12] == 3 || nds->cart->rom[0x12] == 2);
	if (nds->dsi) {
		dsiReset(nds);
		dsiDspDestroy(nds);
		dsiMicDestroy(nds);
		dsiWifiDestroy(nds);
	}
	memset(nds->vram, 0, SIZE_VRAM);
	for (int i = 0; i < EV_COUNT; ++i) {
		nds->events[i] = INT64_MAX;
	}
	nds->nextEvent = INT64_MAX;
	nds->keys = 0x3FF;
	nds->extKeys = 0x7F;

	gpu3dReset(nds);
	spuReset(nds);
	cp15Reset(nds);
	vramRemap(nds);
	video2dReset(nds);

	if (powerOn) {
		wifiReset(nds);
		nds->pmRegs[0] = 0x0D;
		nds->rtcStatus1 = 0x02;
		// Power-on: the BIOS and the firmware set the rest up. The card starts in its raw mode.
		cp15PowerOn(nds);
		userSettings(nds, false);
		if (nds->cart) {
			cartPowerOn(nds);
		}
		arm9PowerOn(nds);
		arm7PowerOn(nds);
	} else {
		// The state the firmware hands the game ("BIOS RAM Usage"): POSTFLG set, all shared WRAM with
		// the ARM7, the slots with the ARM9, both engines and the LCDs powered, the speakers on.
		nds->io9.postFlag = 1;
		nds->io7.postFlag = 1;
		nds->wramControl = 3;
		nds->io9.exmem = 0x6000;
		nds->io7.exmem = 0x6000;
		nds->powcnt1 = 0x820F;
		nds->powcnt2 = 1;
		nds->wifiWait = 0x30;
		wifiReset(nds);
		nds->biosProtect = 0x1204;
		nds->spiControl = 0;
		nds->pmRegs[0] = 0x0D;
		nds->rtcStatus1 = 0x02;

		uint32_t entry9 = 0, entry7 = 0;
		if (nds->cart) {
			const uint8_t* h = nds->cart->rom;
			entry9 = h[0x24] | h[0x25] << 8 | h[0x26] << 16 | (uint32_t) h[0x27] << 24;
			entry7 = h[0x34] | h[0x35] << 8 | h[0x36] << 16 | (uint32_t) h[0x37] << 24;
			if (nds->dsiMode) {
				dsiDirectBoot(nds);
			} else {
				cartDirectBoot(nds);
			}
		}
		if (!nds->dsiMode) {
			userSettings(nds, true);
		}
		arm9Reset(nds, entry9);
		arm7Reset(nds, entry7);
	}

	nds->vcount = 0;
	ndsSchedule(nds, EV_LINE, NDS_CYCLES_PER_LINE);
	ndsSchedule(nds, EV_HBLANK9, NDS_HBLANK9);
	ndsSchedule(nds, EV_HBLANK7, NDS_HBLANK7);
	spuStart(nds);
	if (nds->jit) {
		jitFlush(nds);
	}
	if (nds->dsi) {
		dsiNandMark(nds->dsi);
	}
}

void ndsSetFast(struct NDS* nds, bool fast) {
	nds->fast = fast;
	const char* slice = getenv("NDS_FAST_SLICE");
	nds->fastSlice = slice ? atoi(slice) : 512;
}

void ndsSetOwner(struct NDS* nds, const struct NdsOwner* owner) {
	nds->owner = *owner;
	nds->owner.name[sizeof(nds->owner.name) - 1] = 0;
}

void ndsSetLanguage(struct NDS* nds, int language) {
	nds->language = language >= NDS_LANGUAGE_JAPANESE && language <= NDS_LANGUAGE_CHINESE ? language : NDS_LANGUAGE_AUTO;
}

uint32_t ndsRumble(const struct NDS* nds) {
	return nds->rumbleSwitches;
}

// The Rumble Pak latches data bit 1 (its AD1 line) on each write ("DS Cart Rumble Pak").
void ndsGbaSlotWrite(struct NDS* nds, uint32_t value) {
	uint8_t const latch = (value >> 1) & 1;
	if (nds->slot2 == NDS_SLOT2_RUMBLE && !nds->dsiMode && latch != nds->rumbleLatch) {
		nds->rumbleLatch = latch;
		nds->rumbleSwitches++;
	}
}

void ndsSetKeys(struct NDS* nds, uint16_t keys, uint16_t extKeys) {
	if (movieHolds()) {
		return;
	}
	nds->keys = keys & 0x3FF;
	nds->extKeys = (nds->extKeys & ~0x03) | (extKeys & 0x03);
	// The keypad IRQ, for each CPU whose KEYCNT asks for it (as on the GBA).
	struct CpuIo* ios[2] = { &nds->io9, &nds->io7 };
	for (int i = 0; i < 2; ++i) {
		uint16_t control = ios[i]->keyControl;
		if (!(control & 0x4000)) {
			continue;
		}
		uint16_t pressed = ~nds->keys & 0x3FF;
		uint16_t wanted = control & 0x3FF;
		bool fire = (control & 0x8000) ? (pressed & wanted) == wanted : (pressed & wanted) != 0;
		if (fire) {
			if (i == 0) {
				ndsRequestIrq9(nds, IRQ_KEYPAD);
			} else {
				ndsRequestIrq7(nds, IRQ_KEYPAD);
			}
		}
	}
}

void ndsSetLid(struct NDS* nds, bool closed) {
	if (movieHolds()) {
		return;
	}
	bool const wasClosed = nds->extKeys & 0x80;
	nds->extKeys = closed ? (nds->extKeys | 0x80) : (nds->extKeys & ~0x80);
	if (wasClosed && !closed) {
		ndsRequestIrq7(nds, IRQ_HINGE);
	}
}

void ndsSetTouch(struct NDS* nds, bool touching, int x, int y) {
	if (movieHolds()) {
		return;
	}
	nds->touching = touching;
	nds->touchX = (uint16_t) (x < 0 ? 0 : x > 255 ? 255 : x);
	nds->touchY = (uint16_t) (y < 0 ? 0 : y > 191 ? 191 : y);
	// Pen down shows in EXTKEYIN bit 6.
	nds->extKeys = touching ? (nds->extKeys & ~0x40) : (nds->extKeys | 0x40);
}

void ndsSetMicrophone(struct NDS* nds, const int16_t* samples, int count) {
	if (movieHolds()) {
		return;
	}
	int const room = (int) (sizeof(nds->mic) / sizeof(nds->mic[0]));
	nds->micCount = !samples || count < 0 ? 0 : count > room ? room : count;
	if (nds->micCount) {
		memcpy(nds->mic, samples, (size_t) nds->micCount * sizeof(nds->mic[0]));
	}
}

static void lineStart(struct NDS* nds, int64_t when) {
	nds->vcount = (uint16_t) ((nds->vcount + 1) % NDS_LINES);
	int line = nds->vcount;
	nds->dispstat9 &= ~2;
	nds->dispstat7 &= ~2;
	if (line == 0) {
		nds->frameDone = true;
		nds->frameStart = when;
		nds->frame++;
	}
	if (line == 192) {
		if (nds->cheats) {
			cheatsRun(nds);
		}
		nds->dispstat9 |= 1;
		nds->dispstat7 |= 1;
		if (nds->dispstat9 & 8) {
			ndsRequestIrq9(nds, IRQ_VBLANK);
		}
		if (nds->dispstat7 & 8) {
			ndsRequestIrq7(nds, IRQ_VBLANK);
		}
		dmaTrigger(nds, true, 1);
		dmaTrigger(nds, false, 1);
		gpu3dVBlank(nds);
	}
	if (line == 262) {
		nds->dispstat9 &= ~1;
		nds->dispstat7 &= ~1;
	}
	if (line == 0) {
		video2dFrameStart(nds);
	}
	video2dWindowLine(nds, line);
	// V-counter match, LYC in DISPSTAT bits 8-15 and 7.
	uint16_t lyc9 = (uint16_t) ((nds->dispstat9 >> 8) | ((nds->dispstat9 & 0x80) << 1));
	uint16_t lyc7 = (uint16_t) ((nds->dispstat7 >> 8) | ((nds->dispstat7 & 0x80) << 1));
	if (line == lyc9) {
		nds->dispstat9 |= 4;
		if (nds->dispstat9 & 0x20) {
			ndsRequestIrq9(nds, IRQ_VCOUNT);
		}
	} else {
		nds->dispstat9 &= ~4;
	}
	if (line == lyc7) {
		nds->dispstat7 |= 4;
		if (nds->dispstat7 & 0x20) {
			ndsRequestIrq7(nds, IRQ_VCOUNT);
		}
	} else {
		nds->dispstat7 &= ~4;
	}
	// Start of display DMA, for lines 2..193 ("GBA DMA Transfers", video capture mode, as the DS
	// keeps it).
	if (line >= 2 && line < 194) {
		dmaTrigger(nds, true, 3);
	}
	if (line == 214) {
		gpu3dRender(nds);
	}
	ndsSchedule(nds, EV_LINE, when + NDS_CYCLES_PER_LINE);
	ndsSchedule(nds, EV_HBLANK9, when + NDS_HBLANK9);
	ndsSchedule(nds, EV_HBLANK7, when + NDS_HBLANK7);
}

static void hblank9(struct NDS* nds) {
	int line = nds->vcount;
	nds->dispstat9 |= 2;
	if (nds->dispstat9 & 0x10) {
		ndsRequestIrq9(nds, IRQ_HBLANK);
	}
	if (line < 192) {
		video2dRenderLine(nds, line);
		dmaTrigger(nds, true, 2);
	}
	ndsUnschedule(nds, EV_HBLANK9);
}

static void hblank7(struct NDS* nds) {
	nds->dispstat7 |= 2;
	if (nds->dispstat7 & 0x10) {
		ndsRequestIrq7(nds, IRQ_HBLANK);
	}
	ndsUnschedule(nds, EV_HBLANK7);
}

static void runEvents(struct NDS* nds) {
	while (nds->nextEvent <= nds->now) {
		int64_t const when = nds->nextEvent;
		int which = 0;
		for (int i = 0; i < EV_COUNT; ++i) {
			if (nds->events[i] == when) {
				which = i;
				break;
			}
		}
		ndsUnschedule(nds, which);
		switch (which) {
		case EV_LINE:
			lineStart(nds, when);
			break;
		case EV_HBLANK9:
			hblank9(nds);
			break;
		case EV_HBLANK7:
			hblank7(nds);
			break;
		case EV_TIMER9:
			timersEvent(nds, true);
			break;
		case EV_TIMER7:
			timersEvent(nds, false);
			break;
		case EV_DMA9:
			dmaEvent(nds, true);
			break;
		case EV_DMA7:
			dmaEvent(nds, false);
			break;
		case EV_CART:
			cartEvent(nds);
			break;
		case EV_SPU:
			spuEvent(nds, when);
			break;
		case EV_GX:
			gpu3dEvent(nds);
			break;
		case EV_SPI:
			break;
		case EV_SDMMC:
			sdmmcEvent(nds, &nds->dsi->sd);
			break;
		case EV_CAMERA:
			cameraEvent(nds);
			break;
		case EV_MIC:
			dsiMicEvent(nds, when);
			break;
		case EV_DSIWIFI:
			dsiWifiEvent(nds, when);
			break;
		case EV_WIFI:
			wifiEvent(nds, when);
			break;
		}
	}
}

static int64_t busyNanos, runStart;

static int64_t nanosNow(void) {
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (int64_t) ts.tv_sec * 1000000000 + ts.tv_nsec;
}

// The frontend's time between frames isn't the emulator's.
int64_t ndsBusyNanos(void) {
	return busyNanos + (nanosNow() - runStart);
}

void ndsSkipFrame(struct NDS* nds, bool skip, bool skipNext) {
	video2dSkip(skip);
	gpu3dSkipNext(nds, skipNext);
}

void ndsRunFrame(struct NDS* nds) {
	runStart = nanosNow();
	// A script's input first, so a movie being recorded takes it, and one being played wins over it.
	if (ndsScripting) {
		scriptFrameStart(nds);
	}
	movieFrame(nds);
	if (ndsDebugging) {
		debugFrame(nds);
	}
	nds->frameDone = false;
	nds->audioCount = 0;
	nds->micStart = nds->now;
	if (nds->jit) {
		jitFrame(nds);
	}
	while (!nds->frameDone) {
		int64_t target = nds->now + (nds->jit ? nds->fastSlice : SLICE);
		if (nds->nextEvent < target) {
			target = nds->nextEvent;
		}
		if (target < nds->now) {
			target = nds->now;
		}
		arm9Run(nds, target);
		arm7Run(nds, target);
		if (nds->dsiMode) {
			dsiDspRun(nds, target);
		}
		nds->now = target;
		runEvents(nds);
	}
	video2dFrameEnd(nds);
	// The frontend gives each frame its own sound.
	nds->micCount = 0;
	if (ndsScripting) {
		scriptFrameEnd(nds);
	}
	busyNanos += nanosNow() - runStart;
}

static FILE* traceFiles[2];
static long traceLeft[2];
static long traceFrame;
static bool traceReady;

void ndsTrace(struct NDS* nds, const struct ArmCpu* cpu, int which) {
	if (!traceReady) {
		traceReady = true;
		const char* count = getenv("NDS_TRACE_COUNT");
		const char* frame = getenv("NDS_TRACE_FRAME");
		traceFrame = frame ? atol(frame) : 0;
		for (int i = 0; i < 2; ++i) {
			const char* path = getenv(i ? "NDS_TRACE7" : "NDS_TRACE9");
			traceFiles[i] = path ? fopen(path, "w") : NULL;
			traceLeft[i] = count ? atol(count) : 100000;
		}
	}
	int i = which == 7;
	bool thumb = cpu->cpsr & 0x20;
	if (!traceFiles[i] || nds->frame < (uint32_t) traceFrame || traceLeft[i] <= 0) {
		return;
	}
	fprintf(traceFiles[i], "%08X %c %lld\n", cpu->r[15] - (thumb ? 2 : 4), thumb ? 'T' : 'A', (long long) cpu->time);
	if (--traceLeft[i] == 0) {
		fclose(traceFiles[i]);
		traceFiles[i] = NULL;
	}
}

// The cores this process may run on: its affinity mask's, where the system gives one, else all
// that are online. Thread counts follow it, so a run held to some cores doesn't start a thread for
// each core of the machine.
int ndsCpus(void) {
#ifdef __linux__
	cpu_set_t set;
	if (sched_getaffinity(0, sizeof(set), &set) == 0 && CPU_COUNT(&set) > 0) {
		return CPU_COUNT(&set);
	}
#endif
	long const n = sysconf(_SC_NPROCESSORS_ONLN);
	return n > 0 ? (int) n : 1;
}

static int idleSpins, idleYields;
static pthread_once_t idleOnce = PTHREAD_ONCE_INIT;

static void readIdle(void) {
	bool const many = ndsCpus() >= 8;
	const char* spins = getenv("NDS_SPINS");
	const char* yields = getenv("NDS_YIELDS");
	idleSpins = spins ? atoi(spins) : 4000;
	idleYields = yields ? atoi(yields) : many ? 2000 : 50;
}

int ndsIdleSpins(void) {
	pthread_once(&idleOnce, readIdle);
	return idleSpins;
}

int ndsIdleYields(void) {
	pthread_once(&idleOnce, readIdle);
	return idleYields;
}
