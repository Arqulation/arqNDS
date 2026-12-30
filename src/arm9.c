/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 * Licensed under the GNU General Public License, version 2 or (at your option) any later version: see LICENSE. */
#include "nds.h"

#include "cpu/jit-compile.h"
#include "dsi.h"

#include "cart.h"
#include "gpu3d.h"

#include <stdio.h>
#include <string.h>

// The ARM9: Arqulators' ARM core as an ARMv5TE, its CP15 (TCMs, protection unit, caches), and its
// bus. Access times are GBATEK's "DS Memory Timings" for the NDS9, counted in ARM9 cycles: code
// fetches are always nonsequential 32-bit with the 3-cycle penalty, TCM and cache hits take one
// cycle, and a cache miss loads eight words.

static uint32_t read32(const uint8_t* p) {
	return p[0] | (uint32_t) p[1] << 8 | (uint32_t) p[2] << 16 | (uint32_t) p[3] << 24;
}

static uint16_t read16(const uint8_t* p) {
	return (uint16_t) (p[0] | p[1] << 8);
}

static void write32(uint8_t* p, uint32_t value) {
	p[0] = (uint8_t) value;
	p[1] = (uint8_t) (value >> 8);
	p[2] = (uint8_t) (value >> 16);
	p[3] = (uint8_t) (value >> 24);
}

static void write16(uint8_t* p, uint16_t value) {
	p[0] = (uint8_t) value;
	p[1] = (uint8_t) (value >> 8);
}

static uint32_t loadSized(const uint8_t* p, int size) {
	return size == 4 ? read32(p) : size == 2 ? read16(p) : *p;
}

static void storeSized(uint8_t* p, uint32_t value, int size) {
	if (size == 4) {
		write32(p, value);
	} else if (size == 2) {
		write16(p, (uint16_t) value);
	} else {
		*p = (uint8_t) value;
	}
}

// CP15.

// What Cp15.cachable is for: its table, then this. The table is filled once it has been asked for
// CACHABLE_ASKED times since the protection unit changed, and until then each answer comes from the
// regions: filling a megabyte at every change would take most of the time of code that makes many.
enum { CACHABLE_KEY = 11, CACHABLE_ASKED = 256 };
struct CachableMade {
	uint32_t key[CACHABLE_KEY];
	int asked;
	bool built;
};
_Static_assert(sizeof(struct CachableMade) <= CP15_CACHABLE_SIZE - (1 << 20), "room after the table");

static inline struct CachableMade* cachableMade(const struct Cp15* c) {
	return (struct CachableMade*) (void*) (c->cachable + (1 << 20));
}

// A region's 4K pages, from first up to end, and what is cachable there; false when it's off.
static bool cachableRegion(const struct Cp15* c, int r, uint32_t* first, uint32_t* end, uint8_t* flags) {
	uint32_t const v = c->region[r];
	if (!(v & 1)) {
		return false;
	}
	uint64_t size = 2ull << ((v >> 1) & 0x1F);
	if (size < 0x1000) {
		size = 0x1000;
	}
	uint64_t const base = (v & 0xFFFFF000) & ~(size - 1);
	*first = (uint32_t) (base >> 12);
	*end = (uint32_t) ((base + size) >> 12);
	*flags = (uint8_t) (((c->codeCachable >> r) & 1) | (((c->dataCachable >> r) & 1) << 1));
	return true;
}

static __attribute__((noinline)) uint8_t cachableAsk(const struct Cp15* c, uint32_t page) {
	struct CachableMade* const m = cachableMade(c);
	uint32_t first, end;
	uint8_t flags;
	if (++m->asked > CACHABLE_ASKED) {
		memset(c->cachable, 0, 1 << 20);
		for (int r = 0; (c->control & 1) && r < 8; ++r) {
			if (cachableRegion(c, r, &first, &end, &flags)) {
				end = end < (1u << 20) ? end : 1u << 20;
				if (first < end) {
					memset(c->cachable + first, flags, end - first);
				}
			}
		}
		m->built = true;
		return c->cachable[page];
	}
	for (int r = 7; (c->control & 1) && r >= 0; --r) {
		if (cachableRegion(c, r, &first, &end, &flags) && page >= first && page < end) {
			return flags;
		}
	}
	return 0;
}

// Whether code (bit 0) and data (bit 1) are cachable at an address: by the highest numbered region
// that holds it, when the protection unit is on.
static inline uint8_t cachableAt(const struct Cp15* c, uint32_t address) {
	return cachableMade(c)->built ? c->cachable[address >> 12] : cachableAsk(c, address >> 12);
}

