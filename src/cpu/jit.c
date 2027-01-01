/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 * Licensed under the GNU General Public License, version 2 or (at your option) any later version: see LICENSE. */
#include "jit.h"

#include "nds.h"

#include "jit-internal.h"

#include "dsi.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

// Blocks: from an address to the first instruction that leaves or changes the CPU's state (the
// decoder's ARM(instEndsBlock)), and never past a multiple of MAX_INSTS instructions' bytes (so never
// past the end of a 4K page either, and each block is in one code page). Where a block ends depends on
// the code alone, not on where compiling began: interrupts are taken between blocks, so a run that
// starts with nothing compiled (after a save state is loaded) takes them where a run that compiled
// the same code earlier does. A backend (x64/backend.c, a64/backend.c) compiles them; without one,
// the block interpreter runs them, and its results are what compiled code must match: runBlock here an
// instruction at a time, or plain.inc's loop, which does the same faster.

enum { TABLE_BITS = JIT_TABLE_BITS };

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

static FILE* perfMap;

void jitNameCode(const void* start, const void* end, const char* name) {
	if (perfMap && end > start) {
		fprintf(perfMap, "%lx %lx %s\n", (unsigned long) (uintptr_t) start, (unsigned long) ((const uint8_t*) end - (const uint8_t*) start), name);
		fflush(perfMap);
	}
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
		j->core[i].links = calloc(1u << TABLE_BITS, sizeof(struct LinkSites));
		j->core[i].entries = calloc(1u << TABLE_BITS, sizeof(struct JitEntry));
		j->core[i].pages = calloc(2 * (size_t) PAGE_ENTRIES, sizeof(uintptr_t));
		if (!j->core[i].blocks || !j->core[i].pool || !j->core[i].links || !j->core[i].entries || !j->core[i].pages) {
			nds->jit = j;
			jitDestroy(nds);
			return false;
		}
	}
	if (getenv("NDS_PERFMAP") && !perfMap) {
		char name[64];
		snprintf(name, sizeof(name), "/tmp/perf-%d.map", (int) getpid());
		perfMap = fopen(name, "w");
	}
	const char* env = getenv("NDS_JIT");
	if (!env || atoi(env) != 0) {
		void* code = mmap(NULL, CODE_SIZE, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
		if (code != MAP_FAILED) {
			j->code = code;
			j->codeEnd = j->code + CODE_SIZE;
			j->compiles = backendInit(j);
		}
	}
	nds->jit = j;
	// (NDS_PLAIN=0 has runBlock run every block; without the memory it does too)
	const char* plain = getenv("NDS_PLAIN");
	for (int i = 0; i < 2 && !j->compiles && (!plain || atoi(plain) != 0); ++i) {
		j->core[i].plain = calloc(MAX_PLAIN, sizeof(struct PlainOp));
		j->core[i].near = calloc(1u << PLAIN_NEAR_BITS, sizeof(struct PlainNear));
		if (!j->core[i].near) {
			free(j->core[i].plain);
			j->core[i].plain = NULL;
		}
		j->core[i].ops.plainRun(nds, &j->core[i], NULL, 0);
	}
	jitFlush(nds);
	return true;
}

void jitDestroy(struct NDS* nds) {
	struct Jit* j = nds->jit;
	if (!j) {
		return;
	}
	if (j->code) {
		munmap(j->code, CODE_SIZE);
	}
	for (int i = 0; i < 2; ++i) {
		free(j->core[i].blocks);
		free(j->core[i].pool);
		if (j->core[i].links) {
			for (uint32_t k = 0; k < (1u << TABLE_BITS); ++k) {
				free(j->core[i].links[k].sites);
			}
		}
		free(j->core[i].links);
		free(j->core[i].entries);
		free(j->core[i].pages);
		free(j->core[i].plain);
		free(j->core[i].near);
	}
	for (int p = 0; p < CODE_ALL_PAGES; ++p) {
		free(j->aliases[p].list);
	}
	for (int p = 0; p < CODE_ALL_PAGES; ++p) {
		free(j->pages[p].list);
	}
	free(j);
	nds->jit = NULL;
	memset(nds->codePages, 0, sizeof(nds->codePages));
}

