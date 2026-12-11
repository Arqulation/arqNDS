/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 * Licensed under the GNU General Public License, version 2 or (at your option) any later version: see LICENSE. */

// The BIOS test: calls each BIOS function with a set of inputs and writes what it gave (r0, r1, r3
// and the memory it wrote) to main RAM, the ARM9's at 2100000h and the ARM7's at 2180000h. Run with
// the console's BIOS and with the built-in one, the two dumps (compare.py) show where they differ.
// Each test starts with 7E570000h plus its number.
#include <stdint.h>

#include "data.h"

#ifdef TEST_ARM9
#define ARM9 1
#define OUT 0x02100000
#define CHECK_BITS 0x03003FF8
#define IRQ_VECTOR 0x03003FFC
#else
#define ARM9 0
#define OUT 0x02180000
#define CHECK_BITS 0x0380FFF8
#define IRQ_VECTOR 0x0380FFFC
#endif

#define REG16(a) (*(volatile uint16_t*) (a))
#define REG32(a) (*(volatile uint32_t*) (a))

static volatile uint32_t* out;
static uint32_t result[4];

#define SWI(n, a, b, c, d)                                                                              \
	do {                                                                                                \
		register uint32_t r0 asm("r0") = (uint32_t) (a);                                                \
		register uint32_t r1 asm("r1") = (uint32_t) (b);                                                \
		register uint32_t r2 asm("r2") = (uint32_t) (c);                                                \
		register uint32_t r3 asm("r3") = (uint32_t) (d);                                                \
		asm volatile("svc %c4" : "+r"(r0), "+r"(r1), "+r"(r2), "+r"(r3) : "i"((n) << 16) : "r12", "lr", "memory", "cc"); \
		result[0] = r0;                                                                                 \
		result[1] = r1;                                                                                 \
		result[2] = r2;                                                                                 \
		result[3] = r3;                                                                                 \
	} while (0)

static void put(uint32_t value) {
	*out++ = value;
}

static void test(uint32_t number) {
	put(0x7E570000 | number);
}

static void putResult(void) {
	put(result[0]);
	put(result[1]);
	put(result[3]);
}

// A destination in the output, filled with a pattern first so that what's written past its end shows.
static volatile uint32_t* buffer(uint32_t words) {
	volatile uint32_t* b = out;
	for (uint32_t i = 0; i < words; ++i) {
		*out++ = 0xA5A5A5A5;
	}
	return b;
}

static volatile uint32_t* log;

static int32_t cbOpen(uint32_t source, uint32_t dest, uint32_t param) {
	*log++ = 0x09E40000;
	*log++ = source;
	*log++ = dest;
	*log++ = param;
	return (int32_t) (*(const uint32_t*) source);
}

static int32_t cbClose(uint32_t source) {
	*log++ = 0xC1050000;
	*log++ = source;
	return 0;
}

static uint32_t reads8;

static uint32_t cbGet8(uint32_t source) {
	reads8++;
	return *(const uint8_t*) source;
}

static uint32_t cbGet16(uint32_t source) {
	*log++ = 0x16160000;
	return *(const uint16_t*) source;
}

static uint32_t cbGet32(uint32_t source) {
	return *(const uint32_t*) source;
}

static const void* const callbacks[5] = { cbOpen, cbClose, cbGet8, cbGet16, cbGet32 };

static void irq(void) {
	uint32_t const flags = REG32(0x04000214) & REG32(0x04000210);
	REG32(0x04000214) = flags;
	REG32(CHECK_BITS) |= flags;
}

static void callback(uint32_t number, uint32_t swi, const uint8_t* data, uint32_t words) {
	test(number);
	volatile uint32_t* dest = buffer(words);
	volatile uint32_t* const logged = buffer(16);
	log = logged;
	reads8 = 0;
	switch (swi) {
	case 0x12:
		SWI(0x12, data, dest, 0x1234, callbacks);
		break;
	case 0x15:
		SWI(0x15, data, dest, 0x5678, callbacks);
		break;
	}
	putResult();
	put(reads8);
}

