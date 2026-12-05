/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 * Licensed under the GNU General Public License, version 2 or (at your option) any later version: see LICENSE. */
#include "nds.h"

#include "dsi.h"

#include <stdio.h>
#include <string.h>

// The ARM7: Arqulators' ARM core as the ARM7TDMI, and its bus. Access times are GBATEK's "DS Memory
// Timings" for the NDS7, in bus cycles, doubled here into ARM9 cycles.

static uint32_t read32(const uint8_t* p) {
	return p[0] | (uint32_t) p[1] << 8 | (uint32_t) p[2] << 16 | (uint32_t) p[3] << 24;
}

static uint32_t loadSized(const uint8_t* p, int size) {
	return size == 4 ? read32(p) : size == 2 ? (uint32_t) (p[0] | p[1] << 8) : *p;
}

static void storeSized(uint8_t* p, uint32_t value, int size) {
	p[0] = (uint8_t) value;
	if (size > 1) {
		p[1] = (uint8_t) (value >> 8);
	}
	if (size == 4) {
		p[2] = (uint8_t) (value >> 16);
		p[3] = (uint8_t) (value >> 24);
	}
}

// Shared WRAM as the ARM7 sees it at 3000000h-37FFFFFh; with none given to it, ARM7 WRAM shows there
// ("DS Memory Control - WRAM").
static uint8_t* wram7(struct NDS* nds, uint32_t address) {
	if (nds->dsiMode && address < 0x03800000 && dsiWram7Mapped(nds, address)) {
		return dsiWram7(nds, address);
	}
	if (address >= 0x03800000) {
		return &nds->arm7Wram[address & (SIZE_ARM7_WRAM - 1)];
	}
	switch (nds->wramControl & 3) {
	case 0:
		return &nds->arm7Wram[address & (SIZE_ARM7_WRAM - 1)];
	case 1:
		return &nds->sharedWram[address & 0x3FFF];
	case 2:
		return &nds->sharedWram[0x4000 + (address & 0x3FFF)];
	default:
		return &nds->sharedWram[address & 0x7FFF];
	}
}

static uint32_t gbaSlot7(const struct NDS* nds, uint32_t address, int size) {
	if (!(nds->io9.exmem & 0x80)) {
		return 0;
	}
	if (nds->dsiMode) {
		return size == 4 ? 0xFFFFFFFF : size == 2 ? 0xFFFF : 0xFF;
	}
	if ((address >> 24) >= 0x0A) {
		return size == 4 ? 0xFFFFFFFF : size == 2 ? 0xFFFF : 0xFF;
	}
	uint32_t half = (address >> 1) & 0xFFFF;
	if (size == 4) {
		return half | ((half + 1) & 0xFFFF) << 16;
	}
	return size == 2 ? half : (address & 1) ? half >> 8 : half & 0xFF;
}

uint32_t ndsRead7(struct NDS* nds, uint32_t address, int size) {
	address &= ~(uint32_t) (size - 1);
	switch (address >> 24) {
	case 0x00:
		if (nds->dsiMode && !(nds->dsi->scfgRom & 0x200)) {
			// The DSi BIOS, whose upper half can be switched off (SCFG_ROM bit8).
			if (address >= SIZE_DSI_BIOS || ((address & 0x8000) && (nds->dsi->scfgRom & 0x100))) {
				return 0;
			}
			return loadSized(&nds->dsi->bios7[address], size);
		}
		if (address < SIZE_BIOS7) {
			return loadSized(&nds->bios7[address], size);
		}
		return 0;
	case 0x02:
		return loadSized(&nds->main[address & nds->mainMask], size);
	case 0x03: {
		uint8_t* p = wram7(nds, address);
		return p ? loadSized(p, size) : 0;
	}
	case 0x04:
		return io7Read(nds, address, size);
	case 0x06:
		return vramRead(nds, nds->vramArm7, address & 0x3FFFF, size);
	case 0x08:
	case 0x09:
	case 0x0A:
		return gbaSlot7(nds, address, size);
	case 0x0C:
	case 0x0D:
		if (nds->dsiMode && nds->mainMask == SIZE_DSI_MAIN - 1) {
			return loadSized(&nds->main[address & nds->mainMask], size);
		}
		return 0;
	}
	return 0;
}

