// The DSi's DSP core. See teak.h, and docs/notes/teak.md for what this follows.
#include "teak.h"

#include <stdlib.h>
#include <string.h>

// Register names, as the operand tables pick them. An accumulator's four (whole, low, high,
// extension) come in that order, a0 a1 b0 b1, so name >> 2 is its index in acc[] and name & 3 the
// part.
enum {
	R_A0, R_A0L, R_A0H, R_A0E, R_A1, R_A1L, R_A1H, R_A1E,
	R_B0, R_B0L, R_B0H, R_B0E, R_B1, R_B1L, R_B1H, R_B1E,
	R_R0, R_R1, R_R2, R_R3, R_R4, R_R5, R_R6, R_R7,
	R_Y0, R_P, R_PC, R_SP, R_SV, R_LC, R_AR0, R_AR1, R_ARP0, R_ARP1, R_ARP2, R_ARP3,
	R_EXT0, R_EXT1, R_EXT2, R_EXT3, R_STT0, R_STT1, R_STT2, R_ST0, R_ST1, R_ST2,
	R_CFGI, R_CFGJ, R_MOD0, R_MOD1, R_MOD2, R_MOD3, R_NONE,
};
#define PART_WHOLE 0
#define PART_LOW 1
#define PART_HIGH 2
#define PART_EXT 3

// The operand fields' registers.
static const uint8_t opRegister[32] = {
	R_R0, R_R1, R_R2, R_R3, R_R4, R_R5, R_R7, R_Y0, R_ST0, R_ST1, R_ST2, R_P, R_PC, R_SP, R_CFGI, R_CFGJ,
	R_B0H, R_B1H, R_B0L, R_B1L, R_EXT0, R_EXT1, R_EXT2, R_EXT3, R_A0, R_A1, R_A0L, R_A1L, R_A0H, R_A1H, R_LC, R_SV,
};
static const uint8_t opAx[2] = { R_A0, R_A1 }, opAxl[2] = { R_A0L, R_A1L }, opAxh[2] = { R_A0H, R_A1H };
static const uint8_t opBx[2] = { R_B0, R_B1 }, opBxh[2] = { R_B0H, R_B1H };
static const uint8_t opAb[4] = { R_B0, R_B1, R_A0, R_A1 }, opAbl[4] = { R_B0L, R_B1L, R_A0L, R_A1L };
static const uint8_t opAbh[4] = { R_B0H, R_B1H, R_A0H, R_A1H }, opAbe[4] = { R_B0E, R_B1E, R_A0E, R_A1E };
static const uint8_t opAblh[8] = { R_B0L, R_B0H, R_B1L, R_B1H, R_A0L, R_A0H, R_A1L, R_A1H };
static const uint8_t opRnOld[8] = { R_R0, R_R1, R_R2, R_R3, R_R4, R_R5, R_R7, R_Y0 };
static const uint8_t opArArpSttMod[16] = {
	R_AR0, R_AR1, R_ARP0, R_ARP1, R_ARP2, R_ARP3, R_NONE, R_NONE,
	R_STT0, R_STT1, R_STT2, R_NONE, R_MOD0, R_MOD1, R_MOD2, R_MOD3,
};
static const uint8_t opSttMod[8] = { R_STT0, R_STT1, R_STT2, R_NONE, R_MOD0, R_MOD1, R_MOD2, R_MOD3 };

// Address steps: the four an instruction can name, and the ar/arp registers' other four.
enum { STEP_ZERO, STEP_INC, STEP_DEC, STEP_PLUS, STEP_INC2A, STEP_DEC2A, STEP_INC2B, STEP_DEC2B };
// Offsets for an instruction's second address.
enum { OFFSET_ZERO, OFFSET_PLUS1, OFFSET_MINUS1, OFFSET_MINUS1_DMOD };

static inline uint64_t sx(uint64_t value, unsigned bits) {
	uint64_t const sign = (uint64_t) 1 << (bits - 1);
	value &= (sign << 1) - 1;
	return (value ^ sign) - sign;
}

static inline uint16_t sx16(uint16_t value, unsigned bits) {
	return (uint16_t) sx(value, bits);
}

static unsigned bitWidth(uint16_t value) {
	unsigned n = 0;
	while (value) {
		++n;
		value >>= 1;
	}
	return n;
}

static uint16_t bitReverse(uint16_t value) {
	uint16_t out = 0;
	for (int i = 0; i < 16; ++i) {
		out |= (uint16_t) (((value >> i) & 1) << (15 - i));
	}
	return out;
}

// The memory, through the bus of the step running.
static const struct TeakBus* bus;

static inline uint16_t readData(uint16_t address) {
	return bus->dataRead(bus->user, address);
}

static inline void writeData(uint16_t address, uint16_t value) {
	bus->dataWrite(bus->user, address, value);
}

static inline uint16_t readProgram(uint32_t address) {
	return bus->programRead(bus->user, address);
}

// ---- Pseudo-registers ----

uint16_t teakLc(const struct Teak* t) {
	return t->lp ? t->loop[t->bcn - 1].lc : t->loop[0].lc;
}

void teakSetLc(struct Teak* t, uint16_t value) {
	if (t->lp) {
		t->loop[t->bcn - 1].lc = value;
	} else {
		t->loop[0].lc = value;
	}
}

// Writing 1 to the loop bit ends every block repeat.
static void setLp(struct Teak* t, uint16_t value) {
	if (value) {
		t->lp = 0;
		t->bcn = 0;
	}
}

static uint16_t accExtension(const struct Teak* t, int index) {
	return (uint16_t) ((t->acc[index] >> 32) & 0xF);
}

static void setAccExtension(struct Teak* t, int index, uint16_t value) {
	t->acc[index] = (t->acc[index] & 0xFFFFFFFFu) | (sx(value, 4) << 32);
}

uint16_t teakGet(const struct Teak* t, enum TeakPseudo which) {
	const struct TeakFlags* f = &t->f;
	const struct TeakModes* m = &t->mode;
	switch (which) {
	case TEAK_STT0:
		return (uint16_t) (f->flm | f->fvl << 1 | f->fe << 2 | f->fc0 << 3 | f->fv << 4 | f->fn << 5 | f->fm << 6 | f->fz << 7 | f->fc1 << 11);
	case TEAK_STT1:
		return (uint16_t) (f->fr << 4 | t->iu[0] << 10 | t->iu[1] << 11 | t->pe[0] << 14 | t->pe[1] << 15);
	case TEAK_STT2:
		return (uint16_t) (t->ip[0] | t->ip[1] << 1 | t->ip[2] << 2 | t->ipv << 3 | m->pcmhi << 6 | t->bcn << 12 | t->lp << 15);
	case TEAK_MOD0:
		return (uint16_t) (m->sat | m->sata << 1 | 1 << 2 | m->hwm << 5 | m->s << 7 | t->ou[0] << 8 | t->ou[1] << 9 | m->ps[0] << 10 | m->ps[1] << 13);
	case TEAK_MOD1:
		return (uint16_t) (m->page | m->stp16 << 12 | m->cmd << 13 | m->epi << 14 | m->epj << 15);
	case TEAK_MOD2: {
		uint16_t v = 0;
		for (int i = 0; i < 8; ++i) {
			v |= (uint16_t) (m->m[i] << i | m->br[i] << (i + 8));
		}
		return v;
	}
	case TEAK_MOD3:
		return (uint16_t) (t->nimc | t->ic[0] << 1 | t->ic[1] << 2 | t->ic[2] << 3 | t->ou[2] << 4 | t->ou[3] << 5 | t->ou[4] << 6 | t->ie << 7 |
		                   m->im[0] << 8 | m->im[1] << 9 | m->im[2] << 10 | m->imv << 11 | t->ccnta << 13 | t->cpc << 14 | t->crep << 15);
	case TEAK_ST0:
		return (uint16_t) (m->sat | t->ie << 1 | m->im[0] << 2 | m->im[1] << 3 | f->fr << 4 | (f->flm | f->fvl) << 5 | f->fe << 6 | f->fc0 << 7 |
		                   f->fv << 8 | f->fn << 9 | f->fm << 10 | f->fz << 11 | accExtension(t, 0) << 12);
	case TEAK_ST1:
		return (uint16_t) (m->page | m->ps[0] << 10 | accExtension(t, 1) << 12);
	case TEAK_ST2: {
		uint16_t v = 0;
		for (int i = 0; i < 6; ++i) {
			v |= (uint16_t) (m->m[i] << i);
		}
		return (uint16_t) (v | m->im[2] << 6 | m->s << 7 | t->ou[0] << 8 | t->ou[1] << 9 | t->iu[0] << 10 | t->iu[1] << 11 | t->ip[2] << 13 | t->ip[0] << 14 | t->ip[1] << 15);
	}
	case TEAK_CFGI:
		return (uint16_t) (t->stepi | t->modi << 7);
	case TEAK_CFGJ:
		return (uint16_t) (t->stepj | t->modj << 7);
	case TEAK_AR0:
	case TEAK_AR1: {
		const struct TeakAr* a = &t->ar[which - TEAK_AR0];
		return (uint16_t) (a->step[1] | a->offset[1] << 3 | a->step[0] << 5 | a->offset[0] << 8 | a->rn[1] << 10 | a->rn[0] << 13);
	}
	case TEAK_ARP0:
	case TEAK_ARP1:
	case TEAK_ARP2:
	case TEAK_ARP3: {
		const struct TeakArp* a = &t->arp[which - TEAK_ARP0];
		return (uint16_t) (a->stepi | a->offseti << 3 | a->stepj << 5 | a->offsetj << 8 | a->rni << 10 | a->rnj << 13);
	}
	case TEAK_ICR:
		return (uint16_t) (t->nimc | t->ic[0] << 1 | t->ic[1] << 2 | t->ic[2] << 3 | t->lp << 4 | t->bcn << 5);
	}
	return 0;
}

void teakSet(struct Teak* t, enum TeakPseudo which, uint16_t v) {
	struct TeakFlags* f = &t->f;
	struct TeakModes* m = &t->mode;
	switch (which) {
	case TEAK_STT0:
		f->flm = v & 1;
		f->fvl = v >> 1 & 1;
		f->fe = v >> 2 & 1;
		f->fc0 = v >> 3 & 1;
		f->fv = v >> 4 & 1;
		f->fn = v >> 5 & 1;
		f->fm = v >> 6 & 1;
		f->fz = v >> 7 & 1;
		f->fc1 = v >> 11 & 1;
		break;
	case TEAK_STT1:
		f->fr = v >> 4 & 1;
		t->pe[0] = v >> 14 & 1;
		t->pe[1] = v >> 15 & 1;
		break;
	case TEAK_STT2:
		m->pcmhi = v >> 6 & 3;
		setLp(t, v >> 15 & 1);
		break;
	case TEAK_MOD0:
		m->sat = v & 1;
		m->sata = v >> 1 & 1;
		m->hwm = v >> 5 & 3;
		m->s = v >> 7 & 1;
		t->ou[0] = v >> 8 & 1;
		t->ou[1] = v >> 9 & 1;
		m->ps[0] = v >> 10 & 3;
		m->ps[1] = v >> 13 & 3;
		break;
	case TEAK_MOD1:
		m->page = v & 0xFF;
		m->stp16 = v >> 12 & 1;
		m->cmd = v >> 13 & 1;
		m->epi = v >> 14 & 1;
		m->epj = v >> 15 & 1;
		break;
	case TEAK_MOD2:
		for (int i = 0; i < 8; ++i) {
			m->m[i] = v >> i & 1;
			m->br[i] = v >> (i + 8) & 1;
		}
		break;
	case TEAK_MOD3:
		t->nimc = v & 1;
		t->ic[0] = v >> 1 & 1;
		t->ic[1] = v >> 2 & 1;
		t->ic[2] = v >> 3 & 1;
		t->ou[2] = v >> 4 & 1;
		t->ou[3] = v >> 5 & 1;
		t->ou[4] = v >> 6 & 1;
		t->ie = v >> 7 & 1;
		m->im[0] = v >> 8 & 1;
		m->im[1] = v >> 9 & 1;
		m->im[2] = v >> 10 & 1;
		m->imv = v >> 11 & 1;
		t->ccnta = v >> 13 & 1;
		t->cpc = v >> 14 & 1;
		t->crep = v >> 15 & 1;
		break;
	case TEAK_ST0:
		m->sat = v & 1;
		t->ie = v >> 1 & 1;
		m->im[0] = v >> 2 & 1;
		m->im[1] = v >> 3 & 1;
		f->fr = v >> 4 & 1;
		f->flm = f->fvl = v >> 5 & 1;
		f->fe = v >> 6 & 1;
		f->fc0 = v >> 7 & 1;
		f->fv = v >> 8 & 1;
		f->fn = v >> 9 & 1;
		f->fm = v >> 10 & 1;
		f->fz = v >> 11 & 1;
		setAccExtension(t, 0, v >> 12);
		break;
	case TEAK_ST1:
		m->page = v & 0xFF;
		m->ps[0] = v >> 10 & 3;
		setAccExtension(t, 1, v >> 12);
		break;
	case TEAK_ST2:
		for (int i = 0; i < 6; ++i) {
			m->m[i] = v >> i & 1;
		}
		m->im[2] = v >> 6 & 1;
		m->s = v >> 7 & 1;
		t->ou[0] = v >> 8 & 1;
		t->ou[1] = v >> 9 & 1;
		break;
	case TEAK_CFGI:
		t->stepi = v & 0x7F;
		t->modi = v >> 7;
		break;
	case TEAK_CFGJ:
		t->stepj = v & 0x7F;
		t->modj = v >> 7;
		break;
	case TEAK_AR0:
	case TEAK_AR1: {
		struct TeakAr* a = &t->ar[which - TEAK_AR0];
		a->step[1] = v & 7;
		a->offset[1] = v >> 3 & 3;
		a->step[0] = v >> 5 & 7;
		a->offset[0] = v >> 8 & 3;
		a->rn[1] = v >> 10 & 7;
		a->rn[0] = v >> 13 & 7;
		break;
	}
	case TEAK_ARP0:
	case TEAK_ARP1:
	case TEAK_ARP2:
	case TEAK_ARP3: {
		struct TeakArp* a = &t->arp[which - TEAK_ARP0];
		a->stepi = v & 7;
		a->offseti = v >> 3 & 3;
		a->stepj = v >> 5 & 7;
		a->offsetj = v >> 8 & 3;
		a->rni = v >> 10 & 3;
		a->rnj = v >> 13 & 3;
		break;
	}
	case TEAK_ICR:
		t->nimc = v & 1;
		t->ic[0] = v >> 1 & 1;
		t->ic[1] = v >> 2 & 1;
		t->ic[2] = v >> 3 & 1;
		setLp(t, v >> 4 & 1);
		break;
	}
}

void teakReset(struct Teak* t) {
	memset(t, 0, sizeof(*t));
	t->cpc = 1;
	t->crep = 1;
	t->ccnta = 1;
	t->mode.sata = 1;
	t->mode.cmd = 1;
	static const uint16_t step[4] = { 1, 4, 5, 3 }, offset[4] = { 0, 1, 2, 0 }, rn[4] = { 0, 4, 2, 6 };
	for (int i = 0; i < 4; ++i) {
		t->ar[i >> 1].step[i & 1] = step[i];
		t->ar[i >> 1].offset[i & 1] = offset[i];
		t->ar[i >> 1].rn[i & 1] = rn[i];
		t->arp[i] = (struct TeakArp) { .rni = (uint16_t) i, .rnj = (uint16_t) i, .stepi = step[i], .stepj = step[i], .offseti = offset[i], .offsetj = offset[i] };
	}
}

// ---- Accumulators and flags ----

static inline uint64_t acc(const struct Teak* t, int name) {
	return t->acc[name >> 2];
}

static inline void setAcc(struct Teak* t, int name, uint64_t value) {
	t->acc[name >> 2] = value;
}

// The other accumulator of the pair (a0 and a1, b0 and b1), the same part.
static inline int otherAcc(int name) {
	return name ^ 4;
}

static uint64_t saturate(struct Teak* t, uint64_t value, bool flag) {
	if (value != sx(value, 32)) {
		if (flag) {
			t->f.flm = 1;
		}
		return (value >> 39) & 1 ? 0xFFFFFFFF80000000u : 0x7FFFFFFFu;
	}
	return value;
}

// The accumulator as moved out of it: saturated to 32 bits unless sat is set.
static uint64_t accOut(struct Teak* t, int name, bool flag) {
	uint64_t const value = acc(t, name);
	return t->mode.sat ? value : saturate(t, value, flag);
}

static void setFlags(struct Teak* t, uint64_t value) {
	struct TeakFlags* f = &t->f;
	f->fz = value == 0;
	f->fm = (value >> 39) & 1;
	f->fe = value != sx(value, 32);
	f->fn = f->fz || (!f->fe && (((value >> 31) ^ (value >> 30)) & 1));
}

static void setAccFlags(struct Teak* t, int name, uint64_t value) {
	setFlags(t, value);
	setAcc(t, name, value);
}

// Into an accumulator: the flags, then saturation to 32 bits unless sata is set.
static void setAccSat(struct Teak* t, int name, uint64_t value) {
	setFlags(t, value);
	if (!t->mode.sata) {
		value = saturate(t, value, true);
	}
	setAcc(t, name, value);
}

static uint64_t addSub(struct Teak* t, uint64_t a, uint64_t b, bool sub) {
	a &= 0xFFFFFFFFFFu;
	b &= 0xFFFFFFFFFFu;
	uint64_t const result = sub ? a - b : a + b;
	t->f.fc0 = (result >> 40) & 1;
	if (sub) {
		b = ~b;
	}
	t->f.fv = ((~(a ^ b) & (a ^ result)) >> 39) & 1;
	if (t->f.fv) {
		t->f.fvl = 1;
	}
	return sx(result, 40);
}

// ---- Products ----

static uint64_t product(const struct Teak* t, int unit) {
	uint64_t value = t->p[unit] | ((uint64_t) t->pe[unit] << 32);
	switch (t->mode.ps[unit]) {
	case 0:
		return sx(value, 33);
	case 1:
		return sx(value >> 1, 32);
	case 2:
		return sx(value << 1, 34);
	default:
		return sx(value << 2, 35);
	}
}

static void setProduct(struct Teak* t, int unit, uint32_t value) {
	t->p[unit] = value;
	t->pe[unit] = value >> 31;
}

static void multiply(struct Teak* t, int unit, bool signedX, bool signedY) {
	uint32_t x = t->x[unit], y = t->y[unit];
	uint16_t const hwm = t->mode.hwm;
	if (hwm == 1 || (hwm == 3 && unit == 0)) {
		y >>= 8;
	} else if (hwm == 2 || (hwm == 3 && unit == 1)) {
		y &= 0xFF;
	}
	if (signedX) {
		x = (uint32_t) sx(x, 16);
	}
	if (signedY) {
		y = (uint32_t) sx(y, 16);
	}
	t->p[unit] = x * y;
	t->pe[unit] = (signedX || signedY) ? t->p[unit] >> 31 : 0;
}

enum { BASE_ZERO, BASE_ACC, BASE_SV, BASE_SV_ROUND };

// base ± p0 ± p1, each product taken whole or (align) shifted down 16.
static void productSum(struct Teak* t, int base, int name, bool sub0, bool align0, bool sub1, bool align1) {
	uint64_t a = product(t, 0), b = product(t, 1);
	if (align0) {
		a = sx(a >> 16, 24);
	}
	if (align1) {
		b = sx(b >> 16, 24);
	}
	uint64_t c = 0;
	if (base == BASE_ACC) {
		c = acc(t, name);
	} else if (base == BASE_SV) {
		c = sx((uint64_t) t->sv << 16, 32);
	} else if (base == BASE_SV_ROUND) {
		c = sx((uint64_t) t->sv << 16, 32) | 0x8000;
	}
	uint64_t result = addSub(t, c, a, sub0);
	uint16_t const carry = t->f.fc0, overflow = t->f.fv;
	result = addSub(t, result, b, sub1);
	if (sub0 == sub1) {
		t->f.fc0 |= carry;
		t->f.fv |= overflow;
	} else {
		t->f.fc0 ^= carry;
		t->f.fv ^= overflow;
	}
	setAccSat(t, name, result);
}

// ---- Registers through the 16-bit bus ----

