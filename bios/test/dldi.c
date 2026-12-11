/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 * Licensed under the GNU General Public License, version 2 or (at your option) any later version: see
 * LICENSE. */

// The DLDI test: a DLDI stub laid out as devkitPro's libraries have it (no driver, a 4K space), and an
// ARM9 program that calls the driver the core put in it. It writes what it saw to main RAM at
// 2100000h (dldi.py reads it): the interface's type and features, what each function gave, the boot
// sector's signature and file system name, and the sectors it wrote and read back through buffers
// at both alignments. The first word it reads from sector 400000 is before its own write, so a second
// run on the same card shows that the first one's write stayed.
#include <stdint.h>

#ifdef TEST_ARM9

struct Dldi {
	uint32_t magic;
	char string[8];
	uint8_t version, driverSize, fixFlags, allocated;
	char name[48];
	uint32_t start, end, glueStart, glueEnd, gotStart, gotEnd, bssStart, bssEnd;
	uint32_t ioType, features;
	int (*startup)(void);
	int (*isInserted)(void);
	int (*readSectors)(uint32_t sector, uint32_t count, void* buffer);
	int (*writeSectors)(uint32_t sector, uint32_t count, const void* buffer);
	int (*clearStatus)(void);
	int (*shutdown)(void);
};

__asm__("	.section .text.dldi, \"ax\"\n"
        "	.align 2\n"
        "	.global dldiStub\n"
        "dldiStub:\n"
        "	.word 0xBF8DA5ED\n"
        "	.asciz \" Chishm\"\n"
        "	.byte 1, 12, 0, 12\n"
        "1:	.ascii \"Default (No interface)\"\n"
        "	.space 48 - (. - 1b)\n"
        "	.word dldiStub, dldiStub + 4096\n"
        "	.word 0, 0, 0, 0, 0, 0\n"
        "	.ascii \"DLDI\"\n"
        "	.word 0\n"
        "	.word 2f, 2f, 2f, 2f, 2f, 2f\n"
        "2:	mov r0, #0\n"
        "	bx lr\n"
        "	.space 4096 - (. - dldiStub)\n"
        "	.text\n");

extern struct Dldi dldiStub;

static uint8_t pattern[3 * 512 + 4] __attribute__((aligned(4)));
static uint8_t back[3 * 512 + 4] __attribute__((aligned(4)));

static uint32_t differences(const uint8_t* a, const uint8_t* b, uint32_t size) {
	uint32_t count = 0;
	for (uint32_t i = 0; i < size; ++i) {
		count += a[i] != b[i];
	}
	return count;
}

void main(void) {
	volatile uint32_t* out = (volatile uint32_t*) 0x02100000;
	struct Dldi* d = &dldiStub;
	out[0] = 0xD1D10000;
	out[1] = d->ioType;
	out[2] = d->features;
	out[3] = (uint32_t) d->startup();
	out[4] = (uint32_t) d->isInserted();
	uint32_t* words = (uint32_t*) back;
	out[5] = (uint32_t) d->readSectors(0, 1, back);
	out[6] = (uint32_t) (back[510] | back[511] << 8);
	out[7] = words[0x52 / 4 + 0] >> 16 | words[0x52 / 4 + 1] << 16;
	d->readSectors(400000, 1, back);
	out[8] = words[0];
	for (uint32_t i = 0; i < 3 * 512; ++i) {
		pattern[1 + i] = (uint8_t) (i * 7 + 3 + (i >> 9));
	}
	out[9] = (uint32_t) d->writeSectors(400000, 3, pattern + 1);
	out[10] = (uint32_t) d->readSectors(400000, 3, back);
	out[11] = differences(back, pattern + 1, 3 * 512);
	out[12] = (uint32_t) d->readSectors(400001, 2, back + 3);
	out[13] = differences(back + 3, pattern + 1 + 512, 2 * 512);
	out[14] = (uint32_t) d->readSectors(0x7FFFFFF0, 1, back);
	out[15] = words[0] | words[64];
	out[16] = (uint32_t) d->clearStatus();
	out[17] = (uint32_t) d->shutdown();
	out[0] = 0xD1D1D0E0;
}

#else

void main(void) {
	for (;;) {
	}
}

#endif
