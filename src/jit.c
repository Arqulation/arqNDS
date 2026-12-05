/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 * Licensed under the GNU General Public License, version 2 or (at your option) any later version: see LICENSE. */
#include "jit.h"

#include "nds.h"

#include "arm.h"

#include <stdlib.h>
#include <string.h>

// Blocks: from an address to the first instruction that leaves or changes the CPU's state (the
// decoder's ARM(instEndsBlock)), at most MAX_INSTS, and never past the end of a 4K page, so each
// block is in one code page.

enum {
	MAX_INSTS = 64,
	TABLE_BITS = 16,
	MAX_BLOCKS = 1 << 16,
	MAX_POOL = 1 << 20,
};

struct JitInst {
	struct Inst in;
	// The fetch's cycles.
	int cost;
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
};

struct JitCore {
	struct JitCpu ops;
	struct Block* blocks;
	uint32_t blockCount;
	struct JitInst* pool;
	uint32_t poolUsed;
	// Block index + 1 by hashed key, 0 for none.
	uint32_t table[1 << TABLE_BITS];
};

// Per code page, the blocks compiled from it: core in bit 31, block index below.
struct PageBlocks {
	uint32_t* list;
	uint32_t count;
	uint32_t capacity;
};

struct Jit {
	struct JitCore core[2];
	struct PageBlocks pages[CODE_PAGES];
	// A block of one instruction, for code that isn't kept (VRAM, I/O).
	struct Block once;
	struct JitInst onceInst;
};

// Bit n is set when the condition passes for NZCV = n.
static uint16_t condPasses[16];

static void condTable(void) {
	for (int cond = 0; cond < 16; ++cond) {
		uint16_t mask = 0;
		for (int f = 0; f < 16; ++f) {
			bool n = f & 8, z = f & 4, c = f & 2, v = f & 1;
			bool pass;
			switch (cond) {
			case 0x0: pass = z; break;
			case 0x1: pass = !z; break;
			case 0x2: pass = c; break;
			case 0x3: pass = !c; break;
			case 0x4: pass = n; break;
			case 0x5: pass = !n; break;
			case 0x6: pass = v; break;
			case 0x7: pass = !v; break;
			case 0x8: pass = c && !z; break;
			case 0x9: pass = !c || z; break;
			case 0xA: pass = n == v; break;
			case 0xB: pass = n != v; break;
			case 0xC: pass = !z && n == v; break;
			case 0xD: pass = z || n != v; break;
			case 0xE: pass = true; break;
			default: pass = false; break;
			}
			if (pass) {
				mask |= (uint16_t) (1u << f);
			}
		}
		condPasses[cond] = mask;
	}
}

static bool passes(uint32_t cpsr, int cond) {
	return (condPasses[cond] >> (cpsr >> 28)) & 1;
}

bool jitCreate(struct NDS* nds) {
	struct Jit* j = calloc(1, sizeof(struct Jit));
	if (!j) {
		return false;
	}
	condTable();
	arm9JitCpu(&j->core[0].ops);
	arm7JitCpu(&j->core[1].ops);
	for (int i = 0; i < 2; ++i) {
		j->core[i].blocks = calloc(MAX_BLOCKS, sizeof(struct Block));
		j->core[i].pool = calloc(MAX_POOL, sizeof(struct JitInst));
		if (!j->core[i].blocks || !j->core[i].pool) {
			nds->jit = j;
			jitDestroy(nds);
			return false;
		}
	}
	nds->jit = j;
	jitFlush(nds);
	return true;
}

void jitDestroy(struct NDS* nds) {
	struct Jit* j = nds->jit;
	if (!j) {
		return;
	}
	for (int i = 0; i < 2; ++i) {
		free(j->core[i].blocks);
		free(j->core[i].pool);
	}
	for (int p = 0; p < CODE_PAGES; ++p) {
		free(j->pages[p].list);
	}
	free(j);
	nds->jit = NULL;
	memset(nds->codePages, 0, sizeof(nds->codePages));
}

void jitFlush(struct NDS* nds) {
	struct Jit* j = nds->jit;
	for (int i = 0; i < 2; ++i) {
		struct JitCore* c = &j->core[i];
		c->blockCount = 0;
		c->poolUsed = 0;
		memset(c->table, 0, sizeof(c->table));
	}
	for (int p = 0; p < CODE_PAGES; ++p) {
		j->pages[p].count = 0;
	}
	memset(nds->codePages, 0, sizeof(nds->codePages));
}

static uint32_t slot(uint32_t key) {
	return ((key >> 1) ^ (key >> (TABLE_BITS + 1))) & ((1u << TABLE_BITS) - 1);
}

static void addToPage(struct NDS* nds, int page, uint32_t entry) {
	struct PageBlocks* p = &nds->jit->pages[page];
	if (p->count == p->capacity) {
		uint32_t capacity = p->capacity ? p->capacity * 2 : 16;
		uint32_t* list = realloc(p->list, capacity * sizeof(uint32_t));
		if (!list) {
			return;
		}
		p->list = list;
		p->capacity = capacity;
	}
	p->list[p->count++] = entry;
	nds->codePages[page] = 1;
}

