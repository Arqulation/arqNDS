/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 * Licensed under the GNU General Public License, version 2 or (at your option) any later version: see LICENSE. */
#include "../jit-compile.h"
#include "a64/emit.h"
#include "codemem.h"

#include <stddef.h>
#include <stdio.h>

// Register use in generated code:
//   x19  the machine (struct NDS)      x20  time counted from jitUntil (time - jitUntil)
//   w21  guest NZCV in bits 31-28, as in the CPSR, the other bits clear
//   w22-w29  guest r0-r7               w9-w15  guest r8-r14
//   w0-w8, w16, w17  scratch; memory routines take the address in w0 and a store's value in w1,
//   return a load in w0, and change only w0, w1, w16, w17, x30 and the host's flags
// r15 stays in the CPU's struct. Blocks run on enter's frame and reach the shared routines with BL
// and B; their own conditional branches go to cold stubs at their end. The interpreter they hand
// instructions to sees the CPU whole (spill before, reload after).

static const int8_t hostReg[15] = { 22, 23, 24, 25, 26, 27, 28, 29, 9, 10, 11, 12, 13, 14, 15 };

enum {
	NDS_REG = 19,
	CYCLES = 20,
	FLAGS = 21,
	LR = 30,
	PSR_NZCV = 0xF0000000u,
	BIT_N = 31,
	BIT_Z = 30,
	BIT_C = 29,
	BIT_V = 28,
};

static uint32_t cpuField(int core, size_t field) {
	return (uint32_t) (jitCpuOffset(core) + field);
}

static uint32_t regOffset(int core, int r) {
	return cpuField(core, offsetof(struct ArmCpu, r) + 4 * (size_t) r);
}

static uint32_t cpsrOffset(int core) {
	return cpuField(core, offsetof(struct ArmCpu, cpsr));
}

static uint32_t timeOffset(int core) {
	return cpuField(core, offsetof(struct ArmCpu, time));
}

enum {
	UNTIL = offsetof(struct NDS, jitUntil),
	JIT_EXIT = offsetof(struct NDS, jitExit),
};

// Tells the host about code that was written or changed.
static void flushCode(void* start, void* end) {
	codeMemFlush((char*) start, (char*) end);
}

void backendPatchJump(uint8_t* site, const void* target) {
	codeMemWrite();
	patchBranch(site, target);
	codeMemRun();
	flushCode(site, site + 4);
}

// rd = rn & value, through tmp when the constant has no encoding.
static void andImm(struct Emitter* e, int rd, int rn, uint32_t value, int tmp) {
	if (!aLogicImm(e, A_AND_IMM, rd, rn, value)) {
		aMovImm(e, tmp, value);
		aDp(e, A_AND, rd, rn, tmp, S_LSL, 0);
	}
}

// CMP xn, #0
static void cmpZeroX(struct Emitter* e, int rn) {
	aDpImm(e, A_SUBS_IMM | W64, ZR, rn, 0);
}

// CBZ on 64 bits.
static uint8_t* cbzX(struct Emitter* e, int rt, const void* target) {
	uint8_t* site = emitSite(e, 0xB4000000 | rt);
	if (target && site + 4 <= e->end) {
		patchBranch(site, target);
	}
	return site;
}

// LDR xt, literal: a 64-bit constant the routines keep before themselves.
static void ldrLiteral(struct Emitter* e, int rt, const uint64_t* literal) {
	int64_t offset = ((const uint8_t*) literal - e->p) / 4;
	emit32(e, 0x58000000 | ((uint32_t) offset & 0x7FFFF) << 5 | rt);
}

// Shared routines.

// The constants a core's routines load: its page tables, its lookup table, and its CPU's load,
// store and execute.
enum { LIT_READS, LIT_WRITES, LIT_ENTRIES, LIT_LOAD, LIT_STORE, LITERALS };

static const uint64_t* emitLiterals(struct Emitter* e, const struct JitCore* jc) {
	while ((uintptr_t) e->p & 7) {
		emit32(e, 0xD503201F);
	}
	const uint64_t* at = (const uint64_t*) (void*) e->p;
	uint64_t const values[LITERALS] = {
		(uint64_t) (uintptr_t) jc->pages,
		(uint64_t) (uintptr_t) (jc->pages + PAGE_ENTRIES),
		(uint64_t) (uintptr_t) jc->entries,
		(uint64_t) (uintptr_t) jc->ops.load,
		(uint64_t) (uintptr_t) jc->ops.store,
	};
	for (int i = 0; i < LITERALS; ++i) {
		emit32(e, (uint32_t) values[i]);
		emit32(e, (uint32_t) (values[i] >> 32));
	}
	return at;
}

// The CPU's NZCV from FLAGS; changes w16 and w17.
static void emitFlagsOut(struct Emitter* e, int core) {
	aLdr(e, 17, NDS_REG, cpsrOffset(core));
	andImm(e, 17, 17, ~PSR_NZCV, 16);
	aDp(e, A_ORR, 17, 17, FLAGS, S_LSL, 0);
	aStr(e, 17, NDS_REG, cpsrOffset(core));
}

static void emitFlagsIn(struct Emitter* e, int core) {
	aLdr(e, 17, NDS_REG, cpsrOffset(core));
	andImm(e, FLAGS, 17, PSR_NZCV, 16);
}

// Stores the guest registers, the time and the flags to the CPU; changes w16 and w17.
static void emitSpill(struct Emitter* e, int core) {
	aAddImmX(e, 16, NDS_REG, regOffset(core, 0));
	for (int r = 0; r < 14; r += 2) {
		aStpW(e, hostReg[r], hostReg[r + 1], 16, 4 * r);
	}
	aStr(e, hostReg[14], 16, 56);
	aLdrX(e, 17, NDS_REG, UNTIL);
	aDp(e, A_ADD | W64, 17, 17, CYCLES, S_LSL, 0);
	aStrX(e, 17, NDS_REG, timeOffset(core));
	emitFlagsOut(e, core);
	aRet(e);
}

// The other way; keeps w0-w8.
static void emitReload(struct Emitter* e, int core) {
	aAddImmX(e, 16, NDS_REG, regOffset(core, 0));
	for (int r = 0; r < 14; r += 2) {
		aLdpW(e, hostReg[r], hostReg[r + 1], 16, 4 * r);
	}
	aLdr(e, hostReg[14], 16, 56);
	aLdrX(e, CYCLES, NDS_REG, timeOffset(core));
	aLdrX(e, 17, NDS_REG, UNTIL);
	aDp(e, A_SUB | W64, CYCLES, CYCLES, 17, S_LSL, 0);
	emitFlagsIn(e, core);
	aRet(e);
}

// The way in from C (enter(nds, entry)): saves the host's registers, loads the guest's, and jumps to
// the block.
static void emitEnter(struct Emitter* e, const struct JitCore* jc) {
	aPush(e, 29, LR, 96);
	aStp(e, 19, 20, 16);
	aStp(e, 21, 22, 32);
	aStp(e, 23, 24, 48);
	aStp(e, 25, 26, 64);
	aStp(e, 27, 28, 80);
	aMovX(e, NDS_REG, 0);
	aBl(e, jc->reload);
	aBr(e, 1);
}

// The way back out, with r15 set: stores the guest registers and restores the host's.
static void emitExit(struct Emitter* e, const struct JitCore* jc) {
	aBl(e, jc->spill);
	aLdp(e, 19, 20, 16);
	aLdp(e, 21, 22, 32);
	aLdp(e, 23, 24, 48);
	aLdp(e, 25, 26, 64);
	aLdp(e, 27, 28, 80);
	aPop(e, 29, LR, 96);
	aRet(e);
}

// Leaves after an I/O write, which the run loop looks at.
static void emitExitIo(struct Emitter* e, const struct JitCore* jc) {
	aStrb(e, ZR, NDS_REG, JIT_EXIT);
	aB(e, jc->exit);
}

// Goes to the block for the r15 in w0 (as the CPU keeps it, past the instruction) while there's
// time, else leaves with it set; dispatchCpu takes r15 from the CPU.
static void emitDispatch(struct Emitter* e, int core, struct JitCore* jc, const uint64_t* literals) {
	jc->dispatchCpu = e->p;
	aLdr(e, 0, NDS_REG, regOffset(core, 15));
	jc->dispatch = e->p;
	aStr(e, 0, NDS_REG, regOffset(core, 15));
	cmpZeroX(e, CYCLES);
	aBcond(e, C_GE, jc->exit);
	aLdr(e, 16, NDS_REG, cpsrOffset(core));
	uint8_t* arm = aTbz(e, 16, 5, NULL);
	aDpImm(e, A_SUB_IMM, 1, 0, 2);
	aLogicImm(e, A_AND_IMM, 1, 1, ~1u);
	aLogicImm(e, A_ORR_IMM, 1, 1, 1);
	uint8_t* have = aB(e, NULL);
	patchHere(e, arm);
	aDpImm(e, A_SUB_IMM, 1, 0, 4);
	aLogicImm(e, A_AND_IMM, 1, 1, ~3u);
	patchHere(e, have);
	aMovImm(e, 16, JIT_HASH);
	aMadd(e, 16, 1, 16, ZR);
	aLsrImm(e, 16, 16, 32 - JIT_TABLE_BITS);
	ldrLiteral(e, 17, &literals[LIT_ENTRIES]);
	aDp(e, A_ADD | W64, 17, 17, 16, S_LSL, 4);
	aLdr(e, 16, 17, 0);
	aDp(e, A_SUBS, ZR, 16, 1, S_LSL, 0);
	aBcond(e, C_NE, jc->exit);
	aLdrX(e, 16, 17, 8);
	cbzX(e, 16, jc->exit);
	aBr(e, 16);
}

