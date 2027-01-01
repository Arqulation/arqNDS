/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 * Licensed under the GNU General Public License, version 2 or (at your option) any later version: see LICENSE. */

// A CPU's blocks run without compiled code, for a host that gives no memory for it: the instructions
// games are mostly made of as small operations worked out when the block is made (plainOps), run in one
// loop with the flags and the time in locals (plainRun). Loads and stores take the pages compiled code
// takes. Everything else is run by ARM(stepExecute), with the CPU's state as it wants it.
//
// The results are runBlock's (jit.c), which looks at the interrupts after every instruction. They only
// change through an I/O access, or an instruction ARM(stepExecute) runs, so they're looked at after
// those alone, and blocks go on to the next without looking again.
//
// Included by arm9.c and arm7.c after their Fast mode instance of arm-step.inc, with PLAIN_CORE (0 for
// the ARM9, 1 for the ARM7) and PLAIN_COST (FAST_COST9, FAST_COST7) defined.

// An instruction that only runs on a condition has one of these before it, which skips it. A branch has
// its condition in its own.
enum {
	P_END,
	P_SLOW,
	// Run by ARM(stepExecute) too, but with no use for the flags, the time or r15.
	P_CALL,
	P_SKIP,
	P_B = P_SKIP + 15,
	P_BL = P_B + 15,
	P_BLX,
	P_BX,
	P_BLXR,
	// The PC an instruction reads put in r15, and the jump after one that wrote there; the second as a
	// load does it, with the instruction set from bit 0.
	P_PC,
	P_JUMP,
	P_JUMP_LOADED,
	// After an LDM that loads the PC: the block it last went on to (nothing to run).
	P_LINK,
	P_LR,
	P_MRS,
	P_MSR,
	P_CLZ,
	P_MUL,
	P_MULS,
	P_MLA,
	P_UMULL,
	P_SMULL,
	P_UMLAL,
	P_SMLAL,
	P_LDM,
	P_STM,
	P_LITERAL,
	// The second operand's shift, where it's by a register or a rotation: BY_SHIFTED takes it.
	P_SHIFT,
	P_ROR = P_SHIFT + 4,
	// The same for an address's offset that is taken away, or shifted another way than left.
	P_OFFSET,
	P_SWP,
	P_SWPB,
	// Loads and stores: by enum MemKind's order, then by where the address comes from.
	P_MEM,
	P_ALU = P_MEM + 8 * 9,
	// A comparison and the branch or the skip on what it says, in one: the comparison, by PAIR_ below,
	// then the condition, a branch's first.
	P_PAIR = P_ALU + 16 * 6 * 2,
	P_KINDS = P_PAIR + 5 * 14 * 2,
};

// Where a load's or store's address comes from: the base with a constant, a register (shifted left) or
// P_OFFSET's result added, the same with the base written back, or the base alone, moved after.
enum { AT_IMM, AT_REG, AT_OFFSET, AT_BACK = 3, AT_AFTER = 6 };
// The second operand: a constant, a register, one shifted by a constant from 1 to 31, or what P_SHIFT
// or P_ROR worked out.
enum { BY_IMM, BY_REG, BY_LSL, BY_LSR, BY_ASR, BY_SHIFTED };

// Which comparisons pair up: the ones games are full of.
enum { PAIR_CMP_IMM, PAIR_CMP_REG, PAIR_TST_IMM, PAIR_AND_IMM, PAIR_SUB_IMM };

static int ARM(plainPair)(int kind, int next) {
	int const first = kind == P_ALU + (ALU_CMP * 6 + BY_IMM) * 2 + 1 ? PAIR_CMP_IMM :
		kind == P_ALU + (ALU_CMP * 6 + BY_REG) * 2 + 1 ? PAIR_CMP_REG :
		kind == P_ALU + (ALU_TST * 6 + BY_IMM) * 2 + 1 ? PAIR_TST_IMM :
		kind == P_ALU + (ALU_AND * 6 + BY_IMM) * 2 + 1 ? PAIR_AND_IMM :
		kind == P_ALU + (ALU_SUB * 6 + BY_IMM) * 2 + 1 ? PAIR_SUB_IMM : -1;
	if (first < 0) {
		return kind;
	}
	if (next >= P_B && next < P_B + 14) {
		return P_PAIR + first * 28 + next - P_B;
	}
	return next >= P_SKIP && next < P_SKIP + 14 ? P_PAIR + first * 28 + 14 + next - P_SKIP : kind;
}

static int ARM(plainMemKind)(const struct Inst* in) {
	const struct Operand* const by = &in->op2;
	if (in->size == 8 || (in->rd == 15 && (!in->load || in->size != 4)) || (in->rn == 15 && (in->thumb || in->writeback || !in->pre)) ||
	    (!by->isImm && (by->byReg || (by->type == SHIFT_ROR && !by->amount))) || (!in->pre && !in->writeback)) {
		return P_SLOW;
	}
	int const what = !in->load ? (in->size == 4 ? 5 : in->size == 2 ? 6 : 7) : in->size == 4 ? 0 : in->size == 2 ? (in->signExtend ? 4 : 1) : in->signExtend ? 3 : 2;
	int const from = by->isImm ? AT_IMM : by->type == SHIFT_LSL && in->up ? AT_REG : AT_OFFSET;
	return P_MEM + what * 9 + from + (!in->pre ? AT_AFTER : in->writeback ? AT_BACK : 0);
}