static uint16_t readRegister(struct Teak* t, int name, bool saturated) {
	if (name < R_R0) {
		int const part = name & 3;
		uint64_t const value = (saturated && part != PART_WHOLE) ? accOut(t, name, true) : acc(t, name);
		if (part == PART_HIGH) {
			return (uint16_t) (value >> 16);
		}
		if (part == PART_EXT) {
			t->bad = 1;
		}
		return (uint16_t) value;
	}
	switch (name) {
	case R_R0:
	case R_R1:
	case R_R2:
	case R_R3:
	case R_R4:
	case R_R5:
	case R_R6:
	case R_R7:
		return t->r[name - R_R0];
	case R_Y0:
		return t->y[0];
	case R_P:
		return (uint16_t) (product(t, 0) >> 16);
	case R_SP:
		return t->sp;
	case R_SV:
		return t->sv;
	case R_LC:
		return teakLc(t);
	case R_AR0:
	case R_AR1:
		return teakGet(t, TEAK_AR0 + (name - R_AR0));
	case R_ARP0:
	case R_ARP1:
	case R_ARP2:
	case R_ARP3:
		return teakGet(t, TEAK_ARP0 + (name - R_ARP0));
	case R_EXT0:
	case R_EXT1:
	case R_EXT2:
	case R_EXT3:
		return t->ext[name - R_EXT0];
	case R_STT0:
	case R_STT1:
	case R_STT2:
		return teakGet(t, TEAK_STT0 + (name - R_STT0));
	case R_ST0:
	case R_ST1:
	case R_ST2:
		return teakGet(t, TEAK_ST0 + (name - R_ST0));
	case R_CFGI:
		return teakGet(t, TEAK_CFGI);
	case R_CFGJ:
		return teakGet(t, TEAK_CFGJ);
	case R_MOD0:
	case R_MOD1:
	case R_MOD2:
	case R_MOD3:
		return teakGet(t, TEAK_MOD0 + (name - R_MOD0));
	default:
		// pc through the 16-bit bus, and the unnamed slots.
		t->bad = 1;
		return 0;
	}
}

static void writeRegister(struct Teak* t, int name, uint16_t value) {
	if (name < R_R0) {
		switch (name & 3) {
		case PART_WHOLE:
			setAccSat(t, name, sx(value, 16));
			break;
		case PART_LOW:
			setAccSat(t, name, value);
			break;
		case PART_HIGH:
			setAccSat(t, name, sx((uint64_t) value << 16, 32));
			break;
		default:
			t->bad = 1;
		}
		return;
	}
	switch (name) {
	case R_R0:
	case R_R1:
	case R_R2:
	case R_R3:
	case R_R4:
	case R_R5:
	case R_R6:
	case R_R7:
		t->r[name - R_R0] = value;
		break;
	case R_Y0:
		t->y[0] = value;
		break;
	case R_P:
		// p0's high half.
		t->pe[0] = value > 0x7FFF;
		t->p[0] = (t->p[0] & 0xFFFF) | ((uint32_t) value << 16);
		break;
	case R_SP:
		t->sp = value;
		break;
	case R_SV:
		t->sv = value;
		break;
	case R_LC:
		teakSetLc(t, value);
		break;
	case R_AR0:
	case R_AR1:
		teakSet(t, TEAK_AR0 + (name - R_AR0), value);
		break;
	case R_ARP0:
	case R_ARP1:
	case R_ARP2:
	case R_ARP3:
		teakSet(t, TEAK_ARP0 + (name - R_ARP0), value);
		break;
	case R_EXT0:
	case R_EXT1:
	case R_EXT2:
	case R_EXT3:
		t->ext[name - R_EXT0] = value;
		break;
	case R_STT0:
	case R_STT1:
	case R_STT2:
		teakSet(t, TEAK_STT0 + (name - R_STT0), value);
		break;
	case R_ST0:
	case R_ST1:
	case R_ST2:
		teakSet(t, TEAK_ST0 + (name - R_ST0), value);
		break;
	case R_CFGI:
		teakSet(t, TEAK_CFGI, value);
		break;
	case R_CFGJ:
		teakSet(t, TEAK_CFGJ, value);
		break;
	case R_MOD0:
	case R_MOD1:
	case R_MOD2:
	case R_MOD3:
		teakSet(t, TEAK_MOD0 + (name - R_MOD0), value);
		break;
	default:
		t->bad = 1;
	}
}

// ---- Addressing ----

static uint16_t stepAddress(struct Teak* t, int unit, uint16_t address, int step, bool dmod) {
	struct TeakModes const* m = &t->mode;
	bool const legacy = m->cmd;
	bool twoA = false, twoB = false;
	uint16_t s;
	switch (step) {
	case STEP_ZERO:
		s = 0;
		break;
	case STEP_INC:
		s = 1;
		break;
	case STEP_DEC:
		s = 0xFFFF;
		break;
	case STEP_INC2A:
	case STEP_DEC2A:
		s = step == STEP_INC2A ? 2 : 0xFFFE;
		twoA = !legacy;
		break;
	case STEP_INC2B:
	case STEP_DEC2B:
		s = step == STEP_INC2B ? 2 : 0xFFFE;
		twoB = !legacy;
		break;
	default:
		if (m->br[unit] && !m->m[unit]) {
			s = unit < 4 ? t->stepi0 : t->stepj0;
		} else {
			s = sx16(unit < 4 ? t->stepi : t->stepj, 7);
		}
		if (m->stp16 && !legacy) {
			s = unit < 4 ? t->stepi0 : t->stepj0;
			if (m->m[unit]) {
				s = sx16(s, 9);
			}
		}
	}
	if (s == 0) {
		return address;
	}
	if (dmod || m->br[unit] || !m->m[unit]) {
		return (uint16_t) (address + s);
	}
	// Modulo addressing.
	uint16_t const mod = unit < 4 ? t->modi : t->modj;
	if (mod == 0 || (mod == 1 && twoB)) {
		return address;
	}
	int rounds = 1;
	if (twoA) {
		rounds = 2;
		s = sx16(s >> 1, 15);
	}
	for (int i = 0; i < rounds; ++i) {
		uint16_t next;
		if (legacy || twoB) {
			bool const down = s >> 15;
			uint16_t const span = (uint16_t) (mod | (down ? ~s : s));
			uint16_t const mask = (uint16_t) ((1u << bitWidth(span)) - 1);
			if (!down) {
				next = ((address & mask) == mod && (!twoB || mod != mask)) ? 0 : (uint16_t) ((address + s) & mask);
			} else {
				next = ((address & mask) == 0 && (!twoB || mod != mask)) ? mod : (uint16_t) ((address + s) & mask);
			}
			address = (uint16_t) ((address & ~mask) | next);
		} else {
			uint16_t const mask = (uint16_t) ((1u << bitWidth(mod)) - 1);
			if (s < 0x8000) {
				next = (uint16_t) ((address + s) & mask);
				if (next == ((mod + 1) & mask)) {
					next = 0;
				}
			} else {
				next = address & mask;
				if (next == 0) {
					next = (uint16_t) (mod + 1);
				}
				next = (uint16_t) ((next + s) & mask);
			}
			address = (uint16_t) ((address & ~mask) | next);
		}
	}
	return address;
}

// Rn's value before the step, and Rn stepped. With epi/epj, r3/r7 clear instead of single steps.
static uint16_t rnStep(struct Teak* t, int unit, int step, bool dmod) {
	uint16_t const old = t->r[unit];
	if ((unit == 3 && t->mode.epi) || (unit == 7 && t->mode.epj)) {
		if (step < STEP_INC2A) {
			t->r[unit] = 0;
			return old;
		}
	}
	t->r[unit] = stepAddress(t, unit, old, step, dmod);
	return old;
}

// An address from Rn: bit-reversed when br is set without modulo.
static uint16_t rnAddress(const struct Teak* t, int unit, uint16_t value) {
	return (t->mode.br[unit] && !t->mode.m[unit]) ? bitReverse(value) : value;
}

static uint16_t rnAddressStep(struct Teak* t, int unit, int step, bool dmod) {
	return rnAddress(t, unit, rnStep(t, unit, step, dmod));
}

static uint16_t offsetAddress(struct Teak* t, int unit, uint16_t address, int offset, bool dmod) {
	if (offset == OFFSET_ZERO) {
		return address;
	}
	if (offset == OFFSET_MINUS1_DMOD) {
		return (uint16_t) (address - 1);
	}
	bool const emod = t->mode.m[unit] && !t->mode.br[unit] && !dmod;
	uint16_t const mod = unit < 4 ? t->modi : t->modj;
	uint16_t mask = 1;
	for (int i = 0; i < 9; ++i) {
		mask |= (uint16_t) (mod >> i);
	}
	if (offset == OFFSET_PLUS1) {
		if (emod && (address & mask) == mod) {
			return (uint16_t) (address & ~mask);
		}
		return (uint16_t) (address + 1);
	}
	if (emod) {
		// Minus one within a modulo range is untested on hardware.
		t->bad = 1;
	}
	return (uint16_t) (address - 1);
}

// The ar and arp registers' choices of register, step and offset.
static inline int arUnit(const struct Teak* t, int index) {
	return t->ar[index >> 1].rn[index & 1];
}
static inline int arStep(const struct Teak* t, int index) {
	return t->ar[index >> 1].step[index & 1];
}
static inline int arOffset(const struct Teak* t, int index) {
	return t->ar[index >> 1].offset[index & 1];
}
static inline int arpUnitI(const struct Teak* t, int index) {
	return t->arp[index].rni;
}
static inline int arpUnitJ(const struct Teak* t, int index) {
	return t->arp[index].rnj + 4;
}
// An arp instruction names the i step's register and the j step's register apart.
static inline int arpStepI(const struct Teak* t, int index) {
	return t->arp[index].stepi;
}
static inline int arpStepJ(const struct Teak* t, int index) {
	return t->arp[index].stepj;
}
static inline int arpOffsetI(const struct Teak* t, int index) {
	return t->arp[index].offseti;
}
static inline int arpOffsetJ(const struct Teak* t, int index) {
	return t->arp[index].offsetj;
}

// Memory through the 8-bit page, a 16-bit address or r7 plus an offset.
static inline uint16_t pageAddress(const struct Teak* t, uint16_t low) {
	return (uint16_t) (low + (t->mode.page << 8));
}

static inline uint16_t pageRead(const struct Teak* t, uint16_t low) {
	return readData(pageAddress(t, low));
}

static inline uint16_t r7Read(const struct Teak* t, uint16_t offset) {
	return readData((uint16_t) (t->r[7] + offset));
}

// ---- Program counter, stack and context ----

static void pushPc(struct Teak* t) {
	uint16_t const low = (uint16_t) t->pc, high = (uint16_t) (t->pc >> 16);
	writeData(--t->sp, t->cpc ? high : low);
	writeData(--t->sp, t->cpc ? low : high);
}

static void popPc(struct Teak* t) {
	uint16_t const first = readData(t->sp++), second = readData(t->sp++);
	uint16_t const low = t->cpc ? first : second, high = t->cpc ? second : first;
	t->pc = ((uint32_t) high << 16 | low) & 0x3FFFF;
}

static void push(struct Teak* t, uint16_t value) {
	writeData(--t->sp, value);
}

static uint16_t pop(struct Teak* t) {
	return readData(t->sp++);
}

static void swapWords(uint16_t* a, uint16_t* b) {
	uint16_t const c = *a;
	*a = *b;
	*b = c;
}

static void swapAr(struct Teak* t, int i) {
	struct TeakAr const keep = t->ar[i];
	t->ar[i] = t->arShadow[i];
	t->arShadow[i] = keep;
}

static void swapArp(struct Teak* t, int i) {
	struct TeakArp const keep = t->arp[i];
	t->arp[i] = t->arpShadow[i];
	t->arpShadow[i] = keep;
}

static void swapAllAr(struct Teak* t) {
	swapAr(t, 0);
	swapAr(t, 1);
	for (int i = 0; i < 4; ++i) {
		swapArp(t, i);
	}
}

static void swapModes(struct Teak* t) {
	struct TeakModes const keep = t->mode;
	t->mode = t->modeShadow;
	t->modeShadow = keep;
}

// cntx s: the flags copied to their shadows, the modes and ar/arp swapped with theirs, and a1/b1
// either kept in shadows or swapped with each other.
static void contextStore(struct Teak* t) {
	t->fShadow = t->f;
	swapModes(t);
	swapAllAr(t);
	if (!t->crep) {
		t->repcs = t->repc;
	}
	if (!t->ccnta) {
		t->a1s = t->acc[1];
		t->b1s = t->acc[3];
	} else {
		uint64_t const a = t->acc[1], b = t->acc[3];
		t->acc[3] = a;
		setAccFlags(t, R_A1, b);
	}
}

static void contextRestore(struct Teak* t) {
	t->f = t->fShadow;
	swapModes(t);
	swapAllAr(t);
	if (!t->crep) {
		t->repc = t->repcs;
	}
	if (!t->ccnta) {
		t->acc[1] = t->a1s;
		t->acc[3] = t->b1s;
	} else {
		uint64_t const a = t->acc[1];
		t->acc[1] = t->acc[3];
		t->acc[3] = a;
	}
}

static bool condition(const struct Teak* t, int c) {
	struct TeakFlags const* f = &t->f;
	switch (c) {
	case 0:
		return true;
	case 1:
		return f->fz;
	case 2:
		return !f->fz;
	case 3:
		return !f->fz && !f->fm;
	case 4:
		return !f->fm;
	case 5:
		return f->fm;
	case 6:
		return f->fm || f->fz;
	case 7:
		return !f->fn;
	case 8:
		return f->fc0;
	case 9:
		return f->fv;
	case 10:
		return f->fe;
	case 11:
		return f->flm || f->fvl;
	case 12:
		return !f->fr;
	case 13:
		return !t->iu[0];
	case 14:
		return t->iu[0];
	default:
		return t->iu[1];
	}
}

// ---- Shifts ----

// value shifted by sv (left when positive), arithmetic or (s) logical, into dest.
static void shift40(struct Teak* t, uint64_t value, uint16_t sv, int dest) {
	struct TeakFlags* f = &t->f;
	bool const arithmetic = !t->mode.s;
	value &= 0xFFFFFFFFFFu;
	uint64_t const sign = value >> 39;
	if (!(sv >> 15)) {
		if (sv >= 40) {
			if (arithmetic) {
				f->fv = value != 0;
				f->fvl |= f->fv;
			}
			value = 0;
			f->fc0 = 0;
		} else {
			if (arithmetic) {
				f->fv = sx(value, 40) != sx(value, 40 - sv);
				f->fvl |= f->fv;
			}
			value <<= sv;
			f->fc0 = (value >> 40) & 1;
		}
	} else {
		uint16_t const down = (uint16_t) -sv;
		if (down >= 40) {
			if (arithmetic) {
				f->fc0 = (value >> 39) & 1;
				value = f->fc0 ? 0xFFFFFFFFFFu : 0;
			} else {
				value = 0;
				f->fc0 = 0;
			}
		} else {
			f->fc0 = (value >> (down - 1)) & 1;
			value >>= down;
			if (arithmetic) {
				value = sx(value, 40 - down);
			}
		}
		if (arithmetic) {
			f->fv = 0;
		}
	}
	value = sx(value, 40);
	setFlags(t, value);
	if (arithmetic && !t->mode.sata && (f->fv || sx(value, 32) != value)) {
		f->flm = 1;
		value = sign ? 0xFFFFFFFF80000000u : 0x7FFFFFFFu;
	}
	setAcc(t, dest, value);
}

// ---- Block repeats ----

static void blockRepeat(struct Teak* t, uint16_t count, uint32_t end) {
	if (t->bcn > 3) {
		t->bad = 1;
		return;
	}
	t->loop[t->bcn].start = t->pc;
	t->loop[t->bcn].end = end;
	t->loop[t->bcn].lc = count;
	t->lp = 1;
	++t->bcn;
}

// bkrep stores and restores the outermost loop's frame through a pointer register (or sp), four words
// going down: a flag word (valid, the end's and start's top bits), the end, the start, the count.
static void loopRestore(struct Teak* t, uint16_t* pointer) {
	if (t->lp) {
		if (t->bcn > 3) {
			t->bad = 1;
			return;
		}
		memmove(&t->loop[1], &t->loop[0], sizeof(t->loop[0]) * t->bcn);
		++t->bcn;
	}
	uint16_t const flag = readData((*pointer)++);
	if (!t->lp && (flag >> 15)) {
		t->lp = 1;
		t->bcn = 1;
	}
	t->loop[0].end = readData((*pointer)++) | ((uint32_t) ((flag >> 8) & 3) << 16);
	t->loop[0].start = readData((*pointer)++) | ((uint32_t) (flag & 3) << 16);
	t->loop[0].lc = readData((*pointer)++);
}

static void loopStore(struct Teak* t, uint16_t* pointer) {
	writeData(--*pointer, t->loop[0].lc);
	writeData(--*pointer, (uint16_t) t->loop[0].start);
	writeData(--*pointer, (uint16_t) t->loop[0].end);
	writeData(--*pointer, (uint16_t) (t->lp << 15 | t->loop[0].start >> 16 | (t->loop[0].end >> 16) << 8));
	if (t->lp) {
		memmove(&t->loop[0], &t->loop[1], sizeof(t->loop[0]) * (size_t) (t->bcn - 1));
		--t->bcn;
		if (!t->bcn) {
			t->lp = 0;
		}
	}
}

// ---- Instructions ----
// Each gets the operand fields its table row lists (register fields already turned into names) and
// the instruction's second word.

#define OP(name) static void name(struct Teak* t, const uint16_t* a, uint16_t e)
#define UNUSED_E (void) e
#define UNUSED_A (void) a

OP(opNop) {
	(void) t;
	UNUSED_A;
	UNUSED_E;
}

OP(opBad) {
	UNUSED_A;
	UNUSED_E;
	t->bad = 1;
}

// norm: one step of normalising an accumulator, while it isn't.
OP(opNorm) {
	UNUSED_E;
	if (t->f.fn) {
		return;
	}
	uint64_t value = acc(t, a[0]);
	t->f.fv = value != sx(value, 39);
	t->f.fvl |= t->f.fv;
	value <<= 1;
	t->f.fc0 = (value >> 40) & 1;
	setAccFlags(t, a[0], sx(value, 40));
	rnStep(t, a[1], a[2], false);
	t->f.fr = t->r[a[1]] == 0;
}

// swap: the sources and destinations of each kind, with a second pair first for kinds 4 and 5.
OP(opSwap) {
	UNUSED_E;
	static const uint8_t pairs[14][4] = {
		{ R_A0, R_B0, R_B0, R_A0 }, { R_A0, R_B1, R_B1, R_A0 }, { R_A1, R_B0, R_B0, R_A1 }, { R_A1, R_B1, R_B1, R_A1 },
		{ R_A0, R_B0, R_B0, R_A0 }, { R_A0, R_B1, R_B1, R_A0 }, { R_A0, R_B0, R_B0, R_A1 }, { R_A0, R_B1, R_B1, R_A1 },
		{ R_A1, R_B0, R_B0, R_A0 }, { R_A1, R_B1, R_B1, R_A0 }, { R_A0, R_B1, R_B0, R_A0 }, { R_A1, R_B1, R_B0, R_A1 },
		{ R_A0, R_B0, R_B1, R_A0 }, { R_A1, R_B0, R_B1, R_A1 },
	};
	int const kind = a[0];
	if (kind >= 14) {
		t->bad = 1;
		return;
	}
	if (kind == 4 || kind == 5) {
		int const other = kind == 4 ? R_B1 : R_B0;
		uint64_t const u = acc(t, R_A1), v = acc(t, other);
		setAccSat(t, R_A1, v);
		setAccSat(t, other, u);
	}
	// Each row: s0, d0, s1, d1.
	uint64_t const u = acc(t, pairs[kind][0]), v = acc(t, pairs[kind][2]);
	setAccSat(t, pairs[kind][1], u);
	setAccSat(t, pairs[kind][3], v);
}

// ---- ALM: or, and, xor, add, tst0, tst1, cmp, sub, msu, addh, addl, subh, subl, sqr, sqra, cmpu ----

enum { ALM_OR, ALM_AND, ALM_XOR, ALM_ADD, ALM_TST0, ALM_TST1, ALM_CMP, ALM_SUB, ALM_MSU, ALM_ADDH, ALM_ADDL, ALM_SUBH, ALM_SUBL, ALM_SQR, ALM_SQRA, ALM_CMPU };

static uint64_t almOperand(int op, uint16_t value) {
	switch (op) {
	case ALM_CMP:
	case ALM_SUB:
	case ALM_ADD:
		return sx(value, 16);
	case ALM_ADDH:
	case ALM_SUBH:
		return sx((uint64_t) value << 16, 32);
	default:
		return value;
	}
}

