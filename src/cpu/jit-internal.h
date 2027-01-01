/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 * Licensed under the GNU General Public License, version 2 or (at your option) any later version: see LICENSE. */
#ifndef ARQ_NDS_JIT_INTERNAL_H
#define ARQ_NDS_JIT_INTERNAL_H

#include "arm.h"
#include "jit.h"
#include "nds.h"

#include <stddef.h>

// The recompiler's own structures (blocks, links, code pages, reading loops) and what jit.c and the
// backends share.

enum {
	MAX_INSTS = 64,
	MAX_BLOCKS = 1 << 16,
	MAX_POOL = 1 << 20,
	// The block interpreter's operations, and how many an instruction can take.
	MAX_PLAIN = 2 * MAX_POOL,
	PLAIN_EACH = 5,
	// The code memory, the backend's shared routines first and blocks after them. A block takes at
	// most BLOCK_ROOM; with less left, the code memory is emptied. 32 MiB on a 32-bit host, as far
	// as a 32-bit ARM branch reaches.
	CODE_SIZE = (UINTPTR_MAX > 0xFFFFFFFFu ? 64 : 32) << 20,
	BLOCK_ROOM = 64 << 10,
	MAX_LINKS = 4,
};

struct JitInst {
	struct Inst in;
	// The fetch's cycles.
	int cost;
};

// An instruction as the block interpreter's loop runs it (plain.inc): what it does, its registers and
// its constant, which of the block's instructions it is, and the fetches' cycles from the block's
// start up to its own.
//
// Before a block's first is its head, which isn't run: the block's index in link, its key in imm,
// whether it's still valid in before and whether it's a reading loop in at. What goes on to another
// block keeps where that one's head is (an index in JitCore.plain, 0 for none yet): then all that going
// there takes is beside the operations it runs next.
struct PlainOp {
	// Where in plainRun it's run (while the operations are worked out: its kind).
	int32_t run;
	union {
		struct {
			uint8_t rd, rn, rm, shift;
		};
		uint32_t link;
	};
	uint32_t imm;
	uint16_t before;
	uint8_t at;
	// Its kind, 255 for the ones past that.
	uint8_t kind;
};

// Fast memory for compiled code: per CPU, a table of 2^20 entries for reads and another for writes
// right after it, each the host address of a 4K page minus its guest address, or 0 where the access
// has to go through the bus (I/O, VRAM, the BIOS, and writes to pages blocks were compiled from).
enum { PAGE_ENTRIES = 1 << 20 };
// The cost of each such access (jit.h): ARM9 cycles for the ARM9, two for a bus cycle on the ARM7.
enum { FAST_COST9 = 1, FAST_COST7 = 2 };

// For compiled code's indirect jumps: per core, by jitSlot of the key, the key and its block's code
// (NULL for none).
struct JitEntry {
	uint32_t key;
	uint32_t unused;
	uint8_t* entry;
};

enum { JIT_TABLE_BITS = 16 };

enum { JIT_HASH = 0x9E3779B1u };

// Keys combine the address with the instruction set: bit 0 is set for Thumb.
static inline uint32_t jitSlot(uint32_t key) {
	return (key * JIT_HASH) >> (32 - JIT_TABLE_BITS);
}

// A loop that only reads: a block ending in a branch back to its start, with loads and register
// operations alone. When the registers it writes (and the flags) come out of a pass as they came
// out of the one before, nothing changes until the slice ends, so the CPU's time goes there.
struct JitIdle {
	// Registers written (bit 16 for the flags), and the values after the last pass.
	uint32_t written;
	bool valid;
	uint32_t regs[17];
};

// A place where a block goes on to another, by key, to be pointed at that block's code.
struct JitLink {
	uint32_t key;
	uint8_t* site;
};

struct Block {
	// The address, with bit 0 set for Thumb.
	uint32_t key;
	int page;
	// The bytes of the page it was compiled from.
	uint16_t start, end;
	uint16_t count;
	bool valid;
	uint32_t first;
	// For the block interpreter: its head, with its operations after it.
	struct PlainOp* plain;
	// Its code, and the jump near its start that a change to the code it came from points at
	// leave, which sets r15 to the block's address and goes back to the run loop.
	uint8_t* entry;
	uint8_t* guard;
	uint8_t* leave;
	// The next block (index + 1) in the same slot of the table, 0 for none.
	uint32_t next;
	bool isIdle;
	struct JitIdle idle;
	// The CPU's mode as the block was compiled (its code checks it where it matters).
	uint8_t mode;
};

// Where blocks go on to a key, so the sites can be pointed at its block when it's compiled.
struct LinkSites {
	uint32_t key;
	bool used;
	uint32_t count, capacity;
	uint8_t** sites;
};

struct PlainNear {
	uint32_t key, link;
};

enum { PLAIN_NEAR_BITS = 10 };

static inline uint32_t plainNear(uint32_t key) {
	return (key ^ key >> PLAIN_NEAR_BITS) & ((1u << PLAIN_NEAR_BITS) - 1);
}

