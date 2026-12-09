/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 * Licensed under the GNU General Public License, version 2 or (at your option) any later version: see LICENSE. */
#include "../jit-compile.h"
#include "a32/emit.h"

#include <stddef.h>
#include <stdio.h>

// The 32-bit ARM backend, laid out as arqGBA's. Register use in generated code:
//   r11  the machine (struct NDS)
//   r10  time counted from jitUntil (time - jitUntil): 32 bits, as a slice is short
//   r9   guest NZCV in bits 31-28 (its other bits may be anything)
//   r4-r8  guest r0-r4; r5-r15 stay in the CPU's struct
//   r0-r3, r12, lr  scratch; memory routines take the address in r0 and a store's value in r1,
//   return a load in r0, and change r0-r3, r12, lr and the host's flags
//   [sp] and [sp, #4]: two words blocks keep across memory routines
// The host's shifter and flags work as the guest's do, so data processing compiles to the same
// instruction, between an MSR that gives the host the guest's flags and an MRS that takes them back.
// Blocks run on enter's frame and reach the shared routines with BL and B; their own conditional
// branches go to cold stubs at their end. The interpreter they hand instructions to sees the CPU
// whole (spill before, reload after).

enum {
	R_FLAGS = R9,
	R_CYC = R10,
	R_NDS = R11,
	PSR_NZCV = 0xF0000000u,
	BIT_N = 31,
	BIT_Z = 30,
	BIT_C = 29,
	BIT_V = 28,
};

static const int8_t hostReg[16] = { R4, R5, R6, R7, R8, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1 };

_Static_assert(sizeof(struct JitEntry) == 12 && offsetof(struct JitEntry, entry) == 8, "dispatch's table layout");
_Static_assert(sizeof(uintptr_t) == 4, "a 32-bit host");
// The CPUs, the slice's end, jitExit and CP15's control register within LDR's reach of r11, so
// reaching them changes no scratch register.
_Static_assert(offsetof(struct NDS, cp15) + offsetof(struct Cp15, control) < 4096 && offsetof(struct NDS, jitExit) < 4096, "near fields");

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
	__builtin___clear_cache((char*) start, (char*) end);
}

void backendPatchJump(uint8_t* site, const void* target) {
	patchBranch(site, target);
	flushCode(site, site + 4);
}

// Calls a C function anywhere in the address space.
static void callAbs(struct Emitter* e, const void* fn) {
	aMovI(e, R12, (uint32_t) (uintptr_t) fn);
	aBlx(e, R12);
}

// A word or byte of struct NDS; a far one goes through r12.
static void fieldAccess(struct Emitter* e, bool load, bool byte, int rt, uint32_t offset) {
	if (offset < 4096) {
		aMem(e, C_AL, load, byte, rt, R_NDS, (int32_t) offset);
	} else {
		aMovI(e, R12, offset);
		aMemR(e, load, byte, rt, R_NDS, R12, 0);
	}
}

static void ldrF(struct Emitter* e, int rt, uint32_t offset) {
	fieldAccess(e, true, false, rt, offset);
}

static void strF(struct Emitter* e, int rt, uint32_t offset) {
	fieldAccess(e, false, false, rt, offset);
}

// rd = rn & value, through tmp when the constant has no encoding.
static void andImm(struct Emitter* e, int rd, int rn, uint32_t value, int tmp) {
	if (immEncode(value) >= 0) {
		aDpI(e, C_AL, D_AND, false, rd, rn, value);
	} else if (immEncode(~value) >= 0) {
		aDpI(e, C_AL, D_BIC, false, rd, rn, ~value);
	} else {
		aMovI(e, tmp, value);
		aDpR(e, C_AL, D_AND, false, rd, rn, tmp, S_LSL, 0);
	}
}

// CMP rn, #0
static void cmpZero(struct Emitter* e, int rn) {
	aDpI(e, C_AL, D_CMP, true, 0, rn, 0);
}

// Shared routines.

// The CPU's NZCV from r9; changes r0 and r12.
static void emitFlagsOut(struct Emitter* e, int core) {
	ldrF(e, R0, cpsrOffset(core));
	aDpI(e, C_AL, D_BIC, false, R0, R0, PSR_NZCV);
	aDpI(e, C_AL, D_AND, false, R12, R_FLAGS, PSR_NZCV);
	aDpR(e, C_AL, D_ORR, false, R0, R0, R12, S_LSL, 0);
	strF(e, R0, cpsrOffset(core));
}

// Stores the guest registers, the time and the flags to the CPU; changes r0, r12 and the host's
// flags.
static void emitSpill(struct Emitter* e, int core) {
	for (int r = 0; r < 5; ++r) {
		strF(e, hostReg[r], regOffset(core, r));
	}
	// time = jitUntil + r10, sign-extended.
	ldrF(e, R0, UNTIL);
	aDpR(e, C_AL, D_ADD, true, R0, R0, R_CYC, S_LSL, 0);
	strF(e, R0, timeOffset(core));
	ldrF(e, R0, UNTIL + 4);
	aDpR(e, C_AL, D_ADC, false, R0, R0, R_CYC, S_ASR, 31);
	strF(e, R0, timeOffset(core) + 4);
	emitFlagsOut(e, core);
	aBx(e, LR);
}

// The other way; keeps r1-r3.
static void emitReload(struct Emitter* e, int core) {
	for (int r = 0; r < 5; ++r) {
		ldrF(e, hostReg[r], regOffset(core, r));
	}
	ldrF(e, R0, timeOffset(core));
	ldrF(e, R12, UNTIL);
	aDpR(e, C_AL, D_SUB, false, R_CYC, R0, R12, S_LSL, 0);
	ldrF(e, R_FLAGS, cpsrOffset(core));
	aBx(e, LR);
}

// The way in from C (enter(nds, entry)): saves the host's registers (ten, and the two scratch words,
// keep the stack 8-byte aligned), loads the guest's, and jumps to the block.
static void emitEnter(struct Emitter* e, const struct JitCore* jc) {
	aPush(e, 0x5FF0);
	aDpI(e, C_AL, D_SUB, false, SP, SP, 8);
	aMov(e, R_NDS, R0);
	aBl(e, jc->reload);
	aBx(e, R1);
}

// The way back out, with r15 set: stores the guest registers and restores the host's.
static void emitExit(struct Emitter* e, const struct JitCore* jc) {
	aBl(e, jc->spill);
	aDpI(e, C_AL, D_ADD, false, SP, SP, 8);
	aPop(e, 0x9FF0);
}

// Leaves after an I/O write, which the run loop looks at.
static void emitExitIo(struct Emitter* e, const struct JitCore* jc) {
	aMovI(e, R0, 0);
	aStrb(e, R0, R_NDS, JIT_EXIT);
	aB(e, C_AL, jc->exit);
}

