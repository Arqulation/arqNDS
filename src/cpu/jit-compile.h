/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 * Licensed under the GNU General Public License, version 2 or (at your option) any later version: see LICENSE. */
#ifndef ARQ_NDS_JIT_COMPILE_H
#define ARQ_NDS_JIT_COMPILE_H

#include "jit-internal.h"

// The parts of compiling a block that don't depend on the host CPU: which instructions are compiled
// and which go to the interpreter, which flags are live, and the kinds of memory access. Each backend
// includes this.

// The flags, one bit each.
enum {
	F_V = 1,
	F_C = 2,
	F_Z = 4,
	F_N = 8,
	F_ALL = 15,
};

// Where a shifter's carry comes from: kept, known when compiling, or worked out when it runs.
enum {
	CARRY_SAME,
	CARRY_0,
	CARRY_1,
	CARRY_REG,
};

// The memory routines: loads return the value, stores take one.
enum MemKind {
	MEM_LOAD32,
	MEM_LOAD16,
	MEM_LOAD8,
	MEM_LOADS8,
	MEM_LOADS16,
	MEM_STORE32,
	MEM_STORE16,
	MEM_STORE8,
	MEM_KINDS,
};

static inline int accessSize(int kind) {
	switch (kind) {
	case MEM_LOAD32:
	case MEM_STORE32:
		return 4;
	case MEM_LOAD16:
	case MEM_LOADS16:
	case MEM_STORE16:
		return 2;
	default:
		return 1;
	}
}

static inline bool isStore(int kind) {
	return kind >= MEM_STORE32;
}

static inline bool isSigned(int kind) {
	return kind == MEM_LOADS8 || kind == MEM_LOADS16;
}

static inline int memKind(const struct Inst* in) {
	if (!in->load) {
		return in->size == 4 ? MEM_STORE32 : in->size == 2 ? MEM_STORE16 : MEM_STORE8;
	}
	if (in->size == 4) {
		return MEM_LOAD32;
	}
	if (in->size == 2) {
		return in->signExtend ? MEM_LOADS16 : MEM_LOAD16;
	}
	return in->signExtend ? MEM_LOADS8 : MEM_LOAD8;
}

// The value r15 reads as in an instruction.
static inline uint32_t pcRead(const struct Inst* in) {
	return in->address + (in->thumb ? 4 : 8);
}

// The four that only set flags.
static inline bool isTest(int op) {
	return op >= ALU_TST && op <= ALU_CMN;
}

// The operations whose carry comes from the shifter, not from an addition.
static inline bool isLogical(int op) {
	switch (op) {
	case ALU_AND:
	case ALU_EOR:
	case ALU_TST:
	case ALU_TEQ:
	case ALU_ORR:
	case ALU_MOV:
	case ALU_BIC:
	case ALU_MVN:
		return true;
	default:
		return false;
	}
}

// Whether the second operand is a register shifted by another register.
static inline bool shiftsByReg(const struct Inst* in) {
	return !in->op2.isImm && in->op2.byReg;
}

// Data processing, but for writes to r15 that set flags (the SPSR's restore) and r15 in a shift by
// a register, which reads it 12 ahead.
static inline bool aluCompiles(const struct Inst* in) {
	if (in->rd == 15 && (in->setFlags || isTest(in->op))) {
		return false;
	}
	return !shiftsByReg(in) || (in->rn != 15 && in->op2.rm != 15 && in->op2.rs != 15);
}

// Loads and stores, but for loads of less than a word into r15 and writeback to r15; LDRD and STRD
// but for a pair reaching r15. A word loaded into r15 jumps through the dispatcher, as LDM's.
static inline bool memCompiles(const struct Inst* in) {
	if (in->size == 8 && in->rd >= 14) {
		return false;
	}
	return !(in->load && in->rd == 15 && in->size != 4) && !(in->writeback && in->rn == 15);
}