static void cp15Update(struct NDS* nds) {
	struct Cp15* c = &nds->cp15;
	uint32_t const dsize = 512u << ((c->dtcmSetting >> 1) & 0x1F);
	c->dtcmMask = ~(dsize - 1);
	c->dtcmBase = c->dtcmSetting & 0xFFFFF000 & c->dtcmMask;
	uint32_t const isize = 512u << ((c->itcmSetting >> 1) & 0x1F);
	c->itcmEnd = isize;
	c->dtcmOn = c->control & (1u << 16);
	c->dtcmReadable = c->dtcmOn && !(c->control & (1u << 17));
	c->itcmOn = c->control & (1u << 18);
	c->itcmReadable = c->itcmOn && !(c->control & (1u << 19));
	if (nds->jit) {
		jitMemoryChanged(nds);
	}
	struct CachableMade* const m = cachableMade(c);
	uint32_t key[CACHABLE_KEY] = { c->control & 1, c->dataCachable, c->codeCachable };
	memcpy(key + 3, c->region, sizeof(c->region));
	if (memcmp(key, m->key, sizeof(key))) {
		memcpy(m->key, key, sizeof(key));
		m->built = false;
		m->asked = 0;
	}
}

void cp15Refresh(struct NDS* nds) {
	cp15Update(nds);
}

void cp15Reset(struct NDS* nds) {
	struct Cp15* c = &nds->cp15;
	uint8_t* table = c->cachable;
	memset(c, 0, sizeof(*c));
	c->cachable = table;
	// DTCM on, high vectors. At cartridge boot the ARM9's stacks are at 3002F7Ch, 3003F80h and
	// 3003FC0h ("BIOS RAM Usage") while the shared WRAM belongs to the ARM7, so the firmware leaves
	// the 16K DTCM at 3000000h.
	c->control = 0x00012078;
	c->dtcmSetting = 0x0300000A;
	c->itcmSetting = 0x00000020;
	cp15Update(nds);
}

// As the ARM946E-S leaves reset on the DS: MPU, caches and both TCMs off, vectors high (VINITHI).
void cp15PowerOn(struct NDS* nds) {
	struct Cp15* c = &nds->cp15;
	c->control = 0x00002078;
	c->dtcmSetting = 0;
	c->itcmSetting = 0;
	cp15Update(nds);
}

static void invalidateCode(struct Cp15* c) {
	memset(c->icacheTag, 0xFF, sizeof(c->icacheTag));
}

static void invalidateData(struct Cp15* c) {
	memset(c->dcacheTag, 0xFF, sizeof(c->dcacheTag));
}

static bool cp15Read(struct NDS* nds, uint32_t opcode, uint32_t* value) {
	struct Cp15* c = &nds->cp15;
	if (((opcode >> 8) & 0xF) != 15) {
		return false;
	}
	unsigned const crn = (opcode >> 16) & 0xF, crm = opcode & 0xF, op2 = (opcode >> 5) & 7;
	switch (crn << 8 | crm << 4 | op2) {
	case 0x000:
	case 0x003:
	case 0x004:
	case 0x005:
	case 0x006:
	case 0x007:
		*value = 0x41059461;
		return true;
	case 0x001:
		*value = 0x0F0D2112;
		return true;
	case 0x002:
		*value = 0x00140180;
		return true;
	case 0x100:
		*value = c->control;
		return true;
	case 0x200:
		*value = c->dataCachable;
		return true;
	case 0x201:
		*value = c->codeCachable;
		return true;
	case 0x300:
		*value = c->writeBufferable;
		return true;
	case 0x500:
	case 0x501: {
		// The plain form: two bits per region, from the extended four.
		uint32_t ext = op2 ? c->codePermissions : c->dataPermissions;
		uint32_t plain = 0;
		for (int r = 0; r < 8; ++r) {
			plain |= ((ext >> (4 * r)) & 3) << (2 * r);
		}
		*value = plain;
		return true;
	}
	case 0x502:
		*value = c->dataPermissions;
		return true;
	case 0x503:
		*value = c->codePermissions;
		return true;
	case 0x910:
		*value = c->dtcmSetting;
		return true;
	case 0x911:
		*value = c->itcmSetting;
		return true;
	case 0xD00:
	case 0xD01:
	case 0xD11:
		*value = crm == 0 && op2 == 0 ? 0 : c->traceProcessId;
		return true;
	}
	if (crn == 6 && op2 <= 1) {
		*value = c->region[crm & 7];
		return true;
	}
	*value = 0;
	return true;
}

