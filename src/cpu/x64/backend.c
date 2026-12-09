/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 * Licensed under the GNU General Public License, version 2 or (at your option) any later version: see LICENSE. */
#include "../jit-compile.h"
#include "x64/emit.h"

#include <stddef.h>
#include <stdio.h>

// Register use in generated code:
//   r15  the machine (struct NDS)      r14  time counted from jitUntil (time - jitUntil)
//   ebp  guest NZCV in lahf/seto form: N bit 15, Z bit 14, C bit 8 (ARM sense), V bit 0
//   rbx rsi rdi r8-r12  guest r0-r7    r13d  guest r13
//   rax rcx rdx  scratch; memory routines take the address in ecx and a store's value in edx,
//   return a load in eax and change only these three
// The other guest registers stay in the CPU's struct. Blocks run with nothing on the stack but
// enter's frame, whose padding [rsp] is a scratch slot; the interpreter they hand instructions to
// sees the CPU whole (spill before, reload after).

static const int8_t hostReg[16] = { RBX, RSI, RDI, R8, R9, R10, R11, R12, -1, -1, -1, -1, -1, R13, -1, -1 };

enum {
	NDS_REG = R15,
	CYCLES = R14,
	FLAGS = RBP,
	// Each flag's bit in FLAGS.
	FX_N = 0x8000,
	FX_Z = 0x4000,
	FX_C = 0x100,
	FX_V = 1,
	FX_ALL = FX_N | FX_Z | FX_C | FX_V,
};

static int32_t cpuField(int core, size_t field) {
	return (int32_t) (jitCpuOffset(core) + field);
}

static struct Opnd regSlot(int core, int r) {
	return M(NDS_REG, cpuField(core, offsetof(struct ArmCpu, r) + 4 * (size_t) r));
}

static struct Opnd cpsrSlot(int core) {
	return M(NDS_REG, cpuField(core, offsetof(struct ArmCpu, cpsr)));
}

static struct Opnd ndsField(size_t field) {
	return M(NDS_REG, (int32_t) field);
}

// Calls a C function anywhere in the address space.
static void callAbs(struct Emitter* e, const void* fn) {
	xMovI64(e, RAX, (uint64_t) (uintptr_t) fn);
	xCallR(e, RAX);
}

void backendPatchJump(uint8_t* site, const void* target) {
	patchRel32(site, target);
}

// Shared routines.

// FLAGS into the CPSR's NZCV; changes rax. One multiply moves N and Z up 16 bits, C up 21 and V
// up 28; the other copies land below bit 28 or past bit 31.
static void emitFlagsOut(struct Emitter* e, int core) {
	xMovRR(e, 4, RAX, FLAGS);
	xAluI(e, X_AND, 4, R(RAX), FX_ALL);
	emitOp1(e, 4, 0x69, RAX, R(RAX));
	e32(e, 1u << 16 | 1u << 21 | 1u << 28);
	xAluI(e, X_AND, 4, R(RAX), (int32_t) 0xF0000000);
	xAluI(e, X_AND, 4, cpsrSlot(core), 0x0FFFFFFF);
	xAluRR(e, X_OR, 4, cpsrSlot(core), RAX);
}

// The CPSR's NZCV into FLAGS; changes rax. NZCV shifted down to bits 3-0, then one multiply puts N
// and Z 12 bits up, C 7 and V where it is, the other copies in bits the mask clears.
static void emitFlagsIn(struct Emitter* e, int core) {
	xLoad(e, 4, RAX, cpsrSlot(core));
	xShiftI(e, X_SHR, 4, R(RAX), 28);
	emitOp1(e, 4, 0x69, FLAGS, R(RAX));
	e32(e, 1u << 12 | 1u << 7 | 1);
	xAluI(e, X_AND, 4, R(FLAGS), FX_ALL);
}

// Stores the guest registers held in host registers, the time and the flags to the CPU; changes
// only rax.
static void emitSpill(struct Emitter* e, int core) {
	for (int r = 0; r < 16; ++r) {
		if (hostReg[r] >= 0) {
			xStore(e, 4, regSlot(core, r), hostReg[r]);
		}
	}
	xMovRR(e, 8, RAX, CYCLES);
	xAluRM(e, X_ADD, 8, RAX, ndsField(offsetof(struct NDS, jitUntil)));
	xStore(e, 8, M(NDS_REG, cpuField(core, offsetof(struct ArmCpu, time))), RAX);
	emitFlagsOut(e, core);
	xRet(e);
}

// The other way; changes rax, keeps rcx and rdx.
static void emitReload(struct Emitter* e, int core) {
	for (int r = 0; r < 16; ++r) {
		if (hostReg[r] >= 0) {
			xLoad(e, 4, hostReg[r], regSlot(core, r));
		}
	}
	xLoad(e, 8, CYCLES, M(NDS_REG, cpuField(core, offsetof(struct ArmCpu, time))));
	xAluRM(e, X_SUB, 8, CYCLES, ndsField(offsetof(struct NDS, jitUntil)));
	emitFlagsIn(e, core);
	xRet(e);
}

// The way in from C (enter(nds, entry)): saves the host's registers, loads the guest's, and jumps to
// the block.
static void emitEnter(struct Emitter* e, const struct JitCore* jc) {
	xPush(e, RBX);
	xPush(e, RBP);
	xPush(e, R12);
	xPush(e, R13);
	xPush(e, R14);
	xPush(e, R15);
	xAluI(e, X_SUB, 8, R(RSP), 8);
	xMovRR(e, 8, NDS_REG, RDI);
	xMovRR(e, 8, RCX, RSI);
	xCall(e, jc->reload);
	xJmpR(e, RCX);
}

// The way back out, with r15 set: stores the guest registers and restores the host's.
static void emitExit(struct Emitter* e, const struct JitCore* jc) {
	xCall(e, jc->spill);
	xAluI(e, X_ADD, 8, R(RSP), 8);
	xPop(e, R15);
	xPop(e, R14);
	xPop(e, R13);
	xPop(e, R12);
	xPop(e, RBP);
	xPop(e, RBX);
	xRet(e);
}

// Leaves after an I/O write, which the run loop looks at.
static void emitExitIo(struct Emitter* e, const struct JitCore* jc) {
	xStoreI(e, 1, ndsField(offsetof(struct NDS, jitExit)), 0);
	xJmp(e, jc->exit);
}

// Goes to the block for the r15 in eax (as the CPU keeps it, past the instruction) while there's
// time, else leaves with it set; dispatchCpu takes r15 from the CPU.
static void emitDispatch(struct Emitter* e, int core, struct JitCore* jc) {
	jc->dispatchCpu = e->p;
	xLoad(e, 4, RAX, regSlot(core, 15));
	jc->dispatch = e->p;
	xStore(e, 4, regSlot(core, 15), RAX);
	xTest(e, 8, R(CYCLES), CYCLES);
	xJcc(e, CC_NS, jc->exit);
	xMovRR(e, 4, RCX, RAX);
	xTestI(e, 1, cpsrSlot(core), PSR_T);
	uint8_t* arm = xJcc(e, CC_E, NULL);
	xAluI(e, X_SUB, 4, R(RCX), 2);
	xAluI(e, X_AND, 4, R(RCX), ~1);
	xAluI(e, X_OR, 4, R(RCX), 1);
	uint8_t* have = xJmp(e, NULL);
	patchHere(e, arm);
	xAluI(e, X_SUB, 4, R(RCX), 4);
	xAluI(e, X_AND, 4, R(RCX), ~3);
	patchHere(e, have);
	// imul edx, ecx, JIT_HASH; then the top bits, times the entry's 16 bytes.
	emitOp1(e, 4, 0x69, RDX, R(RCX));
	e32(e, JIT_HASH);
	xShiftI(e, X_SHR, 4, R(RDX), 32 - JIT_TABLE_BITS);
	xShiftI(e, X_SHL, 4, R(RDX), 4);
	xMovI64(e, RAX, (uint64_t) (uintptr_t) jc->entries);
	xAluRM(e, X_CMP, 4, RCX, MI(RAX, RDX, 1, 0));
	xJcc(e, CC_NE, jc->exit);
	xLoad(e, 8, RAX, MI(RAX, RDX, 1, 8));
	xTest(e, 8, R(RAX), RAX);
	xJcc(e, CC_E, jc->exit);
	xJmpR(e, RAX);
}