// LDM and STM, but for an empty list, the user bank, r15 as the base, and writeback with the base
// in the list.
static inline bool blockCompiles(const struct Inst* in) {
	return in->list && !in->userBank && in->rn != 15 && !(in->writeback && (in->list & (1u << in->rn)));
}

// MUL and MLA; the ARM7's leave C as ARMv4 does, which the interpreter has.
static inline bool mulCompiles(int core, const struct Inst* in) {
	return in->rd != 15 && !(in->accumulate && in->rn == 15) && !(core && in->setFlags);
}

// UMULL, SMULL, UMLAL and SMLAL, but for r15 and the ARM7's flags.
static inline bool mullCompiles(int core, const struct Inst* in) {
	return in->rd != 15 && in->rdHi != 15 && !(core && in->setFlags);
}

// The ARM9's halfword multiplies (SMULxy, SMLAxy, SMULWy, SMLAWy, SMLALxy), but for r15 in any of
// their registers. They leave NZCV alone; the accumulating ones but SMLALxy set Q on overflow.
static inline bool smulCompiles(int core, const struct Inst* in) {
	return core == 0 && in->rd != 15 && in->rn != 15 && in->rm != 15 && in->rs != 15;
}

// MSR to the CPSR's flags alone, on the ARM9.
static inline bool msrCompiles(int core, const struct Inst* in) {
	return !in->spsr && !(in->fieldMask & 0x00FFFFFF) && (in->op2.isImm || in->op2.rm != 15) && core == 0;
}

// An MSR to the CPSR's control byte (with or without its flags): compiled for when only the I and F
// bits change, which the code checks as it runs, handing the rest (a change of mode or instruction
// set, and User mode) to the interpreter. Its flags count as read and none as written.
static inline bool msrControlCompiles(const struct Inst* in) {
	return !in->spsr && (in->fieldMask & 0xFF) && (in->op2.isImm || in->op2.rm != 15);
}

// An MRC from the ARM9's p15 that the code answers itself, as cp15Read (arm9.c) would: with a
// constant, or a load of a word of struct NDS (at *value). The rest go to the interpreter.
enum { CP15_NONE, CP15_CONSTANT, CP15_FIELD };
static inline int cp15ReadCompiles(int core, const struct Inst* in, uint32_t* value) {
	uint32_t const op = in->opcode;
	if (core != 0 || in->kind != I_COPROC || !in->load || in->rd == 15 || ((op >> 8) & 15) != 15) {
		return CP15_NONE;
	}
	unsigned const crn = (op >> 16) & 15, crm = op & 15, op2 = (op >> 5) & 7;
	size_t const at = offsetof(struct NDS, cp15);
	size_t field;
	switch (crn << 8 | crm << 4 | op2) {
	case 0x000:
	case 0x003:
	case 0x004:
	case 0x005:
	case 0x006:
	case 0x007:
		*value = 0x41059461;
		return CP15_CONSTANT;
	case 0x001:
		*value = 0x0F0D2112;
		return CP15_CONSTANT;
	case 0x002:
		*value = 0x00140180;
		return CP15_CONSTANT;
	case 0x100:
		field = offsetof(struct Cp15, control);
		break;
	case 0x200:
		field = offsetof(struct Cp15, dataCachable);
		break;
	case 0x201:
		field = offsetof(struct Cp15, codeCachable);
		break;
	case 0x300:
		field = offsetof(struct Cp15, writeBufferable);
		break;
	case 0x500:
	case 0x501:
		return CP15_NONE;
	case 0x502:
		field = offsetof(struct Cp15, dataPermissions);
		break;
	case 0x503:
		field = offsetof(struct Cp15, codePermissions);
		break;
	case 0x910:
		field = offsetof(struct Cp15, dtcmSetting);
		break;
	case 0x911:
		field = offsetof(struct Cp15, itcmSetting);
		break;
	case 0xD00:
		*value = 0;
		return CP15_CONSTANT;
	case 0xD01:
	case 0xD11:
		field = offsetof(struct Cp15, traceProcessId);
		break;
	default:
		if (crn == 6 && op2 <= 1) {
			field = offsetof(struct Cp15, region) + 4 * (crm & 7);
			break;
		}
		*value = 0;
		return CP15_CONSTANT;
	}
	*value = (uint32_t) (at + field);
	return CP15_FIELD;
}