// The host page behind a guest page for compiled code's fast path, or NULL; *page is its code page.
static uint8_t* hostPage(struct NDS* nds, int core, uint32_t address, bool write, int* page) {
	*page = CODE_NONE;
	if (core == 0) {
		struct Cp15* c = &nds->cp15;
		if (c->itcmOn && address < c->itcmEnd) {
			if (c->itcmEnd < 0x1000) {
				return NULL;
			}
			if (write || c->itcmReadable) {
				*page = CODE_ITCM + (int) ((address & (SIZE_ITCM - 1)) >> 12);
				return nds->itcm + (address & (SIZE_ITCM - 1) & ~0xFFFu);
			}
		}
		if (c->dtcmOn && (address & c->dtcmMask) == c->dtcmBase) {
			if (~c->dtcmMask + 1 < 0x1000) {
				return NULL;
			}
			if (write || c->dtcmReadable) {
				return nds->dtcm + (address & (SIZE_DTCM - 1) & ~0xFFFu);
			}
		}
		if ((address >> 24) == 0x02) {
			*page = CODE_MAIN + (int) ((address & nds->mainMask) >> 12);
			return nds->main + (address & nds->mainMask & ~0xFFFu);
		}
		if ((address >> 24) == 0x03 && !nds->dsiMode) {
			uint32_t const w = nds->wramControl & 3;
			if (w == 3) {
				return NULL;
			}
			uint32_t const at = w == 0 ? (address & 0x7FFF) : w == 1 ? 0x4000 + (address & 0x3FFF) : (address & 0x3FFF);
			*page = CODE_SHARED + (int) (at >> 12);
			return nds->sharedWram + (at & ~0xFFFu);
		}
		return NULL;
	}
	if ((address >> 24) == 0x02) {
		*page = CODE_MAIN + (int) ((address & nds->mainMask) >> 12);
		return nds->main + (address & nds->mainMask & ~0xFFFu);
	}
	if ((address >> 24) == 0x03 && !(nds->dsiMode && address < 0x03800000)) {
		uint32_t const w = nds->wramControl & 3;
		if (address >= 0x03800000 || w == 0) {
			*page = CODE_WRAM7 + (int) ((address & (SIZE_ARM7_WRAM - 1)) >> 12);
			return nds->arm7Wram + (address & (SIZE_ARM7_WRAM - 1) & ~0xFFFu);
		}
		uint32_t const at = w == 1 ? (address & 0x3FFF) : w == 2 ? 0x4000 + (address & 0x3FFF) : (address & 0x7FFF);
		*page = CODE_SHARED + (int) (at >> 12);
		return nds->sharedWram + (at & ~0xFFFu);
	}
	return NULL;
}

static void addAlias(struct Aliases* a, uint32_t entry) {
	if (a->count == a->capacity) {
		uint32_t capacity = a->capacity ? a->capacity * 2 : 8;
		uint32_t* list = realloc(a->list, capacity * sizeof(uint32_t));
		if (!list) {
			return;
		}
		a->list = list;
		a->capacity = capacity;
	}
	a->list[a->count++] = entry;
}

static void mapPage(struct NDS* nds, int core, uint32_t vpage) {
	struct Jit* j = nds->jit;
	uint32_t const address = vpage << 12;
	int page;
	uint8_t* r = hostPage(nds, core, address, false, &page);
	j->core[core].pages[vpage] = r ? (uintptr_t) r - address : 0;
	uint8_t* w = hostPage(nds, core, address, true, &page);
	j->core[core].pages[PAGE_ENTRIES + vpage] = w && !(page >= 0 && nds->codePages[page]) ? (uintptr_t) w - address : 0;
	if (w && page >= 0) {
		addAlias(&j->aliases[page], (uint32_t) core << 31 | vpage);
	}
}