// A memory access: the page table's fast path, else the CPU's load or store. The fast path's cost
// goes on the time here; the CPU's own adds its cost. The bus doesn't look at the CPU's registers or
// flags, only its time, so the slow path keeps the registers C may change on the stack.
static void emitMemRoutine(struct Emitter* e, const struct JitCore* jc, int core, int kind, const uint64_t* literals) {
	int const size = accessSize(kind);
	bool const store = isStore(kind);
	aLsrImm(e, 16, 0, 12);
	ldrLiteral(e, 17, &literals[store ? LIT_WRITES : LIT_READS]);
	aLdst(e, L_LDRX, 16, 17, 16, L_LSL | 0x1000);
	uint8_t* slow = cbzX(e, 16, NULL);
	uint8_t* misaligned = NULL;
	if (size > 1) {
		aLogicImm(e, A_ANDS_IMM, ZR, 0, (uint32_t) size - 1);
		misaligned = aBcond(e, C_NE, NULL);
	}
	static const uint32_t ops[MEM_KINDS] = { L_LDR, L_LDRH, L_LDRB, L_LDRSB, L_LDRSH, L_STR, L_STRH, L_STRB };
	aLdst(e, ops[kind], store ? 1 : 0, 16, 0, L_UXTW);
	aDpImm(e, A_ADD_IMM | W64, CYCLES, CYCLES, core ? FAST_COST7 : FAST_COST9);
	aRet(e);
	patchHere(e, slow);
	if (misaligned) {
		patchHere(e, misaligned);
	}
	aPush(e, LR, 2, 128);
	for (int r = 3; r < 15; r += 2) {
		aStp(e, r, r + 1, 16 * ((r - 1) / 2));
	}
	aStrX(e, 15, SP, 112);
	aLdrX(e, 16, NDS_REG, UNTIL);
	aDp(e, A_ADD | W64, 16, 16, CYCLES, S_LSL, 0);
	aStrX(e, 16, NDS_REG, timeOffset(core));
	if (store) {
		aMov(e, 2, 1);
		aMov(e, 1, 0);
		aMovImm(e, 3, (uint32_t) size);
	} else {
		aMov(e, 1, 0);
		aMovImm(e, 2, (uint32_t) size);
		aMovImm(e, 3, isSigned(kind));
	}
	aMovX(e, 0, NDS_REG);
	ldrLiteral(e, 16, &literals[store ? LIT_STORE : LIT_LOAD]);
	aBlr(e, 16);
	aLdrX(e, CYCLES, NDS_REG, timeOffset(core));
	aLdrX(e, 16, NDS_REG, UNTIL);
	aDp(e, A_SUB | W64, CYCLES, CYCLES, 16, S_LSL, 0);
	for (int r = 3; r < 15; r += 2) {
		aLdp(e, r, r + 1, 16 * ((r - 1) / 2));
	}
	aLdrX(e, 15, SP, 112);
	aPop(e, LR, 2, 128);
	aRet(e);
}

// A shift by a register: w0 shifted by the low byte of w1, into w1 with the carry in w17, as
// ARM(shifter) has them; changes w0, w1, w16 and w17.
static void emitShiftRoutine(struct Emitter* e, int type) {
	aLogicImm(e, A_AND_IMM, 1, 1, 0xFF);
	uint8_t* zero = aCbz(e, 1, NULL);
	if (type == SHIFT_ROR) {
		aLogicImm(e, A_AND_IMM, 16, 1, 31);
		uint8_t* whole = aCbz(e, 16, NULL);
		aDpImm(e, A_SUB_IMM, 16, 16, 1);
		aDp(e, A_LSRV, 17, 0, 16, 0, 0);
		aLogicImm(e, A_AND_IMM, 17, 17, 1);
		aDp(e, A_RORV, 1, 0, 1, 0, 0);
		aRet(e);
		patchHere(e, whole);
		aLsrImm(e, 17, 0, 31);
		aMov(e, 1, 0);
		aRet(e);
	} else {
		aDpImm(e, A_SUBS_IMM, ZR, 1, 32);
		uint8_t* far = aBcond(e, C_HS, NULL);
		if (type == SHIFT_LSL) {
			aMovImm(e, 16, 32);
			aDp(e, A_SUB, 16, 16, 1, S_LSL, 0);
		} else {
			aDpImm(e, A_SUB_IMM, 16, 1, 1);
		}
		aDp(e, A_LSRV, 17, 0, 16, 0, 0);
		aLogicImm(e, A_AND_IMM, 17, 17, 1);
		aDp(e, type == SHIFT_LSL ? A_LSLV : type == SHIFT_LSR ? A_LSRV : A_ASRV, 1, 0, 1, 0, 0);
		aRet(e);
		patchHere(e, far);
		if (type == SHIFT_ASR) {
			aAsrImm(e, 1, 0, 31);
			aLogicImm(e, A_AND_IMM, 17, 1, 1);
			aRet(e);
		} else {
			uint8_t* exactly = aBcond(e, C_EQ, NULL);
			aMov(e, 17, ZR);
			aMov(e, 1, ZR);
			aRet(e);
			patchHere(e, exactly);
			if (type == SHIFT_LSL) {
				aLogicImm(e, A_AND_IMM, 17, 0, 1);
			} else {
				aLsrImm(e, 17, 0, 31);
			}
			aMov(e, 1, ZR);
			aRet(e);
		}
	}
	patchHere(e, zero);
	aUbfx(e, 17, FLAGS, BIT_C, 1);
	aMov(e, 1, 0);
	aRet(e);
}

static void align16(struct Emitter* e) {
	while ((uintptr_t) e->p & 15) {
		emit32(e, 0xD503201F);
	}
}

// Starts a shared routine, named for perf after the previous one ends.
static uint8_t* routine(struct Emitter* e, const char* name, int core) {
	static uint8_t* start;
	static char last[24];
	if (start) {
		jitNameCode(start, e->p, last);
	}
	align16(e);
	start = e->p;
	snprintf(last, sizeof(last), "%s%d", name, core ? 7 : 9);
	return e->p;
}

bool backendInit(struct Jit* jit) {
	struct Emitter emitter = { .start = jit->code, .p = jit->code, .end = jit->codeEnd };
	struct Emitter* e = &emitter;
	static const char* const memNames[MEM_KINDS] = { "load32_", "load16_", "load8_", "loads8_", "loads16_", "store32_", "store16_", "store8_" };
	for (int core = 0; core < 2; ++core) {
		struct JitCore* jc = &jit->core[core];
		const uint64_t* literals = emitLiterals(e, jc);
		jc->spill = routine(e, "spill", core);
		emitSpill(e, core);
		jc->reload = routine(e, "reload", core);
		emitReload(e, core);
		jc->flagsOut = routine(e, "flagsOut", core);
		emitFlagsOut(e, core);
		aRet(e);
		jc->flagsIn = routine(e, "flagsIn", core);
		emitFlagsIn(e, core);
		aRet(e);
		jc->exit = routine(e, "exit", core);
		emitExit(e, jc);
		jc->exitIo = routine(e, "exitIo", core);
		emitExitIo(e, jc);
		routine(e, "dispatch", core);
		emitDispatch(e, core, jc, literals);
		for (int kind = 0; kind < MEM_KINDS; ++kind) {
			jc->mem[kind] = routine(e, memNames[kind], core);
			emitMemRoutine(e, jc, core, kind, literals);
		}
		for (int type = 0; type < 4; ++type) {
			jc->shift[type] = routine(e, "shift", core);
			emitShiftRoutine(e, type);
		}
		jc->enter = (void (*)(struct NDS*, const uint8_t*)) (void*) routine(e, "enter", core);
		emitEnter(e, jc);
	}
	routine(e, "", 0);
	if (e->p > e->end) {
		return false;
	}
	flushCode(jit->code, e->p);
	jit->codeStart = e->p;
	jit->codeNext = e->p;
	return true;
}

// Compiling a block.

enum { MAX_STUBS = 4 * MAX_INSTS + 8, NO_R15 = 1 };

