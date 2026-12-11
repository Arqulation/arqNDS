/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 * Licensed under the GNU General Public License, version 2 or (at your option) any later version: see LICENSE. */

// The replacement BIOS's functions in C, built once for each processor (BIOS_ARM9, BIOS_ARM7). What
// each takes and gives is GBATEK's ("BIOS Functions"). This is ROM: nothing here may be written, so
// there is no data but constants.
#include <stdint.h>

#ifdef BIOS_ARM9
#define ARM9 1
#else
#define ARM9 0
#endif

#define REG8(a) (*(volatile uint8_t*) (a))
#define REG16(a) (*(volatile uint16_t*) (a))
#define REG32(a) (*(volatile uint32_t*) (a))
enum { IME = 0x04000208 };

// start.S
volatile uint32_t* checkBits(void);
void halt(void);
void waitByLoop(int32_t count);

static uint32_t read32(const volatile uint8_t* p) {
	return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t) p[3] << 24;
}

// ---- Halting

// The flags of mask an interrupt handler has set in the check bits, taken out of them, with IME off
// while they're looked at. IME is left on.
static uint32_t consume(volatile uint32_t* check, uint32_t mask) {
	REG32(IME) = 0;
	uint32_t const got = *check & mask;
	if (got) {
		*check = *check & ~got;
	}
	REG32(IME) = 1;
	return got;
}

// IntrWait: halts until an interrupt of mask has set its check bit; with discard, those set before
// don't count. The ARM9's waits for at least one interrupt even when one was set before, as the
// console's does.
void intrWait(uint32_t discard, uint32_t mask) {
	volatile uint32_t* const check = checkBits();
	if (discard) {
		REG32(IME) = 0;
		*check = *check & ~mask;
		REG32(IME) = 1;
	} else if (!ARM9 && consume(check, mask)) {
		return;
	}
	do {
		halt();
	} while (!consume(check, mask));
}

void vblankIntrWait(void) {
	intrWait(1, 1);
}

// ---- Copying and filling

// The ARM7's refuses a source in the BIOS, at the start or the end.
static int sourceProtected(uint32_t source, uint32_t bytes) {
	return !ARM9 && (source < 0x4000 || source + bytes - 1 < 0x4000);
}

// CpuSet: count (bits 0-20) halfwords, or words with bit 26, copied, or filled from the first with
// bit 24.
void cpuSet(uint32_t source, uint32_t dest, uint32_t control) {
	uint32_t count = control & 0x1FFFFF;
	int const fill = control >> 24 & 1, words = control >> 26 & 1;
	if (sourceProtected(source, fill ? (words ? 4 : 2) : count << (words ? 2 : 1))) {
		return;
	}
	if (words) {
		volatile uint32_t* s = (volatile uint32_t*) (source & ~3u);
		volatile uint32_t* d = (volatile uint32_t*) (dest & ~3u);
		if (fill) {
			uint32_t const value = *s;
			for (; count; --count) {
				*d++ = value;
			}
		} else {
			for (; count; --count) {
				*d++ = *s++;
			}
		}
	} else {
		volatile uint16_t* s = (volatile uint16_t*) (source & ~1u);
		volatile uint16_t* d = (volatile uint16_t*) (dest & ~1u);
		if (fill) {
			uint16_t const value = *s;
			for (; count; --count) {
				*d++ = value;
			}
		} else {
			for (; count; --count) {
				*d++ = *s++;
			}
		}
	}
}

// ---- Arithmetic

// Sqrt: the integer square root, rounded down.
uint32_t squareRoot(uint32_t x) {
	uint32_t root = 0, bit = 1u << 30;
	while (bit > x) {
		bit >>= 2;
	}
	for (; bit; bit >>= 2) {
		if (x >= root + bit) {
			x -= root + bit;
			root = (root >> 1) + bit;
		} else {
			root >>= 1;
		}
	}
	return root;
}

// GetCRC16's CRC (start.S gives r3): CRC-16 with polynomial A001h, over length bytes from an even
// address, two at a time.
uint32_t crc16(uint32_t crc, const volatile uint16_t* data, uint32_t length) {
	crc &= 0xFFFF;
	for (length >>= 1; length; --length) {
		crc ^= *data++;
		for (int bit = 0; bit < 16; ++bit) {
			crc = (crc & 1) ? (crc >> 1) ^ 0xA001 : crc >> 1;
		}
	}
	return crc;
}

// IsDebugger: a retail console's 4 MB.
uint32_t isDebugger(void) {
	return 0;
}

// ---- Unpacking and decompressing

