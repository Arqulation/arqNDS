/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 * Licensed under the GNU General Public License, version 2 or (at your option) any later version: see LICENSE. */
#include "jit-internal.h"

#include "nds.h"

#if defined(__x86_64__)

#include "x64/emit.h"

#include <stddef.h>
#include <stdlib.h>
#include <sys/mman.h>

// The x86-64 code generator. A block's code keeps the guest's registers in its struct (r12 points
// at it, rbx at the machine) and writes each instruction's flags back to the CPSR, so the
// instructions it hands to the interpreter see the CPU as they would there. Data processing and
// branches are compiled; the rest calls the interpreter's ARM(stepExecute) for that instruction.

enum {
	MAX_INSTS_COMPILED = 64,
	CODE_SIZE = 64 << 20,
	// Room a block's code may take: the largest instruction's code times MAX_INSTS, with margin.
	BLOCK_ROOM = 64 << 10,
};

struct X64 {
	uint8_t* code;
	uint8_t* used;
	// N, Z and C in their CPSR places for each value of AH after LAHF.
	uint32_t* flagsTable;
};

extern uint16_t jitCondPasses[16];

struct X64* x64Create(void) {
	struct X64* x = calloc(1, sizeof(struct X64));
	if (!x) {
		return NULL;
	}
	x->code = mmap(NULL, CODE_SIZE, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (x->code == MAP_FAILED) {
		free(x);
		return NULL;
	}
	x->flagsTable = (uint32_t*) x->code;
	for (int ah = 0; ah < 256; ++ah) {
		x->flagsTable[ah] = (uint32_t) ((ah >> 7) & 1) << 31 | (uint32_t) ((ah >> 6) & 1) << 30 | (uint32_t) (ah & 1) << 29;
	}
	x64Flush(x);
	return x;
}

void x64Destroy(struct X64* x) {
	if (x) {
		munmap(x->code, CODE_SIZE);
		free(x);
	}
}

void x64Flush(struct X64* x) {
	x->used = x->code + 256 * sizeof(uint32_t);
}

// Host registers.
enum {
	NDS_REG = RBX,
	CPU_REG = R12,
	TABLE_REG = R14,
	CARRY_REG = R8,
	// Kept across calls: a load or store's updated base, the page tables, and LDM/STM's address.
	SAVED_REG = R13,
	PAGES_REG = R15,
	ADDR_REG = RBP,
};

struct Gen {
	struct Emitter e;
	int core;
	const struct JitCpu* ops;
	struct JitBlockCode* block;
	// The cost of a data access on the fast path.
	int fastCost;
	// Cycles not yet added to the CPU's time.
	int pending;
	// Jumps to the epilogue, and to the indirect jump's lookup.
	uint8_t* exits[4 * 64 + 8];
	int exitCount;
	uint8_t* indirects[64 + 8];
	int indirectCount;
	struct JitEntry* entries;
	// Where a reading loop goes round again, past its entry's reset.
	uint8_t* loop;
	// Whether the instruction being compiled has to write its flags back: false when a later one
	// in the block writes them all before anything reads them.
	bool flagsLive;
};

// movzx eax, ah: AH is register 4 only without a REX prefix.
static void movzxEaxAh(struct Emitter* e) {
	e8(e, 0x0F);
	e8(e, 0xB6);
	e8(e, 0xC4);
}

static struct Opnd reg(int n) {
	return M(CPU_REG, (int32_t) (offsetof(struct ArmCpu, r) + 4 * (size_t) n));
}

static struct Opnd cpsr(void) {
	return M(CPU_REG, (int32_t) offsetof(struct ArmCpu, cpsr));
}

static void flushTime(struct Gen* g) {
	if (g->pending) {
		xAluI(&g->e, X_ADD, 8, M(CPU_REG, (int32_t) offsetof(struct ArmCpu, time)), g->pending);
		g->pending = 0;
	}
}

static void exitJump(struct Gen* g) {
	g->exits[g->exitCount++] = xJmp(&g->e, NULL);
}

// Skips the instruction when its condition fails: returns the jump to patch, or NULL.
static uint8_t* condition(struct Gen* g, int cond) {
	if (cond == COND_AL) {
		return NULL;
	}
	struct Emitter* e = &g->e;
	xLoad(e, 4, RAX, cpsr());
	xShiftI(e, X_SHR, 4, R(RAX), 28);
	xMovI(e, RCX, jitCondPasses[cond]);
	// bt ecx, eax
	emitOp2(e, 4, 0x0F, 0xA3, RAX, R(RCX));
	return xJcc(e, CC_AE, NULL);
}

// The value of a register as an operand reads it, with r15 ahead of the instruction.
static void loadReg(struct Gen* g, int dst, int n, const struct Inst* in) {
	if (n == 15) {
		xMovI(&g->e, dst, in->address + (in->thumb ? 4 : 8));
	} else {
		xLoad(&g->e, 4, dst, reg(n));
	}
}

enum { CARRY_SAME, CARRY_ZERO, CARRY_ONE, CARRY_HOST };

// ecx = the shifter operand; *carry says where its carry out is (CARRY_HOST: in r8b), when wanted.
static void shifter(struct Gen* g, const struct Inst* in, bool wantCarry, int* carry) {
	struct Emitter* e = &g->e;
	const struct Operand* op = &in->op2;
	if (op->isImm) {
		xMovI(e, RCX, op->imm);
		*carry = op->immRotated ? ((op->imm >> 31) ? CARRY_ONE : CARRY_ZERO) : CARRY_SAME;
		return;
	}
	loadReg(g, RCX, op->rm, in);
	int const a = op->amount;
	*carry = CARRY_HOST;
	switch (op->type) {
	case SHIFT_LSL:
		if (!a) {
			*carry = CARRY_SAME;
			return;
		}
		xShiftI(e, X_SHL, 4, R(RCX), a);
		break;
	case SHIFT_LSR:
		if (!a) {
			if (wantCarry) {
				xBtI(e, 4, R(RCX), 31);
				xSetcc(e, CC_B, R(CARRY_REG));
			}
			xAluRR(e, X_XOR, 4, R(RCX), RCX);
			return;
		}
		xShiftI(e, X_SHR, 4, R(RCX), a);
		break;
	case SHIFT_ASR:
		if (!a) {
			if (wantCarry) {
				xBtI(e, 4, R(RCX), 31);
				xSetcc(e, CC_B, R(CARRY_REG));
			}
			xShiftI(e, X_SAR, 4, R(RCX), 31);
			return;
		}
		xShiftI(e, X_SAR, 4, R(RCX), a);
		break;
	default:
		if (!a) {
			xBtI(e, 4, cpsr(), 29);
			xShiftI(e, X_RCR, 4, R(RCX), 1);
		} else {
			xShiftI(e, X_ROR, 4, R(RCX), a);
		}
		break;
	}
	if (wantCarry) {
		xSetcc(e, CC_B, R(CARRY_REG));
	}
}

// Goes to the block at r15 through the lookup (the time must be up to date).
static void indirect(struct Gen* g) {
	g->indirects[g->indirectCount++] = xJmp(&g->e, NULL);
}

// r15 = eax with bit 0 clear, plus the width of the instruction set in the CPSR.
static void reloadFromEax(struct Gen* g) {
	struct Emitter* e = &g->e;
	xAluI(e, X_AND, 4, R(RAX), ~1);
	xLoad(e, 4, RCX, cpsr());
	xAluI(e, X_AND, 4, R(RCX), PSR_T);
	xShiftI(e, X_SHR, 4, R(RCX), 4);
	// ecx = 2 in Thumb, 0 in ARM: the width is 4 - ecx.
	xLea(e, 4, RAX, M(RAX, 4));
	xAluRR(e, X_SUB, 4, R(RAX), RCX);
	xStore(e, 4, reg(15), RAX);
}

// Bit 0 of eax into the T flag (interworking).
static void interworkFromEax(struct Gen* g) {
	struct Emitter* e = &g->e;
	xMovRR(e, 4, RDX, RAX);
	xAluI(e, X_AND, 4, R(RDX), 1);
	xShiftI(e, X_SHL, 4, R(RDX), 5);
	xLoad(e, 4, RCX, cpsr());
	xAluI(e, X_AND, 4, R(RCX), ~PSR_T);
	xAluRR(e, X_OR, 4, R(RCX), RDX);
	xStore(e, 4, cpsr(), RCX);
}

static bool isTest(int op) {
	return op >= ALU_TST && op <= ALU_CMN;
}

static bool aluCompiles(const struct Inst* in) {
	return (in->rd != 15 || (!in->setFlags && !isTest(in->op))) && (in->op2.isImm || !in->op2.byReg);
}

// Writes N, Z and C from the host's flags (after LAHF's table) and V from cl into the CPSR.
static void packArithmetic(struct Gen* g) {
	struct Emitter* e = &g->e;
	xSetcc(e, CC_O, R(RCX));
	xLahf(e);
	movzxEaxAh(e);
	xLoad(e, 4, RAX, MI(TABLE_REG, RAX, 4, 0));
	xMovzx(e, RCX, 1, R(RCX));
	xShiftI(e, X_SHL, 4, R(RCX), 28);
	xAluRR(e, X_OR, 4, R(RAX), RCX);
	xLoad(e, 4, RCX, cpsr());
	xAluI(e, X_AND, 4, R(RCX), 0x0FFFFFFF);
	xAluRR(e, X_OR, 4, R(RCX), RAX);
	xStore(e, 4, cpsr(), RCX);
}

// N and Z from edx, C as the shifter left it.
static void packLogical(struct Gen* g, int carry) {
	struct Emitter* e = &g->e;
	xTest(e, 4, R(RDX), RDX);
	xLahf(e);
	movzxEaxAh(e);
	xLoad(e, 4, RAX, MI(TABLE_REG, RAX, 4, 0));
	uint32_t keep = 0x3FFFFFFF;
	if (carry != CARRY_SAME) {
		keep = 0x1FFFFFFF;
		if (carry == CARRY_ONE) {
			xAluI(e, X_OR, 4, R(RAX), 0x20000000);
		} else if (carry == CARRY_HOST) {
			xMovzx(e, RCX, 1, R(CARRY_REG));
			xShiftI(e, X_SHL, 4, R(RCX), 29);
			xAluRR(e, X_OR, 4, R(RAX), RCX);
		}
	}
	xLoad(e, 4, RCX, cpsr());
	xAluI(e, X_AND, 4, R(RCX), (int32_t) keep);
	xAluRR(e, X_OR, 4, R(RCX), RAX);
	xStore(e, 4, cpsr(), RCX);
}

static void alu(struct Gen* g, const struct Inst* in) {
	struct Emitter* e = &g->e;
	int const op = in->op;
	bool const arithmetic = !(op == ALU_AND || op == ALU_EOR || op == ALU_TST || op == ALU_TEQ || op == ALU_ORR || op == ALU_MOV || op == ALU_BIC || op == ALU_MVN);
	int carry;
	bool const pack = in->setFlags && g->flagsLive;
	shifter(g, in, pack && !arithmetic, &carry);
	if (op != ALU_MOV && op != ALU_MVN) {
		loadReg(g, RAX, in->rn, in);
	}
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
		xCmc(e);
		break;
	case ALU_RSB:
		xAluRR(e, X_SUB, 4, R(RCX), RAX);
		xCmc(e);
		xMovRR(e, 4, RAX, RCX);
		break;
	case ALU_ADC:
		xBtI(e, 4, cpsr(), 29);
		xAluRR(e, X_ADC, 4, R(RAX), RCX);
		break;
	case ALU_SBC:
		xBtI(e, 4, cpsr(), 29);
		xCmc(e);
		xAluRR(e, X_SBB, 4, R(RAX), RCX);
		xCmc(e);
		break;
	default:
		xBtI(e, 4, cpsr(), 29);
		xCmc(e);
		xAluRR(e, X_SBB, 4, R(RCX), RAX);
		xCmc(e);
		xMovRR(e, 4, RAX, RCX);
		break;
	}
	// mov leaves the flags alone.
	xMovRR(e, 4, RDX, RAX);
	if (pack) {
		if (arithmetic) {
			packArithmetic(g);
		} else {
			packLogical(g, carry);
		}
	}
	if (in->rd == 15) {
		// A jump, as ARM(stepReload) makes it (without interworking).
		xMovRR(e, 4, RAX, RDX);
		reloadFromEax(g);
		flushTime(g);
		indirect(g);
		return;
	}
	if (!isTest(op)) {
		xStore(e, 4, reg(in->rd), RDX);
	}
}