struct Compiler {
	struct Emitter e;
	struct JitCore* jc;
	int core;
	struct Block* block;
	// Cycles not yet added to the time.
	int pending;
	// Whether each instruction's flags are read before being written again.
	bool live[MAX_INSTS];
	bool flagsLive;
	// Where a reading loop goes round again.
	uint8_t* loop;
	// Branches to cold code that sets r15 (unless it's NO_R15) and goes on to a shared routine.
	struct Stub {
		uint8_t* site;
		uint32_t r15;
		uint8_t* to;
	} stubs[MAX_STUBS];
	int stubCount;
	// Block transfers' word-by-word way, with the cold code: the branches there and where it
	// comes back to.
	struct SlowTransfer {
		const struct Inst* in;
		uint8_t* sites[2];
		int siteCount;
		uint8_t* resume;
	} transfers[MAX_INSTS];
	int transferCount;
	struct JitLink* links;
	int* linkCount;
};

static void addStub(struct Compiler* c, uint8_t* site, uint32_t r15, uint8_t* to) {
	if (c->stubCount < MAX_STUBS) {
		c->stubs[c->stubCount++] = (struct Stub) { site, r15, to };
	} else {
		// Can't happen at MAX_INSTS instructions; the block is thrown away if it does.
		c->e.p = c->e.end + 4;
	}
}

static void flush(struct Compiler* c) {
	if (c->pending) {
		aAddImmX(&c->e, CYCLES, CYCLES, (uint32_t) c->pending);
		c->pending = 0;
	}
}

// A guest register's host register; r15 is put in scratch first, as it reads in the instruction.
static int guest(struct Compiler* c, int r, int scratch, const struct Inst* in) {
	if (r == 15) {
		aMovImm(&c->e, scratch, pcRead(in));
		return scratch;
	}
	return hostReg[r];
}

static void storeGuest(struct Compiler* c, int r, int src) {
	if (r == 15) {
		aStr(&c->e, src, NDS_REG, regOffset(c->core, 15));
	} else if (hostReg[r] != src) {
		aMov(&c->e, hostReg[r], src);
	}
}

static void storeGuestImm(struct Compiler* c, int r, uint32_t value) {
	aMovImm(&c->e, hostReg[r], value);
}

// Skips the instruction when its condition fails: returns the branch to patch, or NULL.
static uint8_t* condSkip(struct Compiler* c, int cond) {
	struct Emitter* e = &c->e;
	if (cond == COND_AL) {
		return NULL;
	}
	if (cond == 0xF) {
		return aB(e, NULL);
	}
	if (cond < 8) {
		static const int bit[4] = { BIT_Z, BIT_C, BIT_N, BIT_V };
		return (cond & 1) ? aTbnz(e, FLAGS, bit[cond >> 1], NULL) : aTbz(e, FLAGS, bit[cond >> 1], NULL);
	}
	aMsrNzcv(e, FLAGS);
	return aBcond(e, cond ^ 1, NULL);
}

// N and Z from a result (of 4 or 8 bytes) into FLAGS, C as the shifter left it (in w17 for
// CARRY_REG), V kept.
static void logicalFlags(struct Compiler* c, int result, bool wide, int carry) {
	struct Emitter* e = &c->e;
	aDp(e, A_ANDS | (wide ? W64 : 0), ZR, result, result, S_LSL, 0);
	aMrsNzcv(e, 16);
	aLsrImm(e, 16, 16, BIT_Z);
	aBfi(e, FLAGS, 16, BIT_Z, 2);
	if (carry == CARRY_0) {
		aBfi(e, FLAGS, ZR, BIT_C, 1);
	} else if (carry == CARRY_1) {
		aLogicImm(e, A_ORR_IMM, FLAGS, FLAGS, 1u << BIT_C);
	} else if (carry == CARRY_REG) {
		aBfi(e, FLAGS, 17, BIT_C, 1);
	}
}

// The second operand of a data-processing instruction: a register, shifted by a constant where
// the operation can take that.
struct Operand2 {
	int reg;
	int shift;
	unsigned amount;
};

// The shifter's operand: into w1 when it can't be a shifted register here, with its carry in w17
// when wanted.
static struct Operand2 shifter(struct Compiler* c, const struct Inst* in, bool wantCarry, bool shiftable, bool rorable) {
	struct Emitter* e = &c->e;
	const struct Operand* op = &in->op2;
	if (op->isImm) {
		aMovImm(e, 1, op->imm);
		return (struct Operand2) { 1, S_LSL, 0 };
	}
	if (op->byReg) {
		aMov(e, 0, hostReg[op->rm]);
		aMov(e, 1, hostReg[op->rs]);
		aBl(e, c->jc->shift[op->type]);
		return (struct Operand2) { 1, S_LSL, 0 };
	}
	int const m = guest(c, op->rm, 1, in);
	unsigned const a = op->amount;
	switch (op->type) {
	case SHIFT_LSL:
		if (a && wantCarry) {
			aUbfx(e, 17, m, 32 - a, 1);
		}
		if (a && !shiftable) {
			aLslImm(e, 1, m, a);
			return (struct Operand2) { 1, S_LSL, 0 };
		}
		return (struct Operand2) { m, S_LSL, a };
	case SHIFT_LSR:
		if (wantCarry) {
			aUbfx(e, 17, m, a ? a - 1 : 31, 1);
		}
		if (!a) {
			return (struct Operand2) { ZR, S_LSL, 0 };
		}
		if (!shiftable) {
			aLsrImm(e, 1, m, a);
			return (struct Operand2) { 1, S_LSL, 0 };
		}
		return (struct Operand2) { m, S_LSR, a };
	case SHIFT_ASR:
		if (wantCarry) {
			aUbfx(e, 17, m, a ? a - 1 : 31, 1);
		}
		if (!shiftable) {
			aAsrImm(e, 1, m, a ? a : 31);
			return (struct Operand2) { 1, S_LSL, 0 };
		}
		return (struct Operand2) { m, S_ASR, a ? a : 31 };
	default:
		if (!a) {
			// RRX: the carry in at the top.
			if (wantCarry) {
				aUbfx(e, 17, m, 0, 1);
			}
			aUbfx(e, 16, FLAGS, BIT_C, 1);
			aLsrImm(e, 1, m, 1);
			aBfi(e, 1, 16, 31, 1);
			return (struct Operand2) { 1, S_LSL, 0 };
		}
		if (wantCarry) {
			aUbfx(e, 17, m, a - 1, 1);
		}
		if (!shiftable || !rorable) {
			aRorImm(e, 1, m, a);
			return (struct Operand2) { 1, S_LSL, 0 };
		}
		return (struct Operand2) { m, S_ROR, a };
	}
}

// Sets FLAGS's T bit from bit 0 of w0 (interworking).
static void interworkW0(struct Compiler* c) {
	struct Emitter* e = &c->e;
	aLdr(e, 16, NDS_REG, cpsrOffset(c->core));
	aBfi(e, 16, 0, 5, 1);
	aStr(e, 16, NDS_REG, cpsrOffset(c->core));
}

// A jump to the address in w0: r15 gets it with bit 0 clear, plus the width of the instruction set
// in the CPSR (ARM(stepReload) without interworking); then the block there.
static void jumpW0(struct Compiler* c) {
	struct Emitter* e = &c->e;
	aLogicImm(e, A_AND_IMM, 0, 0, ~1u);
	aLdr(e, 16, NDS_REG, cpsrOffset(c->core));
	aUbfx(e, 16, 16, 5, 1);
	aDpImm(e, A_ADD_IMM, 0, 0, 4);
	aDp(e, A_SUB, 0, 0, 16, S_LSL, 1);
	flush(c);
	aB(e, c->jc->dispatch);
}

// A PC loaded into w0 (and r15): ARMv5 switches instruction set on its bit 0 unless CP15 turns that
// off; then the jump.
static void loadedPcW0(struct Compiler* c) {
	struct Emitter* e = &c->e;
	if (c->core == 0) {
		aLdr(e, 16, NDS_REG, (uint32_t) (offsetof(struct NDS, cp15) + offsetof(struct Cp15, control)));
		uint8_t* fixed = aTbnz(e, 16, 15, NULL);
		interworkW0(c);
		patchHere(e, fixed);
	}
	jumpW0(c);
}