// A memory access: the page table's fast path, else the CPU's load or store. The fast path's cost
// goes on the time here; the CPU's own adds its cost.
static void emitMemRoutine(struct Emitter* e, const struct JitCore* jc, int core, int kind) {
	int const size = accessSize(kind);
	bool const store = isStore(kind);
	xMovRR(e, 4, RAX, RCX);
	xShiftI(e, X_SHR, 4, R(RAX), 12);
	if (store) {
		xPush(e, RDX);
	}
	xMovI64(e, RDX, (uint64_t) (uintptr_t) (jc->pages + (store ? PAGE_ENTRIES : 0)));
	xLoad(e, 8, RAX, MI(RDX, RAX, 8, 0));
	if (store) {
		xPop(e, RDX);
	}
	xTest(e, 8, R(RAX), RAX);
	uint8_t* slow = xJcc(e, CC_E, NULL);
	uint8_t* misaligned = NULL;
	if (size > 1) {
		xTestI(e, 1, R(RCX), (uint32_t) size - 1);
		misaligned = xJcc(e, CC_NE, NULL);
	}
	struct Opnd const at = MI(RAX, RCX, 1, 0);
	switch (kind) {
	case MEM_LOAD32:
		xLoad(e, 4, RAX, at);
		break;
	case MEM_LOAD16:
		xMovzx(e, RAX, 2, at);
		break;
	case MEM_LOAD8:
		xMovzx(e, RAX, 1, at);
		break;
	case MEM_LOADS16:
		xMovsx(e, RAX, 2, at);
		break;
	case MEM_LOADS8:
		xMovsx(e, RAX, 1, at);
		break;
	default:
		xStore(e, size, at, RDX);
		break;
	}
	xAluI(e, X_ADD, 8, R(CYCLES), core ? FAST_COST7 : FAST_COST9);
	xRet(e);
	patchHere(e, slow);
	if (misaligned) {
		patchHere(e, misaligned);
	}
	// The bus doesn't look at the CPU's registers or flags, only its time: the guest registers
	// in host registers C may change are kept on the stack.
	static const int saved[] = { RSI, RDI, R8, R9, R10, R11 };
	for (int i = 0; i < 6; ++i) {
		xPush(e, saved[i]);
	}
	struct Opnd const time = M(NDS_REG, cpuField(core, offsetof(struct ArmCpu, time)));
	xMovRR(e, 8, RAX, CYCLES);
	xAluRM(e, X_ADD, 8, RAX, ndsField(offsetof(struct NDS, jitUntil)));
	xStore(e, 8, time, RAX);
	xMovRR(e, 8, RDI, NDS_REG);
	xMovRR(e, 4, RSI, RCX);
	if (store) {
		xMovI(e, RCX, (uint32_t) size);
	} else {
		xMovI(e, RDX, (uint32_t) size);
		xMovI(e, RCX, isSigned(kind));
	}
	xAluI(e, X_SUB, 8, R(RSP), 8);
	callAbs(e, store ? (const void*) jc->ops.store : (const void*) jc->ops.load);
	xAluI(e, X_ADD, 8, R(RSP), 8);
	xLoad(e, 8, CYCLES, time);
	xAluRM(e, X_SUB, 8, CYCLES, ndsField(offsetof(struct NDS, jitUntil)));
	for (int i = 5; i >= 0; --i) {
		xPop(e, saved[i]);
	}
	xRet(e);
}

// A shift by a register: eax shifted by the low byte of ecx, with the carry in dl, as
// ARM(shifter) has them; changes rax, rcx and rdx.
static void emitShiftRoutine(struct Emitter* e, int type) {
	xAluI(e, X_AND, 4, R(RCX), 0xFF);
	uint8_t* zero = xJcc(e, CC_E, NULL);
	if (type == SHIFT_ROR) {
		xAluI(e, X_AND, 4, R(RCX), 31);
		uint8_t* whole = xJcc(e, CC_E, NULL);
		xShiftCl(e, X_ROR, 4, R(RAX));
		xSetcc(e, CC_B, R(RDX));
		xRet(e);
		patchHere(e, whole);
		xMovRR(e, 4, RDX, RAX);
		xShiftI(e, X_SHR, 4, R(RDX), 31);
		xRet(e);
	} else {
		xAluI(e, X_CMP, 4, R(RCX), 32);
		uint8_t* far = xJcc(e, CC_AE, NULL);
		xShiftCl(e, type == SHIFT_LSL ? X_SHL : type == SHIFT_LSR ? X_SHR : X_SAR, 4, R(RAX));
		xSetcc(e, CC_B, R(RDX));
		xRet(e);
		patchHere(e, far);
		if (type == SHIFT_ASR) {
			xShiftI(e, X_SAR, 4, R(RAX), 31);
			xMovRR(e, 4, RDX, RAX);
			xAluI(e, X_AND, 4, R(RDX), 1);
			xRet(e);
		} else {
			uint8_t* exactly = xJcc(e, CC_E, NULL);
			xMovI(e, RAX, 0);
			xMovI(e, RDX, 0);
			xRet(e);
			patchHere(e, exactly);
			xMovRR(e, 4, RDX, RAX);
			if (type == SHIFT_LSL) {
				xAluI(e, X_AND, 4, R(RDX), 1);
			} else {
				xShiftI(e, X_SHR, 4, R(RDX), 31);
			}
			xMovI(e, RAX, 0);
			xRet(e);
		}
	}
	patchHere(e, zero);
	xBtI(e, 4, R(FLAGS), 8);
	xSetcc(e, CC_B, R(RDX));
	xRet(e);
}

static void align16(struct Emitter* e) {
	while ((uintptr_t) e->p & 15) {
		e8(e, 0xCC);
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
		xRet(e);
		jc->flagsIn = routine(e, "flagsIn", core);
		emitFlagsIn(e, core);
		xRet(e);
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
		for (int type = 0; type < 4; ++type) {
			jc->shift[type] = routine(e, "shift", core);
			emitShiftRoutine(e, type);
		}
		jc->enter = (void (*)(struct NDS*, const uint8_t*)) (void*) routine(e, "enter", core);
		emitEnter(e, jc);
	}
	routine(e, "", 0);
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
	// Jumps to cold code that sets r15 and goes on to a shared routine.
	struct Stub {
		uint8_t* site;
		uint32_t r15;
		uint8_t* to;
	} stubs[MAX_STUBS];
	int stubCount;
	// Block transfers' word-by-word way, with the cold code: the jumps there and where it comes
	// back to.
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
		c->e.p = c->e.end + 1;
	}
}

static void flush(struct Compiler* c) {
	if (c->pending) {
		xAluI(&c->e, X_ADD, 8, R(CYCLES), c->pending);
		c->pending = 0;
	}
}