// Fills both cores' tables from the memory map as it stands.
static void mapAll(struct NDS* nds) {
	struct Jit* j = nds->jit;
	for (int p = 0; p < CODE_ALL_PAGES; ++p) {
		j->aliases[p].count = 0;
	}
	for (uint32_t v = j->dtcmFirst; v < j->dtcmFirst + j->dtcmCount; ++v) {
		j->core[0].pages[v] = 0;
		j->core[0].pages[PAGE_ENTRIES + v] = 0;
	}
	j->dtcmCount = 0;
	for (int core = 0; core < 2; ++core) {
		for (uint32_t v = 0; v < (0x04000000u >> 12); ++v) {
			mapPage(nds, core, v);
		}
	}
	struct Cp15* c = &nds->cp15;
	uint32_t const size = ~c->dtcmMask + 1;
	if (c->dtcmOn && c->dtcmBase >= 0x04000000 && size >= 0x1000) {
		j->dtcmFirst = c->dtcmBase >> 12;
		j->dtcmCount = size >> 12;
		for (uint32_t v = j->dtcmFirst; v < j->dtcmFirst + j->dtcmCount; ++v) {
			mapPage(nds, 0, v);
		}
	}
}

// A code page got its first block or lost its last: its fast writes go off or on.
static void codePageChanged(struct NDS* nds, int page) {
	struct Jit* j = nds->jit;
	struct Aliases* a = &j->aliases[page];
	for (uint32_t i = 0; i < a->count; ++i) {
		int const core = (int) (a->list[i] >> 31);
		uint32_t const vpage = a->list[i] & 0x7FFFFFFF;
		uint32_t const address = vpage << 12;
		int p;
		uint8_t* w = hostPage(nds, core, address, true, &p);
		j->core[core].pages[PAGE_ENTRIES + vpage] = w && !nds->codePages[page] ? (uintptr_t) w - address : 0;
	}
}

static void currentMap(const struct NDS* nds, uint32_t* map) {
	const struct Cp15* c = &nds->cp15;
	map[0] = c->itcmOn | c->itcmReadable << 1 | c->dtcmOn << 2 | c->dtcmReadable << 3;
	map[1] = c->itcmEnd;
	map[2] = c->dtcmBase;
	map[3] = c->dtcmMask;
	map[4] = nds->wramControl;
	map[5] = nds->mainMask;
	map[6] = nds->dsiMode;
	// VRAM banks C and D where given to the ARM7 (their code pages, CODE_VRAM7).
	uint8_t const vc = nds->vramControl[2], vd = nds->vramControl[3];
	map[8] = ((vc & 0x87) == 0x82 ? vc : 0) | ((vd & 0x87) == 0x82 ? vd : 0) << 8;
	// What the ARM9's fetch costs come from (jitCodeCost, priced as blocks are compiled): the
	// protection unit's regions and which of them the instruction cache holds.
	uint32_t h = 2166136261u;
	uint32_t const words[] = { c->control & 0x1001, c->codeCachable, c->region[0], c->region[1], c->region[2], c->region[3], c->region[4], c->region[5], c->region[6], c->region[7] };
	for (size_t i = 0; i < sizeof(words) / sizeof(words[0]); ++i) {
		h = (h ^ words[i]) * 16777619u;
	}
	map[7] = h;
}

// Games move the TCMs and the protection unit's regions a few times as they start. Code gone wrong can
// do it on every pass of a short loop, and a flush each time makes a frame take minutes.
enum { MAP_CHANGES = 64 };

void jitMemoryChanged(struct NDS* nds) {
	uint32_t map[9];
	currentMap(nds, map);
	struct Jit* j = nds->jit;
	if (!j->uncached && memcmp(map, j->map, sizeof(map))) {
		if (++j->mapChanges > MAP_CHANGES) {
			j->uncached = j->apart = true;
		} else {
			jitFlush(nds);
		}
		nds->jitExit = true;
	}
}