// Goes to the block for the r15 in r0 (as the CPU keeps it, past the instruction) while there's
// time, else leaves with it set; dispatchCpu takes r15 from the CPU.
static void emitDispatch(struct Emitter* e, int core, struct JitCore* jc) {
	jc->dispatchCpu = e->p;
	ldrF(e, R0, regOffset(core, 15));
	jc->dispatch = e->p;
	strF(e, R0, regOffset(core, 15));
	cmpZero(e, R_CYC);
	aB(e, C_GE, jc->exit);
	// The key: ARM (r15 - 4) & ~3, Thumb (r15 - 2) | 1.
	ldrF(e, R12, cpsrOffset(core));
	aDpI(e, C_AL, D_TST, true, 0, R12, PSR_T);
	aDpI(e, C_EQ, D_SUB, false, R1, R0, 4);
	aDpI(e, C_EQ, D_BIC, false, R1, R1, 3);
	aDpI(e, C_NE, D_SUB, false, R1, R0, 2);
	aDpI(e, C_NE, D_ORR, false, R1, R1, 1);
	aMovI(e, R2, JIT_HASH);
	aMul(e, false, R2, R1, R2);
	aDpR(e, C_AL, D_MOV, false, R2, 0, R2, S_LSR, 32 - JIT_TABLE_BITS);
	aMovI(e, R3, (uint32_t) (uintptr_t) jc->entries);
	// Entries of 12 bytes.
	aDpR(e, C_AL, D_ADD, false, R2, R2, R2, S_LSL, 1);
	aDpR(e, C_AL, D_ADD, false, R3, R3, R2, S_LSL, 2);
	aLdr(e, R12, R3, 0);
	aDpR(e, C_AL, D_CMP, true, 0, R12, R1, S_LSL, 0);
	aB(e, C_NE, jc->exit);
	aLdr(e, R12, R3, 8);
	cmpZero(e, R12);
	aB(e, C_EQ, jc->exit);
	aBx(e, R12);
}

// A memory access: the page table's fast path, else the CPU's load or store. The fast path's cost
// goes on the time here; the CPU's own adds its cost. The bus doesn't look at the CPU's registers or
// flags, only its time; C keeps r4-r11 as the host's calling convention has it.
static void emitMemRoutine(struct Emitter* e, const struct JitCore* jc, int core, int kind) {
	int const size = accessSize(kind);
	bool const store = isStore(kind);
	aMovI(e, R2, (uint32_t) (uintptr_t) (jc->pages + (store ? PAGE_ENTRIES : 0)));
	aDpR(e, C_AL, D_MOV, false, R3, 0, R0, S_LSR, 12);
	aMemR(e, true, false, R2, R2, R3, 2);
	cmpZero(e, R2);
	uint8_t* slow = aB(e, C_EQ, NULL);
	uint8_t* misaligned = NULL;
	if (size > 1) {
		aDpI(e, C_AL, D_TST, true, 0, R0, (uint32_t) size - 1);
		misaligned = aB(e, C_NE, NULL);
	}
	switch (kind) {
	case MEM_LOAD32:
		aMemR(e, true, false, R0, R2, R0, 0);
		break;
	case MEM_LOAD16:
		aMemHR(e, true, H_HALF, R0, R2, R0);
		break;
	case MEM_LOAD8:
		aMemR(e, true, true, R0, R2, R0, 0);
		break;
	case MEM_LOADS8:
		aMemHR(e, true, H_SBYTE, R0, R2, R0);
		break;
	case MEM_LOADS16:
		aMemHR(e, true, H_SHALF, R0, R2, R0);
		break;
	case MEM_STORE32:
		aMemR(e, false, false, R1, R2, R0, 0);
		break;
	case MEM_STORE16:
		aMemHR(e, false, H_HALF, R1, R2, R0);
		break;
	default:
		aMemR(e, false, true, R1, R2, R0, 0);
		break;
	}
	aDpI(e, C_AL, D_ADD, false, R_CYC, R_CYC, core ? FAST_COST7 : FAST_COST9);
	aBx(e, LR);
	patchHere(e, slow);
	if (misaligned) {
		patchHere(e, misaligned);
	}
	aPush(e, (1u << R3) | (1u << LR));
	// The time, for the CPU's access.
	ldrF(e, R2, UNTIL);
	aDpR(e, C_AL, D_ADD, true, R2, R2, R_CYC, S_LSL, 0);
	strF(e, R2, timeOffset(core));
	ldrF(e, R2, UNTIL + 4);
	aDpR(e, C_AL, D_ADC, false, R2, R2, R_CYC, S_ASR, 31);
	strF(e, R2, timeOffset(core) + 4);
	if (store) {
		aMovI(e, R3, (uint32_t) size);
		aMov(e, R2, R1);
		aMov(e, R1, R0);
	} else {
		aMov(e, R1, R0);
		aMovI(e, R2, (uint32_t) size);
		aMovI(e, R3, isSigned(kind));
	}
	aMov(e, R0, R_NDS);
	callAbs(e, (const void*) (store ? (uintptr_t) jc->ops.store : (uintptr_t) jc->ops.load));
	ldrF(e, R1, timeOffset(core));
	ldrF(e, R2, UNTIL);
	aDpR(e, C_AL, D_SUB, false, R_CYC, R1, R2, S_LSL, 0);
	aPop(e, (1u << R3) | (1u << PC));
}

