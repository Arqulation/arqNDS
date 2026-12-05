/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 * Licensed under the GNU General Public License, version 2 or (at your option) any later version: see LICENSE. */
#ifndef ARQ_NDS_JIT_H
#define ARQ_NDS_JIT_H

#include <stdbool.h>
#include <stdint.h>

struct NDS;
struct Inst;

// Fast mode: both CPUs run blocks of instructions, compiled once and run again until the memory they
// came from is written. Time and interrupts are looked at between blocks, and each instruction costs
// a fixed number of cycles for its fetch plus a fixed number per data access by region, instead of
// the exact bus and cache timing.

// The memory that code runs from, in 4K pages, so a write can find the blocks compiled from it.
enum {
	CODE_MAIN = 0,
	CODE_SHARED = CODE_MAIN + ((16 << 20) >> 12),
	CODE_WRAM7 = CODE_SHARED + ((32 << 10) >> 12),
	CODE_ITCM = CODE_WRAM7 + ((64 << 10) >> 12),
	CODE_PAGES = CODE_ITCM + ((32 << 10) >> 12),
	// Code that is never written (the BIOSes), and code that isn't compiled (VRAM, I/O).
	CODE_FIXED = -2,
	CODE_NONE = -1,
};

// What jit.c needs from each CPU.
struct JitCpu {
	struct ArmCpu* (*cpu)(struct NDS*);
	void (*decodeArm)(struct Inst*, uint32_t address, uint32_t opcode);
	void (*decodeThumb)(struct Inst*, uint32_t address, uint16_t opcode);
	// Runs a decoded instruction with Fast mode's memory and costs.
	void (*execute)(struct NDS*, const struct Inst*);
	void (*takeIrq)(struct NDS*);
	bool (*irqLine)(const struct NDS*);
	bool (*endsBlock)(const struct Inst*);
	// The code at an address, its fetch cost, and its page (or CODE_FIXED, CODE_NONE).
	uint32_t (*code)(struct NDS*, uint32_t address, bool thumb);
	int (*codeCost)(struct NDS*, uint32_t address, bool thumb);
	int (*codePage)(struct NDS*, uint32_t address);
};

void arm9JitCpu(struct JitCpu*);
void arm7JitCpu(struct JitCpu*);

bool jitCreate(struct NDS*);
void jitDestroy(struct NDS*);
// Drops every block: at reset, and when the memory a CPU's addresses lead to changes.
void jitFlush(struct NDS*);
void jitRun(struct NDS*, int cpu, int64_t until);
// A write landed in a page blocks were compiled from (offset within the page).
void jitInvalidate(struct NDS*, int page, uint32_t offset);

#endif