static bool cp15Write(struct NDS* nds, uint32_t opcode, uint32_t value) {
	struct Cp15* c = &nds->cp15;
	if (((opcode >> 8) & 0xF) != 15) {
		return false;
	}
	unsigned const crn = (opcode >> 16) & 0xF, crm = opcode & 0xF, op2 = (opcode >> 5) & 7;
	switch (crn) {
	case 1:
		if (crm == 0 && op2 == 0) {
			// Bits 0, 2, 7 and 12-19 are writable; 3-6 always read set.
			c->control = (value & 0x000FF085) | 0x78;
			cp15Update(nds);
		}
		return true;
	case 2:
		if (op2 == 0) {
			c->dataCachable = value & 0xFF;
		} else if (op2 == 1) {
			c->codeCachable = value & 0xFF;
		}
		cp15Update(nds);
		return true;
	case 3:
		c->writeBufferable = value & 0xFF;
		return true;
	case 5:
		switch (op2) {
		case 0:
		case 1: {
			uint32_t ext = 0;
			for (int r = 0; r < 8; ++r) {
				ext |= ((value >> (2 * r)) & 3) << (4 * r);
			}
			if (op2) {
				c->codePermissions = ext;
			} else {
				c->dataPermissions = ext;
			}
			break;
		}
		case 2:
			c->dataPermissions = value;
			break;
		case 3:
			c->codePermissions = value;
			break;
		}
		return true;
	case 6:
		// The regions are the same for code and data on the NDS.
		c->region[crm & 7] = value;
		cp15Update(nds);
		return true;
	case 7:
		if ((crm == 0 && op2 == 4) || (crm == 8 && op2 == 2)) {
			// Waits for an enabled interrupt with IME on; one already requested ends it at once.
			nds->arm9.halted = !ndsIrqLine9(nds);
		} else if (crm == 5 && op2 == 0) {
			invalidateCode(c);
		} else if (crm == 5 && op2 == 1) {
			unsigned set = (value >> 5) & 63;
			for (int w = 0; w < 4; ++w) {
				if (c->icacheTag[set][w] == (value >> 11)) {
					c->icacheTag[set][w] = ~0u;
				}
			}
		} else if (crm == 6 && op2 == 0) {
			invalidateData(c);
		} else if ((crm == 6 || crm == 14) && op2 == 1) {
			unsigned set = (value >> 5) & 31;
			for (int w = 0; w < 4; ++w) {
				if (c->dcacheTag[set][w] == (value >> 10)) {
					c->dcacheTag[set][w] = ~0u;
				}
			}
		}
		return true;
	case 9:
		if (crm == 1 && op2 == 0) {
			c->dtcmSetting = value & 0xFFFFF03E;
		} else if (crm == 1 && op2 == 1) {
			// The ITCM's base is fixed at 0; only its virtual size changes.
			c->itcmSetting = value & 0x3E;
		}
		cp15Update(nds);
		return true;
	case 13:
		if (crm == 0 && op2 == 1) {
			c->traceProcessId = value;
		} else if (crm == 1 && op2 == 1) {
			c->traceProcessId = value;
		}
		return true;
	}
	return true;
}

// Cache lookups for timing: hit returns true; a miss allocates the line (read-allocate, round
// robin).
static bool icacheHit(struct Cp15* c, uint32_t address) {
	unsigned set = (address >> 5) & 63;
	uint32_t tag = address >> 11;
	for (int w = 0; w < 4; ++w) {
		if (c->icacheTag[set][w] == tag) {
			return true;
		}
	}
	c->icacheTag[set][c->icacheNext[set]] = tag;
	c->icacheNext[set] = (c->icacheNext[set] + 1) & 3;
	return false;
}

static bool dcacheHit(struct Cp15* c, uint32_t address, bool allocate) {
	unsigned set = (address >> 5) & 31;
	uint32_t tag = address >> 10;
	for (int w = 0; w < 4; ++w) {
		if (c->dcacheTag[set][w] == tag) {
			return true;
		}
	}
	if (allocate) {
		c->dcacheTag[set][c->dcacheNext[set]] = tag;
		c->dcacheNext[set] = (c->dcacheNext[set] + 1) & 3;
	}
	return false;
}

// The bus without timing: for the CPU's accesses below, DMA, and loading.

static uint8_t* sharedWram9(struct NDS* nds, uint32_t address) {
	switch (nds->wramControl & 3) {
	case 0:
		return &nds->sharedWram[address & 0x7FFF];
	case 1:
		return &nds->sharedWram[0x4000 + (address & 0x3FFF)];
	case 2:
		return &nds->sharedWram[address & 0x3FFF];
	default:
		return NULL;
	}
}

static const uint16_t* vramArea9(struct NDS* nds, uint32_t address, uint32_t* offset) {
	switch ((address >> 21) & 7) {
	case 0:
		*offset = address & 0x7FFFF;
		return nds->vramBgA;
	case 1:
		*offset = address & 0x1FFFF;
		return nds->vramBgB;
	case 2:
		*offset = address & 0x3FFFF;
		return nds->vramObjA;
	case 3:
		*offset = address & 0x1FFFF;
		return nds->vramObjB;
	default:
		*offset = address & 0xFFFFF;
		if (*offset >= 41 * 0x4000) {
			return NULL;
		}
		return nds->vramLcdc;
	}
}