// Sets r15 for a jump: the target with bit 0 clear, plus a width, as ARM(stepReload) leaves it.
static void jumpTo(struct Gen* g, uint32_t target, bool thumb) {
	xStoreI(&g->e, 4, reg(15), (target & ~1u) + (thumb ? 2 : 4));
}

// Hands one instruction to the interpreter.
static void interpret(struct Gen* g, const struct Inst* in) {
	struct Emitter* e = &g->e;
	uint32_t const pc = in->address + (in->thumb ? 4 : 8);
	flushTime(g);
	xStoreI(e, 4, reg(15), pc);
	uint8_t* skip = condition(g, in->cond);
	xMovRR(e, 8, RDI, NDS_REG);
	xMovI64(e, RSI, (uint64_t) (uintptr_t) in);
	xMovI64(e, RAX, (uint64_t) (uintptr_t) g->ops->execute);
	xCallR(e, RAX);
	xAluI(e, X_CMP, 4, reg(15), (int32_t) pc);
	// A jump that may have restored the CPSR goes back to the dispatcher, which looks at IRQs.
	bool const restores = (in->kind == I_ALU && in->rd == 15 && in->setFlags && !in->thumb) || (in->kind == I_BLOCK && in->userBank);
	if (restores) {
		g->exits[g->exitCount++] = xJcc(e, CC_NE, NULL);
	} else {
		g->indirects[g->indirectCount++] = xJcc(e, CC_NE, NULL);
	}
	struct Opnd const flag = M(NDS_REG, (int32_t) offsetof(struct NDS, jitExit));
	xAluI(e, X_CMP, 1, flag, 0);
	uint8_t* stay = xJcc(e, CC_E, NULL);
	xStoreI(e, 1, flag, 0);
	exitJump(g);
	patchHere(e, stay);
	if (skip) {
		patchHere(e, skip);
	}
}