static void align16(struct Emitter* e) {
	while ((uintptr_t) e->p & 15) {
		emit32(e, 0xE320F000);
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
		jc->spill = routine(e, "spill", core);
		emitSpill(e, core);
		jc->reload = routine(e, "reload", core);
		emitReload(e, core);
		jc->flagsOut = routine(e, "flagsOut", core);
		emitFlagsOut(e, core);
		aBx(e, LR);
		jc->exit = routine(e, "exit", core);
		emitExit(e, jc);
		jc->exitIo = routine(e, "exitIo", core);
		emitExitIo(e, jc);
		routine(e, "dispatch", core);
		emitDispatch(e, core, jc);
		for (int kind = 0; kind < MEM_KINDS; ++kind) {
			jc->mem[kind] = routine(e, memNames[kind], core);
			emitMemRoutine(e, jc, core, kind);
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
	// Whether the host's NZCV are the guest's (as r9's always are) here, so conditions and the
	// operations that read C or keep V use them without an MSR.
	bool hostOk;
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
		aAddI(&c->e, R_CYC, R_CYC, c->pending, R12);
		c->pending = 0;
	}
}

// The host register holding a guest register: its own, or scratch with it loaded; r15 is put in
// scratch, as it reads in the instruction.
static int guest(struct Compiler* c, int r, int scratch, const struct Inst* in) {
	if (r == 15) {
		aMovI(&c->e, scratch, pcRead(in));
		return scratch;
	}
	if (hostReg[r] >= 0) {
		return hostReg[r];
	}
	ldrF(&c->e, scratch, regOffset(c->core, r));
	return scratch;
}

static void storeGuest(struct Compiler* c, int r, int src) {
	if (r != 15 && hostReg[r] >= 0) {
		aMov(&c->e, hostReg[r], src);
	} else {
		strF(&c->e, src, regOffset(c->core, r));
	}
}

// Changes r12 for a guest register kept in the CPU.
static void storeGuestImm(struct Compiler* c, int r, uint32_t value) {
	if (hostReg[r] >= 0) {
		aMovI(&c->e, hostReg[r], value);
	} else {
		aMovI(&c->e, R12, value);
		strF(&c->e, R12, regOffset(c->core, r));
	}
}

// The host's flags from r9.
static void hostFlags(struct Compiler* c) {
	if (!c->hostOk) {
		aMsr(&c->e, R_FLAGS);
		c->hostOk = true;
	}
}

// Ends a conditional instruction: where it was skipped, the host's flags are as they were at the
// skip (skipOk).
static void skipHere(struct Compiler* c, uint8_t* skip, bool skipOk) {
	if (skip) {
		patchHere(&c->e, skip);
		c->hostOk = c->hostOk && skipOk;
	}
}

// Skips the instruction when its condition fails: returns the branch to patch, or NULL.
static uint8_t* condSkip(struct Compiler* c, int cond) {
	struct Emitter* e = &c->e;
	if (cond == COND_AL) {
		return NULL;
	}
	if (cond == 0xF) {
		return aB(e, C_AL, NULL);
	}
	if (c->hostOk) {
		return aB(e, cond ^ 1, NULL);
	}
	if (cond < 8) {
		static const int bit[4] = { BIT_Z, BIT_C, BIT_N, BIT_V };
		aDpI(e, C_AL, D_TST, true, 0, R_FLAGS, 1u << bit[cond >> 1]);
		return aB(e, (cond & 1) ? C_NE : C_EQ, NULL);
	}
	hostFlags(c);
	return aB(e, cond ^ 1, NULL);
}

// The second operand of a data-processing instruction, in host form: a constant (with the rotation
// the guest's carry needs, where it has one), or a register shifted by a constant or by a register.
enum { OP_IMM, OP_SHIFT_IMM, OP_SHIFT_REG };

struct Operand2 {
	int kind;
	int32_t enc;
	uint32_t imm;
	int rm;
	int type;
	int amount;
	int rs;
};

// A register not held in a host register is loaded into r1, and a shift register into r2.
static struct Operand2 shifter(struct Compiler* c, const struct Inst* in) {
	const struct Operand* op = &in->op2;
	struct Operand2 out = { .kind = OP_SHIFT_IMM, .enc = -1, .type = S_LSL };
	if (op->isImm) {
		out.kind = OP_IMM;
		out.imm = op->imm;
		if (op->immRotated && !in->thumb && in->kind == I_ALU) {
			out.enc = (int32_t) (in->opcode & 0xFFF);
		}
		return out;
	}
	out.rm = guest(c, op->rm, R1, in);
	out.type = op->type;
	if (op->byReg) {
		out.kind = OP_SHIFT_REG;
		out.rs = guest(c, op->rs, R2, in);
		return out;
	}
	// The amount is as encoded: LSR and ASR by 0 are by 32, and ROR by 0 is RRX.
	out.amount = (int) op->amount;
	return out;
}

// rd = rn op operand, as a host instruction, setting the flags if s. A constant that doesn't
// encode, or whose encoding would set C where the guest's doesn't, goes through r3.
static void emitDp(struct Compiler* c, int op, bool s, int rd, int rn, const struct Operand2* o) {
	struct Emitter* e = &c->e;
	switch (o->kind) {
	case OP_IMM: {
		int32_t enc = o->enc;
		if (enc < 0 && (!s || !isLogical(op) || o->imm < 256)) {
			enc = immEncode(o->imm);
		}
		if (enc >= 0) {
			aDpEnc(e, C_AL, op, s, rd, rn, (uint32_t) enc);
		} else if (!s && (op == D_ADD || op == D_SUB) && immEncode(-o->imm) >= 0) {
			aDpI(e, C_AL, op == D_ADD ? D_SUB : D_ADD, false, rd, rn, -o->imm);
		} else {
			aMovI(e, R3, o->imm);
			aDpR(e, C_AL, op, s, rd, rn, R3, S_LSL, 0);
		}
		break;
	}
	case OP_SHIFT_IMM:
		aDpR(e, C_AL, op, s, rd, rn, o->rm, o->type, o->amount);
		break;
	default:
		aDpRR(e, C_AL, op, s, rd, rn, o->rm, o->type, o->rs);
		break;
	}
}

// Sets the CPSR's T bit from bit 0 of r0 (interworking); changes r12.
static void interworkR0(struct Compiler* c) {
	struct Emitter* e = &c->e;
	ldrF(e, R12, cpsrOffset(c->core));
	aBfi(e, R12, R0, 5, 1);
	strF(e, R12, cpsrOffset(c->core));
}

// A jump to the address in r0: r15 gets it with bit 0 clear, plus the width of the instruction set
// in the CPSR (ARM(stepReload) without interworking); then the block there.
static void jumpR0(struct Compiler* c) {
	struct Emitter* e = &c->e;
	aDpI(e, C_AL, D_BIC, false, R0, R0, 1);
	ldrF(e, R12, cpsrOffset(c->core));
	aUbfx(e, R12, R12, 5, 1);
	aDpI(e, C_AL, D_ADD, false, R0, R0, 4);
	aDpR(e, C_AL, D_SUB, false, R0, R0, R12, S_LSL, 1);
	flush(c);
	aB(e, C_AL, c->jc->dispatch);
}

// A PC loaded into r0 (and r15): ARMv5 switches instruction set on its bit 0 unless CP15 turns that
// off; then the jump.
static void loadedPcR0(struct Compiler* c) {
	struct Emitter* e = &c->e;
	if (c->core == 0) {
		ldrF(e, R12, (uint32_t) (offsetof(struct NDS, cp15) + offsetof(struct Cp15, control)));
		aDpI(e, C_AL, D_TST, true, 0, R12, 0x8000);
		uint8_t* fixed = aB(e, C_NE, NULL);
		interworkR0(c);
		patchHere(e, fixed);
	}
	jumpR0(c);
}

static void emitAlu(struct Compiler* c, const struct Inst* in) {
	struct Emitter* e = &c->e;
	int const op = in->op;
	bool const logical = isLogical(op);
	bool const pack = in->setFlags && c->flagsLive;
	if (in->rd == 15) {
		flush(c);
	}
	uint8_t* skip = condSkip(c, in->cond);
	bool const skipOk = c->hostOk;
	if (isTest(op) && !pack) {
		// Nothing it writes is read.
		skipHere(c, skip, skipOk);
		return;
	}
	bool const withCarry = op == ALU_ADC || op == ALU_SBC || op == ALU_RSC;
	const struct Operand* o2 = &in->op2;
	bool const rrx = !o2->isImm && !o2->byReg && o2->type == SHIFT_ROR && !o2->amount;
	// The host's C (and V, which a logical operation keeps) where the operation reads or keeps them.
	if (withCarry || rrx || (pack && logical)) {
		hostFlags(c);
	}
	struct Operand2 m = shifter(c, in);
	int const n = op == ALU_MOV || op == ALU_MVN ? 0 : guest(c, in->rn, R0, in);
	int d = in->rd == 15 || hostReg[in->rd] < 0 ? R0 : hostReg[in->rd];
	if (isTest(op)) {
		d = 0;
	}
	emitDp(c, op, pack || isTest(op), d, n, &m);
	if (pack) {
		aMrs(e, R_FLAGS);
		c->hostOk = true;
	}
	if (!isTest(op)) {
		if (in->rd == 15) {
			jumpR0(c);
			// Only the skip comes past it.
			c->hostOk = true;
		} else if (hostReg[in->rd] < 0) {
			storeGuest(c, in->rd, R0);
		}
	}
	skipHere(c, skip, skipOk);
}

// The interpreter's run of one instruction, r15 set to pc: the CPU spilled for it and reloaded
// after, then on to where it went.
static void interpretCall(struct Compiler* c, const struct Inst* in, uint32_t pc) {
	struct Emitter* e = &c->e;
	aBl(e, c->jc->spill);
	aMov(e, R0, R_NDS);
	aMovI(e, R1, (uint32_t) (uintptr_t) in);
	callAbs(e, (const void*) (uintptr_t) c->jc->ops.execute);
	aBl(e, c->jc->reload);
	aLdrb(e, R12, R_NDS, JIT_EXIT);
	cmpZero(e, R12);
	addStub(c, aB(e, C_NE, NULL), NO_R15, c->jc->exitIo);
	ldrF(e, R12, regOffset(c->core, 15));
	aMovI(e, R1, pc);
	aDpR(e, C_AL, D_CMP, true, 0, R12, R1, S_LSL, 0);
	// A jump that may have restored the CPSR goes back to the run loop, which looks at IRQs.
	addStub(c, aB(e, C_NE, NULL), NO_R15, restoresCpsr(in) ? c->jc->exit : c->jc->dispatchCpu);
}

// Hands one instruction to the interpreter with the CPU whole.
static void emitInterpret(struct Compiler* c, const struct Inst* in) {
	struct Emitter* e = &c->e;
	uint32_t const pc = pcRead(in);
	flush(c);
	aMovI(e, R12, pc);
	strF(e, R12, regOffset(c->core, 15));
	uint8_t* skip = condSkip(c, in->cond);
	interpretCall(c, in, pc);
	if (skip) {
		patchHere(e, skip);
	}
}

// After a store: leaves when it went to I/O.
static void storeExit(struct Compiler* c, uint32_t pc) {
	struct Emitter* e = &c->e;
	aLdrb(e, R12, R_NDS, JIT_EXIT);
	cmpZero(e, R12);
	addStub(c, aB(e, C_NE, NULL), pc, c->jc->exitIo);
}

// r0 = a load or store's address, r2 = its base moved by the offset.
static void memAddress(struct Compiler* c, const struct Inst* in) {
	struct Emitter* e = &c->e;
	int n;
	if (in->rn == 15) {
		aMovI(e, R2, in->thumb ? pcRead(in) & ~3u : pcRead(in));
		n = R2;
	} else {
		n = guest(c, in->rn, R2, in);
	}
	if (!in->pre) {
		aMov(e, R0, n);
	}
	const struct Operand* op = &in->op2;
	if (op->isImm) {
		aAddI(e, R2, n, in->up ? (int32_t) op->imm : -(int32_t) op->imm, R12);
	} else {
		if (op->type == SHIFT_ROR && !op->amount) {
			hostFlags(c);
		}
		// As encoded: LSR and ASR by 0 are by 32, and ROR by 0 is RRX, on the host as on the guest.
		int const m = guest(c, op->rm, R1, in);
		aDpR(e, C_AL, in->up ? D_ADD : D_SUB, false, R2, n, m, op->type, (int) op->amount);
	}
	if (in->pre) {
		aMov(e, R0, R2);
	}
}

// LDRD and STRD: two words from the address with its low bits clear (kept at [sp]); a store's base
// is written back after both.
static void emitMemDouble(struct Compiler* c, const struct Inst* in) {
	struct Emitter* e = &c->e;
	flush(c);
	uint8_t* skip = condSkip(c, in->cond);
	memAddress(c, in);
	aDpI(e, C_AL, D_BIC, false, R0, R0, 3);
	aStr(e, R0, SP, 0);
	if (in->load) {
		if (in->writeback) {
			storeGuest(c, in->rn, R2);
		}
		aBl(e, c->jc->mem[MEM_LOAD32]);
		storeGuest(c, in->rd, R0);
		aLdr(e, R0, SP, 0);
		aDpI(e, C_AL, D_ADD, false, R0, R0, 4);
		aBl(e, c->jc->mem[MEM_LOAD32]);
		storeGuest(c, in->rd + 1, R0);
	} else {
		aStr(e, R2, SP, 4);
		aMov(e, R1, guest(c, in->rd, R1, in));
		aBl(e, c->jc->mem[MEM_STORE32]);
		aLdr(e, R0, SP, 0);
		aDpI(e, C_AL, D_ADD, false, R0, R0, 4);
		aMov(e, R1, guest(c, in->rd + 1, R1, in));
		aBl(e, c->jc->mem[MEM_STORE32]);
		if (in->writeback) {
			aLdr(e, R2, SP, 4);
			storeGuest(c, in->rn, R2);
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
			aMovI(e, R1, pc + 4);
		} else {
			aMov(e, R1, guest(c, in->rd, R1, in));
		}
	}
	if (in->writeback) {
		storeGuest(c, in->rn, R2);
	}
	aBl(e, c->jc->mem[memKind(in)]);
	if (in->load) {
		storeGuest(c, in->rd, R0);
		if (in->rd == 15) {
			loadedPcR0(c);
		}
	} else {
		storeExit(c, pc);
	}
	if (skip) {
		patchHere(e, skip);
	}
}

// LDM and STM: the first address in r2 and the written-back base in r3, as the base may be loaded
// over.
// A block transfer word by word through the memory routines, from the cold code: r2 = the first
// word's address, r3 = the written-back base, kept at [sp] and [sp, #4] across the routines.
static void emitTransferWords(struct Compiler* c, const struct Inst* in) {
	struct Emitter* e = &c->e;
	uint32_t const pc = pcRead(in);
	aStr(e, R2, SP, 0);
	aStr(e, R3, SP, 4);
	int k = 0;
	for (int i = 0; i < 16; ++i) {
		if (!(in->list & (1u << i))) {
			continue;
		}
		aLdr(e, R0, SP, 0);
		if (k) {
			aDpI(e, C_AL, D_ADD, false, R0, R0, 4 * (uint32_t) k);
		}
		if (!in->load) {
			if (i == 15) {
				aMovI(e, R1, pc + (in->thumb ? 2 : 4));
			} else {
				aMov(e, R1, guest(c, i, R1, in));
			}
		}
		aBl(e, c->jc->mem[in->load ? MEM_LOAD32 : MEM_STORE32]);
		if (in->load) {
			storeGuest(c, i, R0);
		}
		++k;
	}
	aLdr(e, R3, SP, 4);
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
			ldrF(e, R0, regOffset(c->core, r));
			strF(e, R0, mine);
			if (!in->load) {
				ldrF(e, R0, user);
				strF(e, R0, regOffset(c->core, r));
			}
		} else {
			if (in->load) {
				ldrF(e, R0, regOffset(c->core, r));
				strF(e, R0, user);
			}
			ldrF(e, R0, mine);
			strF(e, R0, regOffset(c->core, r));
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
		ldrF(e, R0, cpsrOffset(c->core));
		aDpI(e, C_AL, D_AND, false, R0, R0, 0x1F);
		aDpI(e, C_AL, D_CMP, true, 0, R0, c->block->mode);
		other = aB(e, C_NE, NULL);
		userSwap(c, in, bank, true);
	}
	int const n = guest(c, in->rn, R3, in);
	aAddI(e, R2, n, transferStart(in), R12);
	aAddI(e, R3, n, transferEnd(in), R12);
	aDpI(e, C_AL, D_BIC, false, R2, R2, 3);
	// Words within one page the memory routines would reach directly go straight to the host's
	// memory after the routines' test made once for them all; the rest go word by word through the
	// routines, from the cold code (as arqGBA's transfers in RAM).
	struct SlowTransfer* t = &c->transfers[c->transferCount++];
	t->in = in;
	t->siteCount = 0;
	int const count = __builtin_popcount(in->list);
	if (count > 1) {
		aAddI(e, R0, R2, 4 * (count - 1), R12);
		aDpR(e, C_AL, D_EOR, false, R0, R0, R2, S_LSL, 0);
		aDpR(e, C_AL, D_MOV, true, R0, 0, R0, S_LSR, 12);
		t->sites[t->siteCount++] = aB(e, C_NE, NULL);
	}
	aMovI(e, R12, (uint32_t) (uintptr_t) (c->jc->pages + (in->load ? 0 : PAGE_ENTRIES)));
	aDpR(e, C_AL, D_MOV, false, R0, 0, R2, S_LSR, 12);
	aMemR(e, true, false, R12, R12, R0, 2);
	cmpZero(e, R12);
	t->sites[t->siteCount++] = aB(e, C_EQ, NULL);
	aDpR(e, C_AL, D_ADD, false, R12, R12, R2, S_LSL, 0);
	int k = 0;
	for (int i = 0; i < 16; ++i) {
		if (!(in->list & (1u << i))) {
			continue;
		}
		int32_t const at = 4 * k++;
		if (in->load) {
			if (i == 15) {
				aLdr(e, R1, R12, at);
			} else if (hostReg[i] >= 0) {
				aLdr(e, hostReg[i], R12, at);
			} else {
				aLdr(e, R0, R12, at);
				strF(e, R0, regOffset(c->core, i));
			}
		} else {
			if (i == 15) {
				aMovI(e, R0, pc + (in->thumb ? 2 : 4));
				aStr(e, R0, R12, at);
			} else if (hostReg[i] >= 0) {
				aStr(e, hostReg[i], R12, at);
			} else {
				ldrF(e, R0, regOffset(c->core, i));
				aStr(e, R0, R12, at);
			}
		}
	}
	if (in->load && (in->list & 0x8000)) {
		strF(e, R1, regOffset(c->core, 15));
	}
	aAddI(e, R_CYC, R_CYC, k * (c->core ? FAST_COST7 : FAST_COST9), R12);
	t->resume = e->p;
	if (in->writeback) {
		storeGuest(c, in->rn, R3);
	}
	if (in->userBank) {
		userSwap(c, in, bank, false);
	}
	if (!in->load) {
		storeExit(c, pc);
	}
	if (in->load && (in->list & 0x8000)) {
		ldrF(e, R0, regOffset(c->core, 15));
		loadedPcR0(c);
	}
	if (other) {
		uint8_t* over = aB(e, C_AL, NULL);
		patchHere(e, other);
		aMovI(e, R12, pc);
		strF(e, R12, regOffset(c->core, 15));
		interpretCall(c, in, pc);
		patchHere(e, over);
	}
	if (skip) {
		patchHere(e, skip);
	}
}