// The GBA slot (slot2.c), and 0 for the CPU that doesn't own it ("DS Memory Control - Cartridges and
// Main RAM").
static uint32_t gbaSlot(const struct NDS* nds, uint32_t address, int size, bool owner) {
	return owner ? slot2Read(nds, address, size, nds->io9.exmem) : 0;
}

// The bus as DMA sees it: without the TCMs, which are inside the CPU.
uint32_t ndsBusRead9(struct NDS* nds, uint32_t address, int size) {
	address &= ~(uint32_t) (size - 1);
	switch (address >> 24) {
	case 0x02:
		return loadSized(&nds->main[address & nds->mainMask], size);
	case 0x03: {
		uint8_t* p = nds->dsiMode && dsiWram9Mapped(nds, address) ? dsiWram9(nds, address) : sharedWram9(nds, address);
		return p ? loadSized(p, size) : 0;
	}
	case 0x04:
		return io9Read(nds, address, size);
	case 0x05:
		video2dRead(nds, (address & (SIZE_PALETTE - 1)) >= 0x400);
		return loadSized(&nds->palette[address & (SIZE_PALETTE - 1)], size);
	case 0x06: {
		// Display capture writes VRAM from the drawing threads.
		video2dSync(nds);
		uint32_t offset;
		const uint16_t* pages = vramArea9(nds, address, &offset);
		return pages ? vramRead(nds, pages, offset, size) : 0;
	}
	case 0x07:
		video2dRead(nds, (address & (SIZE_OAM - 1)) >= 0x400);
		return loadSized(&nds->oam[address & (SIZE_OAM - 1)], size);
	case 0x08:
	case 0x09:
	case 0x0A:
		if (nds->dsiMode) {
			// The DSi has no GBA slot: its areas read FFh ("DSi Basic Differences to NDS").
			return !(nds->io9.exmem & 0x80) ? (size == 4 ? 0xFFFFFFFF : size == 2 ? 0xFFFF : 0xFF) : 0;
		}
		return gbaSlot(nds, address, size, !(nds->io9.exmem & 0x80));
	case 0x0C:
	case 0x0D:
		// The 16MB setting mirrors main RAM here (SCFG_EXT9 bit14-15).
		if (nds->dsiMode && nds->mainMask == SIZE_DSI_MAIN - 1) {
			return loadSized(&nds->main[address & nds->mainMask], size);
		}
		return 0;
	case 0xFF:
		if (address >= 0xFFFF0000) {
			if (nds->dsiMode && !(nds->dsi->scfgRom & 2)) {
				// The DSi BIOS, whose upper half can be switched off (SCFG_A9ROM bit0).
				if ((address & 0x8000) && (nds->dsi->scfgRom & 1)) {
					return 0;
				}
				return loadSized(&nds->dsi->bios9[address & (SIZE_DSI_BIOS - 1)], size);
			}
			return loadSized(&nds->bios9[address & (SIZE_BIOS9 - 1)], size);
		}
		return 0;
	}
	return 0;
}

uint32_t ndsWatch = 0;

void ndsBusWrite9(struct NDS* nds, uint32_t address, uint32_t value, int size) {
	address &= ~(uint32_t) (size - 1);
	if (ndsWatch && (address & ~3u) == ndsWatch) {
		fprintf(stderr, "watch: arm9 bus write %08x = %08x (%d) pc %08x frame %u\n", address, value, size, nds->arm9.r[15], nds->frame);
	}
	switch (address >> 24) {
	case 0x02:
		storeSized(&nds->main[address & nds->mainMask], value, size);
		ndsCodeWritten(nds, CODE_MAIN + (int) ((address & nds->mainMask) >> 12), address & 0xFFF);
		return;
	case 0x03: {
		if (nds->dsiMode && dsiWram9Mapped(nds, address)) {
			uint8_t* p = dsiWram9(nds, address);
			if (p) {
				storeSized(p, value, size);
			}
			return;
		}
		uint8_t* p = sharedWram9(nds, address);
		if (p) {
			storeSized(p, value, size);
			uint32_t const at = (uint32_t) (p - nds->sharedWram);
			ndsCodeWritten(nds, CODE_SHARED + (int) (at >> 12), at & 0xFFF);
		}
		return;
	}
	case 0x0C:
	case 0x0D:
		if (nds->dsiMode && nds->mainMask == SIZE_DSI_MAIN - 1) {
			storeSized(&nds->main[address & nds->mainMask], value, size);
			ndsCodeWritten(nds, CODE_MAIN + (int) ((address & nds->mainMask) >> 12), address & 0xFFF);
		}
		return;
	case 0x04:
		io9Write(nds, address, value, size);
		return;
	case 0x08:
	case 0x09:
	case 0x0A:
		if (!(nds->io9.exmem & 0x80) && !nds->dsiMode) {
			slot2Write(nds, address, value, size);
		}
		return;
	case 0x05:
		// Palette, VRAM and OAM ignore 8-bit writes.
		if (size > 1) {
			uint32_t const at = address & (SIZE_PALETTE - 1);
			video2dWrite(nds, at >= 0x400, VIDEO2D_PALETTE, at, value, size);
		}
		return;
	case 0x06: {
		if (size == 1) {
			return;
		}
		uint32_t offset;
		const uint16_t* pages = vramArea9(nds, address, &offset);
		if (pages) {
			vramWrite(nds, pages, offset, value, size);
		}
		return;
	}
	case 0x07:
		if (size > 1) {
			uint32_t const at = address & (SIZE_OAM - 1);
			video2dWrite(nds, at >= 0x400, VIDEO2D_OAM, at, value, size);
		}
		return;
	}
}