static bool memCompiles(const struct Inst* in) {
	return in->size != 8 && !(in->load && in->rd == 15) && !(in->writeback && in->rn == 15);
}

// ecx = a load or store's offset, as ARM(offsetOf) makes it.
static void memOffset(struct Gen* g, const struct Inst* in) {
	struct Emitter* e = &g->e;
	const struct Operand* op = &in->op2;
	if (op->isImm) {
		xMovI(e, RCX, op->imm);
		return;
	}
	loadReg(g, RCX, op->rm, in);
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
			xAluRR(e, X_XOR, 4, R(RCX), RCX);
		}
		break;
	case SHIFT_ASR:
		xShiftI(e, X_SAR, 4, R(RCX), a ? a : 31);
		break;
	default:
		if (a) {
			xShiftI(e, X_ROR, 4, R(RCX), a);
		} else {
			xBtI(e, 4, cpsr(), 29);
			xShiftI(e, X_RCR, 4, R(RCX), 1);
		}
		break;
	}
}

// rax = the host page for the guest address in esi, or a jump to slow when there is none (or the
// access isn't aligned); returns that jump.
static uint8_t* pageLookup(struct Gen* g, bool write, int size, uint8_t** misaligned) {
	struct Emitter* e = &g->e;
	xMovRR(e, 4, RCX, RSI);
	xShiftI(e, X_SHR, 4, R(RCX), 12);
	xLoad(e, 8, RAX, MI(PAGES_REG, RCX, 8, write ? PAGE_ENTRIES * 8 : 0));
	xTest(e, 8, R(RAX), RAX);
	uint8_t* slow = xJcc(e, CC_E, NULL);
	*misaligned = NULL;
	if (size > 1) {
		xTestI(e, 4, R(RSI), (uint32_t) size - 1);
		*misaligned = xJcc(e, CC_NE, NULL);
	}
	return slow;
}