static int ARM(plainAluKind)(const struct Inst* in) {
	const struct Operand* const by = &in->op2;
	// (writing the PC with the flags is a return from an exception, and a shift by a register reads the
	// PC later)
	if ((in->rd == 15 && in->setFlags) || (isTest(in->op) && !in->setFlags) || (!by->isImm && by->byReg && (in->rn == 15 || by->rm == 15 || by->rs == 15))) {
		return P_SLOW;
	}
	int form = BY_IMM;
	if (!by->isImm) {
		if (by->byReg || (by->type == SHIFT_ROR && by->amount)) {
			form = BY_SHIFTED;
		} else if (by->amount) {
			form = BY_LSL + by->type;
		} else if (by->type == SHIFT_LSL) {
			form = BY_REG;
		} else {
			return P_SLOW;
		}
	}
	return P_ALU + (in->op * 6 + form) * 2 + in->setFlags;
}

// An instruction as one operation (or none: -1).
static int ARM(plainKind)(const struct Inst* in, struct PlainOp* op) {
	op->rd = in->rd;
	op->rn = in->rn;
	op->rm = in->op2.rm;
	op->shift = in->op2.amount;
	op->imm = in->op2.imm;
	switch (in->kind) {
	case I_ALU:
		// The PC with a constant is a constant.
		if (in->rn == 15 && in->rd != 15 && in->op2.isImm && !in->setFlags && (in->op == ALU_ADD || in->op == ALU_SUB)) {
			op->imm = in->op == ALU_ADD ? pcRead(in) + in->op2.imm : pcRead(in) - in->op2.imm;
			return P_ALU + (ALU_MOV * 6 + BY_IMM) * 2;
		}
		if (in->op2.isImm) {
			op->shift = in->op2.immRotated ? in->op2.imm >> 31 : 2;
		}
		return ARM(plainAluKind)(in);
	case I_MEM:
		if (in->rn == 15 && in->rd != 15 && in->load && in->size == 4 && in->pre && !in->writeback && in->op2.isImm) {
			uint32_t const pc = in->thumb ? pcRead(in) & ~3u : pcRead(in);
			op->imm = in->up ? pc + in->op2.imm : pc - in->op2.imm;
			return P_LITERAL;
		}
		if (in->op2.isImm && !in->up) {
			op->imm = -in->op2.imm;
		}
		return ARM(plainMemKind)(in);
	case I_BLOCK:
		if (!blockCompiles(in) || (!in->load && (in->list & 0x8000))) {
			return P_SLOW;
		}
		op->rd = (uint8_t) __builtin_popcount(in->list);
		op->rm = in->writeback;
		op->shift = (uint8_t) transferStart(in);
		op->imm = in->list | (uint32_t) transferEnd(in) << 16;
		return in->load ? P_LDM : P_STM;
	case I_MUL:
		if (!mulCompiles(PLAIN_CORE, in) || (!in->thumb && (in->rm == 15 || in->rs == 15)) || (in->accumulate && in->setFlags)) {
			return P_SLOW;
		}
		op->rm = in->thumb ? in->rd : in->rm;
		op->shift = in->rs;
		return in->accumulate ? P_MLA : in->setFlags ? P_MULS : P_MUL;
	case I_MULL:
		if (!mullCompiles(PLAIN_CORE, in) || in->setFlags || in->rm == 15 || in->rs == 15) {
			return P_SLOW;
		}
		op->rn = in->rdHi;
		op->rm = in->rm;
		op->shift = in->rs;
		return in->accumulate ? (in->signedMul ? P_SMLAL : P_UMLAL) : in->signedMul ? P_SMULL : P_UMULL;
	case I_B:
		op->imm = in->target;
		op->link = 0;
		return in->link ? P_BL : P_B + in->cond;
	case I_BL1:
		op->imm = in->target;
		return P_LR;
	case I_BX:
		op->rm = in->rm;
		op->imm = 0;
		return in->rm == 15 ? P_SLOW : in->link ? P_BLXR : P_BX;
	case I_SWP:
		op->rm = in->rm;
		return in->rd == 15 || in->rn == 15 || in->rm == 15 ? P_SLOW : in->size == 4 ? P_SWP : P_SWPB;
	case I_MRS:
		return in->rd == 15 ? P_SLOW : in->spsr ? P_CALL : P_MRS;
	case I_MSR:
		if (msrSpsrCompiles(in)) {
			return P_CALL;
		}
		// The control byte, with or without the flags; P_MSR leaves a change of mode to stepExecute.
		if (!msrControlCompiles(in)) {
			return P_SLOW;
		}
		op->shift = in->op2.isImm;
		op->rd = (in->fieldMask & 0xF0000000u) != 0;
		return P_MSR;
#if ARM_V5TE
	case I_BLX:
		op->imm = in->target;
		op->link = 0;
		return P_BLX;
	case I_CLZ:
		op->rm = in->rm;
		return in->rd == 15 || in->rm == 15 ? P_SLOW : P_CLZ;
	case I_SMUL:
		return smulCompiles(PLAIN_CORE, in) ? P_CALL : P_SLOW;
	case I_QALU:
		return in->rd == 15 || in->rn == 15 || in->rm == 15 ? P_SLOW : P_CALL;
	case I_NOP:
		return -1;
	case I_COPROC:
		// (cache operations: they only matter to Exact mode, which a saved state may go on in)
		return cp15CacheOp(PLAIN_CORE, in) && in->rd != 15 ? P_CALL : P_SLOW;
#endif
	default:
		return P_SLOW;
	}
}