static void emitAlu(struct Compiler* c, const struct Inst* in) {
	struct Emitter* e = &c->e;
	int const op = in->op;
	bool const logical = isLogical(op);
	bool const pack = in->setFlags && c->flagsLive;
	int const carry = shifterCarry(in);
	if (in->rd == 15) {
		flush(c);
	}
	uint8_t* skip = condSkip(c, in->cond);
	bool const swapped = op == ALU_RSB || op == ALU_RSC;
	bool const withCarry = op == ALU_ADC || op == ALU_SBC || op == ALU_RSC;
	// AArch64 takes a constant shift on the second operand but for ADC/SBC, and ROR only for the
	// logical operations.
	struct Operand2 m = shifter(c, in, pack && logical && carry == CARRY_REG, !swapped && !withCarry, logical);
	int const n = op == ALU_MOV || op == ALU_MVN ? ZR : guest(c, in->rn, 2, in);
	// The result's register; TST and TEQ need theirs for the flags.
	int d = in->rd == 15 ? 0 : hostReg[in->rd];
	if (isTest(op)) {
		d = logical ? 16 : ZR;
	}
	bool const s = pack && !logical;
	if (withCarry) {
		aMsrNzcv(e, FLAGS);
	}
	switch (op) {
	case ALU_AND:
	case ALU_TST:
		aDp(e, A_AND, d, n, m.reg, m.shift, m.amount);
		break;
	case ALU_EOR:
	case ALU_TEQ:
		aDp(e, A_EOR, d, n, m.reg, m.shift, m.amount);
		break;
	case ALU_ORR:
	case ALU_MOV:
		aDp(e, A_ORR, d, n, m.reg, m.shift, m.amount);
		break;
	case ALU_BIC:
		aDp(e, A_BIC, d, n, m.reg, m.shift, m.amount);
		break;
	case ALU_MVN:
		aDp(e, A_ORN, d, ZR, m.reg, m.shift, m.amount);
		break;
	case ALU_ADD:
	case ALU_CMN:
		aDp(e, s ? A_ADDS : A_ADD, d, n, m.reg, m.shift, m.amount);
		break;
	case ALU_SUB:
	case ALU_CMP:
		aDp(e, s ? A_SUBS : A_SUB, d, n, m.reg, m.shift, m.amount);
		break;
	case ALU_RSB:
		aDp(e, s ? A_SUBS : A_SUB, d, m.reg, n, S_LSL, 0);
		break;
	case ALU_ADC:
		aDp(e, s ? A_ADCS : A_ADC, d, n, m.reg, S_LSL, 0);
		break;
	case ALU_SBC:
		aDp(e, s ? A_SBCS : A_SBC, d, n, m.reg, S_LSL, 0);
		break;
	default:
		aDp(e, s ? A_SBCS : A_SBC, d, m.reg, n, S_LSL, 0);
		break;
	}
	if (s) {
		aMrsNzcv(e, FLAGS);
	} else if (pack) {
		logicalFlags(c, d, false, carry);
	}
	if (in->rd == 15 && !isTest(op)) {
		jumpW0(c);
	}
	if (skip) {
		patchHere(e, skip);
	}
}

// The interpreter's run of one instruction, r15 set to pc: the CPU spilled for it and reloaded
// after, then on to where it went.
static void interpretCall(struct Compiler* c, const struct Inst* in, uint32_t pc) {
	struct Emitter* e = &c->e;
	aBl(e, c->jc->spill);
	aMovX(e, 0, NDS_REG);
	aMovImm64(e, 1, (uint64_t) (uintptr_t) in);
	aMovImm64(e, 16, (uint64_t) (uintptr_t) c->jc->ops.execute);
	aBlr(e, 16);
	aBl(e, c->jc->reload);
	aLdrb(e, 16, NDS_REG, JIT_EXIT);
	addStub(c, aCbnz(e, 16, NULL), NO_R15, c->jc->exitIo);
	aLdr(e, 16, NDS_REG, regOffset(c->core, 15));
	aMovImm(e, 17, pc);
	aDp(e, A_SUBS, ZR, 16, 17, S_LSL, 0);
	// A jump that may have restored the CPSR goes back to the run loop, which looks at IRQs.
	addStub(c, aBcond(e, C_NE, NULL), NO_R15, restoresCpsr(in) ? c->jc->exit : c->jc->dispatchCpu);
}

// Hands one instruction to the interpreter with the CPU whole.
static void emitInterpret(struct Compiler* c, const struct Inst* in) {
	struct Emitter* e = &c->e;
	uint32_t const pc = pcRead(in);
	flush(c);
	aMovImm(e, 16, pc);
	aStr(e, 16, NDS_REG, regOffset(c->core, 15));
	uint8_t* skip = condSkip(c, in->cond);
	interpretCall(c, in, pc);
	if (skip) {
		patchHere(e, skip);
	}
}

// After a store: leaves when it went to I/O.
static void storeExit(struct Compiler* c, uint32_t pc) {
	struct Emitter* e = &c->e;
	aLdrb(e, 16, NDS_REG, JIT_EXIT);
	addStub(c, aCbnz(e, 16, NULL), pc, c->jc->exitIo);
}

// A load or store's base register: r15 is word-aligned in Thumb.
static int memBase(struct Compiler* c, const struct Inst* in) {
	if (in->rn == 15) {
		aMovImm(&c->e, 2, in->thumb ? pcRead(in) & ~3u : pcRead(in));
		return 2;
	}
	return hostReg[in->rn];
}

// w0 = a load or store's address, w2 = its base moved by the offset.
static void memAddress(struct Compiler* c, const struct Inst* in) {
	struct Emitter* e = &c->e;
	int const n = memBase(c, in);
	const struct Operand* op = &in->op2;
	if (op->isImm) {
		aAddImm(e, 2, n, in->up ? (int32_t) op->imm : -(int32_t) op->imm, 16);
	} else {
		int const m = hostReg[op->rm];
		uint32_t const dp = in->up ? A_ADD : A_SUB;
		unsigned const a = op->amount;
		switch (op->type) {
		case SHIFT_LSL:
			aDp(e, dp, 2, n, m, S_LSL, a);
			break;
		case SHIFT_LSR:
			aDp(e, dp, 2, n, a ? m : ZR, S_LSR, a);
			break;
		case SHIFT_ASR:
			aDp(e, dp, 2, n, m, S_ASR, a ? a : 31);
			break;
		default:
			if (a) {
				aRorImm(e, 16, m, a);
			} else {
				aUbfx(e, 17, FLAGS, BIT_C, 1);
				aLsrImm(e, 16, m, 1);
				aBfi(e, 16, 17, 31, 1);
			}
			aDp(e, dp, 2, n, 16, S_LSL, 0);
			break;
		}
	}
	aMov(e, 0, in->pre ? 2 : n);
}

// LDRD and STRD: two words from the address with its low bits clear (kept in w3); a store's base is
// written back after both.
static void emitMemDouble(struct Compiler* c, const struct Inst* in) {
	struct Emitter* e = &c->e;
	flush(c);
	uint8_t* skip = condSkip(c, in->cond);
	memAddress(c, in);
	aLogicImm(e, A_AND_IMM, 3, 0, ~3u);
	aMov(e, 0, 3);
	if (in->load) {
		if (in->writeback) {
			storeGuest(c, in->rn, 2);
		}
		aBl(e, c->jc->mem[MEM_LOAD32]);
		storeGuest(c, in->rd, 0);
		aDpImm(e, A_ADD_IMM, 0, 3, 4);
		aBl(e, c->jc->mem[MEM_LOAD32]);
		storeGuest(c, in->rd + 1, 0);
	} else {
		aMov(e, 1, hostReg[in->rd]);
		aBl(e, c->jc->mem[MEM_STORE32]);
		aDpImm(e, A_ADD_IMM, 0, 3, 4);
		aMov(e, 1, hostReg[in->rd + 1]);
		aBl(e, c->jc->mem[MEM_STORE32]);
		if (in->writeback) {
			storeGuest(c, in->rn, 2);
		}
		storeExit(c, pcRead(in));
	}
	if (skip) {
		patchHere(e, skip);
	}
}

static void emitMem(struct Compiler* c, const struct Inst* in) {
	struct Emitter* e = &c->e;
	uint32_t const pc = pcRead(in);
	if (in->size == 8) {
		emitMemDouble(c, in);
		return;
	}
	flush(c);
	uint8_t* skip = condSkip(c, in->cond);
	memAddress(c, in);
	if (!in->load) {
		if (in->rd == 15) {
			aMovImm(e, 1, pc + 4);
		} else {
			aMov(e, 1, hostReg[in->rd]);
		}
	}
	if (in->writeback) {
		storeGuest(c, in->rn, 2);
	}
	aBl(e, c->jc->mem[memKind(in)]);
	if (in->load) {
		storeGuest(c, in->rd, 0);
		if (in->rd == 15) {
			loadedPcW0(c);
		}
	} else {
		storeExit(c, pc);
	}
	if (skip) {
		patchHere(e, skip);
	}
}

// LDM and STM: the first address in w2 and the written-back base in w3, as the base may be loaded
// over.
// A block transfer word by word through the memory routines: w2 = the first word's address.
static void emitTransferWords(struct Compiler* c, const struct Inst* in) {
	struct Emitter* e = &c->e;
	uint32_t const pc = pcRead(in);
	int k = 0;
	for (int i = 0; i < 16; ++i) {
		if (!(in->list & (1u << i))) {
			continue;
		}
		aAddImm(e, 0, 2, 4 * k, 16);
		if (!in->load) {
			if (i == 15) {
				aMovImm(e, 1, pc + (in->thumb ? 2 : 4));
			} else {
				aMov(e, 1, hostReg[i]);
			}
		}
		aBl(e, c->jc->mem[in->load ? MEM_LOAD32 : MEM_STORE32]);
		if (in->load) {
			storeGuest(c, i, 0);
		}
		++k;
	}
}