static struct Opnd guest(const struct Compiler* c, int r) {
	return hostReg[r] >= 0 ? R(hostReg[r]) : regSlot(c->core, r);
}

static void loadGuest(struct Compiler* c, int dst, int r, const struct Inst* in) {
	if (r == 15) {
		xMovIKeepFlags(&c->e, dst, pcRead(in));
	} else if (hostReg[r] >= 0) {
		xMovRR(&c->e, 4, dst, hostReg[r]);
	} else {
		xLoad(&c->e, 4, dst, regSlot(c->core, r));
	}
}

static void storeGuest(struct Compiler* c, int r, int src) {
	if (hostReg[r] >= 0) {
		xMovRR(&c->e, 4, hostReg[r], src);
	} else {
		xStore(&c->e, 4, regSlot(c->core, r), src);
	}
}

static void storeGuestImm(struct Compiler* c, int r, uint32_t value) {
	if (hostReg[r] >= 0) {
		xMovIKeepFlags(&c->e, hostReg[r], value);
	} else {
		xStoreI(&c->e, 4, regSlot(c->core, r), value);
	}
}

// Skips the instruction when its condition fails: returns the jump to patch, or NULL.
static uint8_t* condSkip(struct Compiler* c, int cond) {
	struct Emitter* e = &c->e;
	if (cond == COND_AL) {
		return NULL;
	}
	if (cond == 0xF) {
		return xJmp(e, NULL);
	}
	if (cond < 8) {
		static const int mask[4] = { FX_Z, FX_C, FX_N, FX_V };
		xTestI(e, 4, R(FLAGS), (uint32_t) mask[cond >> 1]);
		return xJcc(e, (cond & 1) ? CC_NE : CC_E, NULL);
	}
	// The guest's flags into the host's: OF from al (1 + 7Fh overflows), the rest by SAHF.
	xMovRR(e, 4, RAX, FLAGS);
	xAluI(e, X_ADD, 1, R(RAX), 0x7F);
	xSahf(e);
	static const int fails[6] = { CC_BE, CC_A, CC_L, CC_GE, CC_LE, CC_G };
	if (cond < 0xA) {
		// HI and LS test x86's carry, which is a borrow: the opposite sense.
		xCmc(e);
	}
	return xJcc(e, fails[cond - 8], NULL);
}

// After an arithmetic operation: the host's flags into FLAGS (C inverted after a subtraction).
static void captureArithmetic(struct Compiler* c, bool borrow) {
	struct Emitter* e = &c->e;
	if (borrow) {
		xCmc(e);
	}
	xSetcc(e, CC_O, R(RAX));
	xLahf(e);
	xMovzx(e, FLAGS, 2, R(RAX));
}

// N and Z from a result register (not rax) of 4 or 8 bytes, C from the shifter (in dl for
// CARRY_REG), V kept.
static void captureLogical(struct Compiler* c, int result, int width, int carry) {
	struct Emitter* e = &c->e;
	xTest(e, width, R(result), result);
	xLahf(e);
	xAluI(e, X_AND, 4, R(RAX), FX_N | FX_Z);
	xAluI(e, X_AND, 4, R(FLAGS), carry == CARRY_SAME ? FX_C | FX_V : FX_V);
	xAluRR(e, X_OR, 4, R(FLAGS), RAX);
	if (carry == CARRY_1) {
		xAluI(e, X_OR, 4, R(FLAGS), FX_C);
	} else if (carry == CARRY_REG) {
		xMovzx(e, RAX, 1, R(RDX));
		xShiftI(e, X_SHL, 4, R(RAX), 8);
		xAluRR(e, X_OR, 4, R(FLAGS), RAX);
	}
}

// ecx = the shifter operand, with its carry in dl when wanted.
static void shifter(struct Compiler* c, const struct Inst* in, bool wantCarry) {
	struct Emitter* e = &c->e;
	const struct Operand* op = &in->op2;
	if (op->isImm) {
		xMovI(e, RCX, op->imm);
		return;
	}
	loadGuest(c, RCX, op->rm, in);
	int const a = op->amount;
	switch (op->type) {
	case SHIFT_LSL:
		if (!a) {
			return;
		}
		xShiftI(e, X_SHL, 4, R(RCX), a);
		break;
	case SHIFT_LSR:
		if (!a) {
			if (wantCarry) {
				xBtI(e, 4, R(RCX), 31);
				xSetcc(e, CC_B, R(RDX));
			}
			xMovI(e, RCX, 0);
			return;
		}
		xShiftI(e, X_SHR, 4, R(RCX), a);
		break;
	case SHIFT_ASR:
		if (!a) {
			if (wantCarry) {
				xBtI(e, 4, R(RCX), 31);
				xSetcc(e, CC_B, R(RDX));
			}
			xShiftI(e, X_SAR, 4, R(RCX), 31);
			return;
		}
		xShiftI(e, X_SAR, 4, R(RCX), a);
		break;
	default:
		if (!a) {
			xBtI(e, 4, R(FLAGS), 8);
			xShiftI(e, X_RCR, 4, R(RCX), 1);
		} else {
			xShiftI(e, X_ROR, 4, R(RCX), a);
		}
		break;
	}
	if (wantCarry) {
		xSetcc(e, CC_B, R(RDX));
	}
}

// A jump to the address in eax: r15 gets it with bit 0 clear, plus the width of the instruction set
// in the CPSR (ARM(stepReload) without interworking); then the block there.
static void jumpEax(struct Compiler* c) {
	struct Emitter* e = &c->e;
	xAluI(e, X_AND, 4, R(RAX), ~1);
	xLoad(e, 4, RCX, cpsrSlot(c->core));
	xAluI(e, X_AND, 4, R(RCX), PSR_T);
	xShiftI(e, X_SHR, 4, R(RCX), 4);
	xAluI(e, X_ADD, 4, R(RAX), 4);
	xAluRR(e, X_SUB, 4, R(RAX), RCX);
	flush(c);
	xJmp(e, c->jc->dispatch);
}

