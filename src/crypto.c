/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 * Licensed under the GNU General Public License, version 2 or (at your option) any later version: see LICENSE. */
#include "crypto.h"

#include <string.h>

// AES-128 (FIPS-197) on byte strings in the standard order. The DSi keeps keys, blocks and counters
// byte-reversed ("DSi AES Little-Endian" chapters), which the dsiAes functions below take care of.

static uint8_t sbox[256];
static bool tablesReady;

static uint8_t times2(uint8_t x) {
	return (uint8_t) (x << 1 ^ (x & 0x80 ? 0x1B : 0));
}

static void makeTables(void) {
	// The S-box from the multiplicative inverse in GF(2^8) and the affine map.
	uint8_t pow[256], log[256];
	uint8_t x = 1;
	for (int i = 0; i < 256; ++i) {
		pow[i] = x;
		log[x] = (uint8_t) i;
		x ^= times2(x);
	}
	for (int i = 0; i < 256; ++i) {
		uint8_t inverse = i ? pow[255 - log[i]] : 0;
		uint8_t s = inverse;
		for (int r = 1; r <= 4; ++r) {
			s ^= (uint8_t) (inverse << r | inverse >> (8 - r));
		}
		sbox[i] = s ^ 0x63;
	}
	tablesReady = true;
}

void aesExpandKey(struct AesKey* key, const uint8_t bytes[16]) {
	if (!tablesReady) {
		makeTables();
	}
	memcpy(key->round, bytes, 16);
	uint8_t rcon = 1;
	for (int i = 16; i < 176; i += 4) {
		uint8_t t[4];
		memcpy(t, key->round + i - 4, 4);
		if (i % 16 == 0) {
			uint8_t first = t[0];
			t[0] = sbox[t[1]] ^ rcon;
			t[1] = sbox[t[2]];
			t[2] = sbox[t[3]];
			t[3] = sbox[first];
			rcon = times2(rcon);
		}
		for (int j = 0; j < 4; ++j) {
			key->round[i + j] = key->round[i - 16 + j] ^ t[j];
		}
	}
}

void aesEncryptBlock(const struct AesKey* key, const uint8_t in[16], uint8_t out[16]) {
	uint8_t s[16];
	for (int i = 0; i < 16; ++i) {
		s[i] = in[i] ^ key->round[i];
	}
	for (int round = 1; round <= 10; ++round) {
		uint8_t t[16];
		// SubBytes and ShiftRows: byte (row r, column c) comes from column c + r.
		for (int c = 0; c < 4; ++c) {
			for (int r = 0; r < 4; ++r) {
				t[c * 4 + r] = sbox[s[((c + r) & 3) * 4 + r]];
			}
		}
		if (round < 10) {
			// MixColumns.
			for (int c = 0; c < 4; ++c) {
				uint8_t* col = t + c * 4;
				uint8_t a0 = col[0], a1 = col[1], a2 = col[2], a3 = col[3];
				uint8_t all = a0 ^ a1 ^ a2 ^ a3;
				col[0] = a0 ^ all ^ times2(a0 ^ a1);
				col[1] = a1 ^ all ^ times2(a1 ^ a2);
				col[2] = a2 ^ all ^ times2(a2 ^ a3);
				col[3] = a3 ^ all ^ times2(a3 ^ a0);
			}
		}
		for (int i = 0; i < 16; ++i) {
			s[i] = t[i] ^ key->round[round * 16 + i];
		}
	}
	memcpy(out, s, 16);
}

static void reverse16(uint8_t* out, const uint8_t* in) {
	for (int i = 0; i < 16; ++i) {
		out[i] = in[15 - i];
	}
}

void dsiAesSetKey(struct AesKey* key, const uint8_t dsiKey[16]) {
	uint8_t standard[16];
	reverse16(standard, dsiKey);
	aesExpandKey(key, standard);
}

void dsiAesEncryptBlock(const struct AesKey* key, const uint8_t in[16], uint8_t out[16]) {
	uint8_t a[16], b[16];
	reverse16(a, in);
	aesEncryptBlock(key, a, b);
	reverse16(out, b);
}

void dsiAesCtrIncrement(uint8_t ctr[16], uint32_t by) {
	// The counter is a little-endian 128-bit number.
	uint64_t carry = by;
	for (int i = 0; i < 16 && carry; ++i) {
		carry += ctr[i];
		ctr[i] = (uint8_t) carry;
		carry >>= 8;
	}
}