// Calls the CPU's load (store) for the slow path, with the time as the interpreter would have it;
// afterwards the time is as if the access had cost what the fast path assumes.
static void slowCall(struct Gen* g, const void* function) {
	struct Emitter* e = &g->e;
	if (g->pending) {
		xAluI(e, X_ADD, 8, M(CPU_REG, (int32_t) offsetof(struct ArmCpu, time)), g->pending);
	}
	xMovRR(e, 8, RDI, NDS_REG);
	xMovI64(e, RAX, (uint64_t) (uintptr_t) function);
	xCallR(e, RAX);
	xAluI(e, X_SUB, 8, M(CPU_REG, (int32_t) offsetof(struct ArmCpu, time)), g->pending + g->fastCost);
}

// After a store: leaves when it went to I/O.
static void storeExit(struct Gen* g, uint32_t pc) {
	struct Emitter* e = &g->e;
	struct Opnd const flag = M(NDS_REG, (int32_t) offsetof(struct NDS, jitExit));
	xAluI(e, X_CMP, 1, flag, 0);
	uint8_t* stay = xJcc(e, CC_E, NULL);
	xStoreI(e, 1, flag, 0);
	if (g->pending) {
		xAluI(e, X_ADD, 8, M(CPU_REG, (int32_t) offsetof(struct ArmCpu, time)), g->pending);
	}
	xStoreI(e, 4, reg(15), pc);
	exitJump(g);
	patchHere(e, stay);
}

static void mem(struct Gen* g, const struct Inst* in) {
	struct Emitter* e = &g->e;
	uint32_t const pc = in->address + (in->thumb ? 4 : 8);
	bool const conditional = in->cond != COND_AL;
	if (conditional) {
		flushTime(g);
	}
	uint8_t* skip = condition(g, in->cond);
	if (in->rn == 15) {
		xMovI(e, RAX, in->thumb ? pc & ~3u : pc);
	} else {
		xLoad(e, 4, RAX, reg(in->rn));
	}
	memOffset(g, in);
	// r13d = the base moved by the offset; esi = the address.
	if (in->up) {
		xLea(e, 4, SAVED_REG, MI(RAX, RCX, 1, 0));
	} else {
		xMovRR(e, 4, SAVED_REG, RAX);
		xAluRR(e, X_SUB, 4, R(SAVED_REG), RCX);
	}
	xMovRR(e, 4, RSI, in->pre ? SAVED_REG : RAX);
	int const size = in->size;
	if (!in->load) {
		if (in->rd == 15) {
			xMovI(e, RDX, pc + 4);
		} else {
			xLoad(e, 4, RDX, reg(in->rd));
		}
	}
	uint8_t* misaligned;
	uint8_t* slow = pageLookup(g, !in->load, size, &misaligned);
	struct Opnd const at = MI(RAX, RSI, 1, 0);
	if (in->load) {
		if (size == 4) {
			xLoad(e, 4, RDX, at);
		} else if (in->signExtend) {
			xMovsx(e, RDX, size, at);
		} else {
			xMovzx(e, RDX, size, at);
		}
	} else {
		xStore(e, size, at, RDX);
	}
	uint8_t* done = xJmp(e, NULL);
	patchHere(e, slow);
	if (misaligned) {
		patchHere(e, misaligned);
	}
	if (in->load) {
		xMovI(e, RDX, (uint32_t) size);
		xMovI(e, RCX, in->signExtend);
		slowCall(g, (const void*) g->ops->load);
		xMovRR(e, 4, RDX, RAX);
	} else {
		xMovI(e, RCX, (uint32_t) size);
		slowCall(g, (const void*) g->ops->store);
	}
	patchHere(e, done);
	g->pending += g->fastCost;
	if (in->writeback) {
		xStore(e, 4, reg(in->rn), SAVED_REG);
	}
	if (in->load) {
		xStore(e, 4, reg(in->rd), RDX);
	} else {
		storeExit(g, pc);
	}
	if (conditional) {
		flushTime(g);
	}
	if (skip) {
		patchHere(e, skip);
	}
}

// LDM and STM without the cases that need the interpreter: an empty list, the user bank, the base
// in the list with writeback, r15 as the base or loaded.
static bool blockCompiles(const struct Inst* in) {
	return in->list && !in->userBank && in->rn != 15 && !(in->writeback && (in->list & (1u << in->rn)));
}