// Bit 0 of eax into the T flag (interworking).
static void interworkEax(struct Compiler* c) {
	struct Emitter* e = &c->e;
	xMovRR(e, 4, RDX, RAX);
	xAluI(e, X_AND, 4, R(RDX), 1);
	xShiftI(e, X_SHL, 4, R(RDX), 5);
	xLoad(e, 4, RCX, cpsrSlot(c->core));
	xAluI(e, X_AND, 4, R(RCX), ~PSR_T);
	xAluRR(e, X_OR, 4, R(RCX), RDX);
	xStore(e, 4, cpsrSlot(c->core), RCX);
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
	if (shiftsByReg(in)) {
		loadGuest(c, RAX, in->op2.rm, in);
		loadGuest(c, RCX, in->op2.rs, in);
		xCall(e, c->jc->shift[in->op2.type]);
		xMovRR(e, 4, RCX, RAX);
	} else {
		shifter(c, in, pack && logical && carry == CARRY_REG);
	}
	if (op != ALU_MOV && op != ALU_MVN) {
		loadGuest(c, RAX, in->rn, in);
	}
	bool borrow = false;
	switch (op) {
	case ALU_AND:
	case ALU_TST:
		xAluRR(e, X_AND, 4, R(RAX), RCX);
		break;
	case ALU_EOR:
	case ALU_TEQ:
		xAluRR(e, X_XOR, 4, R(RAX), RCX);
		break;
	case ALU_ORR:
		xAluRR(e, X_OR, 4, R(RAX), RCX);
		break;
	case ALU_BIC:
		xNot(e, 4, R(RCX));
		xAluRR(e, X_AND, 4, R(RAX), RCX);
		break;
	case ALU_MOV:
		xMovRR(e, 4, RAX, RCX);
		break;
	case ALU_MVN:
		xNot(e, 4, R(RCX));
		xMovRR(e, 4, RAX, RCX);
		break;
	case ALU_ADD:
	case ALU_CMN:
		xAluRR(e, X_ADD, 4, R(RAX), RCX);
		break;
	case ALU_SUB:
	case ALU_CMP:
		xAluRR(e, X_SUB, 4, R(RAX), RCX);
		borrow = true;
		break;
	case ALU_RSB:
		xAluRR(e, X_SUB, 4, R(RCX), RAX);
		xMovRR(e, 4, RAX, RCX);
		borrow = true;
		break;
	case ALU_ADC:
		xBtI(e, 4, R(FLAGS), 8);
		xAluRR(e, X_ADC, 4, R(RAX), RCX);
		break;
	case ALU_SBC:
		xBtI(e, 4, R(FLAGS), 8);
		xCmc(e);
		xAluRR(e, X_SBB, 4, R(RAX), RCX);
		borrow = true;
		break;
	default:
		xBtI(e, 4, R(FLAGS), 8);
		xCmc(e);
		xAluRR(e, X_SBB, 4, R(RCX), RAX);
		xMovRR(e, 4, RAX, RCX);
		borrow = true;
		break;
	}
	// The result in ecx; mov leaves the host's flags alone.
	xMovRR(e, 4, RCX, RAX);
	if (pack) {
		if (logical) {
			captureLogical(c, RCX, 4, carry);
		} else {
			captureArithmetic(c, borrow);
		}
	}
	if (in->rd == 15) {
		xMovRR(e, 4, RAX, RCX);
		jumpEax(c);
	} else if (!isTest(op)) {
		storeGuest(c, in->rd, RCX);
	}
	if (skip) {
		patchHere(e, skip);
	}
}

// The interpreter's run of one instruction, r15 set to pc: the CPU spilled for it and reloaded
// after, then on to where it went.
static void interpretCall(struct Compiler* c, const struct Inst* in, uint32_t pc) {
	struct Emitter* e = &c->e;
	xCall(e, c->jc->spill);
	xMovRR(e, 8, RDI, NDS_REG);
	xMovI64(e, RSI, (uint64_t) (uintptr_t) in);
	callAbs(e, (const void*) c->jc->ops.execute);
	xCall(e, c->jc->reload);
	xAluI(e, X_CMP, 1, ndsField(offsetof(struct NDS, jitExit)), 0);
	xJcc(e, CC_NE, c->jc->exitIo);
	xAluI(e, X_CMP, 4, regSlot(c->core, 15), (int32_t) pc);
	// A jump that may have restored the CPSR goes back to the run loop, which looks at IRQs.
	xJcc(e, CC_NE, restoresCpsr(in) ? c->jc->exit : c->jc->dispatchCpu);
}

// Hands one instruction to the interpreter with the CPU whole.
static void emitInterpret(struct Compiler* c, const struct Inst* in) {
	struct Emitter* e = &c->e;
	uint32_t const pc = pcRead(in);
	flush(c);
	xStoreI(e, 4, regSlot(c->core, 15), pc);
	uint8_t* skip = condSkip(c, in->cond);
	interpretCall(c, in, pc);
	if (skip) {
		patchHere(e, skip);
	}
}

// After a store: leaves when it went to I/O.
static void storeExit(struct Compiler* c, uint32_t pc) {
	struct Emitter* e = &c->e;
	xAluI(e, X_CMP, 1, ndsField(offsetof(struct NDS, jitExit)), 0);
	addStub(c, xJcc(e, CC_NE, NULL), pc, c->jc->exitIo);
}

// A load or store's base: r15 is word-aligned in Thumb.
static void loadBase(struct Compiler* c, int dst, const struct Inst* in) {
	if (in->rn == 15) {
		xMovIKeepFlags(&c->e, dst, in->thumb ? pcRead(in) & ~3u : pcRead(in));
	} else {
		loadGuest(c, dst, in->rn, in);
	}
}

// ecx = a load or store's offset, as ARM(offsetOf) makes it.
static void memOffset(struct Compiler* c, const struct Inst* in) {
	struct Emitter* e = &c->e;
	const struct Operand* op = &in->op2;
	loadGuest(c, RCX, op->rm, in);
	int const a = op->amount;
	switch (op->type) {
	case SHIFT_LSL:
		if (a) {
			xShiftI(e, X_SHL, 4, R(RCX), a);
		}
		break;
	case SHIFT_LSR:
		if (a) {
			xShiftI(e, X_SHR, 4, R(RCX), a);
		} else {
			xMovI(e, RCX, 0);
		}
		break;
	case SHIFT_ASR:
		xShiftI(e, X_SAR, 4, R(RCX), a ? a : 31);
		break;
	default:
		if (a) {
			xShiftI(e, X_ROR, 4, R(RCX), a);
		} else {
			xBtI(e, 4, R(FLAGS), 8);
			xShiftI(e, X_RCR, 4, R(RCX), 1);
		}
		break;
	}
}

// eax = a load or store's base moved by the offset; ecx = its address.
static void memAddress(struct Compiler* c, const struct Inst* in) {
	struct Emitter* e = &c->e;
	if (in->op2.isImm) {
		loadBase(c, RCX, in);
		xLea(e, 4, RAX, M(RCX, in->up ? (int32_t) in->op2.imm : -(int32_t) in->op2.imm));
	} else {
		memOffset(c, in);
		loadBase(c, RAX, in);
		xAluRR(e, in->up ? X_ADD : X_SUB, 4, R(RAX), RCX);
		loadBase(c, RCX, in);
	}
	if (in->pre) {
		xMovRR(e, 4, RCX, RAX);
	}
}

// LDRD and STRD: two words from the address with its low bits clear, kept in [rsp] with the moved
// base in [rsp + 4]; a store's base is written back after both.
static void emitMemDouble(struct Compiler* c, const struct Inst* in) {
	struct Emitter* e = &c->e;
	struct Opnd const slot = M(RSP, 0);
	struct Opnd const moved = M(RSP, 4);
	flush(c);
	uint8_t* skip = condSkip(c, in->cond);
	memAddress(c, in);
	xAluI(e, X_AND, 4, R(RCX), ~3);
	xStore(e, 4, slot, RCX);
	if (in->load) {
		if (in->writeback) {
			storeGuest(c, in->rn, RAX);
		}
		xCall(e, c->jc->mem[MEM_LOAD32]);
		storeGuest(c, in->rd, RAX);
		xLoad(e, 4, RCX, slot);
		xAluI(e, X_ADD, 4, R(RCX), 4);
		xCall(e, c->jc->mem[MEM_LOAD32]);
		storeGuest(c, in->rd + 1, RAX);
	} else {
		xStore(e, 4, moved, RAX);
		loadGuest(c, RDX, in->rd, in);
		xCall(e, c->jc->mem[MEM_STORE32]);
		xLoad(e, 4, RCX, slot);
		xAluI(e, X_ADD, 4, R(RCX), 4);
		loadGuest(c, RDX, in->rd + 1, in);
		xCall(e, c->jc->mem[MEM_STORE32]);
		if (in->writeback) {
			xLoad(e, 4, RAX, moved);
			storeGuest(c, in->rn, RAX);
		}
		storeExit(c, pcRead(in));
	}
	if (skip) {
		patchHere(e, skip);
	}
}

