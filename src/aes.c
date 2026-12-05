/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 * Licensed under the GNU General Public License, version 2 or (at your option) any later version: see LICENSE. */
#include "dsi.h"

#include <string.h>

// The ARM7's AES unit ("DSi AES I/O Ports"): AES-CTR and the DSi's AES-CCM, 16 bytes at a time
// from the write FIFO to the read FIFO, four key slots with the Key_X/Key_Y scrambler. Blocks are
// processed as soon as a whole one is in and there is room for it.
//
// NDMA feeds it in turns: input is asked for when both FIFOs are empty, output once the read FIFO
// holds a DMA block, so a transfer can't overrun either FIFO.

static void bytesFromWords(uint8_t out[16], const uint32_t* words) {
	for (int i = 0; i < 16; ++i) {
		out[i] = (uint8_t) (words[i / 4] >> ((i & 3) * 8));
	}
}

static void pushOut(struct AesUnit* aes, const uint8_t block[16]) {
	for (int i = 0; i < 4; ++i) {
		uint32_t const w = block[i * 4] | (uint32_t) block[i * 4 + 1] << 8 | (uint32_t) block[i * 4 + 2] << 16 | (uint32_t) block[i * 4 + 3] << 24;
		if (aes->outCount < 16) {
			aes->outFifo[aes->outCount++] = w;
		}
	}
}

static void popIn(struct AesUnit* aes, uint8_t block[16]) {
	bytesFromWords(block, aes->inFifo);
	memmove(aes->inFifo, aes->inFifo + 4, (size_t) (aes->inCount - 4) * sizeof(uint32_t));
	aes->inCount -= 4;
}

static int macBytes(const struct AesUnit* aes) {
	int const n = (int) ((aes->control >> 16) & 7);
	return n * 2 + 2 < 4 ? 4 : n * 2 + 2;
}

static void encrypt(struct AesUnit* aes, uint8_t block[16]) {
	dsiAesEncryptBlock(&aes->key, block, block);
}

static void startTransfer(struct AesUnit* aes) {
	int const mode = (int) ((aes->control >> 28) & 3);
	aes->assocLeft = aes->blockCount & 0xFFFF;
	aes->payloadLeft = aes->blockCount >> 16;
	aes->macPending = false;
	aes->macWordsIn = 0;
	aes->control &= ~(1u << 21);
	if (mode >= 2) {
		memcpy(aes->ctr, aes->iv, 16);
		aes->assocLeft = 0;
		return;
	}
	// CCM: CTR = 00h,00h,00h,IV[00h..0Bh],02h; CBC = length, IV, flags, then encrypted once.
	memset(aes->ctr, 0, 16);
	memcpy(aes->ctr + 3, aes->iv, 12);
	aes->ctr[15] = 0x02;
	uint32_t const length = aes->payloadLeft * 16;
	aes->cbc[0] = (uint8_t) length;
	aes->cbc[1] = (uint8_t) (length >> 8);
	aes->cbc[2] = (uint8_t) (length >> 16);
	memcpy(aes->cbc + 3, aes->iv, 12);
	aes->cbc[15] = (uint8_t) ((aes->assocLeft ? 0x40 : 0) | (macBytes(aes) / 2 - 1) << 3 | 2);
	encrypt(aes, aes->cbc);
}

// The tag: CBC XOR the counter block with count 0, its top mac-size bytes, zero-padded below.
static void finishMac(struct AesUnit* aes, uint8_t mac[16]) {
	uint8_t s0[16];
	memcpy(s0, aes->ctr, 16);
	s0[0] = s0[1] = s0[2] = 0;
	encrypt(aes, s0);
	int const z = macBytes(aes);
	memset(mac, 0, 16);
	for (int i = 16 - z; i < 16; ++i) {
		mac[i] = aes->cbc[i] ^ s0[i];
	}
}

static void finish(struct NDS* nds) {
	struct AesUnit* aes = &nds->dsi->aes;
	aes->control &= ~0x80000000u;
	if (aes->control & (1u << 30)) {
		ndsRequestIrq7Ext(nds, IRQ2_AES);
	}
}

static void process(struct NDS* nds) {
	struct AesUnit* aes = &nds->dsi->aes;
	int const mode = (int) ((aes->control >> 28) & 3);
	while ((aes->control & 0x80000000u) && aes->inCount >= 4 && aes->outCount <= 12) {
		uint8_t block[16];
		if (aes->macPending) {
			// CCM decryption: the expected MAC follows the payload in the write FIFO.
			popIn(aes, block);
			uint8_t mac[16];
			finishMac(aes, mac);
			if (memcmp(mac, block, 16) == 0) {
				aes->control |= 1u << 21;
			}
			aes->macPending = false;
			finish(nds);
			break;
		}
		popIn(aes, block);
		if (aes->assocLeft) {
			for (int i = 0; i < 16; ++i) {
				aes->cbc[i] ^= block[i];
			}
			encrypt(aes, aes->cbc);
			if (aes->control & (1u << 19)) {
				pushOut(aes, block);
			}
			--aes->assocLeft;
		} else if (aes->payloadLeft) {
			uint8_t pad[16];
			dsiAesCtrIncrement(aes->ctr, mode >= 2 ? 0 : 1);
			memcpy(pad, aes->ctr, 16);
			encrypt(aes, pad);
			if (mode >= 2) {
				dsiAesCtrIncrement(aes->ctr, 1);
			}
			uint8_t result[16];
			for (int i = 0; i < 16; ++i) {
				result[i] = block[i] ^ pad[i];
			}
			if (mode < 2) {
				const uint8_t* plain = mode == 1 ? block : result;
				for (int i = 0; i < 16; ++i) {
					aes->cbc[i] ^= plain[i];
				}
				encrypt(aes, aes->cbc);
			}
			pushOut(aes, result);
			--aes->payloadLeft;
		}
		if (!aes->assocLeft && !aes->payloadLeft) {
			if (mode == 1) {
				uint8_t mac[16];
				finishMac(aes, mac);
				pushOut(aes, mac);
				finish(nds);
			} else if (mode == 0) {
				if (aes->control & (1u << 20)) {
					uint8_t mac[16];
					finishMac(aes, mac);
					if (memcmp(mac, aes->mac, 16) == 0) {
						aes->control |= 1u << 21;
					}
					finish(nds);
				} else {
					aes->macPending = true;
				}
			} else {
				finish(nds);
			}
		}
	}
	// DMA requests.
	static const int readSizes[4] = { 4, 8, 12, 16 };
	int const readSize = readSizes[(aes->control >> 14) & 3];
	if (aes->outCount >= readSize || (!(aes->control & 0x80000000u) && aes->outCount > 0)) {
		ndmaTrigger(nds, false, 0x0B);
	}
	if ((aes->control & 0x80000000u) && aes->inCount == 0 && aes->outCount == 0) {
		ndmaTrigger(nds, false, 0x0A);
	}
}