void main(void) {
	out = (volatile uint32_t*) OUT;
	put(0);

	static const int32_t divs[][2] = {
		{ 7, 2 }, { -7, 2 }, { 7, -2 }, { -7, -2 }, { 100000, 7 }, { 0x7FFFFFFF, 3 }, { -1, 0x7FFFFFFF },
		{ 1, 1 }, { 0, 5 }, { 12345678, -1000 }, { (int32_t) 0x80000000, 2 }, { (int32_t) 0x80000000, -1 },
		{ 5, 7 }, { -5, 7 }, { 0x40000000, 0x40000001 },
	};
	test(1);
	for (unsigned i = 0; i < sizeof(divs) / sizeof(divs[0]); ++i) {
		SWI(0x09, divs[i][0], divs[i][1], 0, 0);
		putResult();
	}

	static const uint32_t roots[] = { 0, 1, 2, 3, 4, 15, 16, 17, 0xFFFFFFFF, 0x80000000, 1000000, 999999, 0xFFFE0001, 0x40000000, 0x3FFFFFFF };
	test(2);
	for (unsigned i = 0; i < sizeof(roots) / sizeof(roots[0]); ++i) {
		SWI(0x0D, roots[i], 0, 0, 0);
		put(result[0]);
	}

	static const uint32_t crcs[][2] = { { 0, 2 }, { 0xFFFF, 4 }, { 0x1234, 100 }, { 0xFFFF, 512 }, { 0, 0 }, { 0x12345678, 10 } };
	test(3);
	for (unsigned i = 0; i < sizeof(crcs) / sizeof(crcs[0]); ++i) {
		SWI(0x0E, crcs[i][0], raw, crcs[i][1], 0xBEEF);
		putResult();
	}

	test(4);
	volatile uint32_t* dest = buffer(24);
	SWI(0x0B, raw, dest, 37, 0);
	putResult();
	dest = buffer(24);
	SWI(0x0B, raw, dest, 19 | 1 << 26, 0);
	putResult();
	dest = buffer(10);
	SWI(0x0B, raw + 2, dest, 13 | 1 << 24, 0);
	putResult();
	dest = buffer(14);
	SWI(0x0B, raw + 4, dest, 11 | 1 << 24 | 1 << 26, 0);
	putResult();
	dest = buffer(4);
	SWI(0x0B, raw, dest, 0 | 1 << 26, 0);
	putResult();
	dest = buffer(4);
	SWI(0x0B, 0x100, dest, 2 | 1 << 26, 0);
	putResult();

	test(5);
	dest = buffer(28);
	SWI(0x0C, raw, dest, 19, 0);
	putResult();
	dest = buffer(20);
	SWI(0x0C, raw + 8, dest, 13 | 1 << 24, 0);
	putResult();
	dest = buffer(20);
	SWI(0x0C, raw, dest, 16, 0);
	putResult();

	static const uint32_t unpacks[][2] = {
		{ 16 | 1 << 16 | 4 << 24, 0 }, { 16 | 2 << 16 | 8 << 24, 5 }, { 16 | 4 << 16 | 8 << 24, 0x80000003 },
		{ 8 | 8 << 16 | 16 << 24, 1 }, { 4 | 1 << 16 | 32 << 24, 0 }, { 8 | 4 << 16 | 4 << 24, 0x80000001 },
	};
	test(6);
	for (unsigned i = 0; i < sizeof(unpacks) / sizeof(unpacks[0]); ++i) {
		uint32_t const info[2] = { unpacks[i][0], unpacks[i][1] };
		dest = buffer(36);
		SWI(0x10, raw + 64, dest, info, 0);
		putResult();
	}

	test(7);
	dest = buffer(132);
	SWI(0x11, lz, dest, 0, 0);
	putResult();
	callback(8, 0x12, lzSafe, 132);
	callback(9, 0x12, lz, 132);

	test(10);
	dest = buffer(132);
	SWI(0x14, rlData, dest, 0, 0);
	putResult();
	callback(11, 0x15, rlData, 132);

	test(12);
	dest = buffer(68);
	volatile uint32_t* tree = buffer(132);
	log = buffer(16);
	SWI(0x13, huff8, dest, tree, callbacks);
	putResult();
	test(13);
	dest = buffer(132);
	tree = buffer(132);
	log = buffer(16);
	SWI(0x13, huff4, dest, tree, callbacks);
	putResult();

#if ARM9
	test(14);
	dest = buffer(132);
	SWI(0x16, diff8, dest, 0, 0);
	putResult();
	test(15);
	dest = buffer(132);
	SWI(0x18, diff16, dest, 0, 0);
	putResult();
#else
	test(16);
	for (uint32_t i = 0; i < 64; ++i) {
		SWI(0x1A, i, 0, 0, 0);
		put(result[0]);
	}
	test(17);
	for (uint32_t i = 0; i < 768; i += 5) {
		SWI(0x1B, i, 0, 0, 0);
		put(result[0]);
	}
	SWI(0x1B, 767, 0, 0, 0);
	put(result[0]);
	test(18);
	for (uint32_t i = 0; i < 724; ++i) {
		SWI(0x1C, i, 0, 0, 0);
		put(result[0]);
	}
	test(19);
	REG16(0x04000504) = 0x8100;
	SWI(0x08, 1, 3, 0, 0);
	put(REG16(0x04000504));
	SWI(0x08, 0, 0, 0, 0);
	put(REG16(0x04000504));
#endif

	test(20);
	SWI(0x0F, 0, 0, 0, 0);
	put(result[0]);
	SWI(0x03, 1000, 0, 0, 0);
	putResult();

	// Waiting: VBlankIntrWait four times, and IntrWait with its flag already set (the ARM9 waits for
	// another interrupt anyway; the ARM7 doesn't).
	test(21);
	REG32(IRQ_VECTOR) = (uint32_t) irq;
	REG16(0x04000004) |= 8;
	REG32(0x04000210) = 1;
	REG32(0x04000208) = 1;
	asm volatile("mrs r0, cpsr\n bic r0, r0, #0x80\n msr cpsr_c, r0" ::: "r0");
	for (int i = 0; i < 4; ++i) {
		SWI(0x05, 0, 0, 0, 0);
		put(REG16(0x04000006));
	}
	while (REG16(0x04000006) != 100) {
	}
	REG32(CHECK_BITS) |= 1;
	SWI(0x04, 0, 1, 0, 0);
	put(REG16(0x04000006) >= 150);
	SWI(0x04, 1, 1, 0, 0);
	put(REG16(0x04000006));

	*(volatile uint32_t*) OUT = 0xD0E0D0E0;
	for (;;) {
		SWI(0x05, 0, 0, 0, 0);
	}
}