static void alm(struct Teak* t, int op, uint64_t value, int dest) {
	switch (op) {
	case ALM_OR:
		setAccFlags(t, dest, sx(acc(t, dest) | value, 40));
		break;
	case ALM_AND:
		setAccFlags(t, dest, sx(acc(t, dest) & value, 40));
		break;
	case ALM_XOR:
		setAccFlags(t, dest, sx(acc(t, dest) ^ value, 40));
		break;
	case ALM_TST0:
		t->f.fz = ((acc(t, dest) & 0xFFFF) & value) == 0;
		break;
	case ALM_TST1:
		t->f.fz = ((acc(t, dest) & 0xFFFF) & ~value) == 0;
		break;
	case ALM_MSU:
		setAccSat(t, dest, addSub(t, acc(t, dest), product(t, 0), true));
		t->x[0] = (uint16_t) value;
		multiply(t, 0, true, true);
		break;
	case ALM_SQRA:
		setAccSat(t, dest, addSub(t, acc(t, dest), product(t, 0), false));
		// fall through
	case ALM_SQR:
		t->y[0] = t->x[0] = (uint16_t) value;
		multiply(t, 0, true, true);
		break;
	default: {
		bool const add = op == ALM_ADD || op == ALM_ADDL || op == ALM_ADDH;
		uint64_t const result = addSub(t, acc(t, dest), value, !add);
		if (op == ALM_CMP || op == ALM_CMPU) {
			setFlags(t, result);
		} else {
			setAccSat(t, dest, result);
		}
	}
	}
}

OP(opAlmMem8) {
	UNUSED_E;
	alm(t, a[0], almOperand(a[0], pageRead(t, a[1])), a[2]);
}

OP(opAlmRn) {
	UNUSED_E;
	uint16_t const address = rnAddressStep(t, a[1], a[2], false);
	alm(t, a[0], almOperand(a[0], readData(address)), a[3]);
}

// The whole accumulators and p only go with the operations that take 40 bits.
static bool almWide(struct Teak* t, int op) {
	if (op == ALM_OR || op == ALM_AND || op == ALM_XOR || op == ALM_ADD || op == ALM_CMP || op == ALM_SUB) {
		return true;
	}
	t->bad = 1;
	return false;
}

OP(opAlmRegister) {
	UNUSED_E;
	int const op = a[0], name = a[1];
	uint64_t value;
	if (name == R_P) {
		if (!almWide(t, op)) {
			return;
		}
		value = product(t, 0);
	} else if (name == R_A0 || name == R_A1) {
		if (!almWide(t, op)) {
			return;
		}
		value = acc(t, name);
	} else {
		value = almOperand(op, readRegister(t, name, false));
	}
	alm(t, op, value, a[2]);
}

OP(opAlmR6) {
	UNUSED_E;
	alm(t, a[0], almOperand(a[0], t->r[6]), a[1]);
}

OP(opAluMem16) {
	alm(t, a[0], almOperand(a[0], readData(e)), a[1]);
}

OP(opAluR7Imm16) {
	alm(t, a[0], almOperand(a[0], r7Read(t, e)), a[1]);
}

OP(opAluImm16) {
	alm(t, a[0], almOperand(a[0], e), a[1]);
}

// and with an 8-bit immediate leaves bits 8-15 alone.
OP(opAluImm8) {
	UNUSED_E;
	int const op = a[0], dest = a[2];
	uint64_t const keep = acc(t, dest) & 0xFF00;
	alm(t, op, almOperand(op, a[1]), dest);
	if (op == ALM_AND) {
		setAcc(t, dest, keep | (acc(t, dest) & ~(uint64_t) 0xFF00));
	}
}

OP(opAluR7Imm7) {
	UNUSED_E;
	alm(t, a[0], almOperand(a[0], r7Read(t, a[1])), a[2]);
}

// or of two accumulators into a third.
OP(opOr) {
	UNUSED_E;
	setAccFlags(t, a[2], acc(t, a[0]) | acc(t, a[1]));
}

// ---- ALB: set, rst, chng, addv, tst0, tst1, cmpv, subv on a 16-bit operand ----

enum { ALB_SET, ALB_RST, ALB_CHNG, ALB_ADDV, ALB_TST0, ALB_TST1, ALB_CMPV, ALB_SUBV };

static uint16_t alb(struct Teak* t, int op, uint16_t a, uint16_t b) {
	uint16_t result;
	switch (op) {
	case ALB_SET:
		result = a | b;
		t->f.fm = result >> 15;
		break;
	case ALB_RST:
		result = (uint16_t) (~a & b);
		t->f.fm = result >> 15;
		break;
	case ALB_CHNG:
		result = a ^ b;
		t->f.fm = result >> 15;
		break;
	case ALB_ADDV: {
		uint32_t const r = (uint32_t) a + b;
		t->f.fc0 = (r >> 16) != 0;
		t->f.fm = (uint16_t) (((uint32_t) sx(b, 16) + (uint32_t) sx(a, 16)) >> 31);
		result = (uint16_t) r;
		break;
	}
	case ALB_TST0:
		result = (a & b) != 0;
		break;
	case ALB_TST1:
		result = (uint16_t) ((a & ~b) & 0xFFFF) != 0;
		break;
	default: {
		uint32_t const r = (uint32_t) b - a;
		t->f.fc0 = (r >> 16) != 0;
		t->f.fm = (uint16_t) (((uint32_t) sx(b, 16) - (uint32_t) sx(a, 16)) >> 31);
		result = (uint16_t) r;
	}
	}
	t->f.fz = result == 0;
	return result;
}

static bool albWrites(int op) {
	return op != ALB_TST0 && op != ALB_TST1 && op != ALB_CMPV;
}

OP(opAlbMem8) {
	uint16_t const address = pageAddress(t, a[1]);
	uint16_t const result = alb(t, a[0], e, readData(address));
	if (albWrites(a[0])) {
		writeData(address, result);
	}
}

OP(opAlbRn) {
	uint16_t const address = rnAddressStep(t, a[1], a[2], false);
	uint16_t const result = alb(t, a[0], e, readData(address));
	if (albWrites(a[0])) {
		writeData(address, result);
	}
}

OP(opAlbRegister) {
	int const op = a[0], name = a[1];
	uint16_t value;
	if (name == R_P) {
		value = (uint16_t) (product(t, 0) >> 16);
	} else if (name == R_A0 || name == R_A1) {
		t->bad = 1;
		return;
	} else {
		value = readRegister(t, name, false);
	}
	uint16_t const result = alb(t, op, e, value);
	if (!albWrites(op)) {
		return;
	}
	// An accumulator's half takes the result without touching the flags or the rest.
	if (name < R_R0 && (name & 3) == PART_LOW) {
		t->acc[name >> 2] = (t->acc[name >> 2] & ~(uint64_t) 0xFFFF) | result;
	} else if (name < R_R0 && (name & 3) == PART_HIGH) {
		t->acc[name >> 2] = (t->acc[name >> 2] & ~(uint64_t) 0xFFFF0000u) | ((uint64_t) result << 16);
	} else {
		writeRegister(t, name, result);
	}
}

OP(opAlbR6) {
	uint16_t const result = alb(t, a[0], e, t->r[6]);
	if (albWrites(a[0])) {
		t->r[6] = result;
	}
}

OP(opAlbSttMod) {
	uint16_t const result = alb(t, a[0], e, readRegister(t, a[1], false));
	if (albWrites(a[0])) {
		writeRegister(t, a[1], result);
	}
}

// ---- Adds and subtracts between accumulators and products ----

// dest ± an accumulator (a[0]) into dest (a[1]); a[2] says subtract.
OP(opAddAcc) {
	UNUSED_E;
	setAccSat(t, a[1], addSub(t, acc(t, a[1]), acc(t, a[0]), a[2]));
}

// dest ± p (a[0] is which) into dest (a[1]); a[2] says subtract.
OP(opAddProduct) {
	UNUSED_E;
	setAccSat(t, a[1], addSub(t, acc(t, a[1]), product(t, a[0]), a[2]));
}

// The multiply-accumulate families' fixed choices, packed into one constant: which of x0, y0, x1,
// y1 are signed, the sum's base, whether each product is subtracted and whether it's taken shifted
// down 16 (aligned), and for the memory forms whether each address steps without modulo.
#define MF_X0S 0x1
#define MF_Y0S 0x2
#define MF_X1S 0x4
#define MF_Y1S 0x8
#define MF_BASE(b) ((b) << 4)
#define MF_SUB0 0x40
#define MF_ALIGN0 0x80
#define MF_SUB1 0x100
#define MF_ALIGN1 0x200
#define MF_DMODI 0x400
#define MF_DMODJ 0x800

static void flagSum(struct Teak* t, int name, uint16_t flags) {
	productSum(t, (flags >> 4) & 3, name, flags & MF_SUB0, flags & MF_ALIGN0, flags & MF_SUB1, flags & MF_ALIGN1);
}

static void flagMultiply(struct Teak* t, uint16_t flags) {
	multiply(t, 0, flags & MF_X0S, flags & MF_Y0S);
	multiply(t, 1, flags & MF_X1S, flags & MF_Y1S);
}

// app: the products summed into an accumulator.
OP(opApp) {
	UNUSED_E;
	flagSum(t, a[0], a[1]);
}

// add/sub pairs: the high halves from the j and i words, the low from the words beside them.
// a[3]: bit 1 subtracts the high halves, bit 0 the low.
OP(opPairSum) {
	UNUSED_E;
	int const ui = arpUnitI(t, a[0]), uj = arpUnitJ(t, a[0]);
	int const oi = arpOffsetI(t, a[1]), oj = arpOffsetJ(t, a[2]);
	uint16_t const i = rnAddressStep(t, ui, arpStepI(t, a[1]), false);
	uint16_t const j = rnAddressStep(t, uj, arpStepJ(t, a[2]), false);
	uint64_t const hi = sx(readData(i), 16), hj = sx(readData(j), 16);
	uint64_t const high = (a[4] & 2) ? hj - hi : hj + hi;
	uint16_t const li = readData(offsetAddress(t, ui, i, oi, false)), lj = readData(offsetAddress(t, uj, j, oj, false));
	uint16_t const low = (uint16_t) ((a[4] & 1) ? lj - li : lj + li);
	setAcc(t, a[3], (high << 16) | low);
}

// add_sub_sv (a[3] = 0) and sub_add_sv (1): a word and the one beside it against sv.
OP(opSvPair) {
	UNUSED_E;
	int const unit = arUnit(t, a[0]);
	int const offset = arOffset(t, a[1]);
	uint16_t const address = rnAddressStep(t, unit, arStep(t, a[1]), false);
	uint64_t const word = sx(readData(address), 16), sv = sx(t->sv, 16);
	uint16_t const beside = readData(offsetAddress(t, unit, address, offset, false));
	uint64_t const high = a[3] ? word - sv : word + sv;
	uint16_t const low = (uint16_t) (a[3] ? beside + t->sv : beside - t->sv);
	setAcc(t, a[2], (high << 16) | low);
}

// sub_add with sv from one of the arp pair's words, then sv loaded from the other. a[4]: 0 sums the
// i word and loads j's, 1 the other way.
OP(opSvPairLoad) {
	UNUSED_E;
	int const ui = arpUnitI(t, a[0]), uj = arpUnitJ(t, a[0]);
	uint16_t const i = rnAddressStep(t, ui, arpStepI(t, a[1]), false);
	uint16_t const j = rnAddressStep(t, uj, arpStepJ(t, a[2]), false);
	bool const fromJ = a[4];
	int const unit = fromJ ? uj : ui;
	uint16_t const at = fromJ ? j : i;
	int const offset = fromJ ? arpOffsetJ(t, a[2]) : arpOffsetI(t, a[1]);
	uint64_t const high = sx(readData(at), 16) - sx(t->sv, 16);
	uint16_t const low = (uint16_t) (readData(offsetAddress(t, unit, at, offset, false)) + t->sv);
	setAcc(t, a[3], (high << 16) | low);
	t->sv = readData(fromJ ? i : j);
}

// add_sub with sv on one of the arp pair's words, the accumulator's old low half stored to the other.
OP(opSvPairStore) {
	UNUSED_E;
	int const ui = arpUnitI(t, a[0]), uj = arpUnitJ(t, a[0]);
	uint16_t const i = rnAddressStep(t, ui, arpStepI(t, a[1]), false);
	uint16_t const j = rnAddressStep(t, uj, arpStepJ(t, a[2]), false);
	bool const fromJ = a[4];
	int const unit = fromJ ? uj : ui;
	uint16_t const at = fromJ ? j : i;
	int const offset = fromJ ? arpOffsetJ(t, a[2]) : arpOffsetI(t, a[1]);
	uint64_t const high = sx(readData(at), 16) + sx(t->sv, 16);
	uint16_t const low = (uint16_t) (readData(offsetAddress(t, unit, at, offset, false)) - t->sv);
	uint16_t const old = (uint16_t) accOut(t, a[3], false);
	setAcc(t, a[3], (high << 16) | low);
	writeData(fromJ ? i : j, old);
}

// ---- Multiplication ----

enum { MUL_MPY, MUL_MPYSU, MUL_MAC, MUL_MACUS, MUL_MAA, MUL_MACUU, MUL_MACSU, MUL_MAASU };

// Accumulates the last product (shifted down 16 for maa) unless the operation only multiplies, then
// multiplies x0 by y0 with the operation's signs.
static void mulOp(struct Teak* t, int op, int dest) {
	if (op != MUL_MPY && op != MUL_MPYSU) {
		uint64_t p = product(t, 0);
		if (op == MUL_MAA || op == MUL_MAASU) {
			p = sx(p >> 16, 24);
		}
		setAccSat(t, dest, addSub(t, acc(t, dest), p, false));
	}
	static const bool signX[8] = { true, false, true, true, true, false, false, false };
	static const bool signY[8] = { true, true, true, false, true, false, true, true };
	multiply(t, 0, signX[op], signY[op]);
}

OP(opMulRnImm) {
	t->y[0] = readData(rnAddressStep(t, a[1], a[2], false));
	t->x[0] = e;
	mulOp(t, a[0], a[3]);
}

OP(opMulY0Rn) {
	UNUSED_E;
	t->x[0] = readData(rnAddressStep(t, a[1], a[2], false));
	mulOp(t, a[0], a[3]);
}

OP(opMulY0Register) {
	UNUSED_E;
	t->x[0] = readRegister(t, a[1], false);
	mulOp(t, a[0], a[2]);
}

OP(opMulR45) {
	UNUSED_E;
	uint16_t const y = rnAddressStep(t, a[1], a[2], false);
	uint16_t const x = rnAddressStep(t, a[3], a[4], false);
	t->y[0] = readData(y);
	t->x[0] = readData(x);
	mulOp(t, a[0], a[5]);
}

OP(opMulY0R6) {
	UNUSED_E;
	t->x[0] = t->r[6];
	mulOp(t, a[0], a[1]);
}

OP(opMulY0Mem8) {
	UNUSED_E;
	t->x[0] = pageRead(t, a[1]);
	mulOp(t, a[0], a[2]);
}

OP(opMpyi) {
	UNUSED_E;
	t->x[0] = a[0];
	multiply(t, 0, true, true);
}

OP(opMsuR45) {
	UNUSED_E;
	uint16_t const y = rnAddressStep(t, a[0], a[1], false);
	uint16_t const x = rnAddressStep(t, a[2], a[3], false);
	setAccSat(t, a[4], addSub(t, acc(t, a[4]), product(t, 0), true));
	t->y[0] = readData(y);
	t->x[0] = readData(x);
	multiply(t, 0, true, true);
}

OP(opMsuRnImm) {
	uint16_t const y = rnAddressStep(t, a[0], a[1], false);
	setAccSat(t, a[2], addSub(t, acc(t, a[2]), product(t, 0), true));
	t->y[0] = readData(y);
	t->x[0] = e;
	multiply(t, 0, true, true);
}

OP(opMsusu) {
	UNUSED_E;
	uint16_t const x = rnAddressStep(t, arUnit(t, a[0]), arStep(t, a[1]), false);
	setAccSat(t, a[2], addSub(t, acc(t, a[2]), product(t, 0), true));
	t->x[0] = readData(x);
	multiply(t, 0, false, true);
}

OP(opMacX1To0) {
	UNUSED_E;
	setAccSat(t, a[0], addSub(t, acc(t, a[0]), product(t, 0), false));
	t->x[0] = t->x[1];
	multiply(t, 0, true, true);
}

OP(opMac1) {
	UNUSED_E;
	uint16_t const i = rnAddressStep(t, arpUnitI(t, a[0]), arpStepI(t, a[1]), false);
	uint16_t const j = rnAddressStep(t, arpUnitJ(t, a[0]), arpStepJ(t, a[2]), false);
	setAccSat(t, a[3], addSub(t, acc(t, a[3]), product(t, 1), false));
	t->x[1] = readData(i);
	t->y[1] = readData(j);
	multiply(t, 1, true, true);
}

// ---- moda: one-accumulator operations, taken when the condition holds ----

enum { MODA_SHR, MODA_SHR4, MODA_SHL, MODA_SHL4, MODA_ROR, MODA_ROL, MODA_CLR, MODA_RESERVED, MODA_NOT, MODA_NEG, MODA_RND, MODA_PACR, MODA_CLRR, MODA_INC, MODA_DEC, MODA_COPY };

static void moda(struct Teak* t, int op, int name, int cond) {
	if (!condition(t, cond)) {
		return;
	}
	uint64_t const value = acc(t, name);
	switch (op) {
	case MODA_SHR:
		shift40(t, value, 0xFFFF, name);
		break;
	case MODA_SHR4:
		shift40(t, value, 0xFFFC, name);
		break;
	case MODA_SHL:
		shift40(t, value, 1, name);
		break;
	case MODA_SHL4:
		shift40(t, value, 4, name);
		break;
	case MODA_ROR: {
		uint64_t v = value & 0xFFFFFFFFFFu;
		uint16_t const carry = t->f.fc0;
		t->f.fc0 = v & 1;
		v = (v >> 1) | ((uint64_t) carry << 39);
		setAccFlags(t, name, sx(v, 40));
		break;
	}
	case MODA_ROL: {
		uint16_t const carry = t->f.fc0;
		t->f.fc0 = (value >> 39) & 1;
		setAccFlags(t, name, sx((value << 1) | carry, 40));
		break;
	}
	case MODA_CLR:
		setAccSat(t, name, 0);
		break;
	case MODA_NOT:
		setAccFlags(t, name, ~value);
		break;
	case MODA_NEG:
		t->f.fc0 = value != 0;
		t->f.fv = value == 0xFFFFFF8000000000u;
		t->f.fvl |= t->f.fv;
		setAccSat(t, name, sx(~value + 1, 40));
		break;
	case MODA_RND:
		setAccSat(t, name, addSub(t, value, 0x8000, false));
		break;
	case MODA_PACR:
		setAccSat(t, name, addSub(t, product(t, 0), 0x8000, false));
		break;
	case MODA_CLRR:
		setAccSat(t, name, 0x8000);
		break;
	case MODA_INC:
		setAccSat(t, name, addSub(t, value, 1, false));
		break;
	case MODA_DEC:
		setAccSat(t, name, addSub(t, value, 1, true));
		break;
	case MODA_COPY:
		setAccSat(t, name, acc(t, otherAcc(name)));
		break;
	default:
		t->bad = 1;
	}
}

OP(opModa4) {
	UNUSED_E;
	moda(t, a[0], a[1], a[2]);
}

// moda3's last operation is clrr.
OP(opModa3) {
	UNUSED_E;
	moda(t, a[0] == 7 ? MODA_CLRR : a[0], a[1], a[2]);
}

OP(opPacr1) {
	UNUSED_E;
	setAccSat(t, a[0], addSub(t, product(t, 1), 0x8000, false));
}

// clr and clrr name two accumulators, but some pairs stand for others.
static void clearPair(struct Teak* t, int first, int second, uint64_t value) {
	if (first == R_B0) {
		second = R_B1;
	} else if (first == R_B1) {
		second = R_B0;
	} else if (first == R_A0) {
		if (second == R_A0) {
			second = R_A1;
		}
	} else {
		second = second == R_B1 ? R_B1 : R_B0;
	}
	setAccSat(t, first, value);
	setAccSat(t, second, value);
}

OP(opClr) {
	UNUSED_E;
	clearPair(t, a[0], a[1], 0);
}

OP(opClrr) {
	UNUSED_E;
	clearPair(t, a[0], a[1], 0x8000);
}

// ---- Block repeats ----

OP(opBkrepImm) {
	blockRepeat(t, a[0], e | (t->pc & 0x30000));
}

OP(opBkrepRegister) {
	blockRepeat(t, readRegister(t, a[0], false), e | ((uint32_t) a[1] << 16));
}

OP(opBkrepR6) {
	blockRepeat(t, t->r[6], e | ((uint32_t) a[0] << 16));
}