uint32_t ndsRead9(struct NDS* nds, uint32_t address, int size) {
	struct Cp15* c = &nds->cp15;
	if (c->itcmReadable && address < c->itcmEnd) {
		return loadSized(&nds->itcm[address & (SIZE_ITCM - 1) & ~(uint32_t) (size - 1)], size);
	}
	if (c->dtcmReadable && (address & c->dtcmMask) == c->dtcmBase) {
		return loadSized(&nds->dtcm[address & (SIZE_DTCM - 1) & ~(uint32_t) (size - 1)], size);
	}
	return ndsBusRead9(nds, address, size);
}

void ndsWrite9(struct NDS* nds, uint32_t address, uint32_t value, int size) {
	struct Cp15* c = &nds->cp15;
	address &= ~(uint32_t) (size - 1);
	if (c->itcmOn && address < c->itcmEnd) {
		storeSized(&nds->itcm[address & (SIZE_ITCM - 1)], value, size);
		ndsCodeWritten(nds, CODE_ITCM + (int) ((address & (SIZE_ITCM - 1)) >> 12), address & 0xFFF);
		return;
	}
	if (c->dtcmOn && (address & c->dtcmMask) == c->dtcmBase) {
		storeSized(&nds->dtcm[address & (SIZE_DTCM - 1)], value, size);
		return;
	}
	ndsBusWrite9(nds, address, value, size);
}

// Timing. Bus regions by their top byte: main RAM, 32-bit bus (WRAM, BIOS, I/O, OAM), 16-bit
// VRAM and palette, GBA slot.

enum { R_TCM, R_MAIN, R_FAST, R_VRAM, R_SLOT };

static int region(uint32_t address) {
	switch (address >> 24) {
	case 0x02:
	case 0x0C:
	case 0x0D:
		return R_MAIN;
	case 0x05:
	case 0x06:
		return R_VRAM;
	case 0x08:
	case 0x09:
	case 0x0A:
		return R_SLOT;
	default:
		return R_FAST;
	}
}

// Code: nonsequential 32-bit, in ARM9 cycles: 18 main RAM, 8 WRAM/BIOS/I/O, 10 VRAM, 38 GBA slot.
static const int codeCycles[] = { 1, 18, 8, 10, 38 };
// Data, by [region][nonsequential, sequential][32, 16-bit].
static const int dataCycles[5][2][2] = {
	{ { 1, 1 }, { 1, 1 } },
	{ { 20, 18 }, { 4, 2 } },
	{ { 8, 8 }, { 2, 2 } },
	{ { 10, 8 }, { 4, 2 } },
	{ { 38, 26 }, { 24, 12 } },
};

// What a DMA access costs (no cache or TCM on its path).
int arm9BusCycles(uint32_t address, int size, bool seq) {
	return dataCycles[region(address)][seq][size < 4];
}

// Cycles of the CPU's own clock (TCM, cache hits, internal cycles), which SCFG_CLK bit0 doubles to
// 134 MHz in DSi mode; time is counted at 67 MHz, so the odd half cycles are carried.
static int core(struct NDS* nds, int cycles) {
	if (!nds->dsiMode || !(nds->dsi->scfgClock9 & 1)) {
		return cycles;
	}
	int half = nds->dsi->fastHalf + cycles;
	nds->dsi->fastHalf = half & 1;
	return half >> 1;
}