// Works out a block's operations: at most PLAIN_EACH for each instruction, and one more for the end.
static uint32_t ARM(plainOps)(const struct JitInst* insts, int count, struct PlainOp* const ops) {
	struct PlainOp* op = ops;
	uint32_t cost = 0;
	for (int i = 0; i < count; ++i) {
		const struct Inst* const in = &insts[i].in;
		cost += (uint32_t) insts[i].cost;
		if (in->cond > COND_AL) {
			continue;
		}
		struct PlainOp const here = { .at = (uint8_t) i, .before = (uint16_t) cost };
		struct PlainOp made = here;
		int const kind = ARM(plainKind)(in, &made);
		if (kind < 0) {
			continue;
		}
		// Thumb's BL is two instructions, and the first says where it goes but for the last bits.
		if (i && insts[i - 1].in.kind == I_BL1 && (in->kind == I_BL2 || in->kind == I_BLX2)) {
			made.imm = insts[i - 1].in.target + in->target;
			made.link = 0;
			made.run = P_BL;
			if (in->kind == I_BLX2) {
				made.imm &= ~3u;
				made.run = P_BLX;
			}
			op[-1] = made;
			continue;
		}
		struct PlainOp* skip = NULL;
		if (in->cond != COND_AL && (in->kind != I_B || in->link)) {
			skip = op++;
		}
		if (kind >= P_MEM && (in->rn == 15 || (!in->op2.isImm && in->op2.rm == 15))) {
			*op = here;
			op->run = P_PC;
			op++->imm = pcRead(in);
		}
		if (kind >= P_ALU && (kind - P_ALU) / 2 % 6 == BY_SHIFTED) {
			*op = here;
			op->run = (in->op2.byReg ? P_SHIFT + in->op2.type : P_ROR);
			op->rm = in->op2.rm;
			op++->shift = in->op2.byReg ? in->op2.rs : in->op2.amount;
		}
		if (kind >= P_MEM && kind < P_ALU && (kind - P_MEM) % 3 == AT_OFFSET) {
			*op = here;
			op->run = P_OFFSET;
			op->rd = !in->up;
			op->rn = in->op2.type;
			op->rm = in->op2.rm;
			op++->shift = in->op2.amount;
		}
		made.run = kind;
		*op++ = made;
		if (kind >= P_MEM && in->rd == 15 && !(in->kind == I_ALU && isTest(in->op))) {
			*op = here;
			op++->run = in->kind == I_ALU ? P_JUMP : P_JUMP_LOADED;
		} else if (kind == P_LDM && (in->list & 0x8000)) {
			*op = here;
			op++->run = P_LINK;
		}
		if (skip) {
			*skip = here;
			skip->run = (P_SKIP + in->cond);
			skip->imm = (uint32_t) (op - skip - 1);
		}
	}
	// Its constant is the key of what follows the block, which is also what a call there leaves in r14.
	const struct Inst* const last = &insts[count - 1].in;
	*op++ = (struct PlainOp) { .run = P_END, .imm = last->thumb ? (last->address + 2) | 1 : last->address + 4, .at = (uint8_t) (count - 1), .before = (uint16_t) cost };
	for (struct PlainOp* pair = ops; pair < op - 1; ++pair) {
		pair->run = ARM(plainPair)(pair->run, pair[1].run);
	}
	return (uint32_t) (op - ops);
}