OP(opBkrepRestore) {
	UNUSED_E;
	loopRestore(t, &t->r[arUnit(t, a[0])]);
}

OP(opBkrepRestoreSp) {
	UNUSED_A;
	UNUSED_E;
	loopRestore(t, &t->sp);
}

OP(opBkrepStore) {
	UNUSED_E;
	loopStore(t, &t->r[arUnit(t, a[0])]);
}

OP(opBkrepStoreSp) {
	UNUSED_A;
	UNUSED_E;
	loopStore(t, &t->sp);
}

OP(opBreak) {
	UNUSED_A;
	UNUSED_E;
	if (!t->lp) {
		t->bad = 1;
		return;
	}
	--t->bcn;
	t->lp = t->bcn != 0;
}

// ---- Banks ----

OP(opBanke) {
	UNUSED_E;
	uint16_t const flags = a[0];
	if (flags & 1) {
		swapWords(&t->stepi, &t->stepib);
		swapWords(&t->modi, &t->modib);
		if (t->mode.stp16) {
			swapWords(&t->stepi0, &t->stepi0b);
		}
	}
	if (flags & 2) {
		swapWords(&t->r[4], &t->r4b);
	}
	if (flags & 4) {
		swapWords(&t->r[1], &t->r1b);
	}
	if (flags & 8) {
		swapWords(&t->r[0], &t->r0b);
	}
	if (flags & 16) {
		swapWords(&t->r[7], &t->r7b);
	}
	if (flags & 32) {
		swapWords(&t->stepj, &t->stepjb);
		swapWords(&t->modj, &t->modjb);
		if (t->mode.stp16) {
			swapWords(&t->stepj0, &t->stepj0b);
		}
	}
}

OP(opBankrAll) {
	UNUSED_A;
	UNUSED_E;
	swapAllAr(t);
}

OP(opBankrAr) {
	UNUSED_E;
	swapAr(t, a[0]);
}

OP(opBankrArArp) {
	UNUSED_E;
	swapAr(t, a[0]);
	swapArp(t, a[1]);
}

OP(opBankrArp) {
	UNUSED_E;
	swapArp(t, a[0]);
}

// bitrev: a[1] 0 leaves br, 1 clears it, 2 sets it.
OP(opBitrev) {
	UNUSED_E;
	t->r[a[0]] = bitReverse(t->r[a[0]]);
	if (a[1]) {
		t->mode.br[a[0]] = a[1] == 2;
	}
}

// ---- Branches, calls and returns ----

OP(opBr) {
	if (condition(t, a[1])) {
		t->pc = e | ((uint32_t) a[0] << 16);
	}
}

OP(opBrr) {
	UNUSED_E;
	if (condition(t, a[1])) {
		t->pc = (t->pc + (uint32_t) sx(a[0], 7)) & 0x3FFFF;
		if (sx(a[0], 7) == (uint64_t) -1) {
			t->idle = 1;
		}
	}
}

OP(opCall) {
	if (condition(t, a[1])) {
		pushPc(t);
		t->pc = e | ((uint32_t) a[0] << 16);
	}
}

OP(opCallaAxl) {
	UNUSED_E;
	pushPc(t);
	t->pc = readRegister(t, a[0], false);
}

OP(opCallaAx) {
	UNUSED_E;
	pushPc(t);
	t->pc = (uint32_t) (acc(t, a[0]) & 0x3FFFF);
}

OP(opCallr) {
	UNUSED_E;
	if (condition(t, a[1])) {
		pushPc(t);
		t->pc = (t->pc + (uint32_t) sx(a[0], 7)) & 0x3FFFF;
	}
}

OP(opCntxS) {
	UNUSED_A;
	UNUSED_E;
	contextStore(t);
}

OP(opCntxR) {
	UNUSED_A;
	UNUSED_E;
	contextRestore(t);
}

OP(opRet) {
	UNUSED_E;
	if (condition(t, a[0])) {
		popPc(t);
	}
}

OP(opReti) {
	UNUSED_E;
	if (condition(t, a[0])) {
		popPc(t);
		t->ie = 1;
	}
}

OP(opRetic) {
	UNUSED_E;
	if (condition(t, a[0])) {
		popPc(t);
		t->ie = 1;
		contextRestore(t);
	}
}

OP(opRets) {
	UNUSED_E;
	popPc(t);
	t->sp = (uint16_t) (t->sp + a[0]);
}

// ---- Loads of modes ----

OP(opLoadPs) {
	UNUSED_E;
	t->mode.ps[0] = a[0];
}

OP(opLoadStepi) {
	UNUSED_E;
	t->stepi = a[0] & 0x7F;
}

OP(opLoadStepj) {
	UNUSED_E;
	t->stepj = a[0] & 0x7F;
}

OP(opLoadPage) {
	UNUSED_E;
	t->mode.page = a[0];
}

OP(opLoadModi) {
	UNUSED_E;
	t->modi = a[0];
}

OP(opLoadModj) {
	UNUSED_E;
	t->modj = a[0];
}

OP(opLoadMovpd) {
	UNUSED_E;
	t->mode.pcmhi = a[0];
}

OP(opLoadPs01) {
	UNUSED_E;
	t->mode.ps[0] = a[0] & 3;
	t->mode.ps[1] = a[0] >> 2;
}

// ---- The stack ----

OP(opPushImm) {
	UNUSED_A;
	push(t, e);
}

OP(opPushRegister) {
	UNUSED_E;
	push(t, readRegister(t, a[0], true));
}

OP(opPushAbe) {
	UNUSED_E;
	push(t, (uint16_t) (accOut(t, a[0], true) >> 32));
}

OP(opPushPlain) {
	UNUSED_E;
	push(t, readRegister(t, a[0], false));
}

// push of a word that isn't a named register: a[0] picks prpage, r6, repc, x0, x1 or y1.
enum { WORD_PRPAGE, WORD_R6, WORD_REPC, WORD_X0, WORD_X1, WORD_Y1 };

static uint16_t* word(struct Teak* t, int which) {
	switch (which) {
	case WORD_PRPAGE:
		return &t->prpage;
	case WORD_R6:
		return &t->r[6];
	case WORD_REPC:
		return &t->repc;
	case WORD_X0:
		return &t->x[0];
	case WORD_X1:
		return &t->x[1];
	default:
		return &t->y[1];
	}
}

OP(opPushWord) {
	UNUSED_E;
	push(t, *word(t, a[0]));
}

OP(opPopWord) {
	UNUSED_E;
	*word(t, a[0]) = pop(t);
}

OP(opPushProduct) {
	UNUSED_E;
	uint32_t const value = (uint32_t) product(t, a[0]);
	push(t, (uint16_t) value);
	push(t, (uint16_t) (value >> 16));
}

OP(opPusha) {
	UNUSED_E;
	uint32_t const value = (uint32_t) accOut(t, a[0], true);
	push(t, (uint16_t) value);
	push(t, (uint16_t) (value >> 16));
}

OP(opPopRegister) {
	UNUSED_E;
	writeRegister(t, a[0], pop(t));
}

OP(opPopAbe) {
	UNUSED_E;
	uint64_t const high = sx(pop(t) & 0xFF, 8);
	setAccFlags(t, a[0], (acc(t, a[0]) & 0xFFFFFFFFu) | (high << 32));
}

OP(opPopProduct) {
	UNUSED_E;
	uint16_t const high = pop(t), low = pop(t);
	setProduct(t, a[0], (uint32_t) high << 16 | low);
}

OP(opPopa) {
	UNUSED_E;
	uint16_t const high = pop(t), low = pop(t);
	setAccFlags(t, a[0], sx((uint64_t) high << 16 | low, 32));
}

// ---- Repeats ----

static void repeat(struct Teak* t, uint16_t count) {
	t->repc = count;
	t->rep = 1;
}

OP(opRepImm) {
	UNUSED_E;
	repeat(t, a[0]);
}

OP(opRepRegister) {
	UNUSED_E;
	repeat(t, readRegister(t, a[0], false));
}

OP(opRepR6) {
	UNUSED_A;
	UNUSED_E;
	repeat(t, t->r[6]);
}

// ---- Shifts ----

OP(opShfc) {
	UNUSED_E;
	if (condition(t, a[2])) {
		shift40(t, acc(t, a[0]), t->sv, a[1]);
	}
}

OP(opShfi) {
	UNUSED_E;
	shift40(t, acc(t, a[0]), a[2], a[1]);
}

// ---- Bit tests ----

OP(opTst4b) {
	UNUSED_E;
	uint16_t const value = readData(rnAddressStep(t, arUnit(t, a[0]), arStep(t, a[1]), false));
	uint64_t const bit = acc(t, R_A0) & 0xF;
	t->f.fz = t->f.fc0 = (value >> bit) & 1;
}

// tst4b with a shift of a0 by sv into an accumulator alongside; only the carries show it.
OP(opTst4bShift) {
	UNUSED_E;
	uint64_t const a0 = acc(t, R_A0);
	uint64_t const bit = a0 & 0xF;
	struct TeakFlags const keep = t->f;
	shift40(t, a0, t->sv, a[2]);
	t->f.fc1 = t->f.fc0;
	t->f.fv = keep.fv;
	t->f.fvl = keep.fvl;
	t->f.fm = keep.fm;
	t->f.fn = keep.fn;
	t->f.fe = keep.fe;
	uint16_t const value = readData(rnAddressStep(t, arUnit(t, a[0]), arStep(t, a[1]), false));
	t->f.fz = t->f.fc0 = (value >> bit) & 1;
}

OP(opTstbMem8) {
	UNUSED_E;
	t->f.fz = (pageRead(t, a[0]) >> a[1]) & 1;
}

OP(opTstbRn) {
	UNUSED_E;
	t->f.fz = (readData(rnAddressStep(t, a[0], a[1], false)) >> a[2]) & 1;
}

OP(opTstbRegister) {
	UNUSED_E;
	t->f.fz = (readRegister(t, a[0], false) >> a[1]) & 1;
}

OP(opTstbR6) {
	UNUSED_E;
	t->f.fz = (t->r[6] >> a[0]) & 1;
}

// The bit number is the second word's low four bits.
OP(opTstbSttMod) {
	t->f.fz = (readRegister(t, a[0], false) >> (e & 15)) & 1;
}

OP(opAnd) {
	UNUSED_E;
	setAccFlags(t, a[2], acc(t, a[0]) & acc(t, a[1]));
}

OP(opDint) {
	UNUSED_A;
	UNUSED_E;
	t->ie = 0;
}

OP(opEint) {
	UNUSED_A;
	UNUSED_E;
	t->ie = 1;
}

// ---- exp: the count of redundant sign bits, minus 8, into sv ----

static uint16_t signBits(uint64_t value) {
	uint64_t const sign = (value >> 39) & 1;
	uint16_t count = 0;
	for (int bit = 38; bit >= 0; --bit) {
		if (((value >> bit) & 1) != sign) {
			break;
		}
		++count;
	}
	return (uint16_t) (count - 8);
}

// a[1] is the accumulator that also takes sv, or R_NONE.
static void expDone(struct Teak* t, uint64_t value, int store) {
	t->sv = signBits(value);
	if (store != R_NONE) {
		setAcc(t, store, sx(t->sv, 16));
	}
}

OP(opExpAcc) {
	UNUSED_E;
	expDone(t, acc(t, a[0]), a[1]);
}

OP(opExpRn) {
	UNUSED_E;
	uint16_t const address = rnAddressStep(t, a[0], a[1], false);
	expDone(t, sx((uint64_t) readData(address) << 16, 32), a[2]);
}

OP(opExpRegister) {
	UNUSED_E;
	int const name = a[0];
	uint64_t const value = (name == R_A0 || name == R_A1) ? acc(t, name) : sx((uint64_t) readRegister(t, name, false) << 16, 32);
	expDone(t, value, a[1]);
}

OP(opExpR6) {
	UNUSED_E;
	expDone(t, sx((uint64_t) t->r[6] << 16, 32), a[0]);
}

// ---- modr: stepping address registers ----

// a[2]: 1 steps without modulo.
OP(opModr) {
	UNUSED_E;
	rnStep(t, a[0], a[1], a[2]);
	t->f.fr = t->r[a[0]] == 0;
}

// An arp pair stepped; a[3] bit 0 steps i without modulo, bit 1 j.
OP(opModrPair) {
	UNUSED_E;
	rnStep(t, arpUnitI(t, a[0]), arpStepI(t, a[1]), a[3] & 1);
	rnStep(t, arpUnitJ(t, a[0]), arpStepJ(t, a[2]), a[3] & 2);
}

// ---- Moves ----

// Register to register through the 16-bit bus, saturating an accumulator half moved out.
OP(opMov) {
	UNUSED_E;
	writeRegister(t, a[1], readRegister(t, a[0], true));
}

// The same without saturation (the ar/arp/stt/mod registers, and old-style r and y0 sources).
OP(opMovPlain) {
	UNUSED_E;
	writeRegister(t, a[1], readRegister(t, a[0], false));
}

OP(opMovAcc) {
	UNUSED_E;
	setAccSat(t, a[1], acc(t, a[0]));
}

// Register to a b accumulator: p and a0/a1 move whole.
OP(opMovRegisterBx) {
	UNUSED_E;
	int const name = a[0];
	if (name == R_P) {
		setAccSat(t, a[1], product(t, 0));
	} else if (name == R_A0 || name == R_A1) {
		setAccSat(t, a[1], acc(t, name));
	} else {
		writeRegister(t, a[1], readRegister(t, name, true));
	}
}

// Register to register (raw fields): p goes whole to a0 or a1 by the destination field's low bit, pc
// whole to a0/a1 and its low half elsewhere.
OP(opMovRegisterRegister) {
	UNUSED_E;
	int const from = opRegister[a[0]], to = opRegister[a[1]];
	if (from == R_P) {
		setAccSat(t, (a[1] & 1) ? R_A1 : R_A0, product(t, 0));
	} else if (from == R_PC) {
		if (to == R_A0 || to == R_A1) {
			setAccSat(t, to, t->pc);
		} else {
			writeRegister(t, to, (uint16_t) t->pc);
		}
	} else {
		writeRegister(t, to, readRegister(t, from, true));
	}
}

// Words that aren't named registers: a[0] picks one (word()), a[1] is the register.
OP(opMovWordTo) {
	UNUSED_E;
	writeRegister(t, a[1], *word(t, a[0]));
}

OP(opMovToWord) {
	UNUSED_E;
	*word(t, a[0]) = readRegister(t, a[1], true);
}

OP(opMovImmWord) {
	UNUSED_A;
	*word(t, a[0]) = e;
}

OP(opMovX0) {
	UNUSED_E;
	t->x[0] = readRegister(t, a[0], true);
}

OP(opMovX1) {
	UNUSED_E;
	t->x[1] = readRegister(t, a[0], true);
}

OP(opMovY1) {
	UNUSED_E;
	t->y[1] = readRegister(t, a[0], true);
}

OP(opMovToMem8) {
	UNUSED_E;
	writeData(pageAddress(t, a[1]), readRegister(t, a[0], true));
}

OP(opMovPlainToMem8) {
	UNUSED_E;
	writeData(pageAddress(t, a[1]), readRegister(t, a[0], false));
}

OP(opMovToMem16) {
	writeData(e, readRegister(t, a[0], true));
}

OP(opMovToR7Imm16) {
	writeData((uint16_t) (t->r[7] + e), readRegister(t, a[0], true));
}

OP(opMovPlainToR7Imm16) {
	writeData((uint16_t) (t->r[7] + e), readRegister(t, a[0], false));
}

OP(opMovToR7Imm7) {
	UNUSED_E;
	writeData((uint16_t) (t->r[7] + a[1]), readRegister(t, a[0], true));
}

OP(opMovMem16) {
	writeRegister(t, a[0], readData(e));
}

OP(opMovMem8) {
	UNUSED_E;
	writeRegister(t, a[1], pageRead(t, a[0]));
}

// mov to an a accumulator's high half that keeps the extension... clears bits 32 up? It keeps
// bits 32-63, takes the word into 16-31 and clears 0-15.
OP(opMovEu) {
	UNUSED_E;
	uint16_t const value = pageRead(t, a[0]);
	setAccFlags(t, a[1], (acc(t, a[1]) & 0xFFFFFFFF00000000u) | ((uint64_t) value << 16));
}

OP(opMovSvMem8) {
	UNUSED_E;
	t->sv = pageRead(t, a[0]);
}

OP(opMovSvToMem8) {
	UNUSED_E;
	writeData(pageAddress(t, a[0]), t->sv);
}

OP(opMovIcrTo) {
	UNUSED_E;
	writeRegister(t, a[0], teakGet(t, TEAK_ICR));
}

OP(opMovImm16) {
	writeRegister(t, a[0], e);
}

OP(opMovIcrImm) {
	UNUSED_E;
	teakSet(t, TEAK_ICR, (uint16_t) ((teakGet(t, TEAK_ICR) & ~0x1F) | a[0]));
}

OP(opMovIcr) {
	UNUSED_E;
	teakSet(t, TEAK_ICR, readRegister(t, a[0], true));
}

// An immediate in the operand field (sign-extended by the table where it's signed) to a register.
OP(opMovImm) {
	UNUSED_E;
	writeRegister(t, a[1], a[0]);
}

OP(opMovSvImm) {
	UNUSED_E;
	t->sv = a[0];
}

OP(opMovR7Imm16) {
	writeRegister(t, a[0], r7Read(t, e));
}

OP(opMovR7Imm7) {
	UNUSED_E;
	writeRegister(t, a[1], r7Read(t, a[0]));
}

OP(opMovRn) {
	UNUSED_E;
	uint16_t const address = rnAddressStep(t, a[0], a[1], false);
	writeRegister(t, a[2], readData(address));
}

OP(opMovToRn) {
	UNUSED_E;
	uint16_t const value = readRegister(t, a[0], true);
	writeData(rnAddressStep(t, a[1], a[2], false), value);
}

OP(opMovMemSp) {
	UNUSED_E;
	writeRegister(t, a[0], readData(t->sp));
}

OP(opMovMixpTo) {
	UNUSED_E;
	writeRegister(t, a[0], t->mixp);
}

OP(opMovMixp) {
	UNUSED_E;
	t->mixp = readRegister(t, a[0], true);
}

OP(opMovStepi0) {
	UNUSED_A;
	t->stepi0 = e;
}

OP(opMovStepj0) {
	UNUSED_A;
	t->stepj0 = e;
}

OP(opMovPrpageImm) {
	UNUSED_E;
	t->prpage = a[0];
}

OP(opMovA0hStep0) {
	UNUSED_E;
	uint16_t const value = readRegister(t, R_A0H, true);
	if (a[0]) {
		t->stepj0 = value;
	} else {
		t->stepi0 = value;
	}
}

OP(opMovStep0A0h) {
	UNUSED_E;
	writeRegister(t, R_A0H, a[0] ? t->stepj0 : t->stepi0);
}

OP(opMovPrpage) {
	UNUSED_E;
	t->prpage = (uint16_t) (acc(t, a[0]) & 0xF);
}

OP(opMovRepcArTo) {
	UNUSED_E;
	writeData(rnAddressStep(t, arUnit(t, a[0]), arStep(t, a[1]), false), t->repc);
}

OP(opMovToAr) {
	UNUSED_E;
	uint16_t const address = rnAddressStep(t, arUnit(t, a[1]), arStep(t, a[2]), false);
	writeData(address, readRegister(t, a[0], false));
}

OP(opMovRepcAr) {
	UNUSED_E;
	t->repc = readData(rnAddressStep(t, arUnit(t, a[0]), arStep(t, a[1]), false));
}

OP(opMovAr) {
	UNUSED_E;
	uint16_t const address = rnAddressStep(t, arUnit(t, a[0]), arStep(t, a[1]), false);
	writeRegister(t, a[2], readData(address));
}

OP(opMovRepcToR7Imm16) {
	UNUSED_A;
	writeData((uint16_t) (t->r[7] + e), t->repc);
}

OP(opMovRepcR7Imm16) {
	UNUSED_A;
	t->repc = r7Read(t, e);
}

OP(opMovPc) {
	UNUSED_E;
	t->pc = (uint32_t) (acc(t, a[0]) & 0x3FFFF);
}

OP(opMovMixpR6) {
	UNUSED_A;
	UNUSED_E;
	t->r[6] = t->mixp;
}

OP(opMovP0hTo) {
	UNUSED_E;
	writeRegister(t, a[0], (uint16_t) (product(t, 0) >> 16));
}

OP(opMovP0hR6) {
	UNUSED_A;
	UNUSED_E;
	t->r[6] = (uint16_t) (product(t, 0) >> 16);
}