// BitUnPack: units of srcWidth bits (from each byte's low bits up) widened to dstWidth bits and
// packed into words from the low bits up, the offset added to each but zeros unless bit 31 says so.
void bitUnPack(const volatile uint8_t* source, volatile uint32_t* dest, const volatile uint8_t* info) {
	uint32_t length = info[0] | info[1] << 8;
	uint32_t const srcWidth = info[2], dstWidth = info[3], offset = read32(info + 4);
	uint32_t const mask = (1u << srcWidth) - 1;
	uint32_t out = 0, outBits = 0;
	for (; length; --length) {
		uint32_t const byte = *source++;
		for (uint32_t at = 0; at < 8; at += srcWidth) {
			uint32_t value = byte >> at & mask;
			if (value || (offset >> 31)) {
				value += offset & 0x7FFFFFFF;
			}
			out |= value << outBits;
			outBits += dstWidth;
			if (outBits >= 32) {
				*dest++ = out;
				out = 0;
				outBits = 0;
			}
		}
	}
}

// The ...ByCallback functions read the source through the game's functions, each given the source
// address the BIOS has reached: open (with the destination and the parameter) gives the header word,
// negative to give up; close (optional) gives a negative number to report an error.
struct Callbacks {
	int32_t (*open)(uint32_t source, uint32_t dest, uint32_t param);
	int32_t (*close)(uint32_t source);
	uint32_t (*get8)(uint32_t source);
	uint32_t (*get16)(uint32_t source);
	uint32_t (*get32)(uint32_t source);
};

static int32_t closeWith(const struct Callbacks* callbacks, uint32_t source, uint32_t length) {
	if (callbacks->close) {
		int32_t const result = callbacks->close(source);
		if (result < 0) {
			return result;
		}
	}
	return (int32_t) length;
}

// Writing a byte at a time to memory written in halfwords: the low byte waits for the high one.
struct Out16 {
	volatile uint8_t* base;
	uint32_t at;
	uint32_t low;
};

static void put16(struct Out16* out, uint32_t byte) {
	if (out->at & 1) {
		*(volatile uint16_t*) (out->base + out->at - 1) = (uint16_t) (out->low | byte << 8);
	} else {
		out->low = byte;
	}
	out->at++;
}

// LZ77: a flag byte for each eight blocks, the first in bit 7; a set flag is a copy of 3-18 bytes
// from 1-4096 back, else a byte as it is.
void lz77Normal8(const volatile uint8_t* source, volatile uint8_t* dest) {
	uint32_t remaining = read32(source) >> 8;
	source += 4;
	while (remaining) {
		uint32_t flags = *source++;
		for (int block = 0; block < 8 && remaining; ++block, flags <<= 1) {
			if (flags & 0x80) {
				uint32_t const a = *source++, b = *source++;
				uint32_t length = (a >> 4) + 3, back = ((a & 0xF) << 8 | b) + 1;
				for (; length && remaining; --length, --remaining, ++dest) {
					*dest = dest[-(int32_t) back];
				}
			} else {
				*dest++ = *source++;
				remaining--;
			}
		}
	}
}

int32_t lz77Callback16(uint32_t source, uint32_t dest, uint32_t param, const struct Callbacks* callbacks) {
	int32_t const header = callbacks->open(source, dest, param);
	if (header < 0) {
		return header;
	}
	source += 4;
	uint32_t const length = (uint32_t) header >> 8;
	uint32_t remaining = length;
	struct Out16 out = { (volatile uint8_t*) dest, 0, 0 };
	while (remaining) {
		uint32_t flags = callbacks->get8(source++);
		for (int block = 0; block < 8 && remaining; ++block, flags <<= 1) {
			if (flags & 0x80) {
				uint32_t const a = callbacks->get8(source), b = callbacks->get8(source + 1);
				source += 2;
				uint32_t count = (a >> 4) + 3, back = ((a & 0xF) << 8 | b) + 1;
				// What is already in memory, so a byte waiting for its pair reads as it was.
				for (; count && remaining; --count, --remaining) {
					put16(&out, out.base[out.at - back]);
				}
			} else {
				put16(&out, callbacks->get8(source++));
				remaining--;
			}
		}
	}
	return closeWith(callbacks, source, length);
}

// Run lengths: a flag byte, bit 7 for a run of (bits 0-6) + 3 copies of the next byte, else (bits
// 0-6) + 1 bytes as they are.
void rlNormal8(const volatile uint8_t* source, volatile uint8_t* dest) {
	uint32_t remaining = read32(source) >> 8;
	source += 4;
	while (remaining) {
		uint32_t const flag = *source++;
		if (flag & 0x80) {
			uint32_t const value = *source++;
			for (uint32_t count = (flag & 0x7F) + 3; count && remaining; --count, --remaining) {
				*dest++ = (uint8_t) value;
			}
		} else {
			for (uint32_t count = (flag & 0x7F) + 1; count && remaining; --count, --remaining) {
				*dest++ = *source++;
			}
		}
	}
}