// Runs from a block on for as long as each goes on to one that is made, up to the slice's end. The CPU
// is left between two blocks, as runBlock leaves it.
static void ARM(plainRun)(struct NDS* nds, struct JitCore* c, struct PlainOp* head, int64_t const until) {
	struct ArmCpu* const cpu = ARM_CPU(nds);
	uint32_t* const r = cpu->r;
	const uintptr_t* const pages = c->pages;
	struct PlainOp* const plain = c->plain;
	struct PlainOp* op;
	int64_t time = cpu->time;
	// N and V in bit 31, Z when z is 0, and C as 0 or 1.
	uint32_t n = cpu->cpsr, z = ~cpu->cpsr & PSR_Z, cf = cpu->cpsr >> 29 & 1, v = cpu->cpsr << 3;
	uint32_t address, value, to, shifted = 0, carried = 0;
	uintptr_t page;
	// Whether a block has jumped to another since r15 and what ARM(stepReload) keeps were written.
	bool jumped = false;
	struct PlainOp* go;
	// Where the operation that ends the block keeps the one it goes on to, if it does.
	uint32_t* link;
#define FLAGS_OUT() (cpu->cpsr = (cpu->cpsr & 0x0FFFFFFF) | (n & PSR_N) | (z ? 0 : PSR_Z) | cf << 29 | v >> 31 << 28)
#define FLAGS_IN() (n = cpu->cpsr, z = ~cpu->cpsr & PSR_Z, cf = cpu->cpsr >> 29 & 1, v = cpu->cpsr << 3)
#define INST (&c->pool[c->blocks[head->link].first + op->at].in)
#define PC ((head->imm & 1) ? (head->imm & ~1u) + op->at * 2u + 4 : head->imm + op->at * 4u + 8)
#define JUMPED() { if (jumped) { cpu->fetchSeq = false; cpu->irqMasked = cpu->cpsr & PSR_I; jumped = false; } }
// The time and r15 as an access to I/O wants them, and what is left to do after it.
#define BEFORE() (cpu->time = time + op->before, r[15] = PC)
#define AFTER() { time = cpu->time - op->before; if (nds->jitExit || jitMustStop(nds, PLAIN_CORE)) { goto stop; } }
	// Where each kind of operation is run. Each goes straight on to the next, which a processor guesses
	// better than one jump for them all.
#define ONE(kind) [kind] = &&on_##kind - &&on_P_END
#define ON_CONDITION(kind) [P_SKIP + (kind)] = &&on_P_SKIP_##kind - &&on_P_END, [P_B + (kind)] = &&on_P_B_##kind - &&on_P_END
#define ON_ACCESS(what) \
	[P_MEM + (what) * 9 + 0] = &&on_P_MEM_##what##_0 - &&on_P_END, \
	[P_MEM + (what) * 9 + 1] = &&on_P_MEM_##what##_1 - &&on_P_END, \
	[P_MEM + (what) * 9 + 2] = &&on_P_MEM_##what##_2 - &&on_P_END, \
	[P_MEM + (what) * 9 + 3] = &&on_P_MEM_##what##_3 - &&on_P_END, \
	[P_MEM + (what) * 9 + 4] = &&on_P_MEM_##what##_4 - &&on_P_END, \
	[P_MEM + (what) * 9 + 5] = &&on_P_MEM_##what##_5 - &&on_P_END, \
	[P_MEM + (what) * 9 + 6] = &&on_P_MEM_##what##_6 - &&on_P_END, \
	[P_MEM + (what) * 9 + 7] = &&on_P_MEM_##what##_7 - &&on_P_END, \
	[P_MEM + (what) * 9 + 8] = &&on_P_MEM_##what##_8 - &&on_P_END
#define ON_FORM(what, form, flags) [P_ALU + ((what) * 6 + (form)) * 2 + (flags)] = &&on_##what##_##form##_##flags - &&on_P_END
#define ON_ALU(what, flags) \
	ON_FORM(what, BY_IMM, flags), ON_FORM(what, BY_REG, flags), ON_FORM(what, BY_LSL, flags), \
	ON_FORM(what, BY_LSR, flags), ON_FORM(what, BY_ASR, flags), ON_FORM(what, BY_SHIFTED, flags)
	static const int32_t on[P_KINDS] = {
		ONE(P_END), ONE(P_SLOW), ONE(P_CALL), ONE(P_BL), ONE(P_BLX), ONE(P_BX), ONE(P_BLXR),
		ONE(P_PC), ONE(P_JUMP), ONE(P_JUMP_LOADED), ONE(P_LINK), ONE(P_LR), ONE(P_MRS), ONE(P_MSR), ONE(P_CLZ),
		ONE(P_MUL), ONE(P_MULS), ONE(P_MLA), ONE(P_UMULL), ONE(P_SMULL), ONE(P_UMLAL), ONE(P_SMLAL),
		ONE(P_LDM), ONE(P_STM), ONE(P_LITERAL), ONE(P_ROR), ONE(P_OFFSET), ONE(P_SWP), ONE(P_SWPB),
		[P_B + COND_AL] = &&branch - &&on_P_END,
		ON_CONDITION(0x0), ON_CONDITION(0x1), ON_CONDITION(0x2), ON_CONDITION(0x3), ON_CONDITION(0x4),
		ON_CONDITION(0x5), ON_CONDITION(0x6), ON_CONDITION(0x7), ON_CONDITION(0x8), ON_CONDITION(0x9),
		ON_CONDITION(0xA), ON_CONDITION(0xB), ON_CONDITION(0xC), ON_CONDITION(0xD),
		[P_SHIFT + SHIFT_LSL] = &&on_P_SHIFT - &&on_P_END, [P_SHIFT + SHIFT_LSR] = &&on_P_SHIFT - &&on_P_END, [P_SHIFT + SHIFT_ASR] = &&on_P_SHIFT - &&on_P_END, [P_SHIFT + SHIFT_ROR] = &&on_P_SHIFT - &&on_P_END,
		ON_ACCESS(0), ON_ACCESS(1), ON_ACCESS(2), ON_ACCESS(3), ON_ACCESS(4), ON_ACCESS(5), ON_ACCESS(6), ON_ACCESS(7),
		ON_ALU(ALU_AND, 0), ON_ALU(ALU_EOR, 0), ON_ALU(ALU_SUB, 0), ON_ALU(ALU_RSB, 0), ON_ALU(ALU_ADD, 0), ON_ALU(ALU_ADC, 0),
		ON_ALU(ALU_SBC, 0), ON_ALU(ALU_RSC, 0), ON_ALU(ALU_ORR, 0), ON_ALU(ALU_MOV, 0), ON_ALU(ALU_BIC, 0), ON_ALU(ALU_MVN, 0),
		ON_ALU(ALU_AND, 1), ON_ALU(ALU_EOR, 1), ON_ALU(ALU_SUB, 1), ON_ALU(ALU_RSB, 1), ON_ALU(ALU_ADD, 1), ON_ALU(ALU_ADC, 1),
		ON_ALU(ALU_SBC, 1), ON_ALU(ALU_RSC, 1), ON_ALU(ALU_ORR, 1), ON_ALU(ALU_MOV, 1), ON_ALU(ALU_BIC, 1), ON_ALU(ALU_MVN, 1),
		ON_ALU(ALU_TST, 1), ON_ALU(ALU_TEQ, 1), ON_ALU(ALU_CMP, 1), ON_ALU(ALU_CMN, 1),
#define ON_PAIR(first, kind) \
	[P_PAIR + (first) * 28 + (kind)] = &&on_pair_##first##_##kind - &&on_P_END, [P_PAIR + (first) * 28 + 14 + (kind)] = &&on_skip_##first##_##kind - &&on_P_END
#define ON_PAIRS(first) \
		ON_PAIR(first, 0x0), ON_PAIR(first, 0x1), ON_PAIR(first, 0x2), ON_PAIR(first, 0x3), ON_PAIR(first, 0x4), \
		ON_PAIR(first, 0x5), ON_PAIR(first, 0x6), ON_PAIR(first, 0x7), ON_PAIR(first, 0x8), ON_PAIR(first, 0x9), \
		ON_PAIR(first, 0xA), ON_PAIR(first, 0xB), ON_PAIR(first, 0xC), ON_PAIR(first, 0xD)
		ON_PAIRS(PAIR_CMP_IMM), ON_PAIRS(PAIR_CMP_REG), ON_PAIRS(PAIR_TST_IMM), ON_PAIRS(PAIR_AND_IMM), ON_PAIRS(PAIR_SUB_IMM),
	};
#undef ON_PAIR
#undef ON_PAIRS
#undef ONE
#undef ON_CONDITION
#undef ON_ACCESS
#undef ON_FORM
#undef ON_ALU
	// (asked only for where they are)
	if (!head) {
		c->plainAt = on;
		return;
	}
	op = head;
	const char* const base = &&on_P_END;
#define NEXT goto *(base + (++op)->run)
	NEXT;

	on_P_END:
	end:
		// (from a branch that isn't taken too, which ends its block: with op on to P_END)
		time += op->before;
		go = plain + op->link;
		if (time < until && op->link && go->before) {
			goto gone;
		}
		to = op->imm & ~1u;
		link = &op->link;
		goto next;
	on_P_LINK:
		NEXT;
	on_P_CALL:
		ARM(stepExecute)(nds, INST);
		NEXT;

#define CONDITION(kind, passes) \
	on_P_SKIP_##kind: \
		if (!(passes)) { \
			op += op->imm; \
		} \
		NEXT; \
	on_P_B_##kind: \
		if (passes) { \
			goto branch; \
		} \
		++op; \
		goto end;
	CONDITION(0x0, !z)
	CONDITION(0x1, z)
	CONDITION(0x2, cf)
	CONDITION(0x3, !cf)
	CONDITION(0x4, n >> 31)
	CONDITION(0x5, !(n >> 31))
	CONDITION(0x6, v >> 31)
	CONDITION(0x7, !(v >> 31))
	CONDITION(0x8, cf && z)
	CONDITION(0x9, !cf || !z)
	CONDITION(0xA, !((n ^ v) >> 31))
	CONDITION(0xB, (n ^ v) >> 31)
	CONDITION(0xC, z && !((n ^ v) >> 31))
	CONDITION(0xD, !z || (n ^ v) >> 31)
#undef CONDITION
// A comparison, then its branch or skip, which is the operation after it.
#define PAIR_TESTS(first, x, y, kind, passes) \
	on_pair_##first##_##kind: \
		COMPARE_##first(x, y) \
		++op; \
		if (passes) { \
			goto branch; \
		} \
		++op; \
		goto end; \
	on_skip_##first##_##kind: \
		COMPARE_##first(x, y) \
		++op; \
		if (!(passes)) { \
			op += op->imm; \
		} \
		NEXT;
#define COMPARE_PAIR_CMP_IMM(x, y) { uint32_t const a = x, d = a - (y); cf = a >= (y); v = (a ^ (y)) & (a ^ d); n = z = d; }
#define COMPARE_PAIR_CMP_REG(x, y) { uint32_t const a = x, e = y, d = a - e; cf = a >= e; v = (a ^ e) & (a ^ d); n = z = d; }
#define COMPARE_PAIR_TST_IMM(x, y) { n = z = (x) & (y); cf = op->shift < 2 ? op->shift : cf; }
#define COMPARE_PAIR_AND_IMM(x, y) { r[op->rd] = n = z = (x) & (y); cf = op->shift < 2 ? op->shift : cf; }
#define COMPARE_PAIR_SUB_IMM(x, y) { uint32_t const a = x, d = a - (y); cf = a >= (y); v = (a ^ (y)) & (a ^ d); r[op->rd] = n = z = d; }
#define PAIRS(first, x, y) \
	PAIR_TESTS(first, x, y, 0x0, !z) \
	PAIR_TESTS(first, x, y, 0x1, z) \
	PAIR_TESTS(first, x, y, 0x2, cf) \
	PAIR_TESTS(first, x, y, 0x3, !cf) \
	PAIR_TESTS(first, x, y, 0x4, n >> 31) \
	PAIR_TESTS(first, x, y, 0x5, !(n >> 31)) \
	PAIR_TESTS(first, x, y, 0x6, v >> 31) \
	PAIR_TESTS(first, x, y, 0x7, !(v >> 31)) \
	PAIR_TESTS(first, x, y, 0x8, cf && z) \
	PAIR_TESTS(first, x, y, 0x9, !cf || !z) \
	PAIR_TESTS(first, x, y, 0xA, !((n ^ v) >> 31)) \
	PAIR_TESTS(first, x, y, 0xB, (n ^ v) >> 31) \
	PAIR_TESTS(first, x, y, 0xC, z && !((n ^ v) >> 31)) \
	PAIR_TESTS(first, x, y, 0xD, !z || (n ^ v) >> 31)
	PAIRS(PAIR_CMP_IMM, r[op->rn], op->imm)
	PAIRS(PAIR_CMP_REG, r[op->rn], r[op->rm])
	PAIRS(PAIR_TST_IMM, r[op->rn], op->imm)
	PAIRS(PAIR_AND_IMM, r[op->rn], op->imm)
	PAIRS(PAIR_SUB_IMM, r[op->rn], op->imm)
#undef PAIRS
#undef PAIR_TESTS
#undef COMPARE_PAIR_CMP_IMM
#undef COMPARE_PAIR_CMP_REG
#undef COMPARE_PAIR_TST_IMM
#undef COMPARE_PAIR_AND_IMM
#undef COMPARE_PAIR_SUB_IMM

	// (a call ends its block, so P_END is next)
	on_P_BL:
		r[14] = op[1].imm;
		goto branch;
	branch:
		to = op->imm;
		time += op->before;
		jumped = true;
		go = plain + op->link;
		if (time < until && op->link && go->before) {
			goto gone;
		}
		link = &op->link;
		goto next;
	on_P_BLX:
		r[14] = op[1].imm;
		cpu->cpsr ^= PSR_T;
		goto branch;
	on_P_BX:
	on_P_BLXR:
		to = r[op->rm];
		if (op->kind == P_BLXR) {
			r[14] = op[1].imm;
		}
		cpu->cpsr = (cpu->cpsr & ~(uint32_t) PSR_T) | ((to & 1) ? PSR_T : 0);
		link = &op->imm;
		goto jump;
	on_P_PC:
		r[15] = op->imm;
		NEXT;
	on_P_JUMP:
		to = r[15];
		link = &op->imm;
		goto jump;
	on_P_LR:
		r[14] = op->imm;
		NEXT;

	on_P_MRS:
		r[op->rd] = FLAGS_OUT();
		NEXT;
	on_P_MSR:
		value = op->shift ? op->imm : r[op->rm];
		if (((value ^ cpu->cpsr) & 0x3F) || cpu->mode == MODE_USER) {
			goto slow;
		}
		JUMPED()
		cpu->cpsr = (cpu->cpsr & ~(uint32_t) (PSR_I | PSR_F)) | (value & (PSR_I | PSR_F));
		if (op->rd) {
			uint32_t const kept = ARM_PSR_USER_MASK & 0x0FFFFFFF;
			cpu->cpsr = (cpu->cpsr & ~kept) | (value & kept);
			n = value, z = ~value & PSR_Z, cf = value >> 29 & 1, v = value << 3;
		}
		if (!(value & PSR_I) && jitMustStop(nds, PLAIN_CORE)) {
			r[15] = PC;
			goto stop;
		}
		NEXT;

	on_P_CLZ:
		r[op->rd] = r[op->rm] ? (uint32_t) __builtin_clz(r[op->rm]) : 32;
		NEXT;
	on_P_MUL:
		r[op->rd] = r[op->rm] * r[op->shift];
		NEXT;
	on_P_MULS:
		r[op->rd] = n = z = r[op->rm] * r[op->shift];
		NEXT;
	on_P_MLA:
		r[op->rd] = r[op->rm] * r[op->shift] + r[op->rn];
		NEXT;
#define LONG(kind, product, sum) \
	on_##kind: { \
		uint64_t d = (product); \
		if (sum) { \
			d += (uint64_t) r[op->rn] << 32 | r[op->rd]; \
		} \
		r[op->rd] = (uint32_t) d; \
		r[op->rn] = (uint32_t) (d >> 32); \
		NEXT; \
	}
	LONG(P_UMULL, (uint64_t) r[op->rm] * r[op->shift], false)
	LONG(P_SMULL, (uint64_t) ((int64_t) (int32_t) r[op->rm] * (int32_t) r[op->shift]), false)
	LONG(P_UMLAL, (uint64_t) r[op->rm] * r[op->shift], true)
	LONG(P_SMLAL, (uint64_t) ((int64_t) (int32_t) r[op->rm] * (int32_t) r[op->shift]), true)