static void multiple(struct Gen* g, const struct Inst* in) {
	struct Emitter* e = &g->e;
	uint32_t const pc = in->address + (in->thumb ? 4 : 8);
	bool const conditional = in->cond != COND_AL;
	if (conditional) {
		flushTime(g);
	}
	uint8_t* skip = condition(g, in->cond);
	int const count = __builtin_popcount(in->list);
	xLoad(e, 4, RAX, reg(in->rn));
	xLea(e, 4, SAVED_REG, M(RAX, in->up ? 4 * count : -4 * count));
	bool const pre = in->up ? in->pre : !in->pre;
	// ebp = the first address.
	xLea(e, 4, ADDR_REG, M(in->up ? RAX : SAVED_REG, pre ? 4 : 0));
	int k = 0;
	for (int i = 0; i < 16; ++i) {
		if (!(in->list & (1u << i))) {
			continue;
		}
		xLea(e, 4, RSI, M(ADDR_REG, 4 * k));
		xAluI(e, X_AND, 4, R(RSI), ~3);
		if (!in->load) {
			if (i == 15) {
				xMovI(e, RDX, pc + (in->thumb ? 2 : 4));
			} else {
				xLoad(e, 4, RDX, reg(i));
			}
		}
		uint8_t* misaligned;
		uint8_t* slow = pageLookup(g, !in->load, 1, &misaligned);
		if (in->load) {
			xLoad(e, 4, RDX, MI(RAX, RSI, 1, 0));
		} else {
			xStore(e, 4, MI(RAX, RSI, 1, 0), RDX);
		}
		uint8_t* done = xJmp(e, NULL);
		patchHere(e, slow);
		if (in->load) {
			xMovI(e, RDX, 4);
			xMovI(e, RCX, 0);
			slowCall(g, (const void*) g->ops->load);
			xMovRR(e, 4, RDX, RAX);
		} else {
			xMovI(e, RCX, 4);
			slowCall(g, (const void*) g->ops->store);
		}
		patchHere(e, done);
		g->pending += g->fastCost;
		if (in->load) {
			xStore(e, 4, reg(i), RDX);
		}
		++k;
	}
	if (in->writeback) {
		xStore(e, 4, reg(in->rn), SAVED_REG);
	}
	if (!in->load) {
		storeExit(g, pc);
	}
	if (conditional) {
		flushTime(g);
	}
	if (in->load && (in->list & 0x8000)) {
		// A loaded PC: ARMv5 switches instruction set on its bit 0 unless CP15 turns that off.
		flushTime(g);
		xLoad(e, 4, RAX, reg(15));
		if (g->core == 0) {
			xTestI(e, 4, M(NDS_REG, (int32_t) (offsetof(struct NDS, cp15) + offsetof(struct Cp15, control))), 1u << 15);
			uint8_t* fixed = xJcc(e, CC_NE, NULL);
			interworkFromEax(g);
			patchHere(e, fixed);
		}
		reloadFromEax(g);
		indirect(g);
	}
	if (skip) {
		patchHere(e, skip);
	}
}

static bool mulCompiles(const struct Gen* g, const struct Inst* in) {
	return in->rd != 15 && !(in->accumulate && in->rn == 15) && !(g->core && in->setFlags);
}

static void mul(struct Gen* g, const struct Inst* in) {
	struct Emitter* e = &g->e;
	uint8_t* skip = condition(g, in->cond);
	// Thumb's MUL multiplies by the destination's old value; ARM's by Rs.
	loadReg(g, RAX, in->thumb ? in->rs : in->rm, in);
	loadReg(g, RCX, in->thumb ? in->rd : in->rs, in);
	xImul(e, 4, RAX, R(RCX));
	if (in->accumulate) {
		xAluRM(e, X_ADD, 4, RAX, reg(in->rn));
	}
	xMovRR(e, 4, RDX, RAX);
	if (in->setFlags && g->flagsLive) {
		packLogical(g, CARRY_SAME);
	}
	xStore(e, 4, reg(in->rd), RDX);
	if (skip) {
		patchHere(e, skip);
	}
}

static void mrs(struct Gen* g, const struct Inst* in) {
	struct Emitter* e = &g->e;
	uint8_t* skip = condition(g, in->cond);
	xLoad(e, 4, RAX, M(CPU_REG, (int32_t) (in->spsr ? offsetof(struct ArmCpu, spsr) : offsetof(struct ArmCpu, cpsr))));
	xStore(e, 4, reg(in->rd), RAX);
	if (skip) {
		patchHere(e, skip);
	}
}

// MSR to the CPSR's flags alone.
static bool msrCompiles(const struct Gen* g, const struct Inst* in) {
	return !in->spsr && !(in->fieldMask & 0x00FFFFFF) && (in->op2.isImm || in->op2.rm != 15) && g->core == 0;
}

static void msrFlags(struct Gen* g, const struct Inst* in) {
	struct Emitter* e = &g->e;
	uint8_t* skip = condition(g, in->cond);
	uint32_t const mask = in->fieldMask & 0xF8000000;
	if (in->op2.isImm) {
		xMovI(e, RAX, in->op2.imm & mask);
	} else {
		xLoad(e, 4, RAX, reg(in->op2.rm));
		xAluI(e, X_AND, 4, R(RAX), (int32_t) mask);
	}
	xLoad(e, 4, RCX, cpsr());
	xAluI(e, X_AND, 4, R(RCX), (int32_t) ~mask);
	xAluRR(e, X_OR, 4, R(RCX), RAX);
	xStore(e, 4, cpsr(), RCX);
	if (skip) {
		patchHere(e, skip);
	}
}

// SWP: the load and the store through the CPU's own, then the result.
static void swap(struct Gen* g, const struct Inst* in) {
	struct Emitter* e = &g->e;
	uint32_t const pc = in->address + (in->thumb ? 4 : 8);
	flushTime(g);
	uint8_t* skip = condition(g, in->cond);
	xLoad(e, 4, ADDR_REG, reg(in->rn));
	xMovRR(e, 8, RDI, NDS_REG);
	xMovRR(e, 4, RSI, ADDR_REG);
	xMovI(e, RDX, in->size);
	xMovI(e, RCX, 0);
	xMovI64(e, RAX, (uint64_t) (uintptr_t) g->ops->load);
	xCallR(e, RAX);
	xMovRR(e, 4, SAVED_REG, RAX);
	xMovRR(e, 8, RDI, NDS_REG);
	xMovRR(e, 4, RSI, ADDR_REG);
	xLoad(e, 4, RDX, reg(in->rm));
	xMovI(e, RCX, in->size);
	xMovI64(e, RAX, (uint64_t) (uintptr_t) g->ops->store);
	xCallR(e, RAX);
	xStore(e, 4, reg(in->rd), SAVED_REG);
	storeExit(g, pc);
	if (skip) {
		patchHere(e, skip);
	}
}