void jitFrame(struct NDS* nds) {
	struct Jit* j = nds->jit;
	j->mapChanges = 0;
	if (j->uncached) {
		jitFlush(nds);
	}
}

void jitFlush(struct NDS* nds) {
	struct Jit* j = nds->jit;
	for (int i = 0; i < 2; ++i) {
		struct JitCore* c = &j->core[i];
		c->blockCount = 0;
		c->poolUsed = 0;
		// (0 is no block's)
		c->plainUsed = 1;
		c->plainNext = 0;
		if (c->near) {
			memset(c->near, 0, sizeof(*c->near) << PLAIN_NEAR_BITS);
		}
		memset(c->table, 0, sizeof(c->table));
		memset(c->entries, 0, sizeof(struct JitEntry) << TABLE_BITS);
		for (uint32_t k = 0; k < (1u << TABLE_BITS); ++k) {
			c->links[k].used = false;
			c->links[k].count = 0;
		}
		c->linksUsed = 0;
	}
	for (int p = 0; p < CODE_ALL_PAGES; ++p) {
		j->pages[p].count = 0;
	}
	memset(nds->codePages, 0, sizeof(nds->codePages));
	j->codeNext = j->codeStart;
	currentMap(nds, j->map);
	j->uncached = false;
	j->apart = j->core[0].plain || j->core[1].plain;
	mapAll(nds);
}

static uint32_t slot(uint32_t key) {
	return jitSlot(key);
}

static struct LinkSites* linkSites(struct JitCore* c, uint32_t key, bool add) {
	uint32_t const mask = (1u << TABLE_BITS) - 1;
	for (uint32_t i = slot(key);; i = (i + 1) & mask) {
		struct LinkSites* l = &c->links[i];
		if (l->used && l->key == key) {
			return l;
		}
		if (!l->used) {
			if (!add) {
				return NULL;
			}
			l->used = true;
			l->key = key;
			l->count = 0;
			c->linksUsed++;
			return l;
		}
	}
}

static void addSite(struct LinkSites* l, uint8_t* site) {
	if (l->count == l->capacity) {
		uint32_t capacity = l->capacity ? l->capacity * 2 : 4;
		uint8_t** sites = realloc(l->sites, capacity * sizeof(uint8_t*));
		if (!sites) {
			return;
		}
		l->sites = sites;
		l->capacity = capacity;
	}
	l->sites[l->count++] = site;
}

// The valid block for a key. Invalidated blocks leave the chain as it's walked: code rewritten and
// compiled again and again would otherwise leave a longer chain to walk each time.
struct Block* jitFind(struct JitCore* c, uint32_t key) {
	uint32_t* link = &c->table[slot(key)];
	for (uint32_t index = *link; index; index = *link) {
		struct Block* b = &c->blocks[index - 1];
		if (!b->valid) {
			*link = b->next;
		} else if (b->key == key) {
			return b;
		} else {
			link = &b->next;
		}
	}
	return NULL;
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
	struct Block const* b = &nds->jit->core[entry >> 31].blocks[entry & 0x7FFFFFFF];
	if (p->count == 1 || b->start < p->start) {
		p->start = b->start;
	}
	if (p->count == 1 || b->end > p->end) {
		p->end = b->end;
	}
	if (page < CODE_PAGES && !nds->codePages[page]) {
		nds->codePages[page] = 1;
		codePageChanged(nds, page);
	}
}

bool jitPageHasBlocks(const struct NDS* nds, int page) {
	return nds->jit && nds->jit->pages[page].count != 0;
}