#undef LONG

	on_P_LITERAL:
		address = op->imm;
		page = pages[address >> 12];
		if (__builtin_expect(!page || (address & 3), 0)) {
			BEFORE();
			r[op->rd] = jitLoad(nds, address, 4, false);
			AFTER()
			NEXT;
		}
		r[op->rd] = read32((const uint8_t*) (page + address));
		time += PLAIN_COST;
		NEXT;

#define PLAIN_LOAD(what, from, size, sign, load) \
	on_P_MEM_##what##_##from: { \
		uint32_t const moved = r[op->rn] + ((from) % 3 == AT_IMM ? op->imm : (from) % 3 == AT_REG ? r[op->rm] << op->shift : shifted); \
		address = (from) >= AT_AFTER ? r[op->rn] : moved; \
		page = pages[address >> 12]; \
		if (__builtin_expect(!page || (address & ((size) - 1)), 0)) { \
			BEFORE(); \
			value = jitLoad(nds, address, size, sign); \
			if ((from) >= AT_BACK) { \
				r[op->rn] = moved; \
			} \
			r[op->rd] = value; \
			AFTER() \
			NEXT; \
		} \
		const uint8_t* const at = (const uint8_t*) (page + address); \
		if ((from) >= AT_BACK) { \
			r[op->rn] = moved; \
		} \
		r[op->rd] = (uint32_t) (load); \
		time += PLAIN_COST; \
		NEXT; \
	}