// BX and BLX to a register.
static void bx(struct Gen* g, const struct Inst* in) {
	struct Emitter* e = &g->e;
	flushTime(g);
	uint8_t* skip = condition(g, in->cond);
	loadReg(g, RAX, in->rm, in);
	if (in->link) {
		xStoreI(e, 4, reg(14), in->thumb ? (in->address + 2) | 1 : in->address + 4);
	}
	interworkFromEax(g);
	reloadFromEax(g);
	indirect(g);
	if (skip) {
		patchHere(e, skip);
	}
}

// Goes on to the block at target while there's time, else leaves; r15 is set either way.
static void goOn(struct Gen* g, uint32_t target, bool thumb) {
	struct Emitter* e = &g->e;
	jumpTo(g, target, thumb);
	struct JitBlockCode* b = g->block;
	if (b->linkCount == MAX_LINKS) {
		exitJump(g);
		return;
	}
	xLoad(e, 8, RAX, M(NDS_REG, (int32_t) offsetof(struct NDS, jitUntil)));
	xAluRM(e, X_CMP, 8, RAX, M(CPU_REG, (int32_t) offsetof(struct ArmCpu, time)));
	// until <= time: leave.
	g->exits[g->exitCount++] = xJcc(e, CC_LE, NULL);
	struct JitLink* link = &b->links[b->linkCount++];
	link->key = (target & ~1u) | thumb;
	link->site = xJmp(e, NULL);
	g->exits[g->exitCount++] = link->site;
}

// A reading loop's branch back: when the registers it writes are as the last pass left them, the
// time goes to the end of the slice; otherwise they're kept for the next pass, which runs while
// there's time.
static void idleLoop(struct Gen* g, const struct Inst* in) {
	struct Emitter* e = &g->e;
	struct JitIdle* idle = g->block->idle;
	uint32_t const pcAt = (in->target & ~1u) + (in->thumb ? 2 : 4);
	xMovI64(e, RAX, (uint64_t) (uintptr_t) idle);
	xAluI(e, X_CMP, 1, M(RAX, (int32_t) offsetof(struct JitIdle, valid)), 0);
	uint8_t* keeps[18];
	int keepCount = 0;
	keeps[keepCount++] = xJcc(e, CC_E, NULL);
	for (int r = 0; r < 15; ++r) {
		if (idle->written >> r & 1) {
			xLoad(e, 4, RCX, reg(r));
			xAluRM(e, X_CMP, 4, RCX, M(RAX, (int32_t) (offsetof(struct JitIdle, regs) + 4 * (size_t) r)));
			keeps[keepCount++] = xJcc(e, CC_NE, NULL);
		}
	}
	if (idle->written >> 16 & 1) {
		xLoad(e, 4, RCX, cpsr());
		xAluRM(e, X_CMP, 4, RCX, M(RAX, (int32_t) (offsetof(struct JitIdle, regs) + 64)));
		keeps[keepCount++] = xJcc(e, CC_NE, NULL);
	}
	struct Opnd const time = M(CPU_REG, (int32_t) offsetof(struct ArmCpu, time));
	xLoad(e, 8, RCX, M(NDS_REG, (int32_t) offsetof(struct NDS, jitUntil)));
	xAluRM(e, X_CMP, 8, RCX, time);
	uint8_t* later = xJcc(e, CC_LE, NULL);
	xStore(e, 8, time, RCX);
	patchHere(e, later);
	xStoreI(e, 4, reg(15), pcAt);
	exitJump(g);
	for (int i = 0; i < keepCount; ++i) {
		patchHere(e, keeps[i]);
	}
	for (int r = 0; r < 15; ++r) {
		if (idle->written >> r & 1) {
			xLoad(e, 4, RCX, reg(r));
			xStore(e, 4, M(RAX, (int32_t) (offsetof(struct JitIdle, regs) + 4 * (size_t) r)), RCX);
		}
	}
	xLoad(e, 4, RCX, cpsr());
	xStore(e, 4, M(RAX, (int32_t) (offsetof(struct JitIdle, regs) + 64)), RCX);
	xStoreI(e, 1, M(RAX, (int32_t) offsetof(struct JitIdle, valid)), 1);
	xStoreI(e, 4, reg(15), pcAt);
	xLoad(e, 8, RAX, M(NDS_REG, (int32_t) offsetof(struct NDS, jitUntil)));
	xAluRM(e, X_CMP, 8, RAX, time);
	g->exits[g->exitCount++] = xJcc(e, CC_LE, NULL);
	xJmp(e, g->loop);
}

static void branch(struct Gen* g, const struct Inst* in, const struct Inst* bl1) {
	struct Emitter* e = &g->e;
	uint32_t const pc = in->address + (in->thumb ? 4 : 8);
	flushTime(g);
	uint8_t* skip = condition(g, in->cond);
	switch (in->kind) {
	case I_B:
		if (in->link) {
			xStoreI(e, 4, reg(14), in->address + 4);
		}
		if (g->block->idle && !in->link && (in->target & ~1u) == g->block->address) {
			idleLoop(g, in);
			break;
		}
		goOn(g, in->target, in->thumb);
		break;
	default:
		// Thumb's BL, second half: the target is known when the first half came just before.
		if (bl1) {
			xStoreI(e, 4, reg(14), (in->address + 2) | 1);
			goOn(g, bl1->target + in->target, true);
			break;
		}
		xLoad(e, 4, RAX, reg(14));
		xAluI(e, X_ADD, 4, R(RAX), (int32_t) in->target);
		xAluI(e, X_AND, 4, R(RAX), ~1);
		xAluI(e, X_ADD, 4, R(RAX), 2);
		xStore(e, 4, reg(15), RAX);
		xStoreI(e, 4, reg(14), (in->address + 2) | 1);
		exitJump(g);
		break;
	}
	if (skip) {
		patchHere(e, skip);
		goOn(g, pc - (in->thumb ? 2 : 4), in->thumb);
	}
}