// LDM^ and STM^ (userBlockCompiles): before the transfer, the current mode's r13 and r14 in the list
// go to its bank's slots and, for a store, the user bank's come in; after it, a load's go to the user
// bank, and the current mode's come back.
static void userSwap(struct Compiler* c, const struct Inst* in, int bank, bool before) {
	struct Emitter* e = &c->e;
	for (int r = 13; r <= 14 && bank > 0; ++r) {
		if (!(in->list & (1u << r))) {
			continue;
		}
		uint32_t const mine = bankSlot(c->core, bank, r - 13), user = bankSlot(c->core, 0, r - 13);
		if (before) {
			aStr(e, hostReg[r], NDS_REG, mine);
			if (!in->load) {
				aLdr(e, hostReg[r], NDS_REG, user);
			}
		} else {
			if (in->load) {
				aStr(e, hostReg[r], NDS_REG, user);
			}
			aLdr(e, hostReg[r], NDS_REG, mine);
		}
	}
}

static void emitMultiple(struct Compiler* c, const struct Inst* in) {
	struct Emitter* e = &c->e;
	uint32_t const pc = pcRead(in);
	flush(c);
	uint8_t* skip = condSkip(c, in->cond);
	uint8_t* other = NULL;
	int const bank = in->userBank ? modeBank(c->block->mode) : 0;
	if (in->userBank) {
		aLdr(e, 0, NDS_REG, cpsrOffset(c->core));
		aLogicImm(e, A_AND_IMM, 0, 0, 0x1F);
		aDpImm(e, A_SUBS_IMM, ZR, 0, c->block->mode);
		other = aBcond(e, C_NE, NULL);
		userSwap(c, in, bank, true);
	}
	int const n = hostReg[in->rn];
	aAddImm(e, 3, n, transferEnd(in), 16);
	aAddImm(e, 2, n, transferStart(in), 16);
	aLogicImm(e, A_AND_IMM, 2, 2, ~3u);
	// Words within one page the memory routines would reach directly go straight to the host's
	// memory, in pairs, after the routines' test made once for them all; the rest go word by word
	// through the routines, from the cold code (as arqGBA's transfers in RAM).
	struct SlowTransfer* t = &c->transfers[c->transferCount++];
	t->in = in;
	t->siteCount = 0;
	int const count = __builtin_popcount(in->list);
	if (count > 1) {
		aAddImm(e, 4, 2, 4 * (count - 1), 16);
		aDp(e, A_EOR, 4, 4, 2, S_LSL, 0);
		aLsrImm(e, 4, 4, 12);
		t->sites[t->siteCount++] = aCbnz(e, 4, NULL);
	}
	aLsrImm(e, 4, 2, 12);
	aMovImm64(e, 5, (uint64_t) (uintptr_t) (c->jc->pages + (in->load ? 0 : PAGE_ENTRIES)));
	aLdst(e, L_LDRX, 4, 5, 4, L_LSL | 0x1000);
	t->sites[t->siteCount++] = cbzX(e, 4, NULL);
	aDp(e, A_ADD | W64, 4, 4, 2, S_LSL, 0);
	int regs[16];
	int words = 0;
	for (int i = 0; i < 16; ++i) {
		if (in->list & (1u << i)) {
			regs[words++] = i == 15 ? 1 : hostReg[i];
		}
	}
	if (!in->load && (in->list & 0x8000)) {
		aMovImm(e, 1, pc + (in->thumb ? 2 : 4));
	}
	int k = 0;
	for (; k + 1 < words; k += 2) {
		if (in->load) {
			aLdpW(e, regs[k], regs[k + 1], 4, 4 * k);
		} else {
			aStpW(e, regs[k], regs[k + 1], 4, 4 * k);
		}
	}
	if (k < words) {
		if (in->load) {
			aLdr(e, regs[k], 4, 4 * (unsigned) k);
		} else {
			aStr(e, regs[k], 4, 4 * (unsigned) k);
		}
	}
	if (in->load && (in->list & 0x8000)) {
		aStr(e, 1, NDS_REG, regOffset(c->core, 15));
	}
	aDpImm(e, A_ADD_IMM | W64, CYCLES, CYCLES, (unsigned) words * (c->core ? FAST_COST7 : FAST_COST9));
	t->resume = e->p;
	if (in->writeback) {
		storeGuest(c, in->rn, 3);
	}
	if (in->userBank) {
		userSwap(c, in, bank, false);
	}
	if (!in->load) {
		storeExit(c, pc);
	}
	if (in->load && (in->list & 0x8000)) {
		aLdr(e, 0, NDS_REG, regOffset(c->core, 15));
		loadedPcW0(c);
	}
	if (other) {
		uint8_t* over = aB(e, NULL);
		patchHere(e, other);
		aMovImm(e, 16, pc);
		aStr(e, 16, NDS_REG, regOffset(c->core, 15));
		interpretCall(c, in, pc);
		patchHere(e, over);
	}
	if (skip) {
		patchHere(e, skip);
	}
}

static void emitMul(struct Compiler* c, const struct Inst* in) {
	struct Emitter* e = &c->e;
	uint8_t* skip = condSkip(c, in->cond);
	// Thumb's MUL multiplies by the destination's old value; ARM's by Rs.
	int const a = guest(c, in->thumb ? in->rs : in->rm, 0, in);
	int const b = guest(c, in->thumb ? in->rd : in->rs, 1, in);
	int const d = hostReg[in->rd];
	aMadd(e, d, a, b, in->accumulate ? hostReg[in->rn] : ZR);
	if (in->setFlags && c->flagsLive) {
		logicalFlags(c, d, false, CARRY_SAME);
	}
	if (skip) {
		patchHere(e, skip);
	}
}

static void emitMull(struct Compiler* c, const struct Inst* in) {
	struct Emitter* e = &c->e;
	uint8_t* skip = condSkip(c, in->cond);
	int const m = guest(c, in->rm, 0, in);
	int const s = guest(c, in->rs, 1, in);
	if (in->signedMul) {
		aSmull(e, 0, m, s);
	} else {
		aUmull(e, 0, m, s);
	}
	if (in->accumulate) {
		aMov(e, 16, hostReg[in->rd]);
		aDp(e, A_ORR | W64, 16, 16, hostReg[in->rdHi], S_LSL, 32);
		aDp(e, A_ADD | W64, 0, 0, 16, S_LSL, 0);
	}
	if (in->setFlags && c->flagsLive) {
		logicalFlags(c, 0, true, CARRY_SAME);
	}
	aMov(e, hostReg[in->rd], 0);
	aLsrImmX(e, hostReg[in->rdHi], 0, 32);
	if (skip) {
		patchHere(e, skip);
	}
}

// rd = the signed top or bottom half of rn, as bit 5 (x) or 6 (y) of the opcode picks.
static void smulHalf(struct Emitter* e, int rd, int rn, bool top) {
	if (top) {
		aAsrImm(e, rd, rn, 16);
	} else {
		aSxth(e, rd, rn);
	}
}

// Rd = w0 + Rn, setting Q when the sum overflows; changes w1, w16 and the host's flags.
static void smulAccumulate(struct Compiler* c, const struct Inst* in) {
	struct Emitter* e = &c->e;
	aDp(e, A_ADDS, hostReg[in->rd], 0, hostReg[in->rn], S_LSL, 0);
	aCset(e, 1, C_VS);
	aLdr(e, 16, NDS_REG, cpsrOffset(c->core));
	aDp(e, A_ORR, 16, 16, 1, S_LSL, 27);
	aStr(e, 16, NDS_REG, cpsrOffset(c->core));
}

static void emitSmul(struct Compiler* c, const struct Inst* in) {
	struct Emitter* e = &c->e;
	uint8_t* skip = condSkip(c, in->cond);
	bool const xTop = in->opcode & 0x20;
	smulHalf(e, 1, hostReg[in->rs], in->opcode & 0x40);
	switch (in->op) {
	case 0x8:
		smulHalf(e, 0, hostReg[in->rm], xTop);
		aMadd(e, 0, 0, 1, ZR);
		smulAccumulate(c, in);
		break;
	case 0x9:
		// Rm times the half, bits 47-16 of the 48-bit product.
		aSmull(e, 0, hostReg[in->rm], 1);
		aAsrImmX(e, 0, 0, 16);
		if (xTop) {
			aMov(e, hostReg[in->rd], 0);
		} else {
			smulAccumulate(c, in);
		}
		break;
	case 0xA:
		// RdHi is in the Rd field, RdLo in the accumulator's.
		smulHalf(e, 0, hostReg[in->rm], xTop);
		aSmull(e, 0, 0, 1);
		aMov(e, 16, hostReg[in->rn]);
		aDp(e, A_ORR | W64, 16, 16, hostReg[in->rd], S_LSL, 32);
		aDp(e, A_ADD | W64, 0, 0, 16, S_LSL, 0);
		aMov(e, hostReg[in->rn], 0);
		aLsrImmX(e, hostReg[in->rd], 0, 32);
		break;
	default:
		smulHalf(e, 0, hostReg[in->rm], xTop);
		aMadd(e, hostReg[in->rd], 0, 1, ZR);
		break;
	}
	if (skip) {
		patchHere(e, skip);
	}
}