struct JitCore {
	struct JitCpu ops;
	struct Block* blocks;
	uint32_t blockCount;
	struct JitInst* pool;
	uint32_t poolUsed;
	// Without a backend, the blocks' operations.
	struct PlainOp* plain;
	uint32_t plainUsed;
	const int32_t* plainAt;
	// Block index + 1 by jitSlot of the key, 0 for none; blocks in the same slot are chained.
	uint32_t table[1 << JIT_TABLE_BITS];
	struct LinkSites* links;
	uint32_t linksUsed;
	struct JitEntry* entries;
	// Reads, then writes (PAGE_ENTRIES each).
	uintptr_t* pages;
	// The backend's way in from C, which runs compiled code from entry until it leaves, and its
	// shared routines for this core: the CPU's registers, time and flags out of and back into the
	// host's, the flags alone, the way out (with r15 set; exitIo also clears jitExit), the jump to
	// the block for a new r15 (in a host register, or the CPU's), and the memory accesses by
	// jit-compile.h's MemKind, and the shifts by a register, by shift type.
	void (*enter)(struct NDS*, const uint8_t* entry);
	uint8_t* spill;
	uint8_t* reload;
	uint8_t* flagsOut;
	uint8_t* flagsIn;
	uint8_t* exit;
	uint8_t* exitIo;
	uint8_t* dispatch;
	uint8_t* dispatchCpu;
	uint8_t* mem[8];
	uint8_t* shift[4];
	// Where the heads of blocks lately gone on to are, by plainNear of their keys, and of the one the
	// last slice ended before: the whole table is too large to stay in a small processor's cache.
	struct PlainNear* near;
	uint32_t plainNext;
};

// Per code page, the blocks compiled from it: core in bit 31, block index below; and the bytes they
// span, so a write elsewhere in the page is let through at once.
struct PageBlocks {
	uint32_t* list;
	uint32_t count;
	uint32_t capacity;
	uint16_t start, end;
};

// The guest pages each code page shows at, for turning their fast writes off and on.
struct Aliases {
	uint32_t* list;
	uint32_t count, capacity;
};

struct Jit {
	// Whether a backend compiles: without one (NDS_JIT=0, or a host none is written for), the block
	// interpreter runs every block.
	bool compiles;
	// The code memory: shared routines from code, blocks from codeStart, the next block at codeNext.
	uint8_t* code;
	uint8_t* codeStart;
	uint8_t* codeNext;
	uint8_t* codeEnd;
	struct Aliases aliases[CODE_ALL_PAGES];
	// The DTCM's pages when they were mapped above 4000000h, to clear them again.
	uint32_t dtcmFirst, dtcmCount;
	// The memory map the blocks and tables were made for.
	uint32_t map[9];
	// The flushes for a changed map this frame. Past MAP_CHANGES the map isn't followed until the next
	// frame: both cores run an instruction at a time, keeping nothing.
	int mapChanges;
	bool uncached;
	// That, or the block interpreter: the one test that compiled code's run loop makes for both.
	bool apart;
	struct JitCore core[2];
	struct PageBlocks pages[CODE_ALL_PAGES];
	// A block of one instruction, for code that isn't kept (VRAM, I/O).
	struct Block once;
	struct JitInst onceInst;
};

// A core's CPU, as an offset in struct NDS.
static inline size_t jitCpuOffset(int core) {
	return core ? offsetof(struct NDS, arm7) : offsetof(struct NDS, arm9);
}

// The valid block for a key, or NULL.
struct Block* jitFind(struct JitCore*, uint32_t key);

// The head of the valid block for a key, as an index in JitCore.plain, or 0.
static inline uint32_t plainFind(struct JitCore* c, uint32_t key) {
	struct PlainNear* const near = &c->near[plainNear(key)];
	if (near->link && near->key == key && c->plain[near->link].before) {
		return near->link;
	}
	const struct Block* const b = jitFind(c, key);
	if (!b) {
		return 0;
	}
	near->key = key;
	near->link = (uint32_t) (b->plain - c->plain);
	return near->link;
}

// With NDS_PERFMAP set, names generated code for perf in /tmp/perf-<pid>.map.
void jitNameCode(const void* start, const void* end, const char* name);

// Backend.

// Emits the shared routines at the start of the code memory and sets codeStart past them, and each
// core's enter; false when this host has no backend.
bool backendInit(struct Jit*);
// Compiles a block at codeNext and moves codeNext past it: fills in the block's entry, guard and
// leave, and its jumps on to other blocks (each leaving through the backend's way out until linked).
// False when the code didn't fit.
bool backendCompile(struct Jit*, int core, struct Block*, const struct JitInst*, struct JitLink* links, int* linkCount);
// Points the jump at site somewhere else: how blocks are linked, and how a changed block's guard is
// sent to its way out.
void backendPatchJump(uint8_t* site, const void* target);

#endif