enum { FLAG_V = 1, FLAG_C = 2, FLAG_Z = 4, FLAG_N = 8, FLAGS = 15 };

// The flags an instruction compiled here writes (0 for the ones handed to the interpreter).
static int flagsWritten(const struct Gen* g, const struct Inst* in) {
	switch (in->kind) {
	case I_ALU: {
		if (!in->setFlags || !aluCompiles(in) || in->rd == 15) {
			return 0;
		}
		int const op = in->op;
		bool const logical = op == ALU_AND || op == ALU_EOR || op == ALU_TST || op == ALU_TEQ || op == ALU_ORR || op == ALU_MOV || op == ALU_BIC || op == ALU_MVN;
		if (!logical) {
			return FLAGS;
		}
		bool const carry = in->op2.isImm ? in->op2.immRotated : !(in->op2.type == SHIFT_LSL && in->op2.amount == 0);
		return FLAG_N | FLAG_Z | (carry ? FLAG_C : 0);
	}
	case I_MUL:
		return in->setFlags && mulCompiles(g, in) ? FLAG_N | FLAG_Z : 0;
	case I_MSR:
		return msrCompiles(g, in) && (in->fieldMask & 0xF0000000u) ? FLAGS : 0;
	default:
		return 0;
	}
}

// The flags an instruction reads, counting as reads anything that may leave the block or hand the
// CPU to the interpreter (the CPSR must then be whole).
static int flagsRead(const struct Gen* g, const struct Inst* in) {
	if (in->cond != COND_AL) {
		return FLAGS;
	}
	switch (in->kind) {
	case I_ALU:
		if (!aluCompiles(in) || in->rd == 15) {
			return FLAGS;
		}
		if (in->op == ALU_ADC || in->op == ALU_SBC || in->op == ALU_RSC) {
			return FLAG_C;
		}
		return !in->op2.isImm && in->op2.type == SHIFT_ROR && in->op2.amount == 0 ? FLAG_C : 0;
	case I_MEM:
		if (!memCompiles(in) || !in->load) {
			return FLAGS;
		}
		return !in->op2.isImm && in->op2.type == SHIFT_ROR && in->op2.amount == 0 ? FLAG_C : 0;
	case I_BLOCK:
		return blockCompiles(in) && in->load && !(in->list & 0x8000) ? 0 : FLAGS;
	case I_MUL:
		return mulCompiles(g, in) ? 0 : FLAGS;
	case I_BL1:
		return 0;
	case I_MSR:
		return msrCompiles(g, in) ? 0 : FLAGS;
	default:
		return FLAGS;
	}
}