static void emitMul(struct Compiler* c, const struct Inst* in) {
	struct Emitter* e = &c->e;
	bool const pack = in->setFlags && c->flagsLive;
	uint8_t* skip = condSkip(c, in->cond);
	bool const skipOk = c->hostOk;
	// Thumb's MUL multiplies by the destination's old value; ARM's by Rs.
	int const a = guest(c, in->thumb ? in->rs : in->rm, R1, in);
	int const b = guest(c, in->thumb ? in->rd : in->rs, R2, in);
	int const d = hostReg[in->rd] >= 0 ? hostReg[in->rd] : R0;
	if (pack) {
		// MULS sets N and Z, and keeps C and V, as the ARM9's does.
		hostFlags(c);
	}
	if (in->accumulate) {
		aMla(e, pack, d, a, b, guest(c, in->rn, R3, in));
	} else {
		aMul(e, pack, d, a, b);
	}
	if (pack) {
		aMrs(e, R_FLAGS);
		c->hostOk = true;
	}
	if (hostReg[in->rd] < 0) {
		storeGuest(c, in->rd, R0);
	}
	skipHere(c, skip, skipOk);
}

static void emitMull(struct Compiler* c, const struct Inst* in) {
	struct Emitter* e = &c->e;
	bool const pack = in->setFlags && c->flagsLive;
	uint8_t* skip = condSkip(c, in->cond);
	bool const skipOk = c->hostOk;
	int const m = guest(c, in->rm, R1, in);
	int const s = guest(c, in->rs, R2, in);
	if (in->accumulate) {
		aMov(e, R0, guest(c, in->rd, R0, in));
		aMov(e, R3, guest(c, in->rdHi, R3, in));
	}
	if (pack) {
		hostFlags(c);
	}
	uint32_t const op = in->accumulate ? (in->signedMul ? M_SMLAL : M_UMLAL) : (in->signedMul ? M_SMULL : M_UMULL);
	aMull(e, op, pack, R0, R3, m, s);
	if (pack) {
		aMrs(e, R_FLAGS);
		c->hostOk = true;
	}
	storeGuest(c, in->rd, R0);
	storeGuest(c, in->rdHi, R3);
	skipHere(c, skip, skipOk);
}