static void emitClz(struct Compiler* c, const struct Inst* in) {
	struct Emitter* e = &c->e;
	uint8_t* skip = condSkip(c, in->cond);
	aClz(e, hostReg[in->rd], hostReg[in->rm]);
	if (skip) {
		patchHere(e, skip);
	}
}

static void emitMrs(struct Compiler* c, const struct Inst* in) {
	struct Emitter* e = &c->e;
	uint8_t* skip = condSkip(c, in->cond);
	aBl(e, c->jc->flagsOut);
	aLdr(e, hostReg[in->rd], NDS_REG, cpuField(c->core, in->spsr ? offsetof(struct ArmCpu, spsr) : offsetof(struct ArmCpu, cpsr)));
	if (skip) {
		patchHere(e, skip);
	}
}

// An MRC from p15 that cp15ReadCompiles answers.
static void emitCp15Read(struct Compiler* c, const struct Inst* in) {
	struct Emitter* e = &c->e;
	uint32_t value;
	int const kind = cp15ReadCompiles(c->core, in, &value);
	uint8_t* skip = condSkip(c, in->cond);
	if (kind == CP15_FIELD) {
		aLdr(e, hostReg[in->rd], NDS_REG, value);
	} else {
		aMovImm(e, hostReg[in->rd], value);
	}
	if (skip) {
		patchHere(e, skip);
	}
}

static void emitMsrFlags(struct Compiler* c, const struct Inst* in) {
	struct Emitter* e = &c->e;
	uint8_t* skip = condSkip(c, in->cond);
	uint32_t const mask = in->fieldMask & 0xF8000000;
	aBl(e, c->jc->flagsOut);
	if (in->op2.isImm) {
		aMovImm(e, 1, in->op2.imm & mask);
	} else {
		andImm(e, 1, hostReg[in->op2.rm], mask, 16);
	}
	aLdr(e, 0, NDS_REG, cpsrOffset(c->core));
	andImm(e, 0, 0, ~mask, 16);
	aDp(e, A_ORR, 0, 0, 1, S_LSL, 0);
	aStr(e, 0, NDS_REG, cpsrOffset(c->core));
	aBl(e, c->jc->flagsIn);
	if (skip) {
		patchHere(e, skip);
	}
}

// MSR to the control byte (msrControlCompiles). Where the mode and instruction set stay and the CPU
// isn't in User mode, the new I and F (and the flags, when written) go straight into the CPSR, and
// unmasking IRQs with one waiting leaves for the run loop, as the interpreter's path does (its
// jitMustStop); otherwise the interpreter runs it.
// After the CPSR changed: leaves for the run loop, which takes the IRQ, when IRQs are on and one is
// waiting (r15 as the exit stores it, or NO_R15 when it is stored already). Changes w3, w16, w17.
static void irqExit(struct Compiler* c, uint32_t r15) {
	struct Emitter* e = &c->e;
	aLdr(e, 16, NDS_REG, cpsrOffset(c->core));
	uint8_t* masked = aTbnz(e, 16, 7, NULL);
	size_t const at = c->core ? offsetof(struct NDS, io7) : offsetof(struct NDS, io9);
	aLdr(e, 16, NDS_REG, (unsigned) (at + offsetof(struct CpuIo, ime)));
	uint8_t* off = aTbz(e, 16, 0, NULL);
	aLdr(e, 16, NDS_REG, (unsigned) (at + offsetof(struct CpuIo, ie)));
	aLdr(e, 17, NDS_REG, (unsigned) (at + offsetof(struct CpuIo, irqFlags)));
	aDp(e, A_AND, 16, 16, 17, S_LSL, 0);
	if (c->core) {
		aAddImmX(e, 3, NDS_REG, (uint32_t) offsetof(struct NDS, ie2));
		aLdr(e, 17, 3, 0);
		aLdr(e, 3, 3, (unsigned) (offsetof(struct NDS, irqFlags2) - offsetof(struct NDS, ie2)));
		aDp(e, A_AND, 17, 17, 3, S_LSL, 0);
		aDp(e, A_ORR, 16, 16, 17, S_LSL, 0);
	}
	addStub(c, aCbnz(e, 16, NULL), r15, c->jc->exit);
	patchHere(e, masked);
	patchHere(e, off);
}

// Writes the CPSR in w1 with the CPU whole: the CPU's own write switches the register bank.
static void setCpsrW1(struct Compiler* c) {
	struct Emitter* e = &c->e;
	aMovX(e, 0, NDS_REG);
	aMovImm64(e, 16, (uint64_t) (uintptr_t) c->jc->ops.setCpsr);
	aBlr(e, 16);
}

// MSR to the SPSR: the fields merged as ARM(cpuMsr) does.
static void emitMsrSpsr(struct Compiler* c, const struct Inst* in) {
	struct Emitter* e = &c->e;
	uint32_t const mask = msrSpsrMask(c->core, in);
	uint8_t* skip = condSkip(c, in->cond);
	if (in->op2.isImm) {
		aMovImm(e, 1, in->op2.imm & mask);
	} else {
		andImm(e, 1, hostReg[in->op2.rm], mask, 16);
	}
	uint32_t const spsr = cpuField(c->core, offsetof(struct ArmCpu, spsr));
	aLdr(e, 0, NDS_REG, spsr);
	andImm(e, 0, 0, ~mask, 16);
	aDp(e, A_ORR, 0, 0, 1, S_LSL, 0);
	aLogicImm(e, A_ORR_IMM, 0, 0, 0x10);
	aStr(e, 0, NDS_REG, spsr);
	if (skip) {
		patchHere(e, skip);
	}
}

// SUBS pc, Rn, #imm and MOVS pc, Rm: the SPSR to the CPSR (with the bank), then the jump, by the run
// loop when an IRQ is waiting. User and System mode, without an SPSR, go to the interpreter.
static void emitReturn(struct Compiler* c, const struct Inst* in) {
	struct Emitter* e = &c->e;
	uint32_t const pc = pcRead(in);
	flush(c);
	uint8_t* skip = condSkip(c, in->cond);
	aLdr(e, 0, NDS_REG, cpsrOffset(c->core));
	aLogicImm(e, A_AND_IMM, 0, 0, 0x1F);
	aDpImm(e, A_SUBS_IMM, ZR, 0, 0x10);
	uint8_t* user = aBcond(e, C_EQ, NULL);
	aDpImm(e, A_SUBS_IMM, ZR, 0, 0x1F);
	uint8_t* system = aBcond(e, C_EQ, NULL);
	aBl(e, c->jc->spill);
	if (in->op == ALU_SUB) {
		aAddImm(e, 0, hostReg[in->rn], -(int32_t) in->op2.imm, 16);
	} else {
		aMov(e, 0, hostReg[in->op2.rm]);
	}
	aStr(e, 0, NDS_REG, regOffset(c->core, 15));
	aLdr(e, 1, NDS_REG, cpuField(c->core, offsetof(struct ArmCpu, spsr)));
	setCpsrW1(c);
	aBl(e, c->jc->reload);
	// r15 as ARM(stepReload) leaves it, in the instruction set the SPSR gave.
	aLdr(e, 0, NDS_REG, regOffset(c->core, 15));
	aLogicImm(e, A_AND_IMM, 0, 0, ~1u);
	aLdr(e, 16, NDS_REG, cpsrOffset(c->core));
	aUbfx(e, 16, 16, 5, 1);
	aDpImm(e, A_ADD_IMM, 0, 0, 4);
	aDp(e, A_SUB, 0, 0, 16, S_LSL, 1);
	aStr(e, 0, NDS_REG, regOffset(c->core, 15));
	irqExit(c, NO_R15);
	aB(e, c->jc->dispatch);
	patchHere(e, user);
	patchHere(e, system);
	aMovImm(e, 16, pc);
	aStr(e, 16, NDS_REG, regOffset(c->core, 15));
	interpretCall(c, in, pc);
	if (skip) {
		patchHere(e, skip);
	}
}