// An MCR to the ARM9's p15 c7 but for the two halts: cache operations, which change only the cache
// contents that Exact mode's timing keeps (Fast keeps none), so the code does nothing for them.
static inline bool cp15CacheOp(int core, const struct Inst* in) {
	uint32_t const op = in->opcode;
	if (core != 0 || in->kind != I_COPROC || in->load || ((op >> 8) & 15) != 15 || ((op >> 16) & 15) != 7) {
		return false;
	}
	unsigned const crm = op & 15, op2 = (op >> 5) & 7;
	return !((crm == 0 && op2 == 4) || (crm == 8 && op2 == 2));
}

// MSR to the SPSR, which the code merges itself (ARM(cpuMsr)).
static inline bool msrSpsrCompiles(const struct Inst* in) {
	return in->kind == I_MSR && in->spsr && (in->op2.isImm || in->op2.rm != 15);
}

// The SPSR's bits an MSR's fields write (ARM(cpuMsr)).
static inline uint32_t msrSpsrMask(int core, const struct Inst* in) {
	return (in->fieldMask & 0xFF0000FFu) & ((core ? 0xF0000000u : 0xF8000000u) | 0xCFu | 0x20u);
}

// A return from an exception: SUBS pc, Rn, #imm and MOVS pc, Rm, which copy the SPSR to the CPSR
// (outside User and System mode, which the code checks as it runs) and jump.
static inline bool returnCompiles(const struct Inst* in) {
	if (in->kind != I_ALU || in->thumb || in->rd != 15 || !in->setFlags) {
		return false;
	}
	const struct Operand* op = &in->op2;
	if (in->op == ALU_SUB) {
		return op->isImm && in->rn != 15;
	}
	return in->op == ALU_MOV && !op->isImm && !op->byReg && op->type == SHIFT_LSL && !op->amount && op->rm != 15;
}

// LDM^ without r15, and STM^: the user bank's registers. In the mode the block was compiled in, the
// code swaps r13 and r14 with the user bank's through the banks' slots (the current mode's slots are
// free while it runs); in another mode it hands them to the interpreter. The base is below r13 and
// isn't written back.
static inline bool userBlockCompiles(const struct Inst* in) {
	return in->kind == I_BLOCK && in->userBank && in->list && !(in->load && (in->list & 0x8000)) && in->rn < 13 && !in->writeback;
}

// The register bank of a mode, as ARM(selectBank) has it (0 for User and System), or -1 for FIQ (whose
// r8-r12 are banked too) and for modes that don't exist.
static inline int modeBank(unsigned mode) {
	switch (mode) {
	case 0x10:
	case 0x1F:
		return 0;
	case 0x12:
		return 2;
	case 0x13:
		return 3;
	case 0x17:
		return 4;
	case 0x1B:
		return 5;
	default:
		return -1;
	}
}

// The slot of r13 (k 0) or r14 (k 1) in a bank, in struct NDS.
static inline uint32_t bankSlot(int core, int bank, int k) {
	return (uint32_t) (jitCpuOffset(core) + offsetof(struct ArmCpu, bank) + 4 * (size_t) (7 * bank + k));
}

// The carry a shifter leaves, where an instruction's flags take it from the shifter.
static inline int shifterCarry(const struct Inst* in) {
	const struct Operand* op = &in->op2;
	if (op->isImm) {
		return op->immRotated ? ((op->imm >> 31) ? CARRY_1 : CARRY_0) : CARRY_SAME;
	}
	return op->type == SHIFT_LSL && !op->amount && !op->byReg ? CARRY_SAME : CARRY_REG;
}