OP(opMovP0) {
	UNUSED_E;
	setProduct(t, 0, (uint32_t) accOut(t, a[0], true));
}

OP(opMovP1To) {
	UNUSED_E;
	setAccSat(t, a[0], product(t, 1));
}

// A product's two halves to a word and the one beside it (high at the first). a[3]: 1 shifts it as
// read (mov2s), 0 moves p's 32 bits as stored.
OP(opMov2ProductTo) {
	UNUSED_E;
	uint32_t const value = a[3] ? (uint32_t) product(t, a[0]) : t->p[a[0]];
	int const unit = arUnit(t, a[1]);
	uint16_t const address = rnAddressStep(t, unit, arStep(t, a[2]), false);
	uint16_t const beside = offsetAddress(t, unit, address, arOffset(t, a[2]), false);
	writeData(beside, (uint16_t) value);
	writeData(address, (uint16_t) (value >> 16));
}

OP(opMov2Product) {
	UNUSED_E;
	int const unit = arUnit(t, a[0]);
	uint16_t const address = rnAddressStep(t, unit, arStep(t, a[1]), false);
	uint16_t const beside = offsetAddress(t, unit, address, arOffset(t, a[1]), false);
	uint16_t const low = readData(beside), high = readData(address);
	setProduct(t, a[2], (uint32_t) high << 16 | low);
}

OP(opMovaTo) {
	UNUSED_E;
	uint64_t const value = accOut(t, a[0], true);
	int const unit = arUnit(t, a[1]);
	uint16_t const address = rnAddressStep(t, unit, arStep(t, a[2]), false);
	uint16_t const beside = offsetAddress(t, unit, address, arOffset(t, a[2]), false);
	writeData(beside, (uint16_t) value);
	writeData(address, (uint16_t) (value >> 16));
}

OP(opMova) {
	UNUSED_E;
	int const unit = arUnit(t, a[0]);
	uint16_t const address = rnAddressStep(t, unit, arStep(t, a[1]), false);
	uint16_t const beside = offsetAddress(t, unit, address, arOffset(t, a[1]), false);
	uint16_t const low = readData(beside), high = readData(address);
	setAccSat(t, a[2], sx((uint64_t) high << 16 | low, 32));
}

OP(opMovR6Mixp) {
	UNUSED_A;
	UNUSED_E;
	t->mixp = t->r[6];
}

OP(opMovR6ToRn) {
	UNUSED_E;
	uint16_t const value = t->r[6];
	writeData(rnAddressStep(t, a[0], a[1], false), value);
}

OP(opMovR6Rn) {
	UNUSED_E;
	t->r[6] = readData(rnAddressStep(t, a[0], a[1], false));
}

OP(opMovR6MemSp) {
	UNUSED_A;
	UNUSED_E;
	t->r[6] = readData(t->sp);
}

// movs: a 16-bit word sign-extended and shifted by sv; movsi by an immediate.
OP(opMovsMem8) {
	UNUSED_E;
	shift40(t, sx(pageRead(t, a[0]), 16), t->sv, a[1]);
}

OP(opMovsRn) {
	UNUSED_E;
	uint16_t const address = rnAddressStep(t, a[0], a[1], false);
	shift40(t, sx(readData(address), 16), t->sv, a[2]);
}

OP(opMovsRegister) {
	UNUSED_E;
	shift40(t, sx(readRegister(t, a[0], false), 16), t->sv, a[1]);
}

OP(opMovsR6) {
	UNUSED_E;
	shift40(t, sx(t->r[6], 16), t->sv, a[0]);
}

OP(opMovsi) {
	UNUSED_E;
	shift40(t, sx(readRegister(t, a[0], false), 16), a[2], a[1]);
}

// Two moves at once: high halves (or y0) to a word and the one beside it.
OP(opMov2AxhY0) {
	UNUSED_E;
	uint16_t const u = (uint16_t) (accOut(t, a[0], false) >> 16), v = t->y[0];
	int const unit = arUnit(t, a[1]);
	uint16_t const address = rnAddressStep(t, unit, arStep(t, a[2]), false);
	uint16_t const beside = offsetAddress(t, unit, address, arOffset(t, a[2]), false);
	writeData(beside, v);
	writeData(address, u);
}

OP(opMov2Abh) {
	UNUSED_E;
	uint16_t const u = (uint16_t) (accOut(t, a[0], false) >> 16), v = (uint16_t) (accOut(t, a[1], false) >> 16);
	int const unit = arUnit(t, a[2]);
	uint16_t const address = rnAddressStep(t, unit, arStep(t, a[3]), false);
	uint16_t const beside = offsetAddress(t, unit, address, arOffset(t, a[3]), false);
	writeData(beside, v);
	writeData(address, u);
}

// An accumulator's halves to the arp pair's words: a[4] 0 puts the high half at i, 1 at j.
OP(opMov2AccToPair) {
	UNUSED_E;
	uint16_t const i = rnAddressStep(t, arpUnitI(t, a[1]), arpStepI(t, a[2]), false);
	uint16_t const j = rnAddressStep(t, arpUnitJ(t, a[1]), arpStepJ(t, a[3]), false);
	uint64_t const value = accOut(t, a[0], false);
	writeData(a[4] ? j : i, (uint16_t) (value >> 16));
	writeData(a[4] ? i : j, (uint16_t) value);
}

// The arp pair's words to an accumulator: a[4] 0 takes the high half from i, 1 from j.
OP(opMov2PairToAcc) {
	UNUSED_E;
	uint16_t const first = readData(rnAddressStep(t, arpUnitI(t, a[0]), arpStepI(t, a[1]), false));
	uint16_t const second = readData(rnAddressStep(t, arpUnitJ(t, a[0]), arpStepJ(t, a[2]), false));
	uint16_t const high = a[4] ? second : first, low = a[4] ? first : second;
	setAcc(t, a[3], sx((uint64_t) high << 16 | low, 32));
}

// exchange: an accumulator's high half stored to one of the pair's words and loaded from the other.
// a[4]: bit 0 stores to i (loads j), bit 1 rounds what's loaded.
OP(opExchange) {
	UNUSED_E;
	uint16_t const i = rnAddressStep(t, arpUnitI(t, a[1]), arpStepI(t, a[2]), false);
	uint16_t const j = rnAddressStep(t, arpUnitJ(t, a[1]), arpStepJ(t, a[3]), false);
	uint64_t const value = accOut(t, a[0], false);
	bool const toI = a[4] & 1;
	writeData(toI ? i : j, (uint16_t) (value >> 16));
	uint64_t const loaded = ((uint64_t) readData(toI ? j : i) << 16) | ((a[4] & 2) ? 0x8000 : 0);
	setAcc(t, a[0], sx(loaded, 32));
}

// ---- movr: moves with rounding ----

OP(opMovrAr) {
	UNUSED_E;
	uint16_t const value = readData(rnAddressStep(t, arUnit(t, a[0]), arStep(t, a[1]), false));
	setAccSat(t, a[2], addSub(t, sx((uint64_t) value << 16, 32), 0x8000, false));
}

static void roundWord(struct Teak* t, uint16_t value, int dest) {
	uint64_t const result = (uint64_t) value + 0x8000;
	t->f.fc0 = (uint16_t) (result >> 16);
	t->f.fv = 0;
	setAccSat(t, dest, result & 0xFFFF);
}

OP(opMovrRn) {
	UNUSED_E;
	roundWord(t, readData(rnAddressStep(t, a[0], a[1], false)), a[2]);
}

OP(opMovrRegister) {
	UNUSED_E;
	int const name = a[0];
	if (name == R_A0 || name == R_A1) {
		setAccSat(t, a[1], addSub(t, acc(t, name), 0x8000, false));
	} else if (name == R_P) {
		setAccSat(t, a[1], addSub(t, product(t, 0), 0x8000, false));
	} else {
		roundWord(t, readRegister(t, name, false), a[1]);
	}
}

OP(opMovrAcc) {
	UNUSED_E;
	setAccSat(t, a[1], addSub(t, acc(t, a[0]), 0x8000, false));
}

OP(opMovrR6) {
	UNUSED_E;
	roundWord(t, t->r[6], a[0]);
}

OP(opLim) {
	UNUSED_E;
	setAccFlags(t, a[1], saturate(t, acc(t, a[0]), true));
}

// ---- Viterbi ----

// a[0]: bit 0 clears vtr0, bit 1 vtr1.
OP(opVtrclr) {
	UNUSED_E;
	if (a[0] & 1) {
		t->vtr0 = 0;
	}
	if (a[0] & 2) {
		t->vtr1 = 0;
	}
}

// a[1]: 0 vtr0, 1 vtr1, 2 both packed.
OP(opVtrmov) {
	UNUSED_E;
	uint16_t const value = a[1] == 0 ? t->vtr0 : a[1] == 1 ? t->vtr1 : (uint16_t) ((t->vtr1 & 0xFF00) | (t->vtr0 >> 8));
	setAccSat(t, a[0], value);
}

static void vtrShift(struct Teak* t) {
	t->vtr0 = (uint16_t) ((t->vtr0 >> 1) | (t->f.fc0 << 15));
	t->vtr1 = (uint16_t) ((t->vtr1 >> 1) | (t->f.fc1 << 15));
}

OP(opVtrshr) {
	UNUSED_A;
	UNUSED_E;
	vtrShift(t);
}

// a[0]: bit 0 clears p0, bit 1 p1.
OP(opClrp) {
	UNUSED_E;
	if (a[0] & 1) {
		setProduct(t, 0, 0);
	}
	if (a[0] & 2) {
		setProduct(t, 1, 0);
	}
}

// ---- min and max, keeping r0 (stepped) in mixp when the other value wins ----
// a[2]: bit 0 min (else max), bit 1 strict, bit 2 compares with the word at r0 instead of the other
// accumulator.

OP(opMinMax) {
	UNUSED_E;
	int const name = a[0], kind = a[2];
	uint64_t const u = acc(t, name);
	uint64_t v;
	uint16_t r0;
	if (kind & 4) {
		r0 = rnStep(t, 0, a[1], false);
		v = sx(readData(rnAddress(t, 0, r0)), 16);
	} else {
		v = acc(t, otherAcc(name));
		r0 = rnStep(t, 0, a[1], false);
	}
	uint64_t const d = v - u;
	bool const negative = d >> 63;
	bool take;
	if (kind & 1) {
		take = (kind & 2) ? negative : (negative || d == 0);
	} else {
		take = (kind & 2) ? (!negative && d != 0) : !negative;
	}
	if (take) {
		t->f.fm = 1;
		t->mixp = r0;
		setAcc(t, name, v);
	} else {
		t->f.fm = 0;
	}
}

OP(opDivs) {
	UNUSED_E;
	uint16_t const divisor = pageRead(t, a[0]);
	uint64_t const dividend = acc(t, a[1]);
	uint64_t const value = dividend - ((uint64_t) divisor << 15);
	if (value >> 63) {
		setAccFlags(t, a[1], sx(dividend << 1, 40));
	} else {
		setAccFlags(t, a[1], sx((value << 1) + 1, 40));
	}
}

OP(opSqrSqrAdd3Acc) {
	UNUSED_E;
	uint64_t const value = acc(t, a[0]);
	productSum(t, BASE_ACC, a[1], false, false, false, false);
	t->x[0] = t->y[0] = (uint16_t) (value >> 16);
	t->x[1] = t->y[1] = (uint16_t) value;
	multiply(t, 0, true, true);
	multiply(t, 1, true, true);
}

OP(opSqrSqrAdd3Ar) {
	UNUSED_E;
	productSum(t, BASE_ACC, a[2], false, false, false, false);
	int const unit = arUnit(t, a[0]);
	uint16_t const first = rnAddressStep(t, unit, arStep(t, a[1]), false);
	uint16_t const second = offsetAddress(t, unit, first, arOffset(t, a[1]), false);
	t->x[0] = t->y[0] = readData(first);
	t->x[1] = t->y[1] = readData(second);
	multiply(t, 0, true, true);
	multiply(t, 1, true, true);
}

OP(opSqrMpysuAdd3a) {
	UNUSED_E;
	uint64_t const value = acc(t, a[0]);
	productSum(t, BASE_ACC, a[1], false, false, false, true);
	t->x[0] = t->y[0] = t->y[1] = (uint16_t) (value >> 16);
	t->x[1] = (uint16_t) value;
	multiply(t, 0, true, true);
	multiply(t, 1, false, true);
}

// cmp: flags of a[1] - a[0].
OP(opCmp) {
	UNUSED_E;
	setFlags(t, addSub(t, acc(t, a[1]), acc(t, a[0]), true));
}

OP(opCmpP1) {
	UNUSED_E;
	setFlags(t, addSub(t, acc(t, a[0]), product(t, 1), true));
}

// The two halves' min or max at once (24-bit high, 16-bit low), the choices shifted into vtr0/vtr1.
static void minMax2(struct Teak* t, int an, int bn, bool min) {
	uint64_t const u = acc(t, an), v = acc(t, bn);
	uint64_t const uh = sx(u >> 16, 24), ul = sx(u & 0xFFFF, 16);
	uint64_t const vh = sx(v >> 16, 24), vl = sx(v & 0xFFFF, 16);
	uint64_t const wh = min ? uh - vh : vh - uh, wl = min ? ul - vl : vl - ul;
	t->f.fc0 = !(wh >> 63);
	t->f.fc1 = !(wl >> 63);
	uint64_t const high = t->f.fc0 ? vh : uh, low = t->f.fc1 ? vl : ul;
	setAcc(t, an, (high << 16) | (low & 0xFFFF));
	vtrShift(t);
}

// a[2]: 1 min. With a[1] R_NONE the other accumulator of a[0]'s pair.
OP(opMinMax2) {
	UNUSED_E;
	minMax2(t, a[0], a[1] == R_NONE ? otherAcc(a[0]) : a[1], a[2]);
}

// The same, then the other accumulator of a[0]'s pair moved out: a[4] bit 0 its high half (else low)
// to the ar word, bit 1 min.
OP(opMinMax2Mov) {
	UNUSED_E;
	minMax2(t, a[0], a[1], a[4] & 2);
	uint64_t const value = accOut(t, otherAcc(a[0]), false);
	uint16_t const address = rnAddressStep(t, arUnit(t, a[2]), arStep(t, a[3]), false);
	writeData(address, (uint16_t) ((a[4] & 1) ? value >> 16 : value));
}

// The same to the arp pair: a[5] bit 0 puts the high half at j (else i), bit 1 min.
OP(opMinMax2MovPair) {
	UNUSED_E;
	minMax2(t, a[0], a[1], a[5] & 2);
	uint64_t const value = accOut(t, otherAcc(a[0]), false);
	uint16_t const i = rnAddressStep(t, arpUnitI(t, a[2]), arpStepI(t, a[3]), false);
	uint16_t const j = rnAddressStep(t, arpUnitJ(t, a[2]), arpStepJ(t, a[4]), false);
	writeData((a[5] & 1) ? j : i, (uint16_t) (value >> 16));
	writeData((a[5] & 1) ? i : j, (uint16_t) value);
}

// sv from memory, then the products summed into a b accumulator.
OP(opMovSvApp) {
	UNUSED_E;
	t->sv = readData(rnAddressStep(t, arUnit(t, a[0]), arStep(t, a[1]), false));
	flagSum(t, a[2], a[3]);
}

// ---- cbs: codebook search ----

static void codebook(struct Teak* t, uint16_t u, uint16_t v, uint16_t r, bool greater) {
	uint64_t const d = product(t, 0) - product(t, 1);
	bool const take = greater ? (!(d >> 63) && d != 0) : !(d >> 63);
	if (take) {
		t->x[1] = t->p0hCbs;
		t->x[0] = t->y[1];
		t->mixp = r;
	}
	t->y[0] = u;
	uint16_t const x0 = t->x[0];
	t->x[0] = t->y[0];
	multiply(t, 0, true, true);
	t->p0hCbs = t->y[0] = (uint16_t) (product(t, 0) >> 16);
	t->x[0] = x0;
	t->y[1] = v;
	multiply(t, 0, true, true);
	multiply(t, 1, true, true);
}

OP(opCbsAcc) {
	UNUSED_E;
	uint16_t const u = (uint16_t) (acc(t, a[0]) >> 16);
	uint16_t const v = (uint16_t) (acc(t, a[1] == R_NONE ? otherAcc(a[0]) : a[1]) >> 16);
	codebook(t, u, v, t->r[0], a[2]);
}

OP(opCbsPair) {
	UNUSED_E;
	int const ui = arpUnitI(t, a[0]), uj = arpUnitJ(t, a[0]);
	uint16_t const before = rnStep(t, ui, arpStepI(t, a[1]), false);
	uint16_t const i = rnAddress(t, ui, before);
	uint16_t const j = rnAddressStep(t, uj, arpStepJ(t, a[2]), false);
	uint16_t const u = readData(i), v = readData(j);
	codebook(t, u, v, before, a[3]);
}

// ---- mma: the products summed, then new ones multiplied ----

static void mmaSwapMultiply(struct Teak* t, uint16_t flags) {
	uint16_t const x0 = t->x[0];
	t->x[0] = t->x[1];
	t->x[1] = x0;
	flagMultiply(t, flags);
}

OP(opMma) {
	UNUSED_E;
	flagSum(t, a[0], a[1]);
	mmaSwapMultiply(t, a[1]);
}

// From the arp pair's words and the ones beside them.
OP(opMmaPair) {
	UNUSED_E;
	uint16_t const flags = a[4];
	flagSum(t, a[3], flags);
	bool const dmodi = flags & MF_DMODI, dmodj = flags & MF_DMODJ;
	int const ui = arpUnitI(t, a[0]), uj = arpUnitJ(t, a[0]);
	uint16_t const x = rnAddressStep(t, ui, arpStepI(t, a[1]), dmodi);
	uint16_t const y = rnAddressStep(t, uj, arpStepJ(t, a[2]), dmodj);
	t->x[0] = readData(x);
	t->y[0] = readData(y);
	t->x[1] = readData(offsetAddress(t, ui, x, arpOffsetI(t, a[1]), dmodi));
	t->y[1] = readData(offsetAddress(t, uj, y, arpOffsetJ(t, a[2]), dmodj));
	flagMultiply(t, flags);
}

// a[3]: 0 loads y0 from the ar word, 1 y1.
OP(opMmaLoadY) {
	UNUSED_E;
	flagSum(t, a[2], a[4]);
	uint16_t const x0 = t->x[0];
	t->x[0] = t->x[1];
	t->x[1] = x0;
	t->y[a[3]] = readData(rnAddressStep(t, arUnit(t, a[0]), arStep(t, a[1]), false));
	flagMultiply(t, a[4]);
}

OP(opMmaMyMy) {
	UNUSED_E;
	flagSum(t, a[2], a[3]);
	int const unit = arUnit(t, a[0]);
	uint16_t const address = rnAddressStep(t, unit, arStep(t, a[1]), false);
	t->x[0] = readData(address);
	t->x[1] = readData(offsetAddress(t, unit, address, arOffset(t, a[1]), false));
	flagMultiply(t, a[3]);
}

// Two high halves stored first (u at the word, v beside it).
static void mmaStore(struct Teak* t, int u, int v, int arIndex, int stepIndex) {
	int const unit = arUnit(t, arIndex);
	uint16_t const address = rnAddressStep(t, unit, arStep(t, stepIndex), false);
	uint16_t const uh = (uint16_t) (accOut(t, u, false) >> 16), vh = (uint16_t) (accOut(t, v, false) >> 16);
	writeData(offsetAddress(t, unit, address, arOffset(t, stepIndex), false), vh);
	writeData(address, uh);
}

OP(opMmaMov) {
	UNUSED_E;
	mmaStore(t, a[0], a[1], a[2], a[3]);
	flagSum(t, a[4], a[5]);
	mmaSwapMultiply(t, a[5]);
}

OP(opMmaMovAcc) {
	UNUSED_E;
	mmaStore(t, a[2], otherAcc(a[2]), a[0], a[1]);
	flagSum(t, a[2], a[3]);
	mmaSwapMultiply(t, a[3]);
}

OP(opAddhp) {
	UNUSED_E;
	uint16_t const word = readData(rnAddressStep(t, arUnit(t, a[0]), arStep(t, a[1]), false));
	uint64_t const value = sx(((uint64_t) word << 16) | 0x8000, 32);
	setAccSat(t, a[3], addSub(t, value, product(t, a[2]), false));
}

OP(opMovExt) {
	UNUSED_E;
	t->ext[a[1]] = a[0];
}

OP(opMovpdw) {
	UNUSED_E;
	uint32_t const address = (uint32_t) (acc(t, a[0]) & 0x3FFFF);
	uint16_t const high = readProgram(address), low = readProgram((address + 1) & 0x3FFFF);
	t->pc = ((uint32_t) high << 16 | low) & 0x3FFFF;
}