int32_t rlCallback16(uint32_t source, uint32_t dest, uint32_t param, const struct Callbacks* callbacks) {
	int32_t const header = callbacks->open(source, dest, param);
	if (header < 0) {
		return header;
	}
	source += 4;
	uint32_t const length = (uint32_t) header >> 8;
	uint32_t remaining = length;
	struct Out16 out = { (volatile uint8_t*) dest, 0, 0 };
	while (remaining) {
		uint32_t const flag = callbacks->get8(source++);
		if (flag & 0x80) {
			uint32_t const value = callbacks->get8(source++);
			for (uint32_t count = (flag & 0x7F) + 3; count && remaining; --count, --remaining) {
				put16(&out, value);
			}
		} else {
			for (uint32_t count = (flag & 0x7F) + 1; count && remaining; --count, --remaining) {
				put16(&out, callbacks->get8(source++));
			}
		}
	}
	return closeWith(callbacks, source, length);
}

// Huffman: the tree (its size byte, then nodes; a node's bits 0-5 lead to its pair of children at
// (its address AND NOT 1) + offset * 2 + 2, bit 7 marks child 0 a symbol and bit 6 child 1) read
// into the buffer, then words of bits from bit 31 down. Symbols of 4 or 8 bits fill words from the
// low bits up.
int32_t huffCallback(uint32_t source, uint32_t dest, volatile uint8_t* tree, const struct Callbacks* callbacks) {
	int32_t const header = callbacks->open(source, dest, (uint32_t) tree);
	if (header < 0) {
		return header;
	}
	source += 4;
	uint32_t const length = (uint32_t) header >> 8, symbolBits = (uint32_t) header & 0xF;
	uint32_t const treeBytes = (callbacks->get8(source) + 1) * 2;
	for (uint32_t i = 0; i < treeBytes; ++i) {
		tree[i] = (uint8_t) callbacks->get8(source + i);
	}
	source += treeBytes;
	volatile uint32_t* d = (volatile uint32_t*) dest;
	volatile uint8_t* const root = tree + 1;
	volatile uint8_t* node = root;
	uint32_t remaining = length, out = 0, outBits = 0;
	while (remaining) {
		uint32_t bits = callbacks->get32(source);
		source += 4;
		for (int i = 0; i < 32 && remaining; ++i, bits <<= 1) {
			uint32_t const value = *node, one = bits >> 31;
			volatile uint8_t* const child = (volatile uint8_t*) (((uint32_t) node & ~1u) + (value & 0x3F) * 2 + 2 + one);
			if (value & (one ? 0x40 : 0x80)) {
				out |= (uint32_t) *child << outBits;
				outBits += symbolBits;
				node = root;
				if (outBits >= 32) {
					*d++ = out;
					out = 0;
					outBits = 0;
					remaining = remaining > 4 ? remaining - 4 : 0;
				}
			} else {
				node = child;
			}
		}
	}
	return closeWith(callbacks, source, length);
}

#ifdef BIOS_ARM9
// Differences: the first byte (or halfword) as it is, each after it added to the one before.
void diff8Normal8(const volatile uint8_t* source, volatile uint8_t* dest) {
	uint32_t const length = read32(source) >> 8;
	uint32_t value = 0;
	for (uint32_t i = 0; i < length; ++i) {
		value += source[4 + i];
		dest[i] = (uint8_t) value;
	}
}

void diff16(const volatile uint8_t* source, volatile uint16_t* dest) {
	uint32_t const length = read32(source) >> 8;
	const volatile uint16_t* s = (const volatile uint16_t*) (source + 4);
	uint32_t value = 0;
	for (uint32_t i = 0; i < length / 2; ++i) {
		value += s[i];
		dest[i] = (uint16_t) value;
	}
}

// CustomPost: POSTFLG.
void customPost(uint32_t value) {
	REG32(0x04000300) = value;
}
#else
#include "tables.h"

// SoundBias: SOUNDBIAS's level a step at a time to 200h (or 0 when r0 is 0), waiting delay loops
// after each, its other bits kept.
void soundBias(uint32_t up, uint32_t delay) {
	uint32_t const target = up ? 0x200 : 0;
	uint32_t level = REG16(0x04000504) & 0x3FF;
	while (level != target) {
		level = level < target ? level + 1 : level - 1;
		REG16(0x04000504) = (uint16_t) ((REG16(0x04000504) & ~0x3FFu) | level);
		waitByLoop((int32_t) delay);
	}
}

// Sleep, CustomHalt: HALTCNT.
void sleep(void) {
	REG8(0x04000301) = 0xC0;
}

void customHalt(uint32_t r0, uint32_t r1, uint32_t value) {
	(void) r0;
	(void) r1;
	REG8(0x04000301) = (uint8_t) value;
}

uint32_t getSineTable(uint32_t i) {
	return sineTable[i & 0x3F];
}

uint32_t getPitchTable(uint32_t i) {
	return pitchTable[i < 0x300 ? i : 0x2FF];
}

uint32_t getVolumeTable(uint32_t i) {
	return volumeTable[i < 0x2D4 ? i : 0x2D3];
}

// GetBootProcs: the console's hands out its boot procedures; a booted game has no use for them.
uint32_t getBootProcs(void) {
	return 0;
}
#endif
