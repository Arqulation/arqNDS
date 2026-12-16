// Checks the DSP core (src/dsp/teak.c) against instruction results recorded on hardware: each case
// is the registers and two 512-word memory windows before and after one instruction.
//   teaktest FILE [--quiet]
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../src/dsp/teak.h"

extern int teakDecodeClashes;

enum { SPACE_X = 0x6400, SPACE_Y = 0xCC00, SPACE = 0x200, STATE = 2152, CASE = 4312 };

struct State {
	uint64_t a[2], b[2];
	uint32_t p[2];
	uint16_t r[8], x[2], y[2];
	uint16_t stepi0, stepj0, mixp, sv, repc, lc, cfgi, cfgj, stt0, stt1, stt2, mod0, mod1, mod2;
	uint16_t ar[2], arp[4];
	uint16_t spaceX[SPACE], spaceY[SPACE];
};

static uint16_t u16(const uint8_t* p) {
	return (uint16_t) (p[0] | p[1] << 8);
}

static uint32_t u32(const uint8_t* p) {
	return (uint32_t) u16(p) | (uint32_t) u16(p + 2) << 16;
}

static uint64_t u64(const uint8_t* p) {
	return (uint64_t) u32(p) | (uint64_t) u32(p + 4) << 32;
}

static void parse(const uint8_t* p, struct State* s) {
	for (int i = 0; i < 2; ++i) {
		s->a[i] = u64(p + i * 8);
		s->b[i] = u64(p + 16 + i * 8);
		s->p[i] = u32(p + 32 + i * 4);
		s->x[i] = u16(p + 56 + i * 2);
		s->y[i] = u16(p + 60 + i * 2);
		s->ar[i] = u16(p + 92 + i * 2);
	}
	for (int i = 0; i < 8; ++i) {
		s->r[i] = u16(p + 40 + i * 2);
	}
	uint16_t* const words[] = { &s->stepi0, &s->stepj0, &s->mixp, &s->sv, &s->repc, &s->lc, &s->cfgi, &s->cfgj, &s->stt0, &s->stt1, &s->stt2, &s->mod0, &s->mod1, &s->mod2 };
	for (int i = 0; i < 14; ++i) {
		*words[i] = u16(p + 64 + i * 2);
	}
	for (int i = 0; i < 4; ++i) {
		s->arp[i] = u16(p + 96 + i * 2);
	}
	for (int i = 0; i < SPACE; ++i) {
		s->spaceX[i] = u16(p + 104 + i * 2);
		s->spaceY[i] = u16(p + 104 + SPACE * 2 + i * 2);
	}
}

static uint16_t data[0x10000];
static uint16_t program[0x40000];

static uint16_t programRead(void* user, uint32_t address) {
	(void) user;
	return program[address & 0x3FFFF];
}

static void programWrite(void* user, uint32_t address, uint16_t value) {
	(void) user;
	program[address & 0x3FFFF] = value;
}

static uint16_t dataRead(void* user, uint16_t address) {
	(void) user;
	return data[address];
}

static void dataWrite(void* user, uint16_t address, uint16_t value) {
	(void) user;
	data[address] = value;
}

static uint64_t sx40(uint64_t v) {
	v &= 0xFFFFFFFFFFu;
	return (v ^ 0x8000000000u) - 0x8000000000u;
}

static int mismatches;
static bool quiet;
#include <stdbool.h>

static void check(const char* name, uint64_t expected, uint64_t actual) {
	if (expected != actual) {
		if (!quiet && mismatches < 6) {
			printf("  %s: %010llx != %010llx\n", name, (unsigned long long) (expected & 0xFFFFFFFFFFu), (unsigned long long) (actual & 0xFFFFFFFFFFu));
		}
		++mismatches;
	}
}