// ---- Program memory ----

OP(opMovd) {
	UNUSED_E;
	uint16_t const from = rnAddressStep(t, a[0], a[1], false);
	uint32_t const to = rnAddressStep(t, a[2], a[3], false) | ((uint32_t) t->mode.pcmhi << 16);
	bus->programWrite(bus->user, to, readData(from));
}

OP(opMovpAxl) {
	UNUSED_E;
	uint32_t const address = readRegister(t, a[0], false) | ((uint32_t) t->mode.pcmhi << 16);
	writeRegister(t, a[1], readProgram(address));
}

OP(opMovpAx) {
	UNUSED_E;
	writeRegister(t, a[1], readProgram((uint32_t) (acc(t, a[0]) & 0x3FFFF)));
}

OP(opMovpRn) {
	UNUSED_E;
	uint32_t const from = rnAddressStep(t, a[0], a[1], false) | ((uint32_t) t->mode.pcmhi << 16);
	uint16_t const to = rnAddressStep(t, a[2], a[3], false);
	writeData(to, readProgram(from));
}

// ---- The decode table ----
// Each row: the instruction, the opcode's fixed bits (every bit no field names), whether a second
// word follows, then its fields in the order the instruction takes them. A field is raw bits, a
// sign-extended immediate, a register field turned into a register name, or a constant; unused bits
// are only masked. Up to two exceptions name field values that belong to another row.

enum {
	F_END, F_RAW, F_SIGNED, F_CONST, F_UNUSED, F_PLUS2, F_PLUS4, F_MUL2,
	F_REG, F_AX, F_AXL, F_AXH, F_BX, F_BXH, F_AB, F_ABL, F_ABH, F_ABE, F_ABLH, F_RNOLD, F_AAS, F_AA, F_SM,
};

#define FIELD(kind, pos, width) ((uint32_t) (kind) << 24 | (uint32_t) (width) << 16 | (uint32_t) (pos))
#define FR(pos, w) FIELD(F_RAW, pos, w)
#define FS(pos, w) FIELD(F_SIGNED, pos, w)
#define C(v) ((uint32_t) F_CONST << 24 | (uint32_t) (v))
#define UN(pos) FIELD(F_UNUSED, pos, 1)
#define REG(pos) FIELD(F_REG, pos, 5)
#define AX(pos) FIELD(F_AX, pos, 1)
#define AXL(pos) FIELD(F_AXL, pos, 1)
#define AXH(pos) FIELD(F_AXH, pos, 1)
#define BX(pos) FIELD(F_BX, pos, 1)
#define BXH(pos) FIELD(F_BXH, pos, 1)
#define AB(pos) FIELD(F_AB, pos, 2)
#define ABL(pos) FIELD(F_ABL, pos, 2)
#define ABH(pos) FIELD(F_ABH, pos, 2)
#define ABE(pos) FIELD(F_ABE, pos, 2)
#define ABLH(pos) FIELD(F_ABLH, pos, 3)
#define RNOLD(pos) FIELD(F_RNOLD, pos, 3)
#define AAS(pos) FIELD(F_AAS, pos, 4)
#define AA(pos) FIELD(F_AA, pos, 3)
#define SM(pos) FIELD(F_SM, pos, 3)
#define R45(pos) FIELD(F_PLUS4, pos, 1)
#define ALT(pos) FIELD(F_PLUS2, pos, 1)
#define MUL2(pos) FIELD(F_MUL2, pos, 2)
// An exception: the field at pos, width bits, holding value.
#define EX(pos, w, v) ((uint32_t) ((((1u << (w)) - 1) << (pos)) & 0xFFFF) | (uint32_t) ((((v) << (pos)) & 0xFFFF)) << 16)

typedef void (*TeakOp)(struct Teak*, const uint16_t*, uint16_t);

struct Row {
	TeakOp op;
	uint16_t pattern;
	uint8_t expanded;
	uint32_t field[8];
	uint32_t except[2];
};

#define ROW(op, pattern, x, ...) { op, pattern, x, { __VA_ARGS__ }, { 0, 0 } }
#define ROWX(op, pattern, x, e0, e1, ...) { op, pattern, x, { __VA_ARGS__ }, { e0, e1 } }

// The multiply-accumulate constants: signs (S signed, U not), base, add or subtract each product and
// whether aligned, and (pair forms) which address steps without modulo.
enum { U_ = 0, S_ = 1, ADD_ = 0, SUB_ = 1, PP_ = 0, PA_ = 1, EM_ = 0, DM_ = 1 };
#define Z_ BASE_ZERO
#define AC_ BASE_ACC
#define SV_ BASE_SV
#define SR_ BASE_SV_ROUND
#define MF(x0, y0, x1, y1, b, s0, a0, s1, a1, di, dj)                                                                                \
	C((x0) * MF_X0S | (y0) * MF_Y0S | (x1) * MF_X1S | (y1) * MF_Y1S | MF_BASE(b) | (s0) * MF_SUB0 | (a0) * MF_ALIGN0 | (s1) * MF_SUB1 | \
	  (a1) * MF_ALIGN1 | (di) * MF_DMODI | (dj) * MF_DMODJ)
#define APP(b, s0, a0, s1, a1) MF(0, 0, 0, 0, b, s0, a0, s1, a1, 0, 0)
#define MM(x0, y0, x1, y1, b, s0, a0, s1, a1) MF(x0, y0, x1, y1, b, s0, a0, s1, a1, 0, 0)