static uint32_t fetch(struct NDS* nds, uint32_t address, bool thumb) {
	struct ArmCpu* cpu = &nds->arm9;
	struct Cp15* c = &nds->cp15;
	int cost;
	if (c->itcmOn && address < c->itcmEnd) {
		cost = core(nds, 1);
	} else if ((c->control & (1u << 12)) && (cachableAt(c, address) & 1)) {
		cost = icacheHit(c, address) ? core(nds, 1) : ((address >> 24) == 0x02 ? 46 : 22);
	} else {
		cost = codeCycles[region(address)];
		// Thumb code is fetched a word at a time: the second halfword of a word comes with the
		// first.
		if (thumb && (address & 2) && cpu->fetchSeq) {
			cost = core(nds, 1);
		}
	}
	cpu->time += cost;
	cpu->fetchSeq = true;
	uint32_t value;
	if (c->itcmOn && address < c->itcmEnd) {
		value = loadSized(&nds->itcm[address & (SIZE_ITCM - 1) & ~(thumb ? 1u : 3u)], thumb ? 2 : 4);
	} else {
		// TCM load mode doesn't apply to code, and DTCM holds none.
		bool dtcm = c->dtcmReadable;
		c->dtcmReadable = false;
		value = ndsRead9(nds, address & ~(thumb ? 1u : 3u), thumb ? 2 : 4);
		c->dtcmReadable = dtcm;
	}
	return value;
}

static int dataCost(struct NDS* nds, uint32_t address, int size, bool seq, bool write) {
	struct Cp15* c = &nds->cp15;
	if (c->dtcmOn && (address & c->dtcmMask) == c->dtcmBase) {
		return 0;
	}
	if (c->itcmOn && address < c->itcmEnd) {
		return core(nds, 1);
	}
	if ((c->control & (1u << 2)) && (cachableAt(c, address) & 2)) {
		if (dcacheHit(c, address, !write)) {
			return 0;
		}
		if (!write) {
			return (address >> 24) == 0x02 ? 46 : 22;
		}
	}
	return dataCycles[region(address)][seq][size < 4];
}

static uint32_t cpuRead(struct NDS* nds, uint32_t address, int size, bool seq) {
	nds->arm9.time += dataCost(nds, address, size, seq, false);
	uint32_t value = ndsRead9(nds, address, size);
	// A word read from an unaligned address comes rotated; halfwords read the aligned halfword.
	if (size == 4 && (address & 3)) {
		unsigned rotate = (address & 3) * 8;
		value = value >> rotate | value << (32 - rotate);
	}
	return value;
}

static void cpuWrite(struct NDS* nds, uint32_t address, uint32_t value, int size, bool seq) {
	nds->arm9.time += dataCost(nds, address, size, seq, true);
	ndsWrite9(nds, address, value, size);
}

static uint32_t codeAt(struct NDS* nds, uint32_t address, int size) {
	return ndsRead9(nds, address & ~(uint32_t) (size - 1), size);
}

#define ARM(name) arm9_##name
#define ARM_V5TE 1
#define ARM_COPROCESSOR 1
#define ARM_CTX struct NDS*
#define ARM_CPU_TYPE struct ArmCpu
#define ARM_CPU(nds) (&(nds)->arm9)
#define ARM_READ cpuRead
#define ARM_WRITE cpuWrite
#define ARM_FETCH fetch
#define ARM_IDLE(nds) ((void) ((nds)->arm9.time += core(nds, 1)))
#define ARM_CODE16(nds, address) codeAt(nds, address, 2)
#define ARM_CODE32(nds, address) codeAt(nds, address, 4)
#define ARM_JUMPED(nds, pc) ((void) 0)
#define ARM_FETCH_NEEDED(nds, pc, thumb) true
#define ARM_BLOCK_ADDRESS(nds, address) ((address) & ~3u)
#define ARM_IRQ_LINE(nds) ndsIrqLine9(nds)
#define ARM_IRQ_TAKEN(nds, pc) ((void) 0)
#define ARM_STEP_HOOK(nds) ndsStepHook(nds, &(nds)->arm9, 9)
#define ARM_DECODED(nds, address) (&(nds)->decoded9[((address) >> 1) & (DECODE_SLOTS - 1)])
#define ARM_STEP_TRAP(nds, pc) ((void) 0)
#define ARM_VECTOR_BASE(nds) (((nds)->cp15.control & (1u << 13)) ? 0xFFFF0000u : 0)
#define ARM_INTERWORK(nds) (!((nds)->cp15.control & (1u << 15)))
#define ARM_CP_READ cp15Read
#define ARM_CP_WRITE cp15Write
#include "arm-psr.inc"
#include "arm-flags.inc"
#include "arm-decode.inc"
#include "arm-step.inc"
#include "arm-run.inc"

void arm9Refetch(struct NDS* nds) {
	arm9_stepRefetch(nds);
}

void arm9DebugReload(struct NDS* nds) {
	arm9_stepReload(nds);
}

void arm9DebugCpsr(struct NDS* nds, uint32_t cpsr) {
	arm9_cpuWriteCpsr(nds, cpsr);
}