void jitInvalidate(struct NDS* nds, int page, uint32_t offset) {
	struct Jit* j = nds->jit;
	if (!j) {
		return;
	}
	struct PageBlocks* p = &j->pages[page];
	for (uint32_t i = 0; i < p->count;) {
		uint32_t const entry = p->list[i];
		struct Block* b = &j->core[entry >> 31].blocks[entry & 0x7FFFFFFF];
		if (offset < b->end && offset + 4 > b->start) {
			b->valid = false;
			p->list[i] = p->list[--p->count];
		} else {
			++i;
		}
	}
	if (!p->count) {
		nds->codePages[page] = 0;
	}
}

static struct Block* compile(struct NDS* nds, int core, uint32_t address, bool thumb) {
	struct Jit* j = nds->jit;
	struct JitCore* c = &j->core[core];
	int const page = c->ops.codePage(nds, address);
	uint32_t const width = thumb ? 2 : 4;
	if (page == CODE_NONE) {
		struct JitInst* ji = &j->onceInst;
		uint32_t const opcode = c->ops.code(nds, address, thumb);
		if (thumb) {
			c->ops.decodeThumb(&ji->in, address, (uint16_t) opcode);
		} else {
			c->ops.decodeArm(&ji->in, address, opcode);
		}
		ji->cost = c->ops.codeCost(nds, address, thumb);
		j->once.count = 1;
		j->once.first = 0;
		return &j->once;
	}
	if (c->blockCount == MAX_BLOCKS || c->poolUsed + MAX_INSTS > MAX_POOL) {
		jitFlush(nds);
	}
	uint32_t const first = c->poolUsed;
	uint32_t at = address;
	int count = 0;
	for (;;) {
		struct JitInst* ji = &c->pool[first + count];
		uint32_t const opcode = c->ops.code(nds, at, thumb);
		if (thumb) {
			c->ops.decodeThumb(&ji->in, at, (uint16_t) opcode);
		} else {
			c->ops.decodeArm(&ji->in, at, opcode);
		}
		ji->cost = c->ops.codeCost(nds, at, thumb);
		++count;
		at += width;
		if (c->ops.endsBlock(&ji->in) || count == MAX_INSTS || !(at & 0xFFF)) {
			break;
		}
	}
	c->poolUsed += (uint32_t) count;
	uint32_t const index = c->blockCount++;
	struct Block* b = &c->blocks[index];
	b->key = address | thumb;
	b->page = page;
	b->start = (uint16_t) (address & 0xFFF);
	b->end = (uint16_t) (((at - 1) & 0xFFF) + 1);
	b->count = (uint16_t) count;
	b->valid = true;
	b->first = first;
	c->table[slot(b->key)] = index + 1;
	if (page >= 0) {
		addToPage(nds, page, (uint32_t) core << 31 | index);
	}
	return b;
}

static void runBlock(struct NDS* nds, struct JitCore* c, struct ArmCpu* cpu, const struct Block* b, const struct JitInst* insts) {
	uint32_t const ahead = (cpu->cpsr & PSR_T) ? 4 : 8;
	for (int i = 0; i < b->count; ++i) {
		const struct JitInst* ji = &insts[i];
		cpu->time += ji->cost;
		uint32_t const pc = ji->in.address + ahead;
		cpu->r[15] = pc;
		if (ji->in.cond == COND_AL || passes(cpu->cpsr, ji->in.cond)) {
			c->ops.execute(nds, &ji->in);
			if (cpu->r[15] != pc || nds->jitExit) {
				nds->jitExit = false;
				return;
			}
		}
	}
}

void jitRun(struct NDS* nds, int which, int64_t until) {
	struct Jit* j = nds->jit;
	int const core = which == 7;
	struct JitCore* c = &j->core[core];
	struct ArmCpu* cpu = c->ops.cpu(nds);
	if (cpu->time < nds->now) {
		cpu->time = nds->now;
	}
	while (cpu->time < until) {
		if (cpu->halted) {
			cpu->time = until;
			break;
		}
		if (!(cpu->cpsr & PSR_I) && c->ops.irqLine(nds)) {
			c->ops.takeIrq(nds);
		}
		bool const thumb = cpu->cpsr & PSR_T;
		uint32_t const address = (cpu->r[15] - (thumb ? 2 : 4)) & ~(thumb ? 1u : 3u);
		uint32_t const key = address | thumb;
		uint32_t const index = c->table[slot(key)];
		struct Block* b = index ? &c->blocks[index - 1] : NULL;
		if (!b || b->key != key || !b->valid) {
			b = compile(nds, core, address, thumb);
		}
		runBlock(nds, c, cpu, b, b == &j->once ? &j->onceInst : &c->pool[b->first]);
	}
}