static void emitClz(struct Compiler* c, const struct Inst* in) {
	struct Emitter* e = &c->e;
	uint8_t* skip = condSkip(c, in->cond);
	bool const skipOk = c->hostOk;
	int const d = hostReg[in->rd] >= 0 ? hostReg[in->rd] : R0;
	aClz(e, d, guest(c, in->rm, R1, in));
	if (hostReg[in->rd] < 0) {
		storeGuest(c, in->rd, R0);
	}
	skipHere(c, skip, skipOk);
}

static void emitMrs(struct Compiler* c, const struct Inst* in) {
	struct Emitter* e = &c->e;
	uint8_t* skip = condSkip(c, in->cond);
	emitFlagsOut(e, c->core);
	ldrF(e, R0, cpuField(c->core, in->spsr ? offsetof(struct ArmCpu, spsr) : offsetof(struct ArmCpu, cpsr)));
	storeGuest(c, in->rd, R0);
	if (skip) {
		patchHere(e, skip);
	}
}

// An MRC from p15 that cp15ReadCompiles answers.
static void emitCp15Read(struct Compiler* c, const struct Inst* in) {
	struct Emitter* e = &c->e;
	uint32_t value = 0;
	int const kind = cp15ReadCompiles(c->core, in, &value);
	uint8_t* skip = condSkip(c, in->cond);
	bool const skipOk = c->hostOk;
	if (kind == CP15_FIELD) {
		ldrF(e, R0, value);
	} else {
		aMovI(e, R0, value);
	}
	storeGuest(c, in->rd, R0);
	skipHere(c, skip, skipOk);
}