void arm9Loaded(struct NDS* nds) {
	arm9_Loaded(nds);
}

void arm9Reset(struct NDS* nds, uint32_t entry) {
	struct ArmCpu* cpu = &nds->arm9;
	memset(cpu, 0, sizeof(*cpu));
	cpu->time = nds->now;
	// As the firmware leaves it ("BIOS RAM Usage", register settings at cartridge boot time).
	cpu->mode = MODE_SYSTEM;
	cpu->cpsr = MODE_SYSTEM;
	cpu->bank[2][0] = 0x03003F80;
	cpu->bank[3][0] = 0x03003FC0;
	cpu->r[13] = 0x03002F7C;
	cpu->r[12] = entry;
	cpu->r[14] = entry;
	// Entered by BX: bit0 of the header's entry point selects THUMB ("BIOS Reset Functions").
	if (entry & 1) {
		cpu->cpsr |= 0x20;
	}
	cpu->r[15] = entry & ~1u;
	arm9_stepReload(nds);
}

// Out of reset: supervisor mode with IRQ and FIQ off, every register zero, at the reset vector.
void arm9PowerOn(struct NDS* nds) {
	struct ArmCpu* cpu = &nds->arm9;
	memset(cpu, 0, sizeof(*cpu));
	cpu->time = nds->now;
	cpu->mode = MODE_SUPERVISOR;
	cpu->cpsr = MODE_SUPERVISOR | 0xC0;
	cpu->r[15] = 0xFFFF0000;
	arm9_stepReload(nds);
}

void arm9Run(struct NDS* nds, int64_t until) {
	if (ndsAsleep(nds)) {
		nds->arm9.time = until;
		return;
	}
	if (nds->jit) {
		jitRun(nds, 9, until);
		return;
	}
	struct ArmCpu* cpu = &nds->arm9;
	if (cpu->time < nds->now) {
		cpu->time = nds->now;
	}
	while (cpu->time < until) {
		if (cpu->halted) {
			cpu->time = until;
			break;
		}
		arm9_stepInstruction(nds);
	}
}

// Fast mode (cpu/jit.h): the same instructions, run by the recompiler's blocks, with a fixed cost per
// data access by region: one cycle below 4000000h and in DTCM, the bus's nonsequential cost above.

static int fastCost(struct NDS* nds, uint32_t address) {
	struct Cp15* c = &nds->cp15;
	if (address < 0x04000000 || (c->dtcmOn && (address & c->dtcmMask) == c->dtcmBase)) {
		return 1;
	}
	return dataCycles[region(address)][0][0];
}

static uint32_t fastRead(struct NDS* nds, uint32_t address, int size, bool seq) {
	(void) seq;
	nds->arm9.time += fastCost(nds, address);
	uint32_t value = ndsRead9(nds, address, size);
	if (size == 4 && (address & 3)) {
		unsigned rotate = (address & 3) * 8;
		value = value >> rotate | value << (32 - rotate);
	}
	return value;
}

static void fastWrite(struct NDS* nds, uint32_t address, uint32_t value, int size, bool seq) {
	(void) seq;
	nds->arm9.time += fastCost(nds, address);
	ndsWrite9(nds, address, value, size);
	if ((address >> 24) == 0x04 && (nds->arm9.time >= nds->jitUntil || jitMustStop(nds, 0))) {
		nds->jitExit = true;
	}
}

static uint32_t fastFetch(struct NDS* nds, uint32_t address, bool thumb) {
	(void) nds;
	(void) address;
	(void) thumb;
	return 0;
}

#undef ARM
#undef ARM_READ
#undef ARM_WRITE
#undef ARM_FETCH
#undef ARM_IDLE
#undef ARM_FETCH_NEEDED
#define ARM(name) arm9f_##name
#define ARM_READ fastRead
#define ARM_WRITE fastWrite
#define ARM_FETCH fastFetch
#define ARM_IDLE(nds) ((void) 0)
#define ARM_FETCH_NEEDED(nds, pc, thumb) false
// The status register helpers are the exact instance's.
#define arm9f_cpuModeHasSpsr arm9_cpuModeHasSpsr
#define arm9f_cpuSetPrivilegeMode arm9_cpuSetPrivilegeMode
#define arm9f_cpuWriteCpsr arm9_cpuWriteCpsr
#define arm9f_cpuMsr arm9_cpuMsr
#define arm9f_cpuMultiplyCarryFull arm9_cpuMultiplyCarryFull
#define arm9f_cpuMultiplyCarryLow arm9_cpuMultiplyCarryLow
#define arm9f_cpuMultiplyCarryHigh arm9_cpuMultiplyCarryHigh
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-function"
#include "arm-step.inc"
#pragma GCC diagnostic pop