int main(int argc, char** argv) {
	if (argc < 2) {
		fprintf(stderr, "teaktest FILE [--quiet]\n");
		return 2;
	}
	quiet = argc > 2 && !strcmp(argv[2], "--quiet");
	FILE* f = fopen(argv[1], "rb");
	if (!f) {
		perror(argv[1]);
		return 2;
	}
	teakInit();
	printf("decode clashes: %d\n", teakDecodeClashes);
	struct TeakBus const bus = { NULL, programRead, programWrite, dataRead, dataWrite };
	static uint8_t raw[CASE];
	static struct Teak t;
	int total = 0, passed = 0, skipped = 0, failed = 0;
	// Failures by the opcode's top 8 bits, to see which families are off.
	static int byTop[256];
	while (fread(raw, CASE, 1, f) == 1) {
		struct State before, after;
		parse(raw, &before);
		parse(raw + STATE, &after);
		uint16_t const opcode = u16(raw + 2 * STATE), expand = u16(raw + 2 * STATE + 2);
		teakReset(&t);
		t.acc[0] = before.a[0];
		t.acc[1] = before.a[1];
		t.acc[2] = before.b[0];
		t.acc[3] = before.b[1];
		t.p[0] = before.p[0];
		t.p[1] = before.p[1];
		memcpy(t.r, before.r, sizeof(t.r));
		memcpy(t.x, before.x, sizeof(t.x));
		memcpy(t.y, before.y, sizeof(t.y));
		t.stepi0 = before.stepi0;
		t.stepj0 = before.stepj0;
		t.mixp = before.mixp;
		t.sv = before.sv;
		t.repc = before.repc;
		teakSetLc(&t, before.lc);
		teakSet(&t, TEAK_CFGI, before.cfgi);
		teakSet(&t, TEAK_CFGJ, before.cfgj);
		teakSet(&t, TEAK_STT0, before.stt0);
		teakSet(&t, TEAK_STT1, before.stt1);
		teakSet(&t, TEAK_STT2, before.stt2);
		teakSet(&t, TEAK_MOD0, before.mod0);
		teakSet(&t, TEAK_MOD1, before.mod1);
		teakSet(&t, TEAK_MOD2, before.mod2);
		teakSet(&t, TEAK_AR0, before.ar[0]);
		teakSet(&t, TEAK_AR1, before.ar[1]);
		for (int i = 0; i < 4; ++i) {
			teakSet(&t, TEAK_ARP0 + i, before.arp[i]);
		}
		for (int i = 0; i < SPACE; ++i) {
			data[SPACE_X + i] = before.spaceX[i];
			data[SPACE_Y + i] = before.spaceY[i];
		}
		program[0] = opcode;
		program[1] = expand;
		teakStep(&t, &bus);
		if (t.bad) {
			++skipped;
			continue;
		}
		++total;
		// Count the accumulators' mismatches silently first; print a failing case's details after.
		bool const loud = !(argc > 2 && !strcmp(argv[2], "--quiet")) && failed < 300;
		quiet = true;
		mismatches = 0;
		check("a0", sx40(after.a[0]), t.acc[0]);
		check("a1", sx40(after.a[1]), t.acc[1]);
		check("b0", sx40(after.b[0]), t.acc[2]);
		check("b1", sx40(after.b[1]), t.acc[3]);
		int const failedHere = mismatches;
		quiet = !loud;
		mismatches = 0;
		uint16_t const words[][2] = {
			{ after.r[0], t.r[0] }, { after.r[1], t.r[1] }, { after.r[2], t.r[2] }, { after.r[3], t.r[3] },
			{ after.r[4], t.r[4] }, { after.r[5], t.r[5] }, { after.r[6], t.r[6] }, { after.r[7], t.r[7] },
			{ after.x[0], t.x[0] }, { after.x[1], t.x[1] }, { after.y[0], t.y[0] }, { after.y[1], t.y[1] },
			{ after.stepi0, t.stepi0 }, { after.stepj0, t.stepj0 }, { after.mixp, t.mixp }, { after.sv, t.sv },
			{ after.repc, t.repc }, { after.lc, teakLc(&t) }, { after.cfgi, teakGet(&t, TEAK_CFGI) }, { after.cfgj, teakGet(&t, TEAK_CFGJ) },
			{ after.stt0, teakGet(&t, TEAK_STT0) }, { after.stt1, teakGet(&t, TEAK_STT1) }, { after.stt2, teakGet(&t, TEAK_STT2) },
			{ after.mod0, teakGet(&t, TEAK_MOD0) }, { after.mod1, teakGet(&t, TEAK_MOD1) }, { after.mod2, teakGet(&t, TEAK_MOD2) },
			{ after.ar[0], teakGet(&t, TEAK_AR0) }, { after.ar[1], teakGet(&t, TEAK_AR1) },
			{ after.arp[0], teakGet(&t, TEAK_ARP0) }, { after.arp[1], teakGet(&t, TEAK_ARP1) },
			{ after.arp[2], teakGet(&t, TEAK_ARP2) }, { after.arp[3], teakGet(&t, TEAK_ARP3) },
		};
		static const char* const names[] = { "r0", "r1", "r2", "r3", "r4", "r5", "r6", "r7", "x0", "x1", "y0", "y1", "stepi0", "stepj0", "mixp", "sv",
		                                     "repc", "lc", "cfgi", "cfgj", "stt0", "stt1", "stt2", "mod0", "mod1", "mod2", "ar0", "ar1", "arp0", "arp1", "arp2", "arp3" };
		int bad = failedHere;
		bad += after.p[0] != t.p[0];
		bad += after.p[1] != t.p[1];
		for (size_t i = 0; i < sizeof(words) / sizeof(words[0]); ++i) {
			bad += words[i][0] != words[i][1];
		}
		for (int i = 0; i < SPACE; ++i) {
			bad += after.spaceX[i] != data[SPACE_X + i];
			bad += after.spaceY[i] != data[SPACE_Y + i];
		}
		if (!bad) {
			++passed;
			continue;
		}
		++failed;
		++byTop[opcode >> 8];
		if (loud) {
			printf("case %d: %04X %04X\n", total - 1, opcode, expand);
			check("a0", sx40(after.a[0]), t.acc[0]);
			check("a1", sx40(after.a[1]), t.acc[1]);
			check("b0", sx40(after.b[0]), t.acc[2]);
			check("b1", sx40(after.b[1]), t.acc[3]);
			check("p0", after.p[0], t.p[0]);
			check("p1", after.p[1], t.p[1]);
			for (size_t i = 0; i < sizeof(words) / sizeof(words[0]); ++i) {
				check(names[i], words[i][0], words[i][1]);
			}
			for (int i = 0; i < SPACE; ++i) {
				char name[16];
				snprintf(name, sizeof(name), "[%04X]", SPACE_X + i);
				check(name, after.spaceX[i], data[SPACE_X + i]);
				snprintf(name, sizeof(name), "[%04X]", SPACE_Y + i);
				check(name, after.spaceY[i], data[SPACE_Y + i]);
			}
		}
	}
	fclose(f);
	printf("%d / %d passed, %d failed, %d skipped\n", passed, total, failed, skipped);
	if (failed) {
		printf("failures by opcode top byte:");
		for (int i = 0; i < 256; ++i) {
			if (byTop[i]) {
				printf(" %02X:%d", i, byTop[i]);
			}
		}
		printf("\n");
	}
	return failed ? 1 : 0;
}