// The ARM9's halfword multiplies, as the host's own (ARMv5TE's encodings are ARMv7's); the
// accumulating SMLAxy and SMLAWy as the plain multiply and an ADDS, whose overflow sets Q.
static void emitSmul(struct Compiler* c, const struct Inst* in) {
	struct Emitter* e = &c->e;
	uint8_t* skip = condSkip(c, in->cond);
	int const m = guest(c, in->rm, R1, in);
	int const s = guest(c, in->rs, R2, in);
	if (in->op == 0xA) {
		// SMLALxy: RdHi is in the Rd field, RdLo in the accumulator's.
		aMov(e, R0, guest(c, in->rn, R0, in));
		aMov(e, R3, guest(c, in->rd, R3, in));
		emit32(e, cond(C_AL) | 0x01400080 | (in->opcode & 0x60) | (uint32_t) R3 << 16 | (uint32_t) R0 << 12 | (uint32_t) s << 8 | (uint32_t) m);
		storeGuest(c, in->rn, R0);
		storeGuest(c, in->rd, R3);
	} else {
		bool const accumulate = in->op == 0x8 || (in->op == 0x9 && !(in->opcode & 0x20));
		int const d = hostReg[in->rd] >= 0 ? hostReg[in->rd] : R0;
		// SMULWy (bit 6 the half of Rs) or SMULxy.
		uint32_t const op = in->op == 0x9 ? 0x012000A0 | (in->opcode & 0x40) : 0x01600080 | (in->opcode & 0x60);
		emit32(e, cond(C_AL) | op | (uint32_t) (accumulate ? R0 : d) << 16 | (uint32_t) s << 8 | (uint32_t) m);
		if (accumulate) {
			aDpR(e, C_AL, D_ADD, true, d, R0, guest(c, in->rn, R3, in), S_LSL, 0);
			aMem(e, C_VS, true, false, R12, R_NDS, (int32_t) cpsrOffset(c->core));
			aDpI(e, C_VS, D_ORR, false, R12, R12, 1u << 27);
			aMem(e, C_VS, false, false, R12, R_NDS, (int32_t) cpsrOffset(c->core));
		}
		if (hostReg[in->rd] < 0) {
			storeGuest(c, in->rd, R0);
		}
	}
	if (skip) {
		patchHere(e, skip);
	}
}

// MSR to the CPSR's flags alone, on the ARM9.
static void emitMsrFlags(struct Compiler* c, const struct Inst* in) {
	struct Emitter* e = &c->e;
	uint8_t* skip = condSkip(c, in->cond);
	uint32_t const mask = in->fieldMask & 0xF8000000;
	aBl(e, c->jc->flagsOut);
	if (in->op2.isImm) {
		aMovI(e, R1, in->op2.imm & mask);
	} else {
		andImm(e, R1, guest(c, in->op2.rm, R1, in), mask, R12);
	}
	ldrF(e, R0, cpsrOffset(c->core));
	andImm(e, R0, R0, ~mask, R12);
	aDpR(e, C_AL, D_ORR, false, R0, R0, R1, S_LSL, 0);
	strF(e, R0, cpsrOffset(c->core));
	aMov(e, R_FLAGS, R0);
	if (skip) {
		patchHere(e, skip);
	}
}

// R1 = whether an enabled IRQ is waiting, from the CPU's I/O (IME, IE and IF, and the ARM7's DSi
// pair); sets the host's Z when none. Changes r1-r3 and r12.
static void irqWaiting(struct Compiler* c) {
	struct Emitter* e = &c->e;
	size_t const at = c->core ? offsetof(struct NDS, io7) : offsetof(struct NDS, io9);
	ldrF(e, R1, (uint32_t) (at + offsetof(struct CpuIo, ie)));
	ldrF(e, R2, (uint32_t) (at + offsetof(struct CpuIo, irqFlags)));
	aDpR(e, C_AL, D_AND, false, R1, R1, R2, S_LSL, 0);
	if (c->core) {
		ldrF(e, R2, (uint32_t) offsetof(struct NDS, ie2));
		ldrF(e, R3, (uint32_t) offsetof(struct NDS, irqFlags2));
		aDpR(e, C_AL, D_AND, false, R2, R2, R3, S_LSL, 0);
		aDpR(e, C_AL, D_ORR, false, R1, R1, R2, S_LSL, 0);
	}
	cmpZero(e, R1);
}

// After the CPSR changed: leaves for the run loop, which takes the IRQ, when IRQs are on and one is
// waiting (r15 as the exit stores it, or NO_R15 when it is stored already). Keeps r0.
static void irqExit(struct Compiler* c, uint32_t r15) {
	struct Emitter* e = &c->e;
	size_t const at = c->core ? offsetof(struct NDS, io7) : offsetof(struct NDS, io9);
	ldrF(e, R12, cpsrOffset(c->core));
	aDpI(e, C_AL, D_TST, true, 0, R12, 0x80);
	uint8_t* masked = aB(e, C_NE, NULL);
	ldrF(e, R12, (uint32_t) (at + offsetof(struct CpuIo, ime)));
	aDpI(e, C_AL, D_TST, true, 0, R12, 1);
	uint8_t* off = aB(e, C_EQ, NULL);
	irqWaiting(c);
	addStub(c, aB(e, C_NE, NULL), r15, c->jc->exit);
	patchHere(e, masked);
	patchHere(e, off);
}

// Writes the CPSR in r1 with the CPU whole: the CPU's own write switches the register bank.
static void setCpsrR1(struct Compiler* c) {
	struct Emitter* e = &c->e;
	aMov(e, R0, R_NDS);
	callAbs(e, (const void*) (uintptr_t) c->jc->ops.setCpsr);
}