#define PLAIN_STORE(what, from, size) \
	on_P_MEM_##what##_##from: { \
		uint32_t const moved = r[op->rn] + ((from) % 3 == AT_IMM ? op->imm : (from) % 3 == AT_REG ? r[op->rm] << op->shift : shifted); \
		address = (from) >= AT_AFTER ? r[op->rn] : moved; \
		page = pages[PAGE_ENTRIES + (address >> 12)]; \
		value = r[op->rd]; \
		if (__builtin_expect(!page || (address & ((size) - 1)), 0)) { \
			BEFORE(); \
			jitStore(nds, address, value, size); \
			if ((from) >= AT_BACK) { \
				r[op->rn] = moved; \
			} \
			AFTER() \
			NEXT; \
		} \
		storeSized((uint8_t*) (page + address), value, size); \
		if ((from) >= AT_BACK) { \
			r[op->rn] = moved; \
		} \
		time += PLAIN_COST; \
		NEXT; \
	}
#define PLAIN_LOADS(what, size, sign, load) \
	PLAIN_LOAD(what, 0, size, sign, load) \
	PLAIN_LOAD(what, 1, size, sign, load) \
	PLAIN_LOAD(what, 2, size, sign, load) \
	PLAIN_LOAD(what, 3, size, sign, load) \
	PLAIN_LOAD(what, 4, size, sign, load) \
	PLAIN_LOAD(what, 5, size, sign, load) \
	PLAIN_LOAD(what, 6, size, sign, load) \
	PLAIN_LOAD(what, 7, size, sign, load) \
	PLAIN_LOAD(what, 8, size, sign, load)