// A PC loaded into eax (and r15): ARMv5 switches instruction set on its bit 0 unless CP15 turns
// that off; then the jump.
static void loadedPcEax(struct Compiler* c) {
	struct Emitter* e = &c->e;
	if (c->core == 0) {
		xTestI(e, 4, ndsField(offsetof(struct NDS, cp15) + offsetof(struct Cp15, control)), 1u << 15);
		uint8_t* fixed = xJcc(e, CC_NE, NULL);
		interworkEax(c);
		patchHere(e, fixed);
	}
	jumpEax(c);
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
			xMovI(e, RDX, pc + 4);
		} else {
			loadGuest(c, RDX, in->rd, in);
		}
	}
	if (in->writeback) {
		storeGuest(c, in->rn, RAX);
	}
	xCall(e, c->jc->mem[memKind(in)]);
	if (in->load) {
		storeGuest(c, in->rd, RAX);
		if (in->rd == 15) {
			loadedPcEax(c);
		}
	} else {
		storeExit(c, pc);
	}
	if (skip) {
		patchHere(e, skip);
	}
}

// LDM and STM keep their first address in [rsp], as the base may be loaded over.
// A block transfer word by word through the memory routines: [rsp] = the first word's address.
static void emitTransferWords(struct Compiler* c, const struct Inst* in) {
	struct Emitter* e = &c->e;
	struct Opnd const slot = M(RSP, 0);
	uint32_t const pc = pcRead(in);
	int k = 0;
	for (int i = 0; i < 16; ++i) {
		if (!(in->list & (1u << i))) {
			continue;
		}
		xLoad(e, 4, RCX, slot);
		if (k) {
			xAluI(e, X_ADD, 4, R(RCX), 4 * k);
		}
		xAluI(e, X_AND, 4, R(RCX), ~3);
		if (!in->load) {
			if (i == 15) {
				xMovI(e, RDX, pc + (in->thumb ? 2 : 4));
			} else {
				loadGuest(c, RDX, i, in);
			}
		}
		xCall(e, c->jc->mem[in->load ? MEM_LOAD32 : MEM_STORE32]);
		if (in->load) {
			storeGuest(c, i, RAX);
		}
		++k;
	}
}

// A guest register to or from a slot of struct NDS; changes rdx.
static void guestToSlot(struct Compiler* c, int r, uint32_t to) {
	if (hostReg[r] >= 0) {
		xStore(&c->e, 4, ndsField(to), hostReg[r]);
	} else {
		xLoad(&c->e, 4, RDX, regSlot(c->core, r));
		xStore(&c->e, 4, ndsField(to), RDX);
	}
}

static void slotToGuest(struct Compiler* c, int r, uint32_t from) {
	if (hostReg[r] >= 0) {
		xLoad(&c->e, 4, hostReg[r], ndsField(from));
	} else {
		xLoad(&c->e, 4, RDX, ndsField(from));
		xStore(&c->e, 4, regSlot(c->core, r), RDX);
	}
}

// LDM^ and STM^ (userBlockCompiles): before the transfer, the current mode's r13 and r14 in the list
// go to its bank's slots and, for a store, the user bank's come in; after it, a load's go to the user
// bank, and the current mode's come back.
static void userSwap(struct Compiler* c, const struct Inst* in, int bank, bool before) {
	for (int r = 13; r <= 14 && bank > 0; ++r) {
		if (!(in->list & (1u << r))) {
			continue;
		}
		uint32_t const mine = bankSlot(c->core, bank, r - 13), user = bankSlot(c->core, 0, r - 13);
		if (before) {
			guestToSlot(c, r, mine);
			if (!in->load) {
				slotToGuest(c, r, user);
			}
		} else {
			if (in->load) {
				guestToSlot(c, r, user);
			}
			slotToGuest(c, r, mine);
		}
	}
}