// MSR to the SPSR: the fields merged as ARM(cpuMsr) does.
static void emitMsrSpsr(struct Compiler* c, const struct Inst* in) {
	struct Emitter* e = &c->e;
	uint32_t const mask = msrSpsrMask(c->core, in);
	uint8_t* skip = condSkip(c, in->cond);
	if (in->op2.isImm) {
		aMovI(e, R1, in->op2.imm & mask);
	} else {
		andImm(e, R1, guest(c, in->op2.rm, R1, in), mask, R12);
	}
	uint32_t const spsr = cpuField(c->core, offsetof(struct ArmCpu, spsr));
	ldrF(e, R0, spsr);
	andImm(e, R0, R0, ~mask, R12);
	aDpR(e, C_AL, D_ORR, false, R0, R0, R1, S_LSL, 0);
	aDpI(e, C_AL, D_ORR, false, R0, R0, 0x10);
	strF(e, R0, spsr);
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
	ldrF(e, R0, cpsrOffset(c->core));
	aDpI(e, C_AL, D_AND, false, R0, R0, 0x1F);
	aDpI(e, C_AL, D_CMP, true, 0, R0, 0x10);
	uint8_t* user = aB(e, C_EQ, NULL);
	aDpI(e, C_AL, D_CMP, true, 0, R0, 0x1F);
	uint8_t* system = aB(e, C_EQ, NULL);
	aBl(e, c->jc->spill);
	if (in->op == ALU_SUB) {
		aAddI(e, R0, guest(c, in->rn, R0, in), -(int32_t) in->op2.imm, R12);
	} else {
		aMov(e, R0, guest(c, in->op2.rm, R0, in));
	}
	strF(e, R0, regOffset(c->core, 15));
	ldrF(e, R1, cpuField(c->core, offsetof(struct ArmCpu, spsr)));
	setCpsrR1(c);
	aBl(e, c->jc->reload);
	// r15 as ARM(stepReload) leaves it, in the instruction set the SPSR gave.
	ldrF(e, R0, regOffset(c->core, 15));
	aDpI(e, C_AL, D_BIC, false, R0, R0, 1);
	ldrF(e, R12, cpsrOffset(c->core));
	aUbfx(e, R12, R12, 5, 1);
	aDpI(e, C_AL, D_ADD, false, R0, R0, 4);
	aDpR(e, C_AL, D_SUB, false, R0, R0, R12, S_LSL, 1);
	strF(e, R0, regOffset(c->core, 15));
	irqExit(c, NO_R15);
	aB(e, C_AL, c->jc->dispatch);
	patchHere(e, user);
	patchHere(e, system);
	aMovI(e, R12, pc);
	strF(e, R12, regOffset(c->core, 15));
	interpretCall(c, in, pc);
	if (skip) {
		patchHere(e, skip);
	}
}

// MSR to the control byte (msrControlCompiles). Where the mode and instruction set stay and the CPU
// isn't in User mode, the new I and F (and the flags, when written) go straight into the CPSR, and
// unmasking IRQs with one waiting leaves for the run loop, as the interpreter's path does (its
// jitMustStop); a change of mode outside User mode is the CPU's own write; otherwise the
// interpreter runs it.
static void emitMsrControl(struct Compiler* c, const struct Inst* in) {
	struct Emitter* e = &c->e;
	uint32_t const pc = pcRead(in);
	uint32_t const mask = 0xC0 | ((in->fieldMask & 0xFF000000) ? (c->core ? 0xF0000000u : 0xF8000000u) : 0);
	size_t const at = c->core ? offsetof(struct NDS, io7) : offsetof(struct NDS, io9);
	flush(c);
	uint8_t* skip = condSkip(c, in->cond);
	aBl(e, c->jc->flagsOut);
	if (in->op2.isImm) {
		aMovI(e, R1, in->op2.imm);
	} else {
		aMov(e, R1, guest(c, in->op2.rm, R1, in));
	}
	ldrF(e, R0, cpsrOffset(c->core));
	aDpR(e, C_AL, D_EOR, false, R2, R0, R1, S_LSL, 0);
	// The mode's low bits (bit 4 can't be written) and T.
	aDpI(e, C_AL, D_AND, true, R2, R2, 0x2F);
	uint8_t* changes = aB(e, C_NE, NULL);
	aDpI(e, C_AL, D_AND, false, R3, R0, 0x1F);
	aDpI(e, C_AL, D_CMP, true, 0, R3, 0x10);
	uint8_t* user = aB(e, C_EQ, NULL);
	andImm(e, R1, R1, mask, R12);
	andImm(e, R0, R0, ~mask, R12);
	aDpR(e, C_AL, D_ORR, false, R0, R0, R1, S_LSL, 0);
	strF(e, R0, cpsrOffset(c->core));
	if (in->fieldMask & 0xFF000000) {
		aMov(e, R_FLAGS, R0);
	}
	aDpI(e, C_AL, D_TST, true, 0, R0, 0x80);
	uint8_t* masked = aB(e, C_NE, NULL);
	ldrF(e, R12, (uint32_t) (at + offsetof(struct CpuIo, ime)));
	aDpI(e, C_AL, D_TST, true, 0, R12, 1);
	uint8_t* off = aB(e, C_EQ, NULL);
	irqWaiting(c);
	addStub(c, aB(e, C_NE, NULL), pc, c->jc->exit);
	uint8_t* done = aB(e, C_AL, NULL);
	// A change of mode (not of T, and not from User mode): the CPU's own write with the CPU whole.
	patchHere(e, changes);
	aDpI(e, C_AL, D_TST, true, 0, R2, 0x20);
	uint8_t* state = aB(e, C_NE, NULL);
	aDpI(e, C_AL, D_AND, false, R3, R0, 0x1F);
	aDpI(e, C_AL, D_CMP, true, 0, R3, 0x10);
	uint8_t* fromUser = aB(e, C_EQ, NULL);
	aBl(e, c->jc->spill);
	uint32_t const modeMask = mask | 0x0F;
	if (in->op2.isImm) {
		aMovI(e, R1, in->op2.imm & modeMask);
	} else {
		andImm(e, R1, guest(c, in->op2.rm, R1, in), modeMask, R12);
	}
	ldrF(e, R0, cpsrOffset(c->core));
	andImm(e, R0, R0, ~modeMask, R12);
	aDpR(e, C_AL, D_ORR, false, R1, R1, R0, S_LSL, 0);
	setCpsrR1(c);
	aBl(e, c->jc->reload);
	irqExit(c, pc);
	uint8_t* switched = aB(e, C_AL, NULL);
	patchHere(e, state);
	patchHere(e, fromUser);
	patchHere(e, user);
	aMovI(e, R12, pc);
	strF(e, R12, regOffset(c->core, 15));
	interpretCall(c, in, pc);
	patchHere(e, switched);
	patchHere(e, done);
	patchHere(e, masked);
	patchHere(e, off);
	if (skip) {
		patchHere(e, skip);
	}
}