#define PLAIN_STORES(what, size) \
	PLAIN_STORE(what, 0, size) \
	PLAIN_STORE(what, 1, size) \
	PLAIN_STORE(what, 2, size) \
	PLAIN_STORE(what, 3, size) \
	PLAIN_STORE(what, 4, size) \
	PLAIN_STORE(what, 5, size) \
	PLAIN_STORE(what, 6, size) \
	PLAIN_STORE(what, 7, size) \
	PLAIN_STORE(what, 8, size)
	PLAIN_LOADS(0, 4, false, read32(at))
	PLAIN_LOADS(1, 2, false, loadSized(at, 2))
	PLAIN_LOADS(2, 1, false, *at)
	PLAIN_LOADS(3, 1, true, (int8_t) *at)
	PLAIN_LOADS(4, 2, true, (int16_t) loadSized(at, 2))
	PLAIN_STORES(5, 4)
	PLAIN_STORES(6, 2)
	PLAIN_STORES(7, 1)
#undef PLAIN_LOADS
#undef PLAIN_STORES
#undef PLAIN_LOAD
#undef PLAIN_STORE

	// LDM and STM within a page; across two, or off the fast pages, a register at a time.
	on_P_LDM:
	on_P_STM: {
		address = (r[op->rn] + (uint32_t) (int32_t) (int8_t) op->shift) & ~3u;
		page = pages[(op->kind == P_STM ? PAGE_ENTRIES : 0) + (address >> 12)];
		if (__builtin_expect(!page || (address & 0xFFF) + 4u * op->rd > 0x1000, 0)) {
			goto slow;
		}
		uint32_t list = op->imm & 0xFFFF;
		uint8_t* at = (uint8_t*) (page + address);
		uint32_t const moved = r[op->rn] + (uint32_t) ((int32_t) op->imm >> 16);
		time += PLAIN_COST * op->rd;
		if (op->kind == P_STM) {
			do {
				storeSized(at, r[__builtin_ctz(list)], 4);
				at += 4;
			} while (list &= list - 1);
			if (op->rm) {
				r[op->rn] = moved;
			}
			NEXT;
		}
		do {
			r[__builtin_ctz(list)] = read32(at);
			at += 4;
		} while (list &= list - 1);
		if (op->rm) {
			r[op->rn] = moved;
		}
		if (!(op->imm & 0x8000)) {
			NEXT;
		}
	}
		link = &op[1].imm;
		goto loaded;
	on_P_JUMP_LOADED:
		link = &op->imm;
	loaded:
		to = r[15];
#if ARM_V5TE
		if (ARM_INTERWORK(nds)) {
			cpu->cpsr = (cpu->cpsr & ~(uint32_t) PSR_T) | ((to & 1) ? PSR_T : 0);
		}
#endif
		goto jump;

	on_P_SHIFT: {
		uint32_t const from = r[op->rm], by = r[op->shift] & 0xFF;
		shifted = from;
		carried = cf;
		if (!by) {
			NEXT;
		}
		switch (op->kind - P_SHIFT) {
		case SHIFT_LSL:
			shifted = by < 32 ? from << by : 0;
			carried = by <= 32 ? from >> (32 - by) & 1 : 0;
			break;
		case SHIFT_LSR:
			shifted = by < 32 ? from >> by : 0;
			carried = by <= 32 ? from >> (by - 1) & 1 : 0;
			break;
		case SHIFT_ASR:
			shifted = (uint32_t) ((int32_t) from >> (by < 32 ? by : 31));
			carried = by < 32 ? from >> (by - 1) & 1 : from >> 31;
			break;
		default:
			shifted = ARM(ror32)(from, by);
			carried = shifted >> 31;
			break;
		}
		NEXT;
	}
	on_P_ROR:
		shifted = ARM(ror32)(r[op->rm], op->shift);
		carried = shifted >> 31;
		NEXT;

	on_P_OFFSET:
		value = r[op->rm];
		shifted = op->rn == SHIFT_LSL ? value << op->shift : op->rn == SHIFT_LSR ? (op->shift ? value >> op->shift : 0) :
			op->rn == SHIFT_ASR ? (uint32_t) ((int32_t) value >> (op->shift ? op->shift : 31)) : ARM(ror32)(value, op->shift);
		shifted = op->rd ? -shifted : shifted;
		NEXT;
	on_P_SWP:
	on_P_SWPB: {
		address = r[op->rn];
		page = pages[address >> 12];
		uintptr_t const into = pages[PAGE_ENTRIES + (address >> 12)];
		int const size = op->kind == P_SWP ? 4 : 1;
		if (!page || !into || (address & (uint32_t) (size - 1))) {
			goto slow;
		}
		value = loadSized((const uint8_t*) (page + address), size);
		storeSized((uint8_t*) (into + address), r[op->rm], size);
		r[op->rd] = value;
		time += 2 * PLAIN_COST;
		NEXT;
	}