bool x64Compile(struct X64* x, struct NDS* nds, int core, const struct JitCpu* ops, struct JitBlockCode* block, uintptr_t* pages, struct JitEntry* entries) {
	(void) nds;
	if (x->used + BLOCK_ROOM > x->code + CODE_SIZE) {
		return false;
	}
	const struct JitInst* insts = block->insts;
	int const count = block->count;
	struct Gen gen = { .core = core, .ops = ops, .block = block, .fastCost = core ? FAST_COST7 : FAST_COST9, .entries = entries };
	struct Gen* g = &gen;
	struct Emitter* e = &g->e;
	e->start = x->used;
	e->p = x->used;
	e->end = x->code + CODE_SIZE;
	block->entry = (JitCode) (void*) e->p;
	block->linkCount = 0;
	xPush(e, RBX);
	xPush(e, R12);
	xPush(e, R13);
	xPush(e, R14);
	xPush(e, R15);
	xPush(e, RBP);
	xAluI(e, X_SUB, 8, R(RSP), 8);
	xMovRR(e, 8, NDS_REG, RDI);
	xMovI64(e, PAGES_REG, (uint64_t) (uintptr_t) pages);
	xLea(e, 8, CPU_REG, M(RDI, (int32_t) (core ? offsetof(struct NDS, arm7) : offsetof(struct NDS, arm9))));
	xMovI64(e, TABLE_REG, (uint64_t) (uintptr_t) x->flagsTable);
	// Coming from another block: leave if this one no longer holds. A reading loop starts its
	// passes again.
	block->linked = e->p;
	if (block->idle) {
		xMovI64(e, RAX, (uint64_t) (uintptr_t) block->idle);
		xStoreI(e, 1, M(RAX, (int32_t) offsetof(struct JitIdle, valid)), 0);
	}
	g->loop = e->p;
	xMovI64(e, RAX, (uint64_t) (uintptr_t) block->valid);
	xAluI(e, X_CMP, 1, M(RAX, 0), 0);
	uint8_t* invalid = xJcc(e, CC_E, NULL);
	// Which instructions' flags are read before being written again, from the end back.
	bool live[MAX_INSTS_COMPILED];
	int liveFlags = FLAGS;
	for (int i = count - 1; i >= 0; --i) {
		const struct Inst* in = &insts[i].in;
		int const written = flagsWritten(g, in);
		live[i] = (written & liveFlags) != 0;
		if (in->cond == COND_AL) {
			liveFlags &= ~written;
		}
		liveFlags |= flagsRead(g, in);
	}
	bool ended = false;
	const struct Inst* bl1 = NULL;
	for (int i = 0; i < count && !ended; ++i) {
		const struct Inst* in = &insts[i].in;
		g->pending += insts[i].cost;
		g->flagsLive = live[i];
		const struct Inst* before = bl1;
		bl1 = NULL;
		switch (in->kind) {
		case I_ALU:
			if (aluCompiles(in)) {
				if (in->rd == 15) {
					flushTime(g);
				}
				uint8_t* skip = condition(g, in->cond);
				alu(g, in);
				if (skip) {
					patchHere(e, skip);
				}
			} else {
				interpret(g, in);
			}
			break;
		case I_MEM:
			if (memCompiles(in)) {
				mem(g, in);
			} else {
				interpret(g, in);
			}
			break;
		case I_B:
		case I_BL2:
			branch(g, in, before && before->cond == COND_AL ? before : NULL);
			ended = true;
			break;
		case I_BLOCK:
			if (blockCompiles(in)) {
				multiple(g, in);
			} else {
				interpret(g, in);
			}
			break;
		case I_BX:
			bx(g, in);
			break;
		case I_MUL:
			if (mulCompiles(g, in)) {
				mul(g, in);
			} else {
				interpret(g, in);
			}
			break;
		case I_MRS:
			if (in->rd != 15) {
				mrs(g, in);
			} else {
				interpret(g, in);
			}
			break;
		case I_MSR:
			if (msrCompiles(g, in)) {
				msrFlags(g, in);
			} else {
				interpret(g, in);
			}
			break;
		case I_SWP:
			if (in->rd != 15) {
				swap(g, in);
			} else {
				interpret(g, in);
			}
			break;
		case I_BL1: {
			uint8_t* skip = condition(g, in->cond);
			xStoreI(e, 4, reg(14), in->target);
			if (skip) {
				patchHere(e, skip);
			}
			bl1 = in;
			break;
		}
		default:
			interpret(g, in);
			break;
		}
	}
	if (!ended) {
		flushTime(g);
		const struct Inst* last = &insts[count - 1].in;
		uint32_t const next = last->address + (last->thumb ? 2 : 4);
		// Blocks cut short by their length or the page go on; the others end in an instruction
		// that may have halted the CPU or let an IRQ in, so they go back to the dispatcher.
		if (!ops->endsBlock(last)) {
			goOn(g, next, last->thumb);
		} else {
			xStoreI(e, 4, reg(15), next + (last->thumb ? 2 : 4));
		}
	}
	uint8_t* done = xJmp(e, NULL);
	if (g->indirectCount) {
		// The block at the new r15, while there's time.
		for (int i = 0; i < g->indirectCount; ++i) {
			patchHere(e, g->indirects[i]);
		}
		xLoad(e, 8, RAX, M(NDS_REG, (int32_t) offsetof(struct NDS, jitUntil)));
		xAluRM(e, X_CMP, 8, RAX, M(CPU_REG, (int32_t) offsetof(struct ArmCpu, time)));
		g->exits[g->exitCount++] = xJcc(e, CC_LE, NULL);
		xLoad(e, 4, RAX, cpsr());
		xLoad(e, 4, RCX, reg(15));
		xTestI(e, 4, R(RAX), PSR_T);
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
		xMovI64(e, RAX, (uint64_t) (uintptr_t) g->entries);
		xAluRM(e, X_CMP, 4, RCX, MI(RAX, RDX, 1, 0));
		g->exits[g->exitCount++] = xJcc(e, CC_NE, NULL);
		xLoad(e, 8, RAX, MI(RAX, RDX, 1, 8));
		xTest(e, 8, R(RAX), RAX);
		g->exits[g->exitCount++] = xJcc(e, CC_E, NULL);
		xJmpR(e, RAX);
	}
	patchHere(e, invalid);
	xStoreI(e, 4, reg(15), block->address + (insts[0].in.thumb ? 2 : 4));
	uint8_t* epilogue = e->p;
	patchRel32(done, epilogue);
	for (int i = 0; i < g->exitCount; ++i) {
		patchRel32(g->exits[i], epilogue);
	}
	xAluI(e, X_ADD, 8, R(RSP), 8);
	xPop(e, RBP);
	xPop(e, R15);
	xPop(e, R14);
	xPop(e, R13);
	xPop(e, R12);
	xPop(e, RBX);
	xRet(e);
	if (e->p > e->end) {
		return false;
	}
	x->used = (uint8_t*) (((uintptr_t) e->p + 15) & ~(uintptr_t) 15);
	return true;
}

void x64Link(uint8_t* site, uint8_t* target) {
	patchRel32(site, target);
}

#else

struct X64* x64Create(void) {
	return NULL;
}

void x64Destroy(struct X64* x) {
	(void) x;
}

void x64Flush(struct X64* x) {
	(void) x;
}

bool x64Compile(struct X64* x, struct NDS* nds, int core, const struct JitCpu* ops, struct JitBlockCode* block, uintptr_t* pages, struct JitEntry* entries) {
	(void) entries;
	(void) pages;
	(void) x;
	(void) nds;
	(void) core;
	(void) ops;
	(void) block;
	return false;
}

void x64Link(uint8_t* site, uint8_t* target) {
	(void) site;
	(void) target;
}

#endif