void jitInvalidate(struct NDS* nds, int page, uint32_t offset) {
	struct Jit* j = nds->jit;
	if (!j) {
		return;
	}
	struct PageBlocks* p = &j->pages[page];
	if (offset >= p->end || offset + 4 <= p->start) {
		return;
	}
	for (uint32_t i = 0; i < p->count;) {
		uint32_t const entry = p->list[i];
		struct Block* b = &j->core[entry >> 31].blocks[entry & 0x7FFFFFFF];
		if (offset < b->end && offset + 4 > b->start) {
			b->valid = false;
			if (b->plain) {
				b->plain->before = 0;
			}
			struct JitEntry* fast = &j->core[entry >> 31].entries[slot(b->key)];
			if (b->entry && fast->entry == b->entry) {
				fast->entry = NULL;
			}
			if (b->guard) {
				backendPatchJump(b->guard, b->leave);
			}
			p->list[i] = p->list[--p->count];
		} else {
			++i;
		}
	}
	if (!p->count && page < CODE_PAGES && nds->codePages[page]) {
		nds->codePages[page] = 0;
		codePageChanged(nds, page);
	}
}

// Where a block stops: the decoder's rule, but for coprocessor accesses and MSRs that leave the CPU
// as the following code was compiled for (cache operations, reads, the flags, the SPSR).
static bool endsBlock(const struct JitCore* c, int core, const struct Inst* in) {
	if (!c->ops.endsBlock(in)) {
		return false;
	}
	if (in->kind == I_MSR) {
		return !in->spsr && (in->fieldMask & 0x00FFFFFF);
	}
	if (in->kind == I_COPROC && core == 0) {
		uint32_t const op = in->opcode;
		unsigned const cp = (op >> 8) & 15, crn = (op >> 16) & 15, crm = op & 15, op2 = (op >> 5) & 7;
		if (cp != 15 || ((op >> 12) & 15) == 15) {
			return true;
		}
		if (in->load) {
			return false;
		}
		bool const halt = crn == 7 && ((crm == 0 && op2 == 4) || (crm == 8 && op2 == 2));
		return halt || crn == 1 || crn == 6 || crn == 9;
	}
	return true;
}

// Whether a block is a reading loop (jit-internal.h), and which registers it writes.
static bool readingLoop(const struct JitInst* insts, int count, uint32_t address, uint32_t* written) {
	const struct Inst* last = &insts[count - 1].in;
	if (last->kind != I_B || last->link || (last->target & ~1u) != address) {
		return false;
	}
	uint32_t w = 0;
	bool loads = false;
	for (int i = 0; i < count - 1; ++i) {
		const struct Inst* in = &insts[i].in;
		switch (in->kind) {
		case I_ALU:
			if (in->rd == 15 || (!in->op2.isImm && in->op2.byReg && in->op2.rs == 15)) {
				return false;
			}
			if (in->op < ALU_TST || in->op > ALU_CMN) {
				w |= 1u << in->rd;
			}
			if (in->setFlags) {
				w |= 1u << 16;
			}
			break;
		case I_MEM:
			if (!in->load || in->rd == 15 || in->writeback || in->size == 8) {
				return false;
			}
			w |= 1u << in->rd;
			loads = true;
			break;
		case I_MUL:
			if (in->rd == 15) {
				return false;
			}
			w |= 1u << in->rd | (in->setFlags ? 1u << 16 : 0);
			break;
		case I_MRS:
			if (in->rd == 15) {
				return false;
			}
			w |= 1u << in->rd;
			break;
		default:
			return false;
		}
	}
	*written = w | (last->cond != COND_AL ? 0 : 0);
	return loads;
}

static bool idleSame(const struct ArmCpu* cpu, const struct JitIdle* idle) {
	for (int r = 0; r < 15; ++r) {
		if ((idle->written >> r & 1) && cpu->r[r] != idle->regs[r]) {
			return false;
		}
	}
	return !(idle->written >> 16 & 1) || cpu->cpsr == idle->regs[16];
}

static void idleKeep(const struct ArmCpu* cpu, struct JitIdle* idle) {
	for (int r = 0; r < 15; ++r) {
		if (idle->written >> r & 1) {
			idle->regs[r] = cpu->r[r];
		}
	}
	idle->regs[16] = cpu->cpsr;
	idle->valid = true;
}