static const struct Row rows[] = {
	// Misc.
	ROW(opNop, 0x0000, 0, 0),
	ROW(opNorm, 0x94C0, 0, AX(8), FR(0, 3), FR(3, 2)),
	ROW(opSwap, 0x4980, 0, FR(0, 4)),
	ROW(opBad, 0x0020, 0, 0),
	// ALM.
	ROW(opAlmMem8, 0xA000, 0, FR(9, 4), FR(0, 8), AX(8)),
	ROW(opAlmRn, 0x8080, 0, FR(9, 4), FR(0, 3), FR(3, 2), AX(8)),
	ROW(opAlmRegister, 0x80A0, 0, FR(9, 4), REG(0), AX(8)),
	ROW(opAlmR6, 0xD388, 0, C(0), AX(4)),
	ROW(opAlmR6, 0xD389, 0, C(1), AX(4)),
	ROW(opAlmR6, 0xD38A, 0, C(2), AX(4)),
	ROW(opAlmR6, 0xD38B, 0, C(3), AX(4)),
	ROW(opAlmR6, 0xD38C, 0, C(4), AX(4)),
	ROW(opAlmR6, 0xD38D, 0, C(5), AX(4)),
	ROW(opAlmR6, 0xD38E, 0, C(6), AX(4)),
	ROW(opAlmR6, 0xD38F, 0, C(7), AX(4)),
	ROW(opAlmR6, 0x9462, 0, C(8), AX(0)),
	ROW(opAlmR6, 0x9464, 0, C(9), AX(0)),
	ROW(opAlmR6, 0x9466, 0, C(10), AX(0)),
	ROW(opAlmR6, 0x5E23, 0, C(11), AX(8)),
	ROW(opAlmR6, 0x5E22, 0, C(12), AX(8)),
	ROW(opAlmR6, 0x5F41, 0, C(13), C(R_A0)),
	ROW(opAlmR6, 0x9062, 0, C(14), AX(8), UN(0)),
	ROW(opAlmR6, 0x8A63, 0, C(15), AX(3)),
	// ALU.
	ROWX(opAluMem16, 0xD4F8, 1, EX(0, 3, 4), EX(0, 3, 5), FR(0, 3), AX(8)),
	ROWX(opAluR7Imm16, 0xD4D8, 1, EX(0, 3, 4), EX(0, 3, 5), FR(0, 3), AX(8)),
	ROWX(opAluImm16, 0x80C0, 1, EX(9, 3, 4), EX(9, 3, 5), FR(9, 3), AX(8)),
	ROWX(opAluImm8, 0xC000, 0, EX(9, 3, 4), EX(9, 3, 5), FR(9, 3), FR(0, 8), AX(8)),
	ROWX(opAluR7Imm7, 0x4000, 0, EX(9, 3, 4), EX(9, 3, 5), FR(9, 3), FS(0, 7), AX(8)),
	ROW(opOr, 0xD291, 0, AB(10), AX(6), AX(5)),
	ROW(opOr, 0xD4A4, 0, AX(8), BX(1), AX(0)),
	ROW(opOr, 0xD3C4, 0, BX(10), BX(1), AX(0)),
	// ALB.
	ROW(opAlbMem8, 0xE100, 1, FR(9, 3), FR(0, 8)),
	ROW(opAlbRn, 0x80E0, 1, FR(9, 3), FR(0, 3), FR(3, 2)),
	ROW(opAlbRegister, 0x81E0, 1, FR(9, 3), REG(0)),
	ROW(opAlbR6, 0x47B8, 1, FR(0, 3)),
	ROW(opAlbSttMod, 0x43C8, 1, C(0), SM(0)),
	ROW(opAlbSttMod, 0x4388, 1, C(1), SM(0)),
	ROW(opAlbSttMod, 0x0038, 1, C(2), SM(0)),
	ROW(opAlbSttMod, 0x9470, 1, C(4), SM(0)),
	ROW(opAlbSttMod, 0x9478, 1, C(5), SM(0)),
	// Adds and subtracts.
	ROW(opAddAcc, 0xD2DA, 0, AB(10), BX(0), C(0)),
	ROW(opAddAcc, 0x5DF0, 0, BX(1), AX(0), C(0)),
	ROW(opAddProduct, 0xD782, 0, C(1), AX(0), C(0)),
	ROW(opAddProduct, 0x5DF8, 0, FR(1, 1), BX(0), C(0)),
	ROW(opAddAcc, 0x8A61, 0, AB(3), BX(8), C(1)),
	ROW(opAddAcc, 0x8861, 0, BX(4), AX(3), C(1)),
	ROW(opAddProduct, 0xD4B9, 0, C(1), AX(8), C(1)),
	ROW(opAddProduct, 0x8FD0, 0, FR(1, 1), BX(0), C(1)),
	ROW(opApp, 0x5DC0, 0, AB(2), APP(Z_, ADD_, PP_, ADD_, PP_)),
	ROW(opApp, 0x5DC1, 0, AB(2), APP(Z_, ADD_, PP_, ADD_, PA_)),
	ROW(opApp, 0x4590, 0, AB(2), APP(AC_, ADD_, PP_, ADD_, PP_)),
	ROW(opApp, 0x4592, 0, AB(2), APP(AC_, ADD_, PP_, ADD_, PA_)),
	ROW(opApp, 0x4593, 0, AB(2), APP(AC_, ADD_, PA_, ADD_, PA_)),
	ROW(opApp, 0x5DC2, 0, AB(2), APP(Z_, ADD_, PP_, SUB_, PP_)),
	ROW(opApp, 0x5DC3, 0, AB(2), APP(Z_, ADD_, PP_, SUB_, PA_)),
	ROW(opApp, 0x80C6, 0, AB(10), APP(AC_, SUB_, PP_, SUB_, PP_)),
	ROW(opApp, 0x82C6, 0, AB(10), APP(AC_, SUB_, PP_, SUB_, PA_)),
	ROW(opApp, 0x83C6, 0, AB(10), APP(AC_, SUB_, PA_, SUB_, PA_)),
	ROW(opApp, 0x906C, 0, AB(0), APP(AC_, ADD_, PP_, SUB_, PP_)),
	ROW(opApp, 0x49C2, 0, AB(4), APP(AC_, SUB_, PP_, ADD_, PP_)),
	ROW(opApp, 0x916C, 0, AB(0), APP(AC_, ADD_, PP_, SUB_, PA_)),
	ROW(opApp, 0x49C3, 0, AB(4), APP(AC_, SUB_, PP_, ADD_, PA_)),
	ROW(opPairSum, 0x6F80, 0, FR(2, 1), FR(0, 1), FR(1, 1), AB(3), C(0)),
	ROW(opPairSum, 0x6FA0, 0, FR(2, 1), FR(0, 1), FR(1, 1), AB(3), C(1)),
	ROW(opPairSum, 0x6FC0, 0, FR(2, 1), FR(0, 1), FR(1, 1), AB(3), C(2)),
	ROW(opPairSum, 0x6FE0, 0, FR(2, 1), FR(0, 1), FR(1, 1), AB(3), C(3)),
	ROW(opSvPair, 0x5DB0, 0, FR(1, 1), FR(0, 1), AB(2), C(0)),
	ROW(opSvPair, 0x5DE0, 0, FR(1, 1), FR(0, 1), AB(2), C(1)),
	ROW(opSvPairLoad, 0x8064, 0, FR(8, 1), FR(0, 1), FR(1, 1), AB(3), C(0)),
	ROW(opSvPairLoad, 0x5D80, 0, FR(2, 1), FR(0, 1), FR(1, 1), AB(3), C(1)),
	ROW(opSvPairStore, 0x9070, 0, FR(8, 1), FR(0, 1), FR(1, 1), AB(2), C(0)),
	ROW(opSvPairStore, 0x5E30, 0, FR(8, 1), FR(0, 1), FR(1, 1), AB(2), C(1)),
	// Multiplication.
	ROW(opMulRnImm, 0x8000, 1, FR(8, 3), FR(0, 3), FR(3, 2), AX(11)),
	ROW(opMulY0Rn, 0x8020, 0, FR(8, 3), FR(0, 3), FR(3, 2), AX(11)),
	ROW(opMulY0Register, 0x8040, 0, FR(8, 3), REG(0), AX(11)),
	ROW(opMulR45, 0xD000, 0, FR(8, 3), R45(2), FR(5, 2), FR(0, 2), FR(3, 2), AX(11)),
	ROW(opMulY0R6, 0x5EA0, 0, FR(1, 3), AX(0)),
	ROW(opMulY0Mem8, 0xE000, 0, MUL2(9), FR(0, 8), AX(11)),
	ROW(opMpyi, 0x0800, 0, FS(0, 8)),
	ROW(opMsuR45, 0xD080, 0, R45(2), FR(5, 2), FR(0, 2), FR(3, 2), AX(8)),
	ROW(opMsuRnImm, 0x90C0, 1, FR(0, 3), FR(3, 2), AX(8)),
	ROW(opMsusu, 0x8264, 0, FR(3, 2), FR(0, 2), AX(8)),
	ROW(opMacX1To0, 0x4D84, 0, AX(1), UN(0)),
	ROW(opMac1, 0x5E28, 0, FR(2, 1), FR(0, 1), FR(1, 1), AX(8)),
	// moda.
	ROWX(opModa4, 0x6700, 0, EX(4, 4, 7), 0, FR(4, 4), AX(12), FR(0, 4)),
	ROW(opModa3, 0x6F00, 0, FR(4, 3), BX(12), FR(0, 4)),
	ROW(opPacr1, 0xD7C2, 0, AX(0)),
	ROW(opClr, 0x8ED0, 0, AB(2), AB(0)),
	ROW(opClrr, 0x8DD0, 0, AB(2), AB(0)),
	// Block repeats.
	ROW(opBkrepImm, 0x5C00, 1, FR(0, 8)),
	ROW(opBkrepRegister, 0x5D00, 1, REG(0), FR(5, 2)),
	ROW(opBkrepR6, 0x8FDC, 1, FR(0, 2)),
	ROW(opBkrepRestore, 0xDA9C, 0, FR(0, 2)),
	ROW(opBkrepRestoreSp, 0x5F48, 0, UN(0), UN(1)),
	ROW(opBkrepStore, 0xDADC, 0, FR(0, 2), UN(10)),
	ROW(opBkrepStoreSp, 0x9468, 0, UN(0), UN(1), UN(2)),
	// Banks.
	ROW(opBanke, 0x4B80, 0, FR(0, 6)),
	ROW(opBankrAll, 0x8CDF, 0, 0),
	ROW(opBankrAr, 0x8CDC, 0, FR(0, 1)),
	ROW(opBankrArArp, 0x8CD0, 0, FR(2, 1), FR(0, 2)),
	ROW(opBankrArp, 0x8CD8, 0, FR(0, 2)),
	ROW(opBitrev, 0x5EB8, 0, FR(0, 3), C(0)),
	ROW(opBitrev, 0xD7E8, 0, FR(0, 3), C(1)),
	ROW(opBitrev, 0xD7E0, 0, FR(0, 3), C(2)),
	// Branches, calls, returns.
	ROW(opBr, 0x4180, 1, FR(4, 2), FR(0, 4)),
	ROW(opBrr, 0x5000, 0, FR(4, 7), FR(0, 4)),
	ROW(opBreak, 0xD3C0, 0, 0),
	ROW(opCall, 0x41C0, 1, FR(4, 2), FR(0, 4)),
	ROW(opCallaAxl, 0xD480, 0, AXL(8)),
	ROW(opCallaAx, 0xD381, 0, AX(4)),
	ROW(opCallr, 0x1000, 0, FR(4, 7), FR(0, 4)),
	ROW(opCntxS, 0xD380, 0, 0),
	ROW(opCntxR, 0xD390, 0, 0),
	ROW(opRet, 0x4580, 0, FR(0, 4)),
	ROW(opBad, 0xD780, 0, 0),
	ROW(opReti, 0x45C0, 0, FR(0, 4)),
	ROW(opRetic, 0x45D0, 0, FR(0, 4)),
	ROW(opBad, 0xD7C0, 0, 0),
	ROW(opBad, 0xD3C3, 0, 0),
	ROW(opRets, 0x0900, 0, FR(0, 8)),
	// Loads.
	ROW(opLoadPs, 0x4D80, 0, FR(0, 2)),
	ROW(opLoadStepi, 0xDB80, 0, FR(0, 7)),
	ROW(opLoadStepj, 0xDF80, 0, FR(0, 7)),
	ROW(opLoadPage, 0x0400, 0, FR(0, 8)),
	ROW(opLoadModi, 0x0200, 0, FR(0, 9)),
	ROW(opLoadModj, 0x0A00, 0, FR(0, 9)),
	ROW(opLoadMovpd, 0xD7D8, 0, FR(1, 2), UN(0)),
	ROW(opLoadPs01, 0x0010, 0, FR(0, 4)),
	// Push and pop.
	ROW(opPushImm, 0x5F40, 1, 0),
	ROW(opPushRegister, 0x5E40, 0, REG(0)),
	ROW(opPushAbe, 0xD7C8, 0, ABE(1), UN(0)),
	ROW(opPushPlain, 0xD3D0, 0, AAS(0)),
	ROW(opPushWord, 0xD7FC, 0, C(WORD_PRPAGE), UN(0), UN(1)),
	ROW(opPushProduct, 0xD78C, 0, FR(1, 1), UN(0)),
	ROW(opPushWord, 0xD4D7, 0, C(WORD_R6), UN(5)),
	ROW(opPushWord, 0xD7F8, 0, C(WORD_REPC), UN(0), UN(1)),
	ROW(opPushWord, 0xD4D4, 0, C(WORD_X0), UN(5)),
	ROW(opPushWord, 0xD4D5, 0, C(WORD_X1), UN(5)),
	ROW(opPushWord, 0xD4D6, 0, C(WORD_Y1), UN(5)),
	ROW(opPusha, 0x4384, 0, AX(6), UN(0), UN(1)),
	ROW(opPusha, 0xD788, 0, BX(1), UN(0)),
	ROW(opPopRegister, 0x5E60, 0, REG(0)),
	ROW(opPopAbe, 0x47B4, 0, ABE(0)),
	ROW(opPopRegister, 0x80C7, 0, AAS(8)),
	ROW(opPopRegister, 0x0006, 0, BX(5), UN(0)),
	ROW(opPopWord, 0xD7F4, 0, C(WORD_PRPAGE), UN(0), UN(1)),
	ROW(opPopProduct, 0xD496, 0, FR(0, 1)),
	ROW(opPopWord, 0x0024, 0, C(WORD_R6), UN(0)),
	ROW(opPopWord, 0xD7F0, 0, C(WORD_REPC), UN(0), UN(1)),
	ROW(opPopWord, 0xD494, 0, C(WORD_X0)),
	ROW(opPopWord, 0xD495, 0, C(WORD_X1)),
	ROW(opPopWord, 0x0004, 0, C(WORD_Y1), UN(0)),
	ROW(opPopa, 0x47B0, 0, AB(0)),
	// Repeats and shifts.
	ROW(opRepImm, 0x0C00, 0, FR(0, 8)),
	ROW(opRepRegister, 0x0D00, 0, REG(0)),
	ROW(opRepR6, 0x0002, 0, UN(0)),
	ROW(opShfc, 0xD280, 0, AB(10), AB(5), FR(0, 4)),
	ROW(opShfi, 0x9240, 0, AB(10), AB(7), FS(0, 6)),
	// Bit tests.
	ROW(opTst4b, 0x80C1, 0, FR(10, 2), FR(8, 2)),
	ROW(opTst4bShift, 0x4780, 0, FR(2, 2), FR(0, 2), AX(4)),
	ROW(opTstbMem8, 0xF000, 0, FR(0, 8), FR(8, 4)),
	ROW(opTstbRn, 0x9020, 0, FR(0, 3), FR(3, 2), FR(8, 4)),
	ROWX(opTstbRegister, 0x9000, 0, EX(0, 5, 24), 0, REG(0), FR(8, 4)),
	ROW(opTstbR6, 0x9018, 0, FR(8, 4)),
	ROW(opTstbSttMod, 0x0028, 1, SM(0)),
	ROW(opAnd, 0x6770, 0, AB(2), AB(0), AX(12)),
	ROW(opDint, 0x43C0, 0, 0),
	ROW(opEint, 0x4380, 0, 0),
	// exp.
	ROW(opExpAcc, 0x9460, 0, BX(0), C(R_NONE)),
	ROW(opExpAcc, 0x9060, 0, BX(0), AX(8)),
	ROW(opExpRn, 0x9C40, 0, FR(0, 3), FR(3, 2), C(R_NONE)),
	ROW(opExpRn, 0x9840, 0, FR(0, 3), FR(3, 2), AX(8)),
	ROW(opExpRegister, 0x9440, 0, REG(0), C(R_NONE)),
	ROW(opExpRegister, 0x9040, 0, REG(0), AX(8)),
	ROW(opExpR6, 0xD7C1, 0, C(R_NONE)),
	ROW(opExpR6, 0xD382, 0, AX(4)),
	// modr.
	ROW(opModr, 0x0080, 0, FR(0, 3), FR(3, 2), C(0)),
	ROW(opModr, 0x00A0, 0, FR(0, 3), FR(3, 2), C(1)),
	ROW(opModr, 0x4990, 0, FR(0, 3), C(STEP_INC2A), C(0)),
	ROW(opModr, 0x4998, 0, FR(0, 3), C(STEP_INC2A), C(1)),
	ROW(opModr, 0x5DA0, 0, FR(0, 3), C(STEP_DEC2A), C(0)),
	ROW(opModr, 0x5DA8, 0, FR(0, 3), C(STEP_DEC2A), C(1)),
	ROW(opModrPair, 0xD294, 0, FR(10, 2), FR(0, 2), FR(5, 2), C(0)),
	ROW(opModrPair, 0x0D80, 0, FR(5, 2), FR(1, 2), FR(3, 2), C(2)),
	ROW(opModrPair, 0x8464, 0, FR(8, 2), FR(0, 2), FR(3, 2), C(1)),
	ROW(opModrPair, 0x0D81, 0, FR(5, 2), FR(1, 2), FR(3, 2), C(3)),
	// Moves.
	ROW(opMovAcc, 0xD290, 0, AB(10), AB(5)),
	ROW(opBad, 0xD298, 0, FR(10, 2)),
	ROW(opMovX0, 0xD2D8, 0, ABL(10)),
	ROW(opMovX1, 0xD394, 0, ABL(0)),
	ROW(opMovY1, 0xD384, 0, ABL(0)),
	ROW(opMovToMem8, 0x3000, 0, ABLH(9), FR(0, 8)),
	ROW(opMovToMem16, 0xD4BC, 1, AXL(8)),
	ROW(opMovToR7Imm16, 0xD49C, 1, AXL(8)),
	ROW(opMovToR7Imm7, 0xDC80, 0, AXL(8), FS(0, 7)),
	ROW(opMovMem16, 0xD4B8, 1, AX(8)),
	ROW(opMovMem8, 0x6100, 0, FR(0, 8), AB(11)),
	ROW(opMovMem8, 0x6200, 0, FR(0, 8), ABLH(10)),
	ROW(opMovEu, 0x6500, 0, FR(0, 8), AXH(12)),
	ROW(opMovMem8, 0x6000, 0, FR(0, 8), RNOLD(10)),
	ROW(opMovSvMem8, 0x6D00, 0, FR(0, 8)),
	ROW(opBad, 0xD491, 0, FR(5, 2)),
	ROW(opMovIcrTo, 0xD492, 0, AB(5)),
	ROW(opMovImm16, 0x5E20, 1, BX(8)),
	ROW(opMovImm16, 0x5E00, 1, REG(0)),
	ROW(opMovIcrImm, 0x4F80, 0, FR(0, 5)),
	ROW(opMovImm, 0x2500, 0, FS(0, 8), AXH(12)),
	ROW(opMovExt, 0x2900, 0, FS(0, 8), C(0)),
	ROW(opMovExt, 0x2D00, 0, FS(0, 8), C(1)),
	ROW(opMovExt, 0x3900, 0, FS(0, 8), C(2)),
	ROW(opMovExt, 0x3D00, 0, FS(0, 8), C(3)),
	ROW(opMovImm, 0x2300, 0, FS(0, 8), RNOLD(10)),
	ROW(opMovSvImm, 0x0500, 0, FS(0, 8)),
	ROW(opMovImm, 0x2100, 0, FR(0, 8), AXL(12)),
	ROW(opMovR7Imm16, 0xD498, 1, AX(8)),
	ROW(opMovR7Imm7, 0xD880, 0, FS(0, 7), AX(8)),
	ROW(opMovRn, 0x98C0, 0, FR(0, 3), FR(3, 2), BX(8)),
	ROW(opMovRn, 0x1C00, 0, FR(0, 3), FR(3, 2), REG(5)),
	ROW(opMovMemSp, 0x47E0, 0, REG(0)),
	ROW(opMovMixpTo, 0x47C0, 0, REG(0)),
	ROW(opMovPlainToMem8, 0x2000, 0, RNOLD(9), FR(0, 8)),
	ROW(opMovIcr, 0x4FC0, 0, REG(0)),
	ROW(opMovMixp, 0x5E80, 0, REG(0)),
	ROWX(opMovToRn, 0x1800, 0, EX(5, 5, 24), EX(5, 5, 25), REG(5), FR(0, 3), FR(3, 2)),
	ROW(opMovRegisterBx, 0x5EC0, 0, REG(0), BX(5)),
	ROWX(opMovRegisterRegister, 0x5800, 0, EX(0, 5, 24), EX(0, 5, 25), FR(0, 5), FR(5, 5)),
	ROW(opMovWordTo, 0xD490, 0, C(WORD_REPC), AB(5)),
	ROW(opMovSvToMem8, 0x7D00, 0, FR(0, 8)),
	ROW(opMovWordTo, 0xD493, 0, C(WORD_X0), AB(5)),
	ROW(opMovWordTo, 0x49C1, 0, C(WORD_X1), AB(4)),
	ROW(opMovWordTo, 0xD299, 0, C(WORD_Y1), AB(10)),
	ROW(opMovImm16, 0x0008, 1, AA(0)),
	ROW(opMovImmWord, 0x0023, 1, C(WORD_R6)),
	ROW(opMovImmWord, 0x0001, 1, C(WORD_REPC)),
	ROW(opMovStepi0, 0x8971, 1, 0),
	ROW(opMovStepj0, 0x8979, 1, 0),
	ROW(opMovImm16, 0x0030, 1, SM(0)),
	ROW(opMovPrpageImm, 0x5DD0, 0, FR(0, 4)),
	ROW(opMovd, 0x5F80, 0, FR(0, 2), FR(3, 2), R45(2), FR(5, 2)),
	ROW(opMovpAxl, 0x0040, 0, AXL(5), REG(0)),
	ROW(opMovpAx, 0x0D40, 0, AX(5), REG(0)),
	ROW(opMovpRn, 0x0600, 0, FR(0, 3), FR(3, 2), FR(5, 2), FR(7, 2)),
	ROW(opMovpdw, 0xD499, 0, AX(8)),
	ROW(opMovA0hStep0, 0xD49B, 0, C(0)),
	ROW(opMovA0hStep0, 0xD59B, 0, C(1)),
	ROW(opMovStep0A0h, 0xD482, 0, C(0)),
	ROW(opMovStep0A0h, 0xD582, 0, C(1)),
	ROW(opMovPrpage, 0x9164, 0, ABL(0)),
	ROW(opMovToWord, 0x9064, 0, C(WORD_REPC), ABL(0)),
	ROW(opMov, 0x9540, 0, ABL(3), AA(0)),
	ROW(opMov, 0x9C60, 0, ABL(3), SM(0)),
	ROW(opMovWordTo, 0x5EB0, 0, C(WORD_PRPAGE), ABL(0)),
	ROW(opMovWordTo, 0xD2D9, 0, C(WORD_REPC), ABL(10)),
	ROW(opMovPlain, 0x9560, 0, AA(0), ABL(3)),
	ROW(opMovPlain, 0xD2F8, 0, SM(0), ABL(10)),
	ROW(opMovRepcArTo, 0xD7D0, 0, FR(1, 1), FR(0, 1)),
	ROW(opMovToAr, 0xD488, 0, AA(0), FR(8, 1), FR(5, 1)),
	ROW(opMovToAr, 0x49A0, 0, SM(0), FR(4, 1), FR(3, 1)),
	ROW(opMovRepcAr, 0xD7D4, 0, FR(1, 1), FR(0, 1)),
	ROW(opMovAr, 0x8062, 0, FR(4, 1), FR(3, 1), AA(8)),
	ROW(opMovAr, 0x8063, 0, FR(4, 1), FR(3, 1), SM(8)),
	ROW(opMovRepcToR7Imm16, 0xD3C8, 1, UN(0), UN(1), UN(2)),
	ROW(opMovPlainToR7Imm16, 0x5F50, 1, AAS(0)),
	ROW(opMovRepcR7Imm16, 0xD2DC, 1, UN(0), UN(1), UN(10)),
	ROW(opMovR7Imm16, 0x4D90, 1, AAS(0)),
	ROW(opMovPc, 0x886B, 0, AX(8)),
	ROW(opMovPc, 0x8863, 0, BX(8)),
	ROW(opMovMixpTo, 0x8A73, 0, BX(3)),
	ROW(opMovMixpR6, 0x4381, 0, 0),
	ROW(opMovP0hTo, 0x4382, 0, BX(0)),
	ROW(opMovP0hR6, 0xD3C2, 0, 0),
	ROW(opMovP0hTo, 0x4B60, 0, REG(0)),
	ROW(opMovP0, 0x8FD4, 0, AB(0)),
	ROW(opMovP1To, 0x8FD8, 0, AB(0)),
	ROW(opMov2ProductTo, 0x88D0, 0, FR(1, 1), FR(8, 2), FR(2, 2), C(0)),
	ROW(opMov2ProductTo, 0x88D1, 0, FR(1, 1), FR(8, 2), FR(2, 2), C(1)),
	ROW(opMov2Product, 0xD292, 0, FR(10, 2), FR(5, 2), FR(0, 1)),
	ROW(opMovaTo, 0x4DC0, 0, AB(4), FR(2, 2), FR(0, 2)),
	ROW(opMova, 0x4BC0, 0, FR(2, 2), FR(0, 2), AB(4)),
	ROW(opMovWordTo, 0xD481, 0, C(WORD_R6), BX(8)),
	ROW(opMovR6Mixp, 0x43C1, 0, 0),
	ROW(opMovWordTo, 0x5F00, 0, C(WORD_R6), REG(0)),
	ROW(opMovToWord, 0x5F60, 0, C(WORD_R6), REG(0)),
	ROW(opMovR6MemSp, 0xD29C, 0, UN(0), UN(1), UN(10)),
	ROW(opMovR6ToRn, 0x1B00, 0, FR(0, 3), FR(3, 2)),
	ROW(opMovR6Rn, 0x1B20, 0, FR(0, 3), FR(3, 2)),
	ROW(opMovsMem8, 0x6300, 0, FR(0, 8), AB(11)),
	ROW(opMovsRn, 0x0180, 0, FR(0, 3), FR(3, 2), AB(5)),
	ROW(opMovsRegister, 0x0100, 0, REG(0), AB(5)),
	ROW(opMovsR6, 0x5F42, 0, AX(0)),
	ROW(opMovsi, 0x4080, 0, RNOLD(9), AB(5), FS(0, 5)),
	ROW(opMov2AxhY0, 0x4390, 0, AXH(6), FR(2, 2), FR(0, 2)),
	ROW(opMov2AccToPair, 0x43A0, 0, AB(3), FR(2, 1), FR(0, 1), FR(1, 1), C(0)),
	ROW(opMov2AccToPair, 0x43E0, 0, AB(3), FR(2, 1), FR(0, 1), FR(1, 1), C(1)),
	ROW(opMov2PairToAcc, 0x80C4, 0, FR(9, 1), FR(0, 1), FR(8, 1), AB(10), C(0)),
	ROW(opMov2PairToAcc, 0xD4C0, 0, FR(5, 1), FR(0, 1), FR(1, 1), AB(2), C(1)),
	ROW(opMov2Abh, 0x9D40, 0, ABH(4), ABH(2), FR(1, 1), FR(0, 1)),
	ROW(opExchange, 0x8C60, 0, AXH(4), FR(8, 2), FR(0, 2), FR(2, 2), C(0)),
	ROW(opExchange, 0x7F80, 0, AXH(6), FR(4, 2), FR(0, 2), FR(2, 2), C(2)),
	ROW(opExchange, 0x4900, 0, AXH(6), FR(4, 2), FR(0, 2), FR(2, 2), C(1)),
	ROW(opExchange, 0x4800, 0, AXH(6), FR(4, 2), FR(0, 2), FR(2, 2), C(3)),
	// movr, lim, Viterbi, clrp.
	ROW(opMovrAr, 0x8864, 0, FR(3, 2), FR(0, 2), ABH(8)),
	ROW(opMovrRn, 0x9CE0, 0, FR(0, 3), FR(3, 2), AX(8)),
	ROW(opMovrRegister, 0x9CC0, 0, REG(0), AX(8)),
	ROW(opMovrAcc, 0x5DF4, 0, BX(1), AX(0)),
	ROW(opMovrR6, 0x8961, 0, AX(3)),
	ROW(opLim, 0x49C0, 0, AX(5), AX(4)),
	ROW(opVtrclr, 0x5F45, 0, C(1)),
	ROW(opVtrclr, 0x5F46, 0, C(2)),
	ROW(opVtrclr, 0x5F47, 0, C(3)),
	ROW(opVtrmov, 0xD29A, 0, AXL(0), C(0)),
	ROW(opVtrmov, 0xD69A, 0, AXL(0), C(1)),
	ROW(opVtrmov, 0xD383, 0, AXL(4), C(2)),
	ROW(opVtrshr, 0xD781, 0, 0),
	ROW(opClrp, 0x5DFE, 0, C(1)),
	ROW(opClrp, 0x5DFD, 0, C(2)),
	ROW(opClrp, 0x5DFF, 0, C(3)),
	// min and max.
	ROW(opMinMax, 0x8460, 0, AX(8), FR(3, 2), C(0)),
	ROW(opMinMax, 0x8660, 0, AX(8), FR(3, 2), C(2)),
	ROW(opMinMax, 0x8860, 0, AX(8), FR(3, 2), C(1)),
	ROW(opMinMax, 0x8A60, 0, AX(8), FR(3, 2), C(3)),
	ROW(opMinMax, 0x8060, 0, AX(8), FR(3, 2), C(4)),
	ROW(opMinMax, 0x8260, 0, AX(8), FR(3, 2), C(6)),
	ROW(opMinMax, 0x47A0, 0, AX(3), FR(0, 2), C(5)),
	ROW(opMinMax, 0x47A4, 0, AX(3), FR(0, 2), C(7)),
	ROW(opDivs, 0x0E00, 0, FR(0, 8), AX(8)),
	ROW(opSqrSqrAdd3Acc, 0xD790, 0, AB(2), AB(0)),
	ROW(opSqrSqrAdd3Ar, 0x4B00, 0, FR(4, 2), FR(2, 2), AB(0)),
	ROW(opSqrMpysuAdd3a, 0x49C4, 0, AB(4), AB(0)),
	ROW(opCmp, 0x4D8C, 0, AX(1), BX(0)),
	ROW(opCmp, 0xD483, 0, C(R_B0), C(R_B1)),
	ROW(opCmp, 0xD583, 0, C(R_B1), C(R_B0)),
	ROW(opCmp, 0xDA9A, 0, BX(10), AX(0)),
	ROW(opCmpP1, 0x8B63, 0, AX(4)),
	ROW(opMinMax2, 0x5E21, 0, AX(8), C(R_NONE), C(0)),
	ROW(opMinMax2, 0x43C2, 0, AX(0), C(R_NONE), C(1)),
	ROW(opMinMax2, 0xD784, 0, AX(1), BX(0), C(0)),
	ROW(opMinMax2, 0xD4BA, 0, AX(8), BX(0), C(1)),
	ROW(opMinMax2Mov, 0x4A40, 0, AX(3), BX(4), FR(1, 1), FR(0, 1), C(0)),
	ROW(opMinMax2Mov, 0x4A44, 0, AX(3), BX(4), FR(1, 1), FR(0, 1), C(1)),
	ROW(opMinMax2Mov, 0x4A60, 0, BX(4), AX(3), FR(1, 1), FR(0, 1), C(0)),
	ROW(opMinMax2Mov, 0x4A64, 0, BX(4), AX(3), FR(1, 1), FR(0, 1), C(1)),
	ROW(opMinMax2Mov, 0x4A00, 0, AX(3), BX(4), FR(1, 1), FR(0, 1), C(2)),
	ROW(opMinMax2Mov, 0x4A04, 0, AX(3), BX(4), FR(1, 1), FR(0, 1), C(3)),
	ROW(opMinMax2Mov, 0x4A20, 0, BX(4), AX(3), FR(1, 1), FR(0, 1), C(2)),
	ROW(opMinMax2Mov, 0x4A24, 0, BX(4), AX(3), FR(1, 1), FR(0, 1), C(3)),
	ROW(opMinMax2MovPair, 0xD590, 0, AX(6), BX(5), FR(2, 1), FR(0, 1), FR(1, 1), C(0)),
	ROW(opMinMax2MovPair, 0x45A0, 0, AX(4), BX(3), FR(2, 1), FR(0, 1), FR(1, 1), C(1)),
	ROW(opMinMax2MovPair, 0xD2B8, 0, AX(11), BX(10), FR(2, 1), FR(0, 1), FR(1, 1), C(2)),
	ROW(opMinMax2MovPair, 0x45E0, 0, AX(4), BX(3), FR(2, 1), FR(0, 1), FR(1, 1), C(3)),
	// sv loads with product sums.
	ROW(opMovSvApp, 0x4B40, 0, FR(3, 1), FR(2, 1), BX(0), APP(SV_, SUB_, PP_, ADD_, PP_)),
	ROW(opMovSvApp, 0x9960, 0, FR(4, 1), ALT(3), BX(2), APP(SV_, SUB_, PP_, ADD_, PP_)),
	ROW(opMovSvApp, 0x4B42, 0, FR(3, 1), FR(2, 1), BX(0), APP(SR_, SUB_, PP_, ADD_, PP_)),
	ROW(opMovSvApp, 0x99E0, 0, FR(4, 1), ALT(3), BX(2), APP(SR_, SUB_, PP_, ADD_, PP_)),
	ROW(opMovSvApp, 0x5F4C, 0, FR(1, 1), FR(0, 1), C(R_B0), APP(SV_, SUB_, PP_, SUB_, PP_)),
	ROW(opMovSvApp, 0x8873, 0, FR(8, 1), FR(3, 1), C(R_B1), APP(SV_, SUB_, PP_, SUB_, PP_)),
	ROW(opMovSvApp, 0x9860, 0, FR(4, 1), ALT(3), BX(2), APP(SV_, SUB_, PP_, SUB_, PP_)),
	ROW(opMovSvApp, 0xDE9C, 0, FR(1, 1), FR(0, 1), C(R_B0), APP(SR_, SUB_, PP_, SUB_, PP_)),
	ROW(opMovSvApp, 0xD4B4, 0, FR(1, 1), FR(0, 1), C(R_B1), APP(SR_, SUB_, PP_, SUB_, PP_)),
	ROW(opMovSvApp, 0x98E0, 0, FR(4, 1), ALT(3), BX(2), APP(SR_, SUB_, PP_, SUB_, PP_)),
	// Codebook search.
	ROW(opCbsAcc, 0x9068, 0, AXH(0), C(R_NONE), FR(8, 1)),
	ROW(opCbsAcc, 0xD49E, 0, AXH(8), BXH(5), FR(0, 1)),
	ROW(opCbsPair, 0xD5C0, 0, FR(2, 1), FR(0, 1), FR(1, 1), FR(3, 1)),
	// mma from x and y.
	ROW(opMma, 0x4D88, 0, AX(1), MM(S_, S_, S_, S_, Z_, ADD_, PP_, SUB_, PP_)),
	ROW(opMma, 0xD49D, 0, BX(5), MM(S_, S_, S_, S_, Z_, ADD_, PP_, SUB_, PP_)),
	ROW(opMma, 0x5E24, 0, AB(0), MM(S_, S_, S_, S_, Z_, ADD_, PP_, ADD_, PP_)),
	ROW(opMma, 0x8061, 0, AB(8), MM(S_, S_, S_, S_, AC_, ADD_, PP_, ADD_, PP_)),
	ROW(opMma, 0x8071, 0, AB(8), MM(S_, S_, S_, S_, AC_, ADD_, PP_, ADD_, PA_)),
	ROW(opMma, 0x8461, 0, AB(8), MM(S_, S_, S_, S_, AC_, SUB_, PP_, SUB_, PP_)),
	ROW(opMma, 0x8471, 0, AB(8), MM(S_, S_, S_, S_, AC_, SUB_, PP_, SUB_, PA_)),
	ROW(opMma, 0xD484, 0, AB(0), MM(S_, S_, S_, S_, AC_, ADD_, PA_, ADD_, PA_)),
	ROW(opMma, 0xD4A0, 0, AB(0), MM(S_, S_, S_, S_, AC_, ADD_, PP_, SUB_, PP_)),
	ROW(opMma, 0x4D89, 0, AX(1), MM(S_, S_, S_, U_, Z_, ADD_, PP_, SUB_, PP_)),
	ROW(opMma, 0xD59D, 0, BX(5), MM(S_, S_, S_, U_, Z_, ADD_, PP_, SUB_, PP_)),
	ROW(opMma, 0x5F24, 0, AB(0), MM(S_, S_, S_, U_, Z_, ADD_, PP_, ADD_, PP_)),
	ROW(opMma, 0x8069, 0, AB(8), MM(S_, S_, S_, U_, AC_, ADD_, PP_, ADD_, PP_)),
	ROW(opMma, 0x8079, 0, AB(8), MM(S_, S_, S_, U_, AC_, ADD_, PP_, ADD_, PA_)),
	ROW(opMma, 0x8469, 0, AB(8), MM(S_, S_, S_, U_, AC_, SUB_, PP_, SUB_, PP_)),
	ROW(opMma, 0x8479, 0, AB(8), MM(S_, S_, S_, U_, AC_, SUB_, PP_, SUB_, PA_)),
	ROW(opMma, 0xD584, 0, AB(0), MM(S_, S_, S_, U_, AC_, ADD_, PA_, ADD_, PA_)),
	ROW(opMma, 0xD5A0, 0, AB(0), MM(S_, S_, S_, U_, AC_, ADD_, PP_, SUB_, PP_)),
	// mma from the arp pair's words.
#define PAIR1(pat, x0, y0, x1, y1, s0, a0, s1, a1) ROW(opMmaPair, pat, 0, FR(5, 1), FR(3, 1), FR(4, 1), AB(6), MF(x0, y0, x1, y1, AC_, s0, a0, s1, a1, EM_, EM_))
	PAIR1(0xCA00, U_, S_, U_, S_, SUB_, PP_, SUB_, PA_),
	PAIR1(0xCA01, U_, S_, S_, U_, SUB_, PP_, SUB_, PA_),
	PAIR1(0xCA02, U_, S_, U_, S_, SUB_, PA_, SUB_, PA_),
	PAIR1(0xCA03, U_, S_, S_, U_, SUB_, PA_, SUB_, PA_),
	PAIR1(0xCA04, U_, S_, U_, S_, ADD_, PP_, ADD_, PA_),
	PAIR1(0xCA05, U_, S_, S_, U_, ADD_, PP_, ADD_, PA_),
	PAIR1(0xCA06, U_, S_, U_, S_, ADD_, PA_, ADD_, PA_),
	PAIR1(0xCA07, U_, S_, S_, U_, ADD_, PA_, ADD_, PA_),
	PAIR1(0xCB00, S_, S_, U_, S_, SUB_, PP_, SUB_, PP_),
	PAIR1(0xCB01, S_, S_, S_, U_, SUB_, PP_, SUB_, PP_),
	PAIR1(0xCB02, S_, S_, U_, S_, SUB_, PP_, SUB_, PA_),
	PAIR1(0xCB03, S_, S_, S_, U_, SUB_, PP_, SUB_, PA_),
	PAIR1(0xCB04, S_, S_, U_, S_, ADD_, PP_, ADD_, PP_),
	PAIR1(0xCB05, S_, S_, S_, U_, ADD_, PP_, ADD_, PP_),
	PAIR1(0xCB06, S_, S_, U_, S_, ADD_, PP_, ADD_, PA_),
	PAIR1(0xCB07, S_, S_, S_, U_, ADD_, PP_, ADD_, PA_),
#undef PAIR1
	ROW(opMmaPair, 0x0D30, 0, FR(3, 1), FR(1, 1), FR(2, 1), AX(0), MF(S_, S_, S_, U_, AC_, ADD_, PP_, ADD_, PA_, EM_, DM_)),
	ROW(opMmaPair, 0x0D20, 0, FR(3, 1), FR(1, 1), FR(2, 1), AX(0), MF(S_, S_, S_, U_, AC_, ADD_, PP_, ADD_, PA_, DM_, EM_)),
	ROW(opMmaPair, 0x4B50, 0, FR(3, 1), FR(1, 1), FR(2, 1), AX(0), MF(S_, S_, S_, U_, AC_, ADD_, PP_, ADD_, PA_, DM_, DM_)),
	ROW(opMmaPair, 0x9861, 0, FR(4, 1), FR(2, 1), FR(3, 1), AX(8), MF(S_, S_, S_, S_, AC_, ADD_, PP_, ADD_, PP_, EM_, DM_)),
	ROW(opMmaPair, 0x9862, 0, FR(4, 1), FR(2, 1), FR(3, 1), AX(8), MF(S_, S_, S_, S_, AC_, ADD_, PP_, ADD_, PP_, DM_, EM_)),
	ROW(opMmaPair, 0x9863, 0, FR(4, 1), FR(2, 1), FR(3, 1), AX(8), MF(S_, S_, S_, S_, AC_, ADD_, PP_, ADD_, PP_, DM_, DM_)),
	ROW(opMmaPair, 0x98E1, 0, FR(4, 1), FR(2, 1), FR(3, 1), AX(8), MF(S_, S_, S_, S_, AC_, ADD_, PP_, ADD_, PA_, EM_, DM_)),
	ROW(opMmaPair, 0x98E2, 0, FR(4, 1), FR(2, 1), FR(3, 1), AX(8), MF(S_, S_, S_, S_, AC_, ADD_, PP_, ADD_, PA_, DM_, EM_)),
	ROW(opMmaPair, 0x98E3, 0, FR(4, 1), FR(2, 1), FR(3, 1), AX(8), MF(S_, S_, S_, S_, AC_, ADD_, PP_, ADD_, PA_, DM_, DM_)),
	ROW(opMmaPair, 0x80C8, 0, FR(2, 1), FR(0, 1), FR(1, 1), AB(10), MM(S_, S_, S_, S_, AC_, ADD_, PP_, SUB_, PP_)),
	ROW(opMmaPair, 0x81C8, 0, FR(2, 1), FR(0, 1), FR(1, 1), AB(10), MM(S_, S_, S_, S_, AC_, ADD_, PP_, SUB_, PA_)),
	ROW(opMmaPair, 0x82C8, 0, FR(2, 1), FR(0, 1), FR(1, 1), AB(10), MM(S_, S_, S_, S_, Z_, ADD_, PP_, ADD_, PP_)),
	ROW(opMmaPair, 0x83C8, 0, FR(2, 1), FR(0, 1), FR(1, 1), AB(10), MM(S_, S_, S_, S_, Z_, ADD_, PP_, ADD_, PA_)),
	ROW(opMmaPair, 0x80C2, 0, FR(0, 1), FR(8, 1), FR(9, 1), AB(10), MM(S_, S_, S_, S_, AC_, ADD_, PP_, ADD_, PA_)),
	ROW(opMmaPair, 0x49C8, 0, FR(2, 1), FR(0, 1), FR(1, 1), AB(4), MM(S_, S_, S_, S_, AC_, SUB_, PP_, SUB_, PA_)),
	ROW(opMmaPair, 0x00C0, 0, FR(3, 1), FR(1, 1), FR(2, 1), AB(4), MM(S_, S_, S_, S_, Z_, ADD_, PP_, SUB_, PP_)),
	ROW(opMmaPair, 0x00C1, 0, FR(3, 1), FR(1, 1), FR(2, 1), AB(4), MM(S_, S_, S_, S_, Z_, ADD_, PP_, SUB_, PA_)),
	ROW(opMmaPair, 0xD7A0, 0, FR(3, 1), FR(1, 1), FR(2, 1), AX(4), MM(S_, S_, S_, S_, SV_, ADD_, PP_, ADD_, PP_)),
	ROW(opMmaPair, 0xD7A1, 0, FR(3, 1), FR(1, 1), FR(2, 1), AX(4), MM(S_, S_, S_, S_, SR_, ADD_, PP_, ADD_, PP_)),
	ROW(opMmaPair, 0xC800, 0, FR(4, 2), FR(0, 2), FR(2, 2), AB(6), MM(S_, S_, S_, S_, AC_, ADD_, PP_, ADD_, PP_)),
	ROW(opMmaPair, 0xC900, 0, FR(4, 2), FR(0, 2), FR(2, 2), AB(6), MM(S_, S_, S_, S_, AC_, SUB_, PP_, SUB_, PP_)),
	// mma with a y loaded, or both x loaded.
	ROW(opMmaLoadY, 0xD5E0, 0, FR(1, 1), FR(0, 1), AX(3), C(0), MM(S_, S_, S_, S_, AC_, SUB_, PP_, SUB_, PP_)),
	ROW(opMmaLoadY, 0xD5E4, 0, FR(1, 1), FR(0, 1), AX(3), C(0), MM(S_, S_, S_, S_, AC_, ADD_, PP_, ADD_, PP_)),
	ROW(opMmaLoadY, 0x8862, 0, FR(4, 1), FR(3, 1), AX(8), C(1), MM(S_, S_, S_, S_, AC_, SUB_, PP_, SUB_, PP_)),
	ROW(opMmaLoadY, 0x8A62, 0, FR(4, 1), FR(3, 1), AX(8), C(1), MM(S_, S_, S_, S_, AC_, ADD_, PP_, ADD_, PP_)),
	ROW(opMmaMyMy, 0x4DA0, 0, FR(3, 1), FR(2, 1), AX(4), MM(S_, S_, S_, U_, AC_, SUB_, PP_, SUB_, PP_)),
	ROW(opMmaMyMy, 0x4DA1, 0, FR(3, 1), FR(2, 1), AX(4), MM(S_, S_, S_, U_, AC_, SUB_, PP_, SUB_, PA_)),
	ROW(opMmaMyMy, 0x4DA2, 0, FR(3, 1), FR(2, 1), AX(4), MM(S_, S_, S_, U_, AC_, ADD_, PP_, ADD_, PP_)),
	ROW(opMmaMyMy, 0x4DA3, 0, FR(3, 1), FR(2, 1), AX(4), MM(S_, S_, S_, U_, AC_, ADD_, PP_, ADD_, PA_)),
	ROW(opMmaMyMy, 0x94E0, 0, FR(4, 1), FR(3, 1), AX(8), MM(S_, S_, S_, S_, AC_, SUB_, PP_, SUB_, PP_)),
	ROW(opMmaMyMy, 0x94E1, 0, FR(4, 1), FR(3, 1), AX(8), MM(S_, S_, U_, S_, AC_, SUB_, PP_, SUB_, PP_)),
	ROW(opMmaMyMy, 0x94E2, 0, FR(4, 1), FR(3, 1), AX(8), MM(S_, S_, S_, S_, AC_, SUB_, PP_, SUB_, PA_)),
	ROW(opMmaMyMy, 0x94E3, 0, FR(4, 1), FR(3, 1), AX(8), MM(S_, S_, U_, S_, AC_, SUB_, PP_, SUB_, PA_)),
	ROW(opMmaMyMy, 0x94E4, 0, FR(4, 1), FR(3, 1), AX(8), MM(S_, S_, S_, S_, AC_, ADD_, PP_, ADD_, PP_)),
	ROW(opMmaMyMy, 0x94E5, 0, FR(4, 1), FR(3, 1), AX(8), MM(S_, S_, U_, S_, AC_, ADD_, PP_, ADD_, PP_)),
	ROW(opMmaMyMy, 0x94E6, 0, FR(4, 1), FR(3, 1), AX(8), MM(S_, S_, S_, S_, AC_, ADD_, PP_, ADD_, PA_)),
	ROW(opMmaMyMy, 0x94E7, 0, FR(4, 1), FR(3, 1), AX(8), MM(S_, S_, U_, S_, AC_, ADD_, PP_, ADD_, PA_)),
	// mma with two high halves stored first.
	ROW(opMmaMov, 0x4FA0, 0, AXH(6), BXH(2), FR(1, 1), FR(0, 1), AB(3), MM(S_, S_, S_, S_, AC_, ADD_, PP_, ADD_, PP_)),
	ROW(opMmaMov, 0xD3A0, 0, AXH(6), BXH(2), FR(1, 1), FR(0, 1), AB(3), MM(S_, S_, S_, S_, AC_, ADD_, PP_, SUB_, PP_)),
	ROW(opMmaMov, 0x80D0, 0, AXH(9), BXH(8), FR(3, 1), FR(2, 1), AX(10), MM(S_, S_, S_, S_, SV_, ADD_, PP_, SUB_, PP_)),
	ROW(opMmaMov, 0x80D1, 0, AXH(9), BXH(8), FR(3, 1), FR(2, 1), AX(10), MM(S_, S_, S_, S_, SR_, ADD_, PP_, SUB_, PP_)),
	ROW(opMmaMov, 0x80D2, 0, AXH(9), BXH(8), FR(3, 1), FR(2, 1), AX(10), MM(S_, S_, S_, S_, SV_, ADD_, PP_, ADD_, PP_)),
	ROW(opMmaMov, 0x80D3, 0, AXH(9), BXH(8), FR(3, 1), FR(2, 1), AX(10), MM(S_, S_, S_, S_, SR_, ADD_, PP_, ADD_, PP_)),
	ROW(opMmaMovAcc, 0x5818, 0, FR(7, 2), FR(6, 1), AX(0), MM(S_, S_, S_, S_, SV_, ADD_, PP_, SUB_, PP_)),
	ROW(opMmaMovAcc, 0x5838, 0, FR(7, 2), FR(6, 1), AX(0), MM(S_, S_, S_, S_, SR_, ADD_, PP_, SUB_, PP_)),
	ROW(opAddhp, 0x90E0, 0, FR(2, 2), FR(0, 2), FR(4, 1), AX(8)),
};