// The flags an instruction compiled here writes (0 for the ones handed to the interpreter).
static inline int flagsWritten(int core, const struct Inst* in) {
	switch (in->kind) {
	case I_ALU:
		if (!in->setFlags || !aluCompiles(in) || in->rd == 15) {
			return 0;
		}
		if (!isLogical(in->op)) {
			return F_ALL;
		}
		return F_N | F_Z | (shifterCarry(in) != CARRY_SAME ? F_C : 0);
	case I_MUL:
		return in->setFlags && mulCompiles(core, in) ? F_N | F_Z : 0;
	case I_MULL:
		return in->setFlags && mullCompiles(core, in) ? F_N | F_Z : 0;
	case I_MSR:
		return msrCompiles(core, in) && (in->fieldMask & 0xF0000000u) ? F_ALL : 0;
	default:
		return 0;
	}
}

// Whether a shifter or address offset reads the carry: RRX, and a shift by a register of 0.
static inline bool readsCarry(const struct Operand* op) {
	return !op->isImm && (op->byReg || (op->type == SHIFT_ROR && op->amount == 0));
}

// The flags an instruction reads, counting as reads anything that may leave the block or hand the
// CPU to the interpreter (the CPSR must then be whole).
static inline int flagsRead(int core, const struct Inst* in) {
	if (in->cond != COND_AL) {
		return F_ALL;
	}
	switch (in->kind) {
	case I_ALU:
		if (!aluCompiles(in) || in->rd == 15) {
			return F_ALL;
		}
		if (in->op == ALU_ADC || in->op == ALU_SBC || in->op == ALU_RSC) {
			return F_C;
		}
		return readsCarry(&in->op2) ? F_C : 0;
	case I_MEM:
		if (!memCompiles(in) || !in->load || in->rd == 15) {
			return F_ALL;
		}
		return readsCarry(&in->op2) ? F_C : 0;
	case I_BLOCK:
		return blockCompiles(in) && in->load && !(in->list & 0x8000) ? 0 : F_ALL;
	case I_MUL:
		return mulCompiles(core, in) ? 0 : F_ALL;
	case I_MULL:
		return mullCompiles(core, in) ? 0 : F_ALL;
	case I_SMUL:
		return smulCompiles(core, in) ? 0 : F_ALL;
	case I_CLZ:
		return in->rd != 15 && in->rm != 15 ? 0 : F_ALL;
	case I_BL1:
	case I_NOP:
		return 0;
	case I_MSR:
		return msrCompiles(core, in) || msrSpsrCompiles(in) ? 0 : F_ALL;
	case I_COPROC: {
		uint32_t value;
		return cp15ReadCompiles(core, in, &value) != CP15_NONE || cp15CacheOp(core, in) ? 0 : F_ALL;
	}
	default:
		return F_ALL;
	}
}

// For each instruction, whether a flag it writes is read before being written again, from the end
// back: the ones that aren't needn't work their flags out.
static inline void liveFlags(int core, const struct JitInst* insts, int count, bool* live) {
	int flags = F_ALL;
	for (int i = count - 1; i >= 0; --i) {
		const struct Inst* in = &insts[i].in;
		int const written = flagsWritten(core, in);
		live[i] = (written & flags) != 0;
		if (in->cond == COND_AL) {
			flags &= ~written;
		}
		flags |= flagsRead(core, in);
	}
}

// Whether an instruction handed to the interpreter may have restored the CPSR from the SPSR, so
// compiled code goes back to the run loop, which looks at IRQs, rather than to the next block.
static inline bool restoresCpsr(const struct Inst* in) {
	return (in->kind == I_ALU && in->rd == 15 && in->setFlags && !in->thumb) || (in->kind == I_BLOCK && in->userBank);
}

// A block transfer's first address, counted from its base register, and where writeback leaves the
// base.
static inline int32_t transferStart(const struct Inst* in) {
	int const count = __builtin_popcount(in->list);
	return in->up ? (in->pre ? 4 : 0) : (in->pre ? -4 * count : -4 * count + 4);
}

static inline int32_t transferEnd(const struct Inst* in) {
	int const count = __builtin_popcount(in->list);
	return in->up ? 4 * count : -4 * count;
}

#endif