static void emitMultiple(struct Compiler* c, const struct Inst* in) {
	struct Emitter* e = &c->e;
	struct Opnd const slot = M(RSP, 0);
	uint32_t const pc = pcRead(in);
	flush(c);
	uint8_t* skip = condSkip(c, in->cond);
	uint8_t* other = NULL;
	int const bank = in->userBank ? modeBank(c->block->mode) : 0;
	if (in->userBank) {
		xLoad(e, 4, RAX, cpsrSlot(c->core));
		xAluI(e, X_AND, 4, R(RAX), 0x1F);
		xAluI(e, X_CMP, 4, R(RAX), c->block->mode);
		other = xJcc(e, CC_NE, NULL);
		userSwap(c, in, bank, true);
	}
	loadGuest(c, RAX, in->rn, in);
	xLea(e, 4, RCX, M(RAX, transferStart(in)));
	xStore(e, 4, slot, RCX);
	// Words within one page the memory routines would reach directly go straight to the host's
	// memory after the routines' test made once for them all; the rest go word by word through the
	// routines, from the cold code (as arqGBA's transfers in RAM).
	struct SlowTransfer* t = &c->transfers[c->transferCount++];
	t->in = in;
	t->siteCount = 0;
	int const count = __builtin_popcount(in->list);
	xAluI(e, X_AND, 4, R(RCX), ~3);
	if (count > 1) {
		xLea(e, 4, RAX, M(RCX, 4 * (count - 1)));
		xAluRR(e, X_XOR, 4, R(RAX), RCX);
		xShiftI(e, X_SHR, 4, R(RAX), 12);
		t->sites[t->siteCount++] = xJcc(e, CC_NE, NULL);
	}
	xMovRR(e, 4, RAX, RCX);
	xShiftI(e, X_SHR, 4, R(RAX), 12);
	xMovI64(e, RDX, (uint64_t) (uintptr_t) (c->jc->pages + (in->load ? 0 : PAGE_ENTRIES)));
	xLoad(e, 8, RAX, MI(RDX, RAX, 8, 0));
	xTest(e, 8, R(RAX), RAX);
	t->sites[t->siteCount++] = xJcc(e, CC_E, NULL);
	xAluRR(e, X_ADD, 8, R(RAX), RCX);
	int words = 0;
	for (int i = 0; i < 16; ++i) {
		if (!(in->list & (1u << i))) {
			continue;
		}
		struct Opnd const at = M(RAX, 4 * words);
		if (in->load) {
			xLoad(e, 4, RDX, at);
			storeGuest(c, i, RDX);
		} else {
			if (i == 15) {
				xMovI(e, RDX, pc + (in->thumb ? 2 : 4));
			} else {
				loadGuest(c, RDX, i, in);
			}
			xStore(e, 4, at, RDX);
		}
		++words;
	}
	xAluI(e, X_ADD, 8, R(CYCLES), words * (c->core ? FAST_COST7 : FAST_COST9));
	t->resume = e->p;
	if (in->writeback) {
		xLoad(e, 4, RAX, slot);
		xLea(e, 4, RAX, M(RAX, transferEnd(in) - transferStart(in)));
		storeGuest(c, in->rn, RAX);
	}
	if (in->userBank) {
		userSwap(c, in, bank, false);
	}
	if (!in->load) {
		storeExit(c, pc);
	}
	if (in->load && (in->list & 0x8000)) {
		xLoad(e, 4, RAX, regSlot(c->core, 15));
		loadedPcEax(c);
	}
	if (other) {
		uint8_t* over = xJmp(e, NULL);
		patchHere(e, other);
		xStoreI(e, 4, regSlot(c->core, 15), pc);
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
	loadGuest(c, RAX, in->thumb ? in->rs : in->rm, in);
	loadGuest(c, RCX, in->thumb ? in->rd : in->rs, in);
	xImul(e, 4, RAX, R(RCX));
	if (in->accumulate) {
		xAluRM(e, X_ADD, 4, RAX, guest(c, in->rn));
	}
	xMovRR(e, 4, RCX, RAX);
	if (in->setFlags && c->flagsLive) {
		captureLogical(c, RCX, 4, CARRY_SAME);
	}
	storeGuest(c, in->rd, RCX);
	if (skip) {
		patchHere(e, skip);
	}
}

static void emitMull(struct Compiler* c, const struct Inst* in) {
	struct Emitter* e = &c->e;
	uint8_t* skip = condSkip(c, in->cond);
	loadGuest(c, RAX, in->rm, in);
	loadGuest(c, RCX, in->rs, in);
	if (in->signedMul) {
		xMovsxd(e, RAX, R(RAX));
		xMovsxd(e, RCX, R(RCX));
	}
	xImul(e, 8, RAX, R(RCX));
	if (in->accumulate) {
		loadGuest(c, RDX, in->rdHi, in);
		xShiftI(e, X_SHL, 8, R(RDX), 32);
		loadGuest(c, RCX, in->rd, in);
		xAluRR(e, X_OR, 8, R(RDX), RCX);
		xAluRR(e, X_ADD, 8, R(RAX), RDX);
	}
	xMovRR(e, 8, RCX, RAX);
	if (in->setFlags && c->flagsLive) {
		captureLogical(c, RCX, 8, CARRY_SAME);
	}
	storeGuest(c, in->rd, RCX);
	xShiftI(e, X_SHR, 8, R(RCX), 32);
	storeGuest(c, in->rdHi, RCX);
	if (skip) {
		patchHere(e, skip);
	}
}

// The signed top or bottom half of a register, as bit 5 (x) or 6 (y) of the opcode picks.
static void smulHalf(struct Emitter* e, int reg, bool top) {
	if (top) {
		xShiftI(e, X_SAR, 4, R(reg), 16);
	} else {
		xMovsx(e, reg, 2, R(reg));
	}
}

// Rd = eax + Rn, setting Q when the sum overflows; changes eax and edx.
static void smulAccumulate(struct Compiler* c, const struct Inst* in) {
	struct Emitter* e = &c->e;
	xAluRM(e, X_ADD, 4, RAX, guest(c, in->rn));
	xSetcc(e, CC_O, R(RDX));
	xMovzx(e, RDX, 1, R(RDX));
	xShiftI(e, X_SHL, 4, R(RDX), 27);
	xAluRR(e, X_OR, 4, cpsrSlot(c->core), RDX);
	storeGuest(c, in->rd, RAX);
}

static void emitSmul(struct Compiler* c, const struct Inst* in) {
	struct Emitter* e = &c->e;
	uint8_t* skip = condSkip(c, in->cond);
	bool const xTop = in->opcode & 0x20;
	loadGuest(c, RAX, in->rm, in);
	loadGuest(c, RCX, in->rs, in);
	smulHalf(e, RCX, in->opcode & 0x40);
	if (in->op == 0x9) {
		// Rm times the half, bits 47-16 of the 48-bit product.
		xMovsxd(e, RAX, R(RAX));
		xMovsxd(e, RCX, R(RCX));
		xImul(e, 8, RAX, R(RCX));
		xShiftI(e, X_SAR, 8, R(RAX), 16);
		if (xTop) {
			storeGuest(c, in->rd, RAX);
		} else {
			smulAccumulate(c, in);
		}
	} else {
		smulHalf(e, RAX, xTop);
		xImul(e, 4, RAX, R(RCX));
		if (in->op == 0x8) {
			smulAccumulate(c, in);
		} else if (in->op == 0xA) {
			// RdHi is in the Rd field, RdLo in the accumulator's.
			xMovsxd(e, RAX, R(RAX));
			loadGuest(c, RDX, in->rd, in);
			xShiftI(e, X_SHL, 8, R(RDX), 32);
			loadGuest(c, RCX, in->rn, in);
			xAluRR(e, X_OR, 8, R(RDX), RCX);
			xAluRR(e, X_ADD, 8, R(RAX), RDX);
			storeGuest(c, in->rn, RAX);
			xShiftI(e, X_SHR, 8, R(RAX), 32);
			storeGuest(c, in->rd, RAX);
		} else {
			storeGuest(c, in->rd, RAX);
		}
	}
	if (skip) {
		patchHere(e, skip);
	}
}

static void emitClz(struct Compiler* c, const struct Inst* in) {
	struct Emitter* e = &c->e;
	uint8_t* skip = condSkip(c, in->cond);
	loadGuest(c, RCX, in->rm, in);
	xBsr(e, 4, RAX, R(RCX));
	xMovI(e, RDX, 63);
	xCmov(e, CC_E, 4, RAX, R(RDX));
	xAluI(e, X_XOR, 4, R(RAX), 31);
	storeGuest(c, in->rd, RAX);
	if (skip) {
		patchHere(e, skip);
	}
}

static void emitMrs(struct Compiler* c, const struct Inst* in) {
	struct Emitter* e = &c->e;
	uint8_t* skip = condSkip(c, in->cond);
	xCall(e, c->jc->flagsOut);
	xLoad(e, 4, RCX, M(NDS_REG, cpuField(c->core, in->spsr ? offsetof(struct ArmCpu, spsr) : offsetof(struct ArmCpu, cpsr))));
	storeGuest(c, in->rd, RCX);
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
		xLoad(e, 4, RCX, M(NDS_REG, value));
	} else {
		xMovIKeepFlags(e, RCX, value);
	}
	storeGuest(c, in->rd, RCX);
	if (skip) {
		patchHere(e, skip);
	}
}

static void emitMsrFlags(struct Compiler* c, const struct Inst* in) {
	struct Emitter* e = &c->e;
	uint8_t* skip = condSkip(c, in->cond);
	uint32_t const mask = in->fieldMask & 0xF8000000;
	xCall(e, c->jc->flagsOut);
	if (in->op2.isImm) {
		xMovI(e, RCX, in->op2.imm & mask);
	} else {
		loadGuest(c, RCX, in->op2.rm, in);
		xAluI(e, X_AND, 4, R(RCX), (int32_t) mask);
	}
	xAluI(e, X_AND, 4, cpsrSlot(c->core), (int32_t) ~mask);
	xAluRR(e, X_OR, 4, cpsrSlot(c->core), RCX);
	xCall(e, c->jc->flagsIn);
	if (skip) {
		patchHere(e, skip);
	}
}

// MSR to the control byte (msrControlCompiles). Where the mode and instruction set stay and the CPU
// isn't in User mode, the new I and F (and the flags, when written) go straight into the CPSR, and
// unmasking IRQs with one waiting leaves for the run loop, as the interpreter's path does (its
// jitMustStop); otherwise the interpreter runs it.
// After the CPSR changed: leaves for the run loop, which takes the IRQ, when IRQs are on and one is
// waiting (r15 as the exit stores it, or NO_R15 when it is stored already). Changes rdx.
static void irqExit(struct Compiler* c, uint32_t r15) {
	struct Emitter* e = &c->e;
	xTestI(e, 4, cpsrSlot(c->core), PSR_I);
	uint8_t* masked = xJcc(e, CC_NE, NULL);
	size_t const at = c->core ? offsetof(struct NDS, io7) : offsetof(struct NDS, io9);
	xTestI(e, 4, ndsField(at + offsetof(struct CpuIo, ime)), 1);
	uint8_t* off = xJcc(e, CC_E, NULL);
	xLoad(e, 4, RDX, ndsField(at + offsetof(struct CpuIo, ie)));
	xAluRM(e, X_AND, 4, RDX, ndsField(at + offsetof(struct CpuIo, irqFlags)));
	addStub(c, xJcc(e, CC_NE, NULL), r15, c->jc->exit);
	if (c->core) {
		xLoad(e, 4, RDX, ndsField(offsetof(struct NDS, ie2)));
		xAluRM(e, X_AND, 4, RDX, ndsField(offsetof(struct NDS, irqFlags2)));
		addStub(c, xJcc(e, CC_NE, NULL), r15, c->jc->exit);
	}
	patchHere(e, masked);
	patchHere(e, off);
}