static void jitSetCpsr(struct NDS* nds, uint32_t cpsr) {
	arm9_cpuWriteCpsr(nds, cpsr);
}

static void jitExecute(struct NDS* nds, const struct Inst* in) {
	arm9f_stepExecute(nds, in);
	if (jitMustStop(nds, 0)) {
		nds->jitExit = true;
	}
}

// An aligned I/O access that no TCM covers (and no write being watched), which the recompiled code's
// loads and stores take straight to the I/O registers, the maths unit's (280h-2BFh) at once: some
// games save and restore those on every thread switch.
static inline bool ioAccess(const struct NDS* nds, uint32_t address, int size, bool write) {
	const struct Cp15* c = &nds->cp15;
	return (address >> 24) == 0x04 && !(address & (uint32_t) (size - 1)) && !((write ? c->itcmOn : c->itcmReadable) && address < c->itcmEnd) && !((write ? c->dtcmOn : c->dtcmReadable) && (address & c->dtcmMask) == c->dtcmBase) && !(write && ndsWatch);
}

static uint32_t jitLoad(struct NDS* nds, uint32_t address, int size, bool signExtend) {
	uint32_t value;
	if (ioAccess(nds, address, size, false)) {
		nds->arm9.time += fastCost(nds, address);
		value = (address & ~0x3Fu) == 0x04000280 ? io9MathsRead(nds, address, size) : io9Read(nds, address, size);
	} else {
		value = fastRead(nds, address, size, false);
	}
	if (signExtend) {
		value = size == 1 ? (uint32_t) (int8_t) value : (uint32_t) (int16_t) value;
	}
	return value;
}

static void jitStore(struct NDS* nds, uint32_t address, uint32_t value, int size) {
	if (ioAccess(nds, address, size, true)) {
		nds->arm9.time += fastCost(nds, address);
		if ((address & ~0x3Fu) == 0x04000280) {
			io9MathsWrite(nds, address, value, size);
		} else {
			io9Write(nds, address, value, size);
		}
		if (nds->arm9.time >= nds->jitUntil || jitMustStop(nds, 0)) {
			nds->jitExit = true;
		}
		return;
	}
	fastWrite(nds, address, value, size, false);
}

#define PLAIN_CORE 0
#define PLAIN_COST FAST_COST9
#include "cpu/plain.inc"

static struct ArmCpu* jitCpu(struct NDS* nds) {
	return &nds->arm9;
}

static uint32_t jitCode(struct NDS* nds, uint32_t address, bool thumb) {
	struct Cp15* c = &nds->cp15;
	int const size = thumb ? 2 : 4;
	address &= ~(uint32_t) (size - 1);
	if (c->itcmOn && address < c->itcmEnd) {
		return loadSized(&nds->itcm[address & (SIZE_ITCM - 1)], size);
	}
	return ndsBusRead9(nds, address, size);
}

static int jitCodeCost(struct NDS* nds, uint32_t address, bool thumb) {
	(void) thumb;
	struct Cp15* c = &nds->cp15;
	if ((c->itcmOn && address < c->itcmEnd) || ((c->control & (1u << 12)) && (cachableAt(c, address) & 1))) {
		return 1;
	}
	return codeCycles[region(address)];
}

static int jitCodePage(struct NDS* nds, uint32_t address) {
	struct Cp15* c = &nds->cp15;
	if (c->itcmOn && address < c->itcmEnd) {
		return CODE_ITCM + (int) ((address & (SIZE_ITCM - 1)) >> 12);
	}
	switch (address >> 24) {
	case 0x02:
		return CODE_MAIN + (int) ((address & nds->mainMask) >> 12);
	case 0x03: {
		if (nds->dsiMode && dsiWram9Mapped(nds, address)) {
			return CODE_NONE;
		}
		uint8_t* p = sharedWram9(nds, address);
		return p ? CODE_SHARED + (int) ((p - nds->sharedWram) >> 12) : CODE_NONE;
	}
	case 0xFF:
		return address >= 0xFFFF0000 ? CODE_FIXED : CODE_NONE;
	}
	return CODE_NONE;
}

void arm9JitCpu(struct JitCpu* j) {
	j->cpu = jitCpu;
	j->decodeArm = arm9_decodeArm;
	j->decodeThumb = arm9_decodeThumb;
	j->execute = jitExecute;
	j->takeIrq = arm9f_stepTakeIrq;
	j->setCpsr = jitSetCpsr;
	j->irqLine = ndsIrqLine9;
	j->endsBlock = arm9_instEndsBlock;
	j->code = jitCode;
	j->codeCost = jitCodeCost;
	j->codePage = jitCodePage;
	j->load = jitLoad;
	j->store = jitStore;
	j->plainOps = arm9f_plainOps;
	j->plainRun = arm9f_plainRun;
}
