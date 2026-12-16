// The DSi's DSP: a Teak (TeakLite II family) core, written for arqNDS from GBATEK and from notes
// taken while reading Teakra (docs/notes/teak.md). Words are 16 bits; program addresses are 18.
#ifndef ARQ_NDS_TEAK_H
#define ARQ_NDS_TEAK_H

#include <stdbool.h>
#include <stdint.h>

// Where the core reads and writes: program memory (18-bit word addresses) and data memory (16-bit).
struct TeakBus {
	void* user;
	uint16_t (*programRead)(void* user, uint32_t address);
	void (*programWrite)(void* user, uint32_t address, uint16_t value);
	uint16_t (*dataRead)(void* user, uint16_t address);
	void (*dataWrite)(void* user, uint16_t address, uint16_t value);
};

// The flags, kept apart so that a context switch can copy them all (one-way: cntx s stores them,
// cntx r brings them back).
struct TeakFlags {
	uint16_t fz, fm, fn, fv, fe, fc0, fc1, flm, fvl, fr;
};

// The modes a context switch swaps with their shadows both ways.
struct TeakModes {
	uint16_t pcmhi, sat, sata, hwm, s, page, stp16, cmd, epi, epj, imv;
	uint16_t ps[2];
	uint16_t m[8], br[8];
	uint16_t im[3];
};

// One of the two ar registers' halves... both halves of arN: which register each picks, its step and
// its offset.
struct TeakAr {
	uint16_t rn[2], step[2], offset[2];
};

// One arp register: the i and j registers, steps and offsets.
struct TeakArp {
	uint16_t rni, rnj, stepi, stepj, offseti, offsetj;
};

struct Teak {
	// Program control.
	uint32_t pc;
	uint16_t prpage, cpc, repc, repcs, crep, bcn, lp, rep;
	struct {
		uint32_t start, end;
		uint16_t lc;
	} loop[4];
	// The accumulators a0, a1, b0, b1: 40 bits, kept sign-extended to 64.
	uint64_t acc[4];
	uint64_t a1s, b1s;
	uint16_t ccnta, sv, vtr0, vtr1;
	struct TeakFlags f, fShadow;
	struct TeakModes mode, modeShadow;
	// Multiplication.
	uint16_t x[2], y[2];
	uint32_t p[2];
	uint16_t pe[2];
	uint16_t p0hCbs;
	// Addresses.
	uint16_t r[8];
	uint16_t mixp, sp, r0b, r1b, r4b, r7b;
	uint16_t stepi, stepj, modi, modj, stepi0, stepj0;
	uint16_t stepib, stepjb, modib, modjb, stepi0b, stepj0b;
	struct TeakAr ar[2], arShadow[2];
	struct TeakArp arp[4], arpShadow[4];
	// Interrupts.
	uint16_t ip[3], ipv, ic[3], nimc, ie;
	uint32_t vectorAddress;
	uint16_t vectorContext;
	// Pins and extension registers.
	uint16_t ou[5], iu[2], ext[4];
	// Set by an instruction that waits for an interrupt (brr to itself).
	uint16_t idle;
	// Set when an instruction the core doesn't know, or one left unimplemented, ran.
	uint16_t bad;
};

void teakInit(void);
void teakReset(struct Teak* t);
// Runs one instruction, with repeats, block loops and interrupts as the hardware does them.
void teakStep(struct Teak* t, const struct TeakBus* bus);
// Raises interrupt 0-2, or the vectored interrupt at address.
void teakInterrupt(struct Teak* t, int which);
void teakVectoredInterrupt(struct Teak* t, uint32_t address, bool contextSwitch);

// The pseudo-registers, as tests and states see them.
enum TeakPseudo {
	TEAK_STT0, TEAK_STT1, TEAK_STT2, TEAK_ST0, TEAK_ST1, TEAK_ST2, TEAK_CFGI, TEAK_CFGJ,
	TEAK_MOD0, TEAK_MOD1, TEAK_MOD2, TEAK_MOD3, TEAK_AR0, TEAK_AR1, TEAK_ARP0, TEAK_ARP1,
	TEAK_ARP2, TEAK_ARP3, TEAK_ICR,
};
uint16_t teakGet(const struct Teak* t, enum TeakPseudo which);
void teakSet(struct Teak* t, enum TeakPseudo which, uint16_t value);
uint16_t teakLc(const struct Teak* t);
void teakSetLc(struct Teak* t, uint16_t value);

#endif