// SWP: a load and a store through the memory routines, as LDR and STR, the address and the loaded
// value kept at [sp] and [sp, #4]. (r15 in it goes to the interpreter.)
static void emitSwap(struct Compiler* c, const struct Inst* in) {
	struct Emitter* e = &c->e;
	flush(c);
	uint8_t* skip = condSkip(c, in->cond);
	aMov(e, R0, guest(c, in->rn, R0, in));
	aStr(e, R0, SP, 0);
	aBl(e, c->jc->mem[in->size == 4 ? MEM_LOAD32 : MEM_LOAD8]);
	aStr(e, R0, SP, 4);
	aLdr(e, R0, SP, 0);
	aMov(e, R1, guest(c, in->rm, R1, in));
	aBl(e, c->jc->mem[in->size == 4 ? MEM_STORE32 : MEM_STORE8]);
	aLdr(e, R0, SP, 4);
	storeGuest(c, in->rd, R0);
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
	aMov(e, R0, guest(c, in->rm, R0, in));
	if (in->link) {
		storeGuestImm(c, 14, in->thumb ? (in->address + 2) | 1 : in->address + 4);
	}
	interworkR0(c);
	jumpR0(c);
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
		addStub(c, aB(e, C_AL, NULL), r15, c->jc->exit);
		return;
	}
	cmpZero(e, R_CYC);
	addStub(c, aB(e, C_GE, NULL), r15, c->jc->exit);
	uint8_t* site = aB(e, C_AL, NULL);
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
	int32_t const regs = (int32_t) offsetof(struct JitIdle, regs);
	aMovI(e, R3, (uint32_t) (uintptr_t) idle);
	aLdrb(e, R12, R3, (int32_t) offsetof(struct JitIdle, valid));
	uint8_t* keeps[18];
	int keepCount = 0;
	cmpZero(e, R12);
	keeps[keepCount++] = aB(e, C_EQ, NULL);
	for (int r = 0; r < 15; ++r) {
		if (idle->written >> r & 1) {
			aLdr(e, R12, R3, regs + 4 * r);
			aDpR(e, C_AL, D_CMP, true, 0, guest(c, r, R1, in), R12, S_LSL, 0);
			keeps[keepCount++] = aB(e, C_NE, NULL);
		}
	}
	if (idle->written >> 16 & 1) {
		aLdr(e, R12, R3, regs + 64);
		aDpI(e, C_AL, D_AND, false, R1, R_FLAGS, PSR_NZCV);
		aDpR(e, C_AL, D_CMP, true, 0, R1, R12, S_LSL, 0);
		keeps[keepCount++] = aB(e, C_NE, NULL);
	}
	cmpZero(e, R_CYC);
	aDpI(e, C_LT, D_MOV, false, R_CYC, 0, 0);
	addStub(c, aB(e, C_AL, NULL), r15, c->jc->exit);
	for (int i = 0; i < keepCount; ++i) {
		patchHere(e, keeps[i]);
	}
	for (int r = 0; r < 15; ++r) {
		if (idle->written >> r & 1) {
			aStr(e, guest(c, r, R1, in), R3, regs + 4 * r);
		}
	}
	aDpI(e, C_AL, D_AND, false, R1, R_FLAGS, PSR_NZCV);
	aStr(e, R1, R3, regs + 64);
	aMovI(e, R12, 1);
	aStrb(e, R12, R3, (int32_t) offsetof(struct JitIdle, valid));
	cmpZero(e, R_CYC);
	addStub(c, aB(e, C_GE, NULL), r15, c->jc->exit);
	aB(e, C_AL, c->loop);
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
		ldrF(e, R12, cpsrOffset(c->core));
		aDpI(e, C_AL, D_ORR, false, R12, R12, PSR_T);
		strF(e, R12, cpsrOffset(c->core));
		goOn(c, in->target, true);
	} else if (in->kind == I_BLX2) {
		// Thumb's BLX, second half, to ARM.
		if (!bl1) {
			aAddI(e, R0, guest(c, 14, R0, in), (int32_t) in->target, R12);
			aDpI(e, C_AL, D_BIC, false, R0, R0, 3);
		}
		storeGuestImm(c, 14, (in->address + 2) | 1);
		ldrF(e, R12, cpsrOffset(c->core));
		aDpI(e, C_AL, D_BIC, false, R12, R12, PSR_T);
		strF(e, R12, cpsrOffset(c->core));
		if (bl1) {
			goOn(c, (bl1->target + in->target) & ~3u, false);
		} else {
			jumpR0(c);
		}
	} else if (bl1) {
		// Thumb's BL, second half: the target is known when the first half came just before.
		storeGuestImm(c, 14, (in->address + 2) | 1);
		goOn(c, bl1->target + in->target, true);
	} else {
		aAddI(e, R0, guest(c, 14, R0, in), (int32_t) in->target, R12);
		aDpI(e, C_AL, D_BIC, false, R0, R0, 1);
		aDpI(e, C_AL, D_ADD, false, R0, R0, 2);
		strF(e, R0, regOffset(c->core, 15));
		storeGuestImm(c, 14, (in->address + 2) | 1);
		aB(e, C_AL, c->jc->exit);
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
		aMovI(e, R12, (uint32_t) (uintptr_t) &block->idle.valid);
		aMovI(e, R0, 0);
		aStrb(e, R0, R12, 0);
	}
	// The guard: a branch to the next instruction until the block's code changes.
	c->loop = e->p;
	block->guard = aB(e, C_AL, NULL);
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
		// Whether the instruction's code keeps hostOk right; any other leaves the host's flags
		// changed.
		bool keeps = false;
		switch (in->kind) {
		case I_ALU:
			if (aluCompiles(in)) {
				emitAlu(c, in);
				keeps = true;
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
				keeps = true;
			} else {
				emitInterpret(c, in);
			}
			break;
		case I_MULL:
			if (mullCompiles(core, in)) {
				emitMull(c, in);
				keeps = true;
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
				keeps = true;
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
			uint32_t value = 0;
			if (cp15ReadCompiles(core, in, &value) != CP15_NONE) {
				emitCp15Read(c, in);
				keeps = true;
			} else if (cp15CacheOp(core, in)) {
				// Nothing to do in Fast mode.
				keeps = true;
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
			if (in->rd != 15 && in->rn != 15 && in->rm != 15) {
				emitSwap(c, in);
			} else {
				emitInterpret(c, in);
			}
			break;
		case I_NOP:
			keeps = true;
			break;
		case I_BL1: {
			uint8_t* skip = condSkip(c, in->cond);
			bool const skipOk = c->hostOk;
			storeGuestImm(c, 14, in->target);
			skipHere(c, skip, skipOk);
			bl1 = in;
			keeps = true;
			break;
		}
		default:
			emitInterpret(c, in);
			break;
		}
		if (!keeps) {
			c->hostOk = false;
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
		aB(e, C_AL, t->resume);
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
				aMovI(e, R12, s->r15);
				strF(e, R12, regOffset(core, 15));
			}
			aB(e, C_AL, s->to);
		}
		if (e->p <= e->end) {
			patchBranch(site, s->site);
		}
	}
	block->leave = e->p;
	aMovI(e, R12, (block->key & ~1u) + ((block->key & 1) ? 2 : 4));
	strF(e, R12, regOffset(core, 15));
	aB(e, C_AL, c->jc->exit);
	if (e->p > e->end) {
		return false;
	}
	flushCode(e->start, e->p);
	jit->codeNext = (uint8_t*) (((uintptr_t) e->p + 15) & ~(uintptr_t) 15);
	return true;
}
