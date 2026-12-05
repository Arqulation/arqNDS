/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 * Licensed under the GNU General Public License, version 2 or (at your option) any later version: see LICENSE. */
#ifndef ARQ_NDS_CRYPTO_H
#define ARQ_NDS_CRYPTO_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

struct AesKey {
	uint8_t round[176];
};

// Standard AES-128, bytes in the usual order.
void aesExpandKey(struct AesKey*, const uint8_t bytes[16]);
void aesEncryptBlock(const struct AesKey*, const uint8_t in[16], uint8_t out[16]);

// The DSi's byte-reversed form: keys, blocks and counters as the AES unit and its users hold them.
void dsiAesSetKey(struct AesKey*, const uint8_t dsiKey[16]);
void dsiAesEncryptBlock(const struct AesKey*, const uint8_t in[16], uint8_t out[16]);
void dsiAesCtrIncrement(uint8_t ctr[16], uint32_t by);
// CTR mode in place; ctr moves past the data.
void dsiAesCtr(const struct AesKey*, uint8_t ctr[16], uint8_t* data, size_t length);
// The key scrambler: the normal key from Key_X and Key_Y.
void dsiAesScramble(uint8_t key[16], const uint8_t keyX[16], const uint8_t keyY[16]);

void sha1(const uint8_t* data, size_t length, uint8_t out[20]);

#endif