static void emitMsrControl(struct Compiler* c, const struct Inst* in) {
	struct Emitter* e = &c->e;
	uint32_t const pc = pcRead(in);
	uint32_t const mask = 0xC0 | ((in->fieldMask & 0xFF000000) ? (c->core ? 0xF0000000u : 0xF8000000u) : 0);
	flush(c);
	uint8_t* skip = condSkip(c, in->cond);
	aBl(e, c->jc->flagsOut);
	if (in->op2.isImm) {
		aMovImm(e, 1, in->op2.imm);
	} else {
		aMov(e, 1, hostReg[in->op2.rm]);
	}
	aLdr(e, 0, NDS_REG, cpsrOffset(c->core));
	aDp(e, A_EOR, 2, 0, 1, S_LSL, 0);
	// The mode's low bits (bit 4 can't be written) and T.
	andImm(e, 2, 2, 0x2F, 16);
	uint8_t* changes = aCbnz(e, 2, NULL);
	aLogicImm(e, A_AND_IMM, 2, 0, 0x1F);
	aDpImm(e, A_SUBS_IMM, ZR, 2, 0x10);
	uint8_t* user = aBcond(e, C_EQ, NULL);
	andImm(e, 1, 1, mask, 16);
	andImm(e, 0, 0, ~mask, 16);
	aDp(e, A_ORR, 0, 0, 1, S_LSL, 0);
	aStr(e, 0, NDS_REG, cpsrOffset(c->core));
	if (in->fieldMask & 0xFF000000) {
		aBl(e, c->jc->flagsIn);
	}
	uint8_t* masked = aTbnz(e, 0, 7, NULL);
	size_t const at = c->core ? offsetof(struct NDS, io7) : offsetof(struct NDS, io9);
	aLdr(e, 16, NDS_REG, (unsigned) (at + offsetof(struct CpuIo, ime)));
	uint8_t* off = aTbz(e, 16, 0, NULL);
	aLdr(e, 16, NDS_REG, (unsigned) (at + offsetof(struct CpuIo, ie)));
	aLdr(e, 17, NDS_REG, (unsigned) (at + offsetof(struct CpuIo, irqFlags)));
	aDp(e, A_AND, 16, 16, 17, S_LSL, 0);
	if (c->core) {
		aAddImmX(e, 2, NDS_REG, (uint32_t) offsetof(struct NDS, ie2));
		aLdr(e, 17, 2, 0);
		aLdr(e, 2, 2, (unsigned) (offsetof(struct NDS, irqFlags2) - offsetof(struct NDS, ie2)));
		aDp(e, A_AND, 17, 17, 2, S_LSL, 0);
		aDp(e, A_ORR, 16, 16, 17, S_LSL, 0);
	}
	addStub(c, aCbnz(e, 16, NULL), pc, c->jc->exit);
	uint8_t* done = aB(e, NULL);
	// A change of mode (not of T, and not from User mode): the CPU's own write with the CPU whole.
	patchHere(e, changes);
	uint8_t* state = aTbnz(e, 2, 5, NULL);
	aLogicImm(e, A_AND_IMM, 2, 0, 0x1F);
	aDpImm(e, A_SUBS_IMM, ZR, 2, 0x10);
	uint8_t* fromUser = aBcond(e, C_EQ, NULL);
	aBl(e, c->jc->spill);
	uint32_t const modeMask = mask | 0x0F;
	if (in->op2.isImm) {
		aMovImm(e, 1, in->op2.imm & modeMask);
	} else {
		andImm(e, 1, hostReg[in->op2.rm], modeMask, 16);
	}
	aLdr(e, 0, NDS_REG, cpsrOffset(c->core));
	andImm(e, 0, 0, ~modeMask, 16);
	aDp(e, A_ORR, 1, 1, 0, S_LSL, 0);
	setCpsrW1(c);
	aBl(e, c->jc->reload);
	irqExit(c, pc);
	uint8_t* switched = aB(e, NULL);
	patchHere(e, state);
	patchHere(e, fromUser);
	patchHere(e, user);
	aMovImm(e, 16, pc);
	aStr(e, 16, NDS_REG, regOffset(c->core, 15));
	interpretCall(c, in, pc);
	patchHere(e, switched);
	patchHere(e, done);
	patchHere(e, masked);
	patchHere(e, off);
	if (skip) {
		patchHere(e, skip);
	}
}

// SWP: a load and a store through the memory routines, as LDR and STR, with the address in w3 and
// the loaded value in w4 (which the routines keep); with r15 as the address or the value, the CPU's
// load and store with the CPU whole, w22 and w23, spilled, keeping the address and the loaded value.
static void emitSwap(struct Compiler* c, const struct Inst* in) {
	struct Emitter* e = &c->e;
	flush(c);
	uint8_t* skip = condSkip(c, in->cond);
	if (in->rn != 15 && in->rm != 15) {
		aMov(e, 3, hostReg[in->rn]);
		aMov(e, 0, 3);
		aBl(e, c->jc->mem[in->size == 4 ? MEM_LOAD32 : MEM_LOAD8]);
		aMov(e, 4, 0);
		aMov(e, 0, 3);
		aMov(e, 1, hostReg[in->rm]);
		aBl(e, c->jc->mem[in->size == 4 ? MEM_STORE32 : MEM_STORE8]);
		storeGuest(c, in->rd, 4);
		storeExit(c, pcRead(in));
		if (skip) {
			patchHere(e, skip);
		}
		return;
	}
	aBl(e, c->jc->spill);
	aLdr(e, 22, NDS_REG, regOffset(c->core, in->rn));
	aMovX(e, 0, NDS_REG);
	aMov(e, 1, 22);
	aMovImm(e, 2, in->size);
	aMovImm(e, 3, 0);
	aMovImm64(e, 16, (uint64_t) (uintptr_t) c->jc->ops.load);
	aBlr(e, 16);
	aMov(e, 23, 0);
	aMovX(e, 0, NDS_REG);
	aMov(e, 1, 22);
	aLdr(e, 2, NDS_REG, regOffset(c->core, in->rm));
	aMovImm(e, 3, in->size);
	aMovImm64(e, 16, (uint64_t) (uintptr_t) c->jc->ops.store);
	aBlr(e, 16);
	aStr(e, 23, NDS_REG, regOffset(c->core, in->rd));
	aBl(e, c->jc->reload);
	storeExit(c, pcRead(in));
	if (skip) {
		patchHere(e, skip);
	}
}

// BX and BLX to a register.
static void emitBx(struct Compiler* c, const struct Inst* in) {
	struct Emitter* e = &c->e;
	flush(c);
	uint8_t* skip = condSkip(c, in->cond);
	aMov(e, 0, guest(c, in->rm, 0, in));
	if (in->link) {
		storeGuestImm(c, 14, in->thumb ? (in->address + 2) | 1 : in->address + 4);
	}
	interworkW0(c);
	jumpW0(c);
	if (skip) {
		patchHere(e, skip);
	}
}

// Goes on to the block at target while there's time, else leaves with r15 set.
static void goOn(struct Compiler* c, uint32_t target, bool thumb) {
	struct Emitter* e = &c->e;
	uint32_t const r15 = (target & ~1u) + (thumb ? 2 : 4);
	flush(c);
	if (*c->linkCount == MAX_LINKS) {
		addStub(c, aB(e, NULL), r15, c->jc->exit);
		return;
	}
	cmpZeroX(e, CYCLES);
	addStub(c, aBcond(e, C_GE, NULL), r15, c->jc->exit);
	uint8_t* site = aB(e, NULL);
	addStub(c, site, r15, c->jc->exit);
	c->links[(*c->linkCount)++] = (struct JitLink) { .key = (target & ~1u) | thumb, .site = site };
}

// A reading loop's branch back: when the registers it writes and the flags are as the last pass
// left them, the time goes to the end of the slice; otherwise they're kept for the next pass, which
// runs while there's time.
static void emitIdleLoop(struct Compiler* c, const struct Inst* in) {
	struct Emitter* e = &c->e;
	struct JitIdle* idle = &c->block->idle;
	uint32_t const r15 = (in->target & ~1u) + (in->thumb ? 2 : 4);
	uint32_t const regs = offsetof(struct JitIdle, regs);
	aMovImm64(e, 8, (uint64_t) (uintptr_t) idle);
	aLdrb(e, 16, 8, offsetof(struct JitIdle, valid));
	uint8_t* keeps[18];
	int keepCount = 0;
	keeps[keepCount++] = aCbz(e, 16, NULL);
	for (int r = 0; r < 15; ++r) {
		if (idle->written >> r & 1) {
			aLdr(e, 16, 8, regs + 4 * (uint32_t) r);
			aDp(e, A_SUBS, ZR, hostReg[r], 16, S_LSL, 0);
			keeps[keepCount++] = aBcond(e, C_NE, NULL);
		}
	}
	if (idle->written >> 16 & 1) {
		aLdr(e, 16, 8, regs + 64);
		aDp(e, A_SUBS, ZR, FLAGS, 16, S_LSL, 0);
		keeps[keepCount++] = aBcond(e, C_NE, NULL);
	}
	cmpZeroX(e, CYCLES);
	aCselX(e, CYCLES, CYCLES, ZR, C_GE);
	addStub(c, aB(e, NULL), r15, c->jc->exit);
	for (int i = 0; i < keepCount; ++i) {
		patchHere(e, keeps[i]);
	}
	for (int r = 0; r < 15; ++r) {
		if (idle->written >> r & 1) {
			aStr(e, hostReg[r], 8, regs + 4 * (uint32_t) r);
		}
	}
	aStr(e, FLAGS, 8, regs + 64);
	aMovImm(e, 16, 1);
	aStrb(e, 16, 8, offsetof(struct JitIdle, valid));
	cmpZeroX(e, CYCLES);
	addStub(c, aBcond(e, C_GE, NULL), r15, c->jc->exit);
	aB(e, c->loop);
}