bool aesDataRequest(const struct NDS* nds, bool output) {
	const struct AesUnit* aes = &nds->dsi->aes;
	static const int readSizes[4] = { 4, 8, 12, 16 };
	if (output) {
		return aes->outCount >= readSizes[(aes->control >> 14) & 3] || (!(aes->control & 0x80000000u) && aes->outCount > 0);
	}
	return (aes->control & 0x80000000u) && aes->inCount == 0 && aes->outCount == 0;
}

void aesSetKeyBytes(struct NDS* nds, int slot, int which, const uint8_t bytes[16]) {
	struct AesUnit* aes = &nds->dsi->aes;
	memcpy(aes->keys[slot][which], bytes, 16);
	if (which == 2) {
		dsiAesScramble(aes->keys[slot][0], aes->keys[slot][1], aes->keys[slot][2]);
	}
}

uint32_t aesRead(struct NDS* nds, uint32_t address, int size) {
	struct AesUnit* aes = &nds->dsi->aes;
	uint32_t const a = address & 0xFF & ~3u;
	uint32_t value = 0;
	if (a == 0x00) {
		value = (aes->control & 0xFFFFFC00u & ~(1u << 24) & ~(1u << 25)) | (uint32_t) aes->inCount | (uint32_t) aes->outCount << 5;
	} else if (a == 0x0C) {
		if (aes->outCount) {
			value = aes->outFifo[0];
			memmove(aes->outFifo, aes->outFifo + 1, (size_t) (aes->outCount - 1) * sizeof(uint32_t));
			--aes->outCount;
			process(nds);
		}
	}
	value >>= (address & 3) * 8;
	return size == 4 ? value : size == 2 ? value & 0xFFFF : value & 0xFF;
}

void aesWrite(struct NDS* nds, uint32_t address, uint32_t value, int size) {
	struct AesUnit* aes = &nds->dsi->aes;
	uint32_t const a = address & 0xFF;
	if (a >= 0x20) {
		// IV, MAC and the keys take bytes.
		for (int i = 0; i < size; ++i) {
			uint32_t const at = a + (uint32_t) i;
			uint8_t const b = (uint8_t) (value >> (8 * i));
			if (at < 0x30) {
				aes->iv[at - 0x20] = b;
			} else if (at < 0x40) {
				aes->mac[at - 0x30] = b;
			} else {
				int const slot = (int) (at - 0x40) / 0x30;
				int const offset = (int) (at - 0x40) % 0x30;
				aes->keys[slot][offset / 16][offset % 16] = b;
				// Writing the last word of Key_Y makes the normal key from Key_X and Key_Y.
				if (offset >= 0x2C) {
					dsiAesScramble(aes->keys[slot][0], aes->keys[slot][1], aes->keys[slot][2]);
				}
			}
		}
		return;
	}
	uint32_t const word = a & ~3u;
	uint32_t const shift = (a & 3) * 8;
	uint32_t const mask = (size == 4 ? 0xFFFFFFFFu : size == 2 ? 0xFFFFu : 0xFFu) << shift;
	value <<= shift;
	switch (word) {
	case 0x00: {
		uint32_t const was = aes->control;
		if (value & mask & (1u << 10)) {
			aes->inCount = 0;
		}
		if (value & mask & (1u << 11)) {
			aes->outCount = 0;
		}
		uint32_t const writable = mask & 0xFC1FF000u;
		aes->control = (aes->control & ~writable) | (value & writable);
		if (value & mask & (1u << 24)) {
			int const slot = (int) ((aes->control >> 26) & 3);
			dsiAesSetKey(&aes->key, aes->keys[slot][0]);
		}
		if (!(was & 0x80000000u) && (aes->control & 0x80000000u)) {
			startTransfer(aes);
			if (!aes->assocLeft && !aes->payloadLeft) {
				finish(nds);
			}
		}
		process(nds);
		break;
	}
	case 0x04:
		aes->blockCount = (aes->blockCount & ~mask) | (value & mask);
		break;
	case 0x08:
		if (aes->inCount < 16) {
			aes->inFifo[aes->inCount++] = value >> shift;
		}
		process(nds);
		break;
	}
}