// Writes the CPSR in esi with the CPU whole (spilled): the CPU's own write switches the register
// bank.
static void setCpsrEsi(struct Compiler* c) {
	xMovRR(&c->e, 8, RDI, NDS_REG);
	callAbs(&c->e, (const void*) c->jc->ops.setCpsr);
}

// MSR to the SPSR: the fields merged as ARM(cpuMsr) does.
static void emitMsrSpsr(struct Compiler* c, const struct Inst* in) {
	struct Emitter* e = &c->e;
	uint32_t const mask = msrSpsrMask(c->core, in);
	uint8_t* skip = condSkip(c, in->cond);
	if (in->op2.isImm) {
		xMovI(e, RCX, in->op2.imm & mask);
	} else {
		loadGuest(c, RCX, in->op2.rm, in);
		xAluI(e, X_AND, 4, R(RCX), (int32_t) mask);
	}
	struct Opnd const spsr = M(NDS_REG, cpuField(c->core, offsetof(struct ArmCpu, spsr)));
	xLoad(e, 4, RAX, spsr);
	xAluI(e, X_AND, 4, R(RAX), (int32_t) ~mask);
	xAluRR(e, X_OR, 4, R(RAX), RCX);
	xAluI(e, X_OR, 4, R(RAX), 0x10);
	xStore(e, 4, spsr, RAX);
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
	xLoad(e, 4, RAX, cpsrSlot(c->core));
	xAluI(e, X_AND, 4, R(RAX), 0x1F);
	xAluI(e, X_CMP, 4, R(RAX), 0x10);
	uint8_t* user = xJcc(e, CC_E, NULL);
	xAluI(e, X_CMP, 4, R(RAX), 0x1F);
	uint8_t* system = xJcc(e, CC_E, NULL);
	xCall(e, c->jc->spill);
	if (in->op == ALU_SUB) {
		loadGuest(c, RAX, in->rn, in);
		xAluI(e, X_SUB, 4, R(RAX), (int32_t) in->op2.imm);
	} else {
		loadGuest(c, RAX, in->op2.rm, in);
	}
	xStore(e, 4, regSlot(c->core, 15), RAX);
	xLoad(e, 4, RSI, M(NDS_REG, cpuField(c->core, offsetof(struct ArmCpu, spsr))));
	setCpsrEsi(c);
	xCall(e, c->jc->reload);
	// r15 as ARM(stepReload) leaves it, in the instruction set the SPSR gave.
	xLoad(e, 4, RAX, regSlot(c->core, 15));
	xAluI(e, X_AND, 4, R(RAX), ~1);
	xLoad(e, 4, RCX, cpsrSlot(c->core));
	xAluI(e, X_AND, 4, R(RCX), PSR_T);
	xShiftI(e, X_SHR, 4, R(RCX), 4);
	xAluI(e, X_ADD, 4, R(RAX), 4);
	xAluRR(e, X_SUB, 4, R(RAX), RCX);
	xStore(e, 4, regSlot(c->core, 15), RAX);
	irqExit(c, NO_R15);
	xJmp(e, c->jc->dispatch);
	patchHere(e, user);
	patchHere(e, system);
	xStoreI(e, 4, regSlot(c->core, 15), pc);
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
	xCall(e, c->jc->flagsOut);
	if (in->op2.isImm) {
		xMovI(e, RCX, in->op2.imm);
	} else {
		loadGuest(c, RCX, in->op2.rm, in);
	}
	xLoad(e, 4, RAX, cpsrSlot(c->core));
	// The mode's low bits (bit 4 can't be written) and T.
	xMovRR(e, 4, RDX, RAX);
	xAluRR(e, X_XOR, 4, R(RDX), RCX);
	xTestI(e, 4, R(RDX), 0x2F);
	uint8_t* changes = xJcc(e, CC_NE, NULL);
	xMovRR(e, 4, RDX, RAX);
	xAluI(e, X_AND, 4, R(RDX), 0x1F);
	xAluI(e, X_CMP, 4, R(RDX), 0x10);
	uint8_t* user = xJcc(e, CC_E, NULL);
	xAluI(e, X_AND, 4, R(RCX), (int32_t) mask);
	xAluI(e, X_AND, 4, R(RAX), (int32_t) ~mask);
	xAluRR(e, X_OR, 4, R(RAX), RCX);
	xStore(e, 4, cpsrSlot(c->core), RAX);
	if (in->fieldMask & 0xFF000000) {
		xCall(e, c->jc->flagsIn);
	}
	xTestI(e, 4, cpsrSlot(c->core), PSR_I);
	uint8_t* masked = xJcc(e, CC_NE, NULL);
	size_t const at = c->core ? offsetof(struct NDS, io7) : offsetof(struct NDS, io9);
	xTestI(e, 4, ndsField(at + offsetof(struct CpuIo, ime)), 1);
	uint8_t* off = xJcc(e, CC_E, NULL);
	xLoad(e, 4, RDX, ndsField(at + offsetof(struct CpuIo, ie)));
	xAluRM(e, X_AND, 4, RDX, ndsField(at + offsetof(struct CpuIo, irqFlags)));
	addStub(c, xJcc(e, CC_NE, NULL), pc, c->jc->exit);
	if (c->core) {
		xLoad(e, 4, RDX, ndsField(offsetof(struct NDS, ie2)));
		xAluRM(e, X_AND, 4, RDX, ndsField(offsetof(struct NDS, irqFlags2)));
		addStub(c, xJcc(e, CC_NE, NULL), pc, c->jc->exit);
	}
	uint8_t* done = xJmp(e, NULL);
	// A change of mode (not of T, and not from User mode): the CPU's own write with the CPU whole.
	patchHere(e, changes);
	xTestI(e, 4, R(RDX), PSR_T);
	uint8_t* state = xJcc(e, CC_NE, NULL);
	xMovRR(e, 4, RDX, RAX);
	xAluI(e, X_AND, 4, R(RDX), 0x1F);
	xAluI(e, X_CMP, 4, R(RDX), 0x10);
	uint8_t* fromUser = xJcc(e, CC_E, NULL);
	xCall(e, c->jc->spill);
	uint32_t const modeMask = mask | 0x0F;
	if (in->op2.isImm) {
		xMovI(e, RSI, in->op2.imm & modeMask);
	} else {
		loadGuest(c, RSI, in->op2.rm, in);
		xAluI(e, X_AND, 4, R(RSI), (int32_t) modeMask);
	}
	xLoad(e, 4, RAX, cpsrSlot(c->core));
	xAluI(e, X_AND, 4, R(RAX), (int32_t) ~modeMask);
	xAluRR(e, X_OR, 4, R(RSI), RAX);
	setCpsrEsi(c);
	xCall(e, c->jc->reload);
	irqExit(c, pc);
	uint8_t* switched = xJmp(e, NULL);
	patchHere(e, state);
	patchHere(e, fromUser);
	patchHere(e, user);
	xStoreI(e, 4, regSlot(c->core, 15), pc);
	interpretCall(c, in, pc);
	patchHere(e, switched);
	patchHere(e, done);
	patchHere(e, masked);
	patchHere(e, off);
	if (skip) {
		patchHere(e, skip);
	}
}