static void emitBranch(struct Compiler* c, const struct Inst* in, const struct Inst* bl1) {
	struct Emitter* e = &c->e;
	flush(c);
	uint8_t* skip = condSkip(c, in->cond);
	if (in->kind == I_B) {
		if (in->link) {
			storeGuestImm(c, 14, in->address + 4);
		}
		if (c->block->isIdle && !in->link && (in->target & ~1u) == (c->block->key & ~1u)) {
			emitIdleLoop(c, in);
		} else {
			goOn(c, in->target, in->thumb);
		}
	} else if (in->kind == I_BLX) {
		storeGuestImm(c, 14, in->address + 4);
		aLdr(e, 16, NDS_REG, cpsrOffset(c->core));
		aLogicImm(e, A_ORR_IMM, 16, 16, PSR_T);
		aStr(e, 16, NDS_REG, cpsrOffset(c->core));
		goOn(c, in->target, true);
	} else if (in->kind == I_BLX2) {
		// Thumb's BLX, second half, to ARM.
		if (!bl1) {
			aAddImm(e, 0, hostReg[14], (int32_t) in->target, 16);
			aLogicImm(e, A_AND_IMM, 0, 0, ~3u);
		}
		storeGuestImm(c, 14, (in->address + 2) | 1);
		aLdr(e, 16, NDS_REG, cpsrOffset(c->core));
		aLogicImm(e, A_AND_IMM, 16, 16, ~PSR_T);
		aStr(e, 16, NDS_REG, cpsrOffset(c->core));
		if (bl1) {
			goOn(c, (bl1->target + in->target) & ~3u, false);
		} else {
			jumpW0(c);
		}
	} else if (bl1) {
		// Thumb's BL, second half: the target is known when the first half came just before.
		storeGuestImm(c, 14, (in->address + 2) | 1);
		goOn(c, bl1->target + in->target, true);
	} else {
		aAddImm(e, 0, hostReg[14], (int32_t) in->target, 16);
		aLogicImm(e, A_AND_IMM, 0, 0, ~1u);
		aDpImm(e, A_ADD_IMM, 0, 0, 2);
		aStr(e, 0, NDS_REG, regOffset(c->core, 15));
		storeGuestImm(c, 14, (in->address + 2) | 1);
		aB(e, c->jc->exit);
	}
	if (skip) {
		patchHere(e, skip);
		goOn(c, in->address + (in->thumb ? 2 : 4), in->thumb);
	}
}

bool backendCompile(struct Jit* jit, int core, struct Block* block, const struct JitInst* insts, struct JitLink* links, int* linkCount) {
	struct Compiler compiler = { .jc = &jit->core[core], .core = core, .block = block, .links = links, .linkCount = linkCount };
	struct Compiler* c = &compiler;
	struct Emitter* e = &c->e;
	int const count = block->count;
	if (jit->codeNext + BLOCK_ROOM > jit->codeEnd) {
		return false;
	}
	e->start = jit->codeNext;
	e->p = jit->codeNext;
	e->end = jit->codeNext + BLOCK_ROOM;
	*linkCount = 0;
	block->entry = e->p;
	if (block->isIdle) {
		aMovImm64(e, 16, (uint64_t) (uintptr_t) &block->idle.valid);
		aStrb(e, ZR, 16, 0);
	}
	// The guard: a branch to the next instruction until the block's code changes.
	c->loop = e->p;
	block->guard = aB(e, NULL);
	patchHere(e, block->guard);
	liveFlags(core, insts, count, c->live);
	bool ended = false;
	const struct Inst* bl1 = NULL;
	for (int i = 0; i < count && !ended; ++i) {
		const struct Inst* in = &insts[i].in;
		c->pending += insts[i].cost;
		c->flagsLive = c->live[i];
		const struct Inst* before = bl1;
		bl1 = NULL;
		switch (in->kind) {
		case I_ALU:
			if (aluCompiles(in)) {
				emitAlu(c, in);
			} else if (returnCompiles(in)) {
				emitReturn(c, in);
			} else {
				emitInterpret(c, in);
			}
			break;
		case I_MEM:
			if (memCompiles(in)) {
				emitMem(c, in);
			} else {
				emitInterpret(c, in);
			}
			break;
		case I_B:
		case I_BL2:
		case I_BLX:
		case I_BLX2:
			emitBranch(c, in, before && before->cond == COND_AL ? before : NULL);
			ended = true;
			break;
		case I_BLOCK:
			if (blockCompiles(in) || (userBlockCompiles(in) && modeBank(c->block->mode) >= 0)) {
				emitMultiple(c, in);
			} else {
				emitInterpret(c, in);
			}
			break;
		case I_BX:
			emitBx(c, in);
			break;
		case I_MUL:
			if (mulCompiles(core, in)) {
				emitMul(c, in);
			} else {
				emitInterpret(c, in);
			}
			break;
		case I_MULL:
			if (mullCompiles(core, in)) {
				emitMull(c, in);
			} else {
				emitInterpret(c, in);
			}
			break;
		case I_SMUL:
			if (smulCompiles(core, in)) {
				emitSmul(c, in);
			} else {
				emitInterpret(c, in);
			}
			break;
		case I_CLZ:
			if (in->rd != 15 && in->rm != 15) {
				emitClz(c, in);
			} else {
				emitInterpret(c, in);
			}
			break;
		case I_MRS:
			if (in->rd != 15) {
				emitMrs(c, in);
			} else {
				emitInterpret(c, in);
			}
			break;
		case I_COPROC: {
			uint32_t value;
			if (cp15ReadCompiles(core, in, &value) != CP15_NONE) {
				emitCp15Read(c, in);
			} else if (cp15CacheOp(core, in)) {
				// Nothing to do in Fast mode.
			} else {
				emitInterpret(c, in);
			}
			break;
		}
		case I_MSR:
			if (msrCompiles(core, in)) {
				emitMsrFlags(c, in);
			} else if (msrControlCompiles(in)) {
				emitMsrControl(c, in);
			} else if (msrSpsrCompiles(in)) {
				emitMsrSpsr(c, in);
			} else {
				emitInterpret(c, in);
			}
			break;
		case I_SWP:
			if (in->rd != 15) {
				emitSwap(c, in);
			} else {
				emitInterpret(c, in);
			}
			break;
		case I_NOP:
			break;
		case I_BL1: {
			uint8_t* skip = condSkip(c, in->cond);
			storeGuestImm(c, 14, in->target);
			if (skip) {
				patchHere(e, skip);
			}
			bl1 = in;
			break;
		}
		default:
			emitInterpret(c, in);
			break;
		}
	}
	if (!ended) {
		const struct Inst* last = &insts[count - 1].in;
		uint32_t const next = last->address + (last->thumb ? 2 : 4);
		// An instruction that halted the CPU or let an IRQ in has left already (jitMustStop).
		goOn(c, next, last->thumb);
	}
	// Cold code: the block transfers' word-by-word ways, then the stubs, one for each r15 and
	// routine.
	for (int i = 0; i < c->transferCount; ++i) {
		const struct SlowTransfer* t = &c->transfers[i];
		for (int j = 0; j < t->siteCount; ++j) {
			patchHere(e, t->sites[j]);
		}
		emitTransferWords(c, t->in);
		aB(e, t->resume);
	}
	for (int i = 0; i < c->stubCount; ++i) {
		struct Stub* s = &c->stubs[i];
		uint8_t* site = s->site;
		int j = 0;
		while (j < i && (c->stubs[j].r15 != s->r15 || c->stubs[j].to != s->to)) {
			++j;
		}
		if (j < i) {
			s->site = c->stubs[j].site;
		} else {
			s->site = e->p;
			if (s->r15 != NO_R15) {
				aMovImm(e, 16, s->r15);
				aStr(e, 16, NDS_REG, regOffset(core, 15));
			}
			aB(e, s->to);
		}
		if (e->p <= e->end) {
			patchBranch(site, s->site);
		}
	}
	block->leave = e->p;
	aMovImm(e, 16, (block->key & ~1u) + ((block->key & 1) ? 2 : 4));
	aStr(e, 16, NDS_REG, regOffset(core, 15));
	aB(e, c->jc->exit);
	if (e->p > e->end) {
		return false;
	}
	flushCode(e->start, e->p);
	jit->codeNext = (uint8_t*) (((uintptr_t) e->p + 15) & ~(uintptr_t) 15);
	return true;
}