// Data processing. The operation and the operand's form are constants, so each case comes down to its own.
#define PLAIN_ALU(what, form, flags) \
	on_##what##_##form##_##flags: { \
		uint32_t const x = r[op->rn], from = r[op->rm]; \
		uint32_t const y = (form) == BY_IMM ? op->imm : (form) == BY_REG ? from : (form) == BY_LSL ? from << op->shift : (form) == BY_LSR ? from >> op->shift : (form) == BY_ASR ? (uint32_t) ((int32_t) from >> op->shift) : shifted; \
		uint32_t d; \
		switch (what) { \
		case ALU_AND: case ALU_TST: d = x & y; break; \
		case ALU_EOR: case ALU_TEQ: d = x ^ y; break; \
		case ALU_SUB: case ALU_CMP: d = x - y; break; \
		case ALU_RSB: d = y - x; break; \
		case ALU_ADD: case ALU_CMN: d = x + y; break; \
		case ALU_ADC: d = x + y + cf; break; \
		case ALU_SBC: d = x - y - !cf; break; \
		case ALU_RSC: d = y - x - !cf; break; \
		case ALU_ORR: d = x | y; break; \
		case ALU_MOV: d = y; break; \
		case ALU_BIC: d = x & ~y; break; \
		default: d = ~y; break; \
		} \
		if (flags) { \
			switch (what) { \
			case ALU_SUB: case ALU_CMP: cf = x >= y; v = (x ^ y) & (x ^ d); break; \
			case ALU_RSB: cf = y >= x; v = (y ^ x) & (y ^ d); break; \
			case ALU_ADD: case ALU_CMN: cf = d < x; v = ~(x ^ y) & (x ^ d); break; \
			case ALU_ADC: cf = (uint32_t) (((uint64_t) x + y + cf) >> 32); v = ~(x ^ y) & (x ^ d); break; \
			case ALU_SBC: cf = (uint64_t) x >= (uint64_t) y + !cf; v = (x ^ y) & (x ^ d); break; \
			case ALU_RSC: cf = (uint64_t) y >= (uint64_t) x + !cf; v = (y ^ x) & (y ^ d); break; \
			default: \
				if ((form) == BY_IMM) { \
					cf = op->shift < 2 ? op->shift : cf; \
				} else if ((form) == BY_LSL) { \
					cf = from >> (32 - op->shift) & 1; \
				} else if ((form) == BY_SHIFTED) { \
					cf = carried; \
				} else if ((form) != BY_REG) { \
					cf = from >> (op->shift - 1) & 1; \
				} \
				break; \
			} \
			n = z = d; \
		} \
		if (!isTest(what)) { \
			r[op->rd] = d; \
		} \
		NEXT; \
	}
#define PLAIN_FORMS(what, flags) \
	PLAIN_ALU(what, BY_IMM, flags) \
	PLAIN_ALU(what, BY_REG, flags) \
	PLAIN_ALU(what, BY_LSL, flags) \
	PLAIN_ALU(what, BY_LSR, flags) \
	PLAIN_ALU(what, BY_ASR, flags) \
	PLAIN_ALU(what, BY_SHIFTED, flags)
#define PLAIN_BOTH(what) \
	PLAIN_FORMS(what, 0) \
	PLAIN_FORMS(what, 1)
	PLAIN_BOTH(ALU_AND)
	PLAIN_BOTH(ALU_EOR)
	PLAIN_BOTH(ALU_SUB)
	PLAIN_BOTH(ALU_RSB)
	PLAIN_BOTH(ALU_ADD)
	PLAIN_BOTH(ALU_ADC)
	PLAIN_BOTH(ALU_SBC)
	PLAIN_BOTH(ALU_RSC)
	PLAIN_FORMS(ALU_TST, 1)
	PLAIN_FORMS(ALU_TEQ, 1)
	PLAIN_FORMS(ALU_CMP, 1)
	PLAIN_FORMS(ALU_CMN, 1)
	PLAIN_BOTH(ALU_ORR)
	PLAIN_BOTH(ALU_MOV)
	PLAIN_BOTH(ALU_BIC)
	PLAIN_BOTH(ALU_MVN)
#undef PLAIN_BOTH
#undef PLAIN_FORMS
#undef PLAIN_ALU

	on_P_SLOW:
	slow: {
		uint32_t const pc = PC;
		JUMPED()
		cpu->time = time + op->before;
		r[15] = pc;
		FLAGS_OUT();
		ARM(stepExecute)(nds, INST);
		FLAGS_IN();
		time = cpu->time - op->before;
		if (nds->jitExit || jitMustStop(nds, PLAIN_CORE)) {
			goto stop;
		}
		if (r[15] == pc && !(cpu->cpsr & PSR_T) == !(head->imm & 1)) {
			NEXT;
		}
		time += op->before;
		to = r[15] - ((cpu->cpsr & PSR_T) ? 2 : 4);
		link = NULL;
		goto next;
	}

jump:
	time += op->before;
	to &= ~1u;
	jumped = true;
	go = plain + *link;
	if (time < until && *link && go->before && go->imm == ((cpu->cpsr & PSR_T) ? to | 1 : to & ~3u)) {
		goto gone;
	}
next:
	// The next block looked up, if it's made, and kept for the next time. One that only reads is left
	// to jitRun, which keeps its passes.
	if (time >= until || head->at) {
		c->plainNext = link ? *link : 0;
		goto leave;
	}
	value = plainFind(c, (cpu->cpsr & PSR_T) ? to | 1 : to & ~3u);
	go = plain + value;
	if (!value || go->at) {
		goto leave;
	}
	if (link) {
		*link = value;
	}
gone:
	head = go;
	op = go;
	NEXT;
leave:
	JUMPED()
	cpu->time = time;
	r[15] = to + ((cpu->cpsr & PSR_T) ? 2 : 4);
	FLAGS_OUT();
	return;
stop:
	// An instruction that says to leave, as runBlock does it: with r15 where it was read, or by the jump
	// of a load that also wrote r15.
	JUMPED()
	cpu->time = time + op->before;
	FLAGS_OUT();
	nds->jitExit = false;
	if (op[1].kind == P_JUMP_LOADED) {
#if ARM_V5TE
		ARM(interwork)(nds);
#endif
		ARM(stepReload)(nds);
	}
#undef NEXT
#undef FLAGS_OUT
#undef FLAGS_IN
#undef INST
#undef PC
#undef JUMPED
#undef BEFORE
#undef AFTER
}