// SWP: a load and a store through the memory routines, as LDR and STR, with the address and the
// loaded value in [rsp] and [rsp + 4]; with r15 as the address or the value, the CPU's load and store
// with the CPU whole, rbx and r12, spilled, keeping the address and the loaded value.
static void emitSwap(struct Compiler* c, const struct Inst* in) {
	struct Emitter* e = &c->e;
	flush(c);
	uint8_t* skip = condSkip(c, in->cond);
	if (in->rn != 15 && in->rm != 15) {
		struct Opnd const slot = M(RSP, 0), loaded = M(RSP, 4);
		loadGuest(c, RCX, in->rn, in);
		xStore(e, 4, slot, RCX);
		xCall(e, c->jc->mem[in->size == 4 ? MEM_LOAD32 : MEM_LOAD8]);
		xStore(e, 4, loaded, RAX);
		xLoad(e, 4, RCX, slot);
		loadGuest(c, RDX, in->rm, in);
		xCall(e, c->jc->mem[in->size == 4 ? MEM_STORE32 : MEM_STORE8]);
		xLoad(e, 4, RAX, loaded);
		storeGuest(c, in->rd, RAX);
		storeExit(c, pcRead(in));
		if (skip) {
			patchHere(e, skip);
		}
		return;
	}
	xCall(e, c->jc->spill);
	xLoad(e, 4, RBX, regSlot(c->core, in->rn));
	xMovRR(e, 8, RDI, NDS_REG);
	xMovRR(e, 4, RSI, RBX);
	xMovI(e, RDX, in->size);
	xMovI(e, RCX, 0);
	callAbs(e, (const void*) c->jc->ops.load);
	xMovRR(e, 4, R12, RAX);
	xMovRR(e, 8, RDI, NDS_REG);
	xMovRR(e, 4, RSI, RBX);
	xLoad(e, 4, RDX, regSlot(c->core, in->rm));
	xMovI(e, RCX, in->size);
	callAbs(e, (const void*) c->jc->ops.store);
	xStore(e, 4, regSlot(c->core, in->rd), R12);
	xCall(e, c->jc->reload);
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
	loadGuest(c, RAX, in->rm, in);
	if (in->link) {
		storeGuestImm(c, 14, in->thumb ? (in->address + 2) | 1 : in->address + 4);
	}
	interworkEax(c);
	jumpEax(c);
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
		addStub(c, xJmp(e, NULL), r15, c->jc->exit);
		return;
	}
	xTest(e, 8, R(CYCLES), CYCLES);
	addStub(c, xJcc(e, CC_NS, NULL), r15, c->jc->exit);
	uint8_t* site = xJmp(e, NULL);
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
	struct Opnd const valid = M(RAX, (int32_t) offsetof(struct JitIdle, valid));
	xMovI64(e, RAX, (uint64_t) (uintptr_t) idle);
	xAluI(e, X_CMP, 1, valid, 0);
	uint8_t* keeps[18];
	int keepCount = 0;
	keeps[keepCount++] = xJcc(e, CC_E, NULL);
	for (int r = 0; r < 15; ++r) {
		if (idle->written >> r & 1) {
			loadGuest(c, RCX, r, in);
			xAluRM(e, X_CMP, 4, RCX, M(RAX, (int32_t) (offsetof(struct JitIdle, regs) + 4 * (size_t) r)));
			keeps[keepCount++] = xJcc(e, CC_NE, NULL);
		}
	}
	if (idle->written >> 16 & 1) {
		xMovRR(e, 4, RCX, FLAGS);
		xAluI(e, X_AND, 4, R(RCX), FX_ALL);
		xAluRM(e, X_CMP, 4, RCX, M(RAX, (int32_t) (offsetof(struct JitIdle, regs) + 64)));
		keeps[keepCount++] = xJcc(e, CC_NE, NULL);
	}
	xTest(e, 8, R(CYCLES), CYCLES);
	uint8_t* later = xJcc(e, CC_NS, NULL);
	xMovI(e, CYCLES, 0);
	patchHere(e, later);
	addStub(c, xJmp(e, NULL), r15, c->jc->exit);
	for (int i = 0; i < keepCount; ++i) {
		patchHere(e, keeps[i]);
	}
	for (int r = 0; r < 15; ++r) {
		if (idle->written >> r & 1) {
			loadGuest(c, RCX, r, in);
			xStore(e, 4, M(RAX, (int32_t) (offsetof(struct JitIdle, regs) + 4 * (size_t) r)), RCX);
		}
	}
	xMovRR(e, 4, RCX, FLAGS);
	xAluI(e, X_AND, 4, R(RCX), FX_ALL);
	xStore(e, 4, M(RAX, (int32_t) (offsetof(struct JitIdle, regs) + 64)), RCX);
	xStoreI(e, 1, valid, 1);
	xTest(e, 8, R(CYCLES), CYCLES);
	addStub(c, xJcc(e, CC_NS, NULL), r15, c->jc->exit);
	xJmp(e, c->loop);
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
		xAluI(e, X_OR, 4, cpsrSlot(c->core), PSR_T);
		goOn(c, in->target, true);
	} else if (in->kind == I_BLX2) {
		// Thumb's BLX, second half, to ARM.
		if (!bl1) {
			loadGuest(c, RAX, 14, in);
			xAluI(e, X_ADD, 4, R(RAX), (int32_t) in->target);
			xAluI(e, X_AND, 4, R(RAX), ~3);
		}
		storeGuestImm(c, 14, (in->address + 2) | 1);
		xAluI(e, X_AND, 4, cpsrSlot(c->core), ~PSR_T);
		if (bl1) {
			goOn(c, (bl1->target + in->target) & ~3u, false);
		} else {
			jumpEax(c);
		}
	} else if (bl1) {
		// Thumb's BL, second half: the target is known when the first half came just before.
		storeGuestImm(c, 14, (in->address + 2) | 1);
		goOn(c, bl1->target + in->target, true);
	} else {
		loadGuest(c, RAX, 14, in);
		xAluI(e, X_ADD, 4, R(RAX), (int32_t) in->target);
		xAluI(e, X_AND, 4, R(RAX), ~1);
		xAluI(e, X_ADD, 4, R(RAX), 2);
		xStore(e, 4, regSlot(c->core, 15), RAX);
		storeGuestImm(c, 14, (in->address + 2) | 1);
		xJmp(e, c->jc->exit);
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
		xMovI64(e, RAX, (uint64_t) (uintptr_t) &block->idle.valid);
		xStoreI(e, 1, M(RAX, 0), 0);
	}
	// The guard: a jump to the next instruction until the block's code changes.
	c->loop = e->p;
	block->guard = xJmp(e, NULL);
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
		xJmp(e, t->resume);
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
				xStoreI(e, 4, regSlot(core, 15), s->r15);
			}
			xJmp(e, s->to);
		}
		if (e->p <= e->end) {
			patchRel32(site, s->site);
		}
	}
	block->leave = e->p;
	xStoreI(e, 4, regSlot(core, 15), (block->key & ~1u) + ((block->key & 1) ? 2 : 4));
	xJmp(e, c->jc->exit);
	if (e->p > e->end) {
		return false;
	}
	jit->codeNext = (uint8_t*) (((uintptr_t) e->p + 15) & ~(uintptr_t) 15);
	return true;
}
