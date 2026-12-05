/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 * Licensed under the GNU General Public License, version 2 or (at your option) any later version: see LICENSE. */
#ifndef ARQ_NDS_JIT_INTERNAL_H
#define ARQ_NDS_JIT_INTERNAL_H

#include "arm.h"
#include "jit.h"

// Between jit.c and the code generators.

struct JitInst {
	struct Inst in;
	// The fetch's cycles.
	int cost;
};

// A host function for a block: runs it with the CPU's registers in its struct, and leaves time,
// r15 and the CPSR as the block interpreter in jit.c would.
typedef void (*JitCode)(struct NDS*);

// A place where a block goes on to another, by key, to be pointed at that block's code.
struct JitLink {
	uint32_t key;
	uint8_t* site;
};

enum { MAX_LINKS = 4 };

// A loop that only reads: a block ending in a branch back to its start, with loads and register
// operations alone. When the registers it writes (and the flags) come out of a pass as they came
// out of the one before, nothing changes until the slice ends, so the CPU's time goes there.
struct JitIdle {
	// Registers written (bit 16 for the CPSR), and the values after the last pass.
	uint32_t written;
	bool valid;
	uint32_t regs[17];
};

// What a block's code is compiled from and for.
struct JitBlockCode {
	const struct JitInst* insts;
	int count;
	// The block's address and whether it still holds (the code leaves when it doesn't).
	uint32_t address;
	const bool* valid;
	// Not NULL for a reading loop.
	struct JitIdle* idle;
	// Out: the entry, the entry from another block, and where it may go on.
	JitCode entry;
	uint8_t* linked;
	struct JitLink links[MAX_LINKS];
	int linkCount;
};

// Fast memory for compiled code: per CPU, a table of 2^20 entries for reads and another for writes
// right after it, each the host address of a 4K page minus its guest address, or 0 where the access
// has to go through the bus (I/O, VRAM, the BIOS, and writes to pages blocks were compiled from).
enum { PAGE_ENTRIES = 1 << 20 };
// The cost of each such access (jit.h): ARM9 cycles for the ARM9, two for a bus cycle on the ARM7.
enum { FAST_COST9 = 1, FAST_COST7 = 2 };

// For compiled code's indirect jumps: per core, by the dispatcher's hash of the key, the key and
// where its block's code takes over from another block (NULL for none).
struct JitEntry {
	uint32_t key;
	uint32_t unused;
	uint8_t* linked;
};

enum { JIT_TABLE_BITS = 16 };

enum { JIT_HASH = 0x9E3779B1u };

static inline uint32_t jitSlot(uint32_t key) {
	return (key * JIT_HASH) >> (32 - JIT_TABLE_BITS);
}

struct X64;
struct X64* x64Create(void);
void x64Destroy(struct X64*);
void x64Flush(struct X64*);
// False when the code buffer is full.
bool x64Compile(struct X64*, struct NDS*, int core, const struct JitCpu* ops, struct JitBlockCode* block, uintptr_t* pages, struct JitEntry* entries);
void x64Link(uint8_t* site, uint8_t* target);

#endif