extern uint32_t ndsWatch;

void ndsWrite7(struct NDS* nds, uint32_t address, uint32_t value, int size) {
	address &= ~(uint32_t) (size - 1);
	if (ndsWatch && (address & ~3u) == ndsWatch) {
		fprintf(stderr, "watch: arm7 write %08x = %08x (%d) pc %08x frame %u\n", address, value, size, nds->arm7.r[15], nds->frame);
	}
	switch (address >> 24) {
	case 0x02:
		storeSized(&nds->main[address & nds->mainMask], value, size);
		return;
	case 0x03: {
		uint8_t* p = wram7(nds, address);
		if (p) {
			storeSized(p, value, size);
		}
		return;
	}
	case 0x0C:
	case 0x0D:
		if (nds->dsiMode && nds->mainMask == SIZE_DSI_MAIN - 1) {
			storeSized(&nds->main[address & nds->mainMask], value, size);
		}
		return;
	case 0x04:
		io7Write(nds, address, value, size);
		return;
	case 0x06:
		// VRAM given to the ARM7 takes byte writes too.
		vramWrite(nds, nds->vramArm7, address & 0x3FFFF, value, size);
		return;
	}
}

enum { R_MAIN, R_FAST, R_VRAM, R_SLOT };

static int region(uint32_t address) {
	switch (address >> 24) {
	case 0x02:
	case 0x0C:
	case 0x0D:
		return R_MAIN;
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

// [region][nonsequential, sequential][32, 16-bit], in bus cycles.
static const int codeCycles[4][2][2] = {
	{ { 9, 8 }, { 2, 1 } },
	{ { 1, 1 }, { 1, 1 } },
	{ { 2, 1 }, { 2, 1 } },
	{ { 16, 10 }, { 12, 6 } },
};
static const int dataCycles[4][2][2] = {
	{ { 10, 9 }, { 2, 1 } },
	{ { 1, 1 }, { 1, 1 } },
	{ { 2, 1 }, { 2, 1 } },
	{ { 15, 9 }, { 12, 6 } },
};

// What a DMA access costs, in bus cycles.
int arm7BusCycles(uint32_t address, int size, bool seq) {
	return dataCycles[region(address)][seq][size < 4];
}

static uint32_t fetch(struct NDS* nds, uint32_t address, bool thumb) {
	struct ArmCpu* cpu = &nds->arm7;
	cpu->time += 2 * codeCycles[region(address)][cpu->fetchSeq][thumb];
	cpu->fetchSeq = true;
	return ndsRead7(nds, address, thumb ? 2 : 4);
}

// Only code in the BIOS reads the BIOS: from its protected start when the PC is below BIOSPROT,
// from BIOSPROT up otherwise; anything else reads FFh ("DS Memory Control - BIOS").
static uint32_t biosSize7(const struct NDS* nds) {
	return nds->dsiMode && !(nds->dsi->scfgRom & 0x200) ? SIZE_DSI_BIOS : SIZE_BIOS7;
}

static bool biosReadable(const struct NDS* nds, uint32_t address) {
	uint32_t pc = nds->arm7.r[15];
	if (pc >= biosSize7(nds)) {
		return false;
	}
	return pc < nds->biosProtect || address >= nds->biosProtect;
}

static uint32_t cpuRead(struct NDS* nds, uint32_t address, int size, bool seq) {
	nds->arm7.time += 2 * dataCycles[region(address)][seq][size < 4];
	uint32_t value;
	if (address < biosSize7(nds) && !biosReadable(nds, address)) {
		value = 0xFFFFFFFF;
	} else {
		value = ndsRead7(nds, address, size);
	}
	if (size == 4 && (address & 3)) {
		unsigned rotate = (address & 3) * 8;
		value = value >> rotate | value << (32 - rotate);
	} else if (size == 2 && (address & 1)) {
		// A halfword from an odd address comes rotated ("ARM CPU Memory Alignments").
		value = (value >> 8) | (value << 24);
	} else if (size == 1) {
		value &= 0xFF;
	} else if (size == 2) {
		value &= 0xFFFF;
	}
	return value;
}

static void cpuWrite(struct NDS* nds, uint32_t address, uint32_t value, int size, bool seq) {
	nds->arm7.time += 2 * dataCycles[region(address)][seq][size < 4];
	ndsWrite7(nds, address, value, size);
}

static uint32_t codeAt(struct NDS* nds, uint32_t address, int size) {
	return ndsRead7(nds, address & ~(uint32_t) (size - 1), size);
}

// The NDS7 has no coprocessor but a disabled CP14, whose reads return the opcode fetched at $+8 and
// whose writes do nothing; the others are undefined ("ARM CP14 ICEbreaker").
static bool cp14Read(struct NDS* nds, uint32_t opcode, uint32_t* value) {
	if (((opcode >> 8) & 0xF) != 14) {
		return false;
	}
	*value = nds->arm7.prefetch[1];
	return true;
}

static bool cp14Write(struct NDS* nds, uint32_t opcode, uint32_t value) {
	(void) nds;
	(void) value;
	return ((opcode >> 8) & 0xF) == 14;
}

#define ARM(name) arm7_##name
#define ARM_COPROCESSOR 1
#define ARM_CTX struct NDS*
#define ARM_CPU_TYPE struct ArmCpu
#define ARM_CPU(nds) (&(nds)->arm7)
#define ARM_READ cpuRead
#define ARM_WRITE cpuWrite
#define ARM_FETCH fetch
#define ARM_IDLE(nds) ((void) ((nds)->arm7.time += 2))
#define ARM_CODE16(nds, address) codeAt(nds, address, 2)
#define ARM_CODE32(nds, address) codeAt(nds, address, 4)
#define ARM_JUMPED(nds, pc) ((void) 0)
#define ARM_FETCH_NEEDED(nds, pc, thumb) true
#define ARM_BLOCK_ADDRESS(nds, address) ((address) & ~3u)
#define ARM_IRQ_LINE(nds) ndsIrqLine7(nds)
#define ARM_IRQ_TAKEN(nds, pc) ((void) 0)
#define ARM_STEP_HOOK(nds) ndsStepHook(nds, &(nds)->arm7, 7)
#define ARM_DECODED(nds, address) (&(nds)->decoded7[((address) >> 1) & (DECODE_SLOTS - 1)])
#define ARM_STEP_TRAP(nds, pc) ((void) 0)
#define ARM_CP_READ cp14Read
#define ARM_CP_WRITE cp14Write
#include "arm-psr.inc"
#include "arm-flags.inc"
#include "arm-decode.inc"
#include "arm-step.inc"
#include "arm-run.inc"

void arm7Reset(struct NDS* nds, uint32_t entry) {
	struct ArmCpu* cpu = &nds->arm7;
	memset(cpu, 0, sizeof(*cpu));
	cpu->time = nds->now;
	cpu->mode = MODE_SYSTEM;
	cpu->cpsr = MODE_SYSTEM;
	cpu->bank[2][0] = 0x0380FF80;
	cpu->bank[3][0] = 0x0380FFC0;
	cpu->r[13] = 0x0380FD80;
	cpu->r[12] = entry;
	cpu->r[14] = entry;
	// Entered by BX: bit0 of the header's entry point selects THUMB ("BIOS Reset Functions").
	if (entry & 1) {
		cpu->cpsr |= 0x20;
	}
	cpu->r[15] = entry & ~1u;
	arm7_stepReload(nds);
}

void arm7Run(struct NDS* nds, int64_t until) {
	struct ArmCpu* cpu = &nds->arm7;
	if (cpu->time < nds->now) {
		cpu->time = nds->now;
	}
	while (cpu->time < until) {
		if (cpu->halted) {
			cpu->time = until;
			break;
		}
		arm7_stepInstruction(nds);
	}
}