// ---- Decoding ----

struct Decoded {
	TeakOp op;
	uint8_t expanded;
	uint16_t arg[6];
};

static struct Decoded* decoded;

static uint16_t rowMask(const struct Row* r) {
	uint16_t named = 0;
	for (int i = 0; i < 8 && r->field[i]; ++i) {
		uint32_t const f = r->field[i];
		int const kind = (int) (f >> 24);
		if (kind == F_CONST) {
			continue;
		}
		unsigned const width = (f >> 16) & 0xFF, pos = f & 0xFFFF;
		named |= (uint16_t) (((1u << width) - 1) << pos);
	}
	return (uint16_t) ~named;
}

static bool rowMatches(const struct Row* r, uint16_t opcode) {
	if ((opcode & rowMask(r)) != r->pattern) {
		return false;
	}
	for (int i = 0; i < 2; ++i) {
		uint32_t const x = r->except[i];
		if (x && (opcode & (uint16_t) x) == (uint16_t) (x >> 16)) {
			return false;
		}
	}
	return true;
}

static uint16_t fieldValue(uint32_t f, uint16_t opcode) {
	int const kind = (int) (f >> 24);
	if (kind == F_CONST) {
		return (uint16_t) f;
	}
	unsigned const width = (f >> 16) & 0xFF, pos = f & 0xFFFF;
	uint16_t const raw = (uint16_t) ((opcode >> pos) & ((1u << width) - 1));
	switch (kind) {
	case F_SIGNED:
		return sx16(raw, width);
	case F_PLUS2:
		return raw + 2;
	case F_PLUS4:
		return raw + 4;
	case F_MUL2:
		return (uint16_t) (raw * 2);
	case F_REG:
		return opRegister[raw];
	case F_AX:
		return opAx[raw];
	case F_AXL:
		return opAxl[raw];
	case F_AXH:
		return opAxh[raw];
	case F_BX:
		return opBx[raw];
	case F_BXH:
		return opBxh[raw];
	case F_AB:
		return opAb[raw];
	case F_ABL:
		return opAbl[raw];
	case F_ABH:
		return opAbh[raw];
	case F_ABE:
		return opAbe[raw];
	case F_ABLH:
		return opAblh[raw];
	case F_RNOLD:
		return opRnOld[raw];
	case F_AAS:
		return opArArpSttMod[raw];
	case F_AA:
		return opArArpSttMod[raw];
	case F_SM:
		return opSttMod[raw];
	default:
		return raw;
	}
}

// How many opcodes more than one row claims; a table check for the tests.
int teakDecodeClashes;

void teakInit(void) {
	if (decoded) {
		return;
	}
	decoded = calloc(0x10000, sizeof(*decoded));
	if (!decoded) {
		return;
	}
	int const count = (int) (sizeof(rows) / sizeof(rows[0]));
	for (uint32_t opcode = 0; opcode < 0x10000; ++opcode) {
		struct Decoded* d = &decoded[opcode];
		d->op = opBad;
		bool found = false;
		for (int i = 0; i < count; ++i) {
			const struct Row* r = &rows[i];
			if (!rowMatches(r, (uint16_t) opcode)) {
				continue;
			}
			if (found) {
				++teakDecodeClashes;
				break;
			}
			found = true;
			d->op = r->op;
			d->expanded = r->expanded;
			int n = 0;
			for (int k = 0; k < 8 && r->field[k]; ++k) {
				if ((int) (r->field[k] >> 24) != F_UNUSED && n < 6) {
					d->arg[n++] = fieldValue(r->field[k], (uint16_t) opcode);
				}
			}
		}
	}
}

// ---- Running ----

static void takeInterrupt(struct Teak* t, uint32_t address, bool context) {
	t->ie = 0;
	pushPc(t);
	t->pc = address;
	t->idle = 0;
	if (context) {
		contextStore(t);
	}
}

void teakStep(struct Teak* t, const struct TeakBus* b) {
	bus = b;
	uint32_t const page = (uint32_t) t->prpage << 18;
	uint16_t const opcode = readProgram((t->pc++ & 0x3FFFF) | page);
	const struct Decoded* d = &decoded[opcode];
	uint16_t e = 0;
	if (d->expanded) {
		e = readProgram((t->pc++ & 0x3FFFF) | page);
	}
	if (t->rep) {
		if (t->repc == 0) {
			t->rep = 0;
		} else {
			--t->repc;
			--t->pc;
		}
	}
	if (t->lp && t->loop[t->bcn - 1].end + 1 == t->pc) {
		if (t->loop[t->bcn - 1].lc == 0) {
			--t->bcn;
			t->lp = t->bcn != 0;
		} else {
			--t->loop[t->bcn - 1].lc;
			t->pc = t->loop[t->bcn - 1].start;
		}
	}
	d->op(t, d->arg, e);
	if (t->ie && !t->rep) {
		for (int i = 0; i < 3; ++i) {
			if (t->mode.im[i] && t->ip[i]) {
				t->ip[i] = 0;
				takeInterrupt(t, 0x0006 + (uint32_t) i * 8, t->ic[i]);
				return;
			}
		}
		if (t->mode.imv && t->ipv) {
			t->ipv = 0;
			takeInterrupt(t, t->vectorAddress, t->vectorContext);
		}
	}
}

void teakInterrupt(struct Teak* t, int which) {
	t->ip[which] = 1;
}

void teakVectoredInterrupt(struct Teak* t, uint32_t address, bool contextSwitch) {
	t->vectorAddress = address;
	t->vectorContext = contextSwitch;
	t->ipv = 1;
}