void dsiAesCtr(const struct AesKey* key, uint8_t ctr[16], uint8_t* data, size_t length) {
	uint8_t pad[16];
	for (size_t at = 0; at < length; at += 16) {
		dsiAesEncryptBlock(key, ctr, pad);
		dsiAesCtrIncrement(ctr, 1);
		size_t n = length - at < 16 ? length - at : 16;
		for (size_t i = 0; i < n; ++i) {
			data[at + i] ^= pad[i];
		}
	}
}

void dsiAesScramble(uint8_t key[16], const uint8_t keyX[16], const uint8_t keyY[16]) {
	// Key = ((Key_X XOR Key_Y) + FFFEFB4E295902582A680F5F1A4F3E79h) ROL 42, as little-endian numbers
	// ("DSi AES I/O Ports").
	static const uint8_t constant[16] = { 0x79, 0x3E, 0x4F, 0x1A, 0x5F, 0x0F, 0x68, 0x2A, 0x58, 0x02, 0x59, 0x29, 0x4E, 0xFB, 0xFE, 0xFF };
	uint8_t sum[16];
	unsigned carry = 0;
	for (int i = 0; i < 16; ++i) {
		carry += (unsigned) (keyX[i] ^ keyY[i]) + constant[i];
		sum[i] = (uint8_t) carry;
		carry >>= 8;
	}
	// Rotating left by 42 bits: 5 bytes and 2 bits.
	for (int i = 0; i < 16; ++i) {
		uint8_t hi = sum[(i - 5 + 16) % 16];
		uint8_t lo = sum[(i - 6 + 16) % 16];
		key[i] = (uint8_t) (hi << 2 | lo >> 6);
	}
}

// SHA-1 (FIPS 180-4).

static uint32_t rol32(uint32_t x, int n) {
	return x << n | x >> (32 - n);
}

static void sha1Block(uint32_t h[5], const uint8_t* p) {
	uint32_t w[80];
	for (int i = 0; i < 16; ++i) {
		w[i] = (uint32_t) p[i * 4] << 24 | (uint32_t) p[i * 4 + 1] << 16 | (uint32_t) p[i * 4 + 2] << 8 | p[i * 4 + 3];
	}
	for (int i = 16; i < 80; ++i) {
		w[i] = rol32(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);
	}
	uint32_t a = h[0], b = h[1], c = h[2], d = h[3], e = h[4];
	for (int i = 0; i < 80; ++i) {
		uint32_t f, k;
		if (i < 20) {
			f = (b & c) | (~b & d);
			k = 0x5A827999;
		} else if (i < 40) {
			f = b ^ c ^ d;
			k = 0x6ED9EBA1;
		} else if (i < 60) {
			f = (b & c) | (b & d) | (c & d);
			k = 0x8F1BBCDC;
		} else {
			f = b ^ c ^ d;
			k = 0xCA62C1D6;
		}
		uint32_t t = rol32(a, 5) + f + e + k + w[i];
		e = d;
		d = c;
		c = rol32(b, 30);
		b = a;
		a = t;
	}
	h[0] += a;
	h[1] += b;
	h[2] += c;
	h[3] += d;
	h[4] += e;
}

void sha1(const uint8_t* data, size_t length, uint8_t out[20]) {
	uint32_t h[5] = { 0x67452301, 0xEFCDAB89, 0x98BADCFE, 0x10325476, 0xC3D2E1F0 };
	size_t at = 0;
	for (; at + 64 <= length; at += 64) {
		sha1Block(h, data + at);
	}
	uint8_t tail[128] = { 0 };
	size_t rest = length - at;
	memcpy(tail, data + at, rest);
	tail[rest] = 0x80;
	size_t total = rest + 9 <= 64 ? 64 : 128;
	uint64_t bits = (uint64_t) length * 8;
	for (int i = 0; i < 8; ++i) {
		tail[total - 1 - i] = (uint8_t) (bits >> (8 * i));
	}
	sha1Block(h, tail);
	if (total == 128) {
		sha1Block(h, tail + 64);
	}
	for (int i = 0; i < 5; ++i) {
		out[i * 4] = (uint8_t) (h[i] >> 24);
		out[i * 4 + 1] = (uint8_t) (h[i] >> 16);
		out[i * 4 + 2] = (uint8_t) (h[i] >> 8);
		out[i * 4 + 3] = (uint8_t) h[i];
	}
}