// The instruction at an address as a block that isn't kept.
static struct Block* once(struct NDS* nds, struct JitCore* c, uint32_t address, bool thumb) {
	struct Jit* j = nds->jit;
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
	j->once.entry = NULL;
	return &j->once;
}

static struct Block* compile(struct NDS* nds, int core, uint32_t address, bool thumb) {
	struct Jit* j = nds->jit;
	struct JitCore* c = &j->core[core];
	int const page = c->ops.codePage(nds, address);
	uint32_t const width = thumb ? 2 : 4;
	if (page == CODE_NONE) {
		return once(nds, c, address, thumb);
	}
	// Out of blocks, code memory or link table: start again with nothing compiled.
	if (c->blockCount == MAX_BLOCKS || c->poolUsed + MAX_INSTS > MAX_POOL || c->plainUsed + PLAIN_EACH * MAX_INSTS + 2 > MAX_PLAIN || (j->compiles && (j->codeNext + BLOCK_ROOM > j->codeEnd || c->linksUsed > (1u << TABLE_BITS) / 2))) {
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
		if (endsBlock(c, core, &ji->in) || !(at & (MAX_INSTS * width - 1))) {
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
	b->entry = NULL;
	b->guard = NULL;
	b->leave = NULL;
	b->isIdle = readingLoop(&c->pool[first], count, address, &b->idle.written);
	b->mode = (uint8_t) c->ops.cpu(nds)->mode;
	b->idle.valid = false;
	b->plain = NULL;
	if (c->plain) {
		b->plain = &c->plain[c->plainUsed];
		*b->plain = (struct PlainOp) { .link = index, .imm = b->key, .before = 1, .at = b->isIdle };
		uint32_t const from = ++c->plainUsed;
		c->plainUsed += c->ops.plainOps(&c->pool[first], count, &c->plain[from]);
		for (uint32_t i = from; i < c->plainUsed; ++i) {
			c->plain[i].kind = (uint8_t) (c->plain[i].run < 255 ? c->plain[i].run : 255);
			c->plain[i].run = c->plainAt[c->plain[i].run];
		}
	}
	if (j->compiles) {
		struct JitLink links[MAX_LINKS];
		int linkCount = 0;
		if (!backendCompile(j, core, b, &c->pool[first], links, &linkCount)) {
			c->blockCount--;
			c->poolUsed = first;
			jitFlush(nds);
			return compile(nds, core, address, thumb);
		}
		if (perfMap) {
			char name[32];
			snprintf(name, sizeof(name), "%c%d_%08X", (b->key & 1) ? 't' : 'a', core ? 7 : 9, address);
			jitNameCode(b->entry, j->codeNext, name);
		}
		c->entries[slot(b->key)] = (struct JitEntry) { .key = b->key, .entry = b->entry };
		for (int i = 0; i < linkCount; ++i) {
			struct Block* to = jitFind(c, links[i].key);
			if (to && to->entry) {
				backendPatchJump(links[i].site, to->entry);
			}
			addSite(linkSites(c, links[i].key, true), links[i].site);
		}
		struct LinkSites* l = linkSites(c, b->key, false);
		for (uint32_t i = 0; l && i < l->count; ++i) {
			backendPatchJump(l->sites[i], b->entry);
		}
	}
	b->next = c->table[slot(b->key)];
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

// The IRQ lines, as nds.c has them, for the dispatcher.
static bool irqLine(const struct NDS* nds, int core) {
	if (core == 0) {
		return (nds->io9.ime & 1) && (nds->io9.ie & nds->io9.irqFlags);
	}
	return (nds->io7.ime & 1) && ((nds->io7.ie & nds->io7.irqFlags) || (nds->ie2 & nds->irqFlags2));
}

bool jitMustStop(struct NDS* nds, int core) {
	const struct ArmCpu* cpu = core ? &nds->arm7 : &nds->arm9;
	return cpu->halted || (!(cpu->cpsr & PSR_I) && irqLine(nds, core));
}

// Goes on in the block interpreter's loop from where the last slice stopped, or another block that is
// made. The loops that only read are left to the run loop, and false returned.
static bool plainGo(struct NDS* nds, struct JitCore* c, uint32_t key, int64_t until) {
	uint32_t at = c->plainNext;
	if (!at || c->plain[at].imm != key || !c->plain[at].before) {
		at = plainFind(c, key);
	}
	if (!at || c->plain[at].at) {
		return false;
	}
	c->ops.plainRun(nds, c, &c->plain[at], until);
	return true;
}

static void runPlain(struct NDS* nds, int which, int64_t until);

// The run loop, made once for the block interpreter and once for the rest: compiled code comes back
// here thousands of times a frame, and a test more each time is measurable.
static inline __attribute__((always_inline)) void runUntil(struct NDS* nds, int which, int64_t until, bool const plain) {
	struct Jit* j = nds->jit;
	int const core = which == 7;
	struct JitCore* c = &j->core[core];
	struct ArmCpu* cpu = core ? &nds->arm7 : &nds->arm9;
	if (cpu->time < nds->now) {
		cpu->time = nds->now;
	}
	nds->jitUntil = until;
	struct Block* looping = NULL;
	while (cpu->time < until) {
		if (cpu->halted) {
			cpu->time = until;
			break;
		}
		if (!(cpu->cpsr & PSR_I) && irqLine(nds, core)) {
			c->ops.takeIrq(nds);
		}
		bool const thumb = cpu->cpsr & PSR_T;
		uint32_t const address = (cpu->r[15] - (thumb ? 2 : 4)) & ~(thumb ? 1u : 3u);
		if (plain ? j->uncached : j->apart) {
			if (!plain && c->plain) {
				runPlain(nds, which, until);
				return;
			}
			if (j->uncached) {
				runBlock(nds, c, cpu, once(nds, c, address, thumb), &j->onceInst);
				looping = NULL;
				continue;
			}
		}
		if (plain && !nds->jitExit && plainGo(nds, c, address | thumb, until)) {
			looping = NULL;
			continue;
		}
		// A compiled block's entry where the indirect jumps find it (kept to valid blocks alone)
		// saves walking the table.
		const struct JitEntry* const fast = &c->entries[slot(address | thumb)];
		if (fast->key == (address | thumb) && fast->entry) {
			c->enter(nds, fast->entry);
			continue;
		}
		struct Block* b = jitFind(c, address | thumb);
		if (!b) {
			b = compile(nds, core, address, thumb);
		} else if (b->entry) {
			c->entries[slot(b->key)] = (struct JitEntry) { .key = b->key, .entry = b->entry };
		}
		if (b->entry) {
			c->enter(nds, b->entry);
			continue;
		}
		// The block interpreter keeps a reading loop's passes as the compiled code does.
		if (b != looping) {
			b->idle.valid = false;
		}
		looping = NULL;
		if (plain && b != &j->once && !nds->jitExit) {
			c->ops.plainRun(nds, c, b->plain, until);
		} else {
			runBlock(nds, c, cpu, b, b == &j->once ? &j->onceInst : &c->pool[b->first]);
		}
		if (b->isIdle && cpu->r[15] == (b->key & ~1u) + (thumb ? 2 : 4)) {
			if (b->idle.valid && idleSame(cpu, &b->idle)) {
				if (cpu->time < until) {
					cpu->time = until;
				}
			} else {
				idleKeep(cpu, &b->idle);
				looping = b;
			}
		}
	}
}

static __attribute__((noinline)) void runPlain(struct NDS* nds, int which, int64_t until) {
	runUntil(nds, which, until, true);
}

void jitRun(struct NDS* nds, int which, int64_t until) {
	runUntil(nds, which, until, false);
}
