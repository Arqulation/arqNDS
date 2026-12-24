/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 * Licensed under the GNU General Public License, version 2 or (at your option) any later version: see LICENSE. */
#include "dsi.h"

#include <string.h>

// The ARM7's SD/MMC controller ("DSi SD/MMC I/O Ports") with the onboard eMMC on port 1; the SD
// slot (port 0) is empty. The eMMC holds the raw image: its sectors are encrypted, and software
// decrypts them with the AES unit.
//
// Commands answer after their bits and the response have crossed the bus at the selected SDCLK;
// a 512-byte block takes its 1024 nibbles plus framing.

enum {
	SD_CMDRESPEND = 1 << 0,
	SD_DATAEND = 1 << 2,
	SD_INSERTED = 1 << 5,
	SD_WRITABLE = 1 << 7,
	SD_CMDTIMEOUT = 1 << 22,
	SD_RXRDY = 1 << 24,
	SD_TXRQ = 1 << 25,
	SD_ILA = 1u << 31,
	// The bits that are interrupt flags (the rest read the slot's state).
	SD_FLAGS = 0x837F031D,
};

enum { EMMC_IDLE, EMMC_READY, EMMC_IDENT, EMMC_STBY, EMMC_TRAN, EMMC_DATA, EMMC_RCV, EMMC_PRG };

enum { PHASE_NONE, PHASE_RESPONSE, PHASE_READ_BLOCK, PHASE_WRITE_BLOCK };

// eMMC registers, as the launcher keeps them at 2FFD7BCh ("DSi BIOS RAM").
static const uint8_t csd[16] = { 0x40, 0x40, 0x96, 0xE9, 0x7F, 0xDB, 0xF6, 0xDF, 0x01, 0x59, 0x0F, 0x2A, 0x01, 0x26, 0x90, 0x00 };
static const uint32_t ocr = 0x80FF8080;

static int64_t sdclk(const struct Sdmmc* sd) {
	// HCLK/2 .. HCLK/512, in ARM9 cycles per SDCLK.
	uint8_t const div = (uint8_t) sd->clockControl;
	int shift = 0;
	while (shift < 8 && !(div & (1 << shift)) && div) {
		++shift;
	}
	int64_t const hclk = div ? (int64_t) 4 << shift : 2;
	return hclk * 2;
}

// The same controller serves the wifi chip at 4004A00h (dsiwifi.c), with interrupts, a DMA request and
// an event of its own.
static bool wifiPort(const struct NDS* nds, const struct Sdmmc* sd) {
	return sd != &nds->dsi->sd;
}

static uint32_t irqBit(const struct NDS* nds, const struct Sdmmc* sd) {
	return wifiPort(nds, sd) ? IRQ2_SDIO : IRQ2_SDMMC;
}

static void trigger(struct NDS* nds, const struct Sdmmc* sd) {
	ndmaTrigger(nds, false, wifiPort(nds, sd) ? 0x09 : 0x08);
}

static void arm(struct NDS* nds, const struct Sdmmc* sd, int64_t when) {
	if (wifiPort(nds, sd)) {
		dsiWifiArm(nds, when);
	} else {
		ndsSchedule(nds, EV_SDMMC, when);
	}
}

static bool dataMode32(const struct Sdmmc* sd) {
	return (sd->dataControl & 2) && (sd->data32Irq & 2);
}

static void updateIrq(struct NDS* nds, struct Sdmmc* sd, uint32_t before, uint16_t before32) {
	uint32_t const now = sd->irqStatus & ~sd->irqMask & SD_FLAGS;
	uint32_t const was = before & ~sd->irqMask & SD_FLAGS;
	bool edge = (now & ~was) != 0;
	// DATA32 flags: RX32RDY (bit8, enabled by bit11) and TX32RQ (bit9 low, enabled by bit12).
	bool const rx = (sd->data32Irq & 0x100) && (sd->data32Irq & 0x800);
	bool const rxWas = (before32 & 0x100) && (sd->data32Irq & 0x800);
	bool const tx = !(sd->data32Irq & 0x200) && (sd->data32Irq & 0x1000);
	bool const txWas = !(before32 & 0x200) && (sd->data32Irq & 0x1000);
	edge = edge || (rx && !rxWas) || (tx && !txWas);
	if (edge) {
		ndsRequestIrq7Ext(nds, irqBit(nds, sd));
	}
}

static void setFlags(struct NDS* nds, struct Sdmmc* sd, uint32_t flags) {
	uint32_t const before = sd->irqStatus;
	uint16_t const before32 = sd->data32Irq;
	sd->irqStatus |= flags;
	updateIrq(nds, sd, before, before32);
}

static uint32_t cardStatus(const struct Sdmmc* sd) {
	return (sd->cardStatus & ~0x1E00u) | (uint32_t) sd->state << 9 | 0x100;
}

static void respond32(struct Sdmmc* sd, uint32_t value) {
	// Older responses move up.
	memmove(sd->response + 2, sd->response, 12);
	sd->response[0] = (uint16_t) value;
	sd->response[1] = (uint16_t) (value >> 16);
}

static void respond128(struct Sdmmc* sd, const uint8_t bytes[16]) {
	for (int i = 0; i < 8; ++i) {
		sd->response[i] = (uint16_t) (bytes[i * 2] | bytes[i * 2 + 1] << 8);
	}
}

static uint32_t sectorBytes(const struct NDS* nds) {
	return nds->dsi->nandSize;
}

static void loadBlock(struct NDS* nds, struct Sdmmc* sd) {
	uint32_t const length = sd->blockLength ? sd->blockLength : 0x200;
	sd->bufferLength = (int) (length > 0x200 ? 0x200 : length);
	if (wifiPort(nds, sd)) {
		sd->bufferLength = dsiWifiTake(nds, sd->buffer, sd->bufferLength);
	} else if (sd->address + (uint32_t) sd->bufferLength <= sectorBytes(nds)) {
		memcpy(sd->buffer, nds->dsi->nand + sd->address, (size_t) sd->bufferLength);
	} else {
		memset(sd->buffer, 0xFF, sizeof(sd->buffer));
	}
	sd->address += (uint32_t) sd->bufferLength;
	sd->bufferPos = 0;
	sd->bufferReady = true;
	uint16_t const before32 = sd->data32Irq;
	if (dataMode32(sd)) {
		sd->data32Irq |= 0x100;
		updateIrq(nds, sd, sd->irqStatus, before32);
		setFlags(nds, sd, SD_RXRDY);
		trigger(nds, sd);
	} else {
		setFlags(nds, sd, SD_RXRDY);
	}
}

static void endData(struct NDS* nds, struct Sdmmc* sd) {
	sd->reading = false;
	sd->writing = false;
	sd->bufferReady = false;
	sd->bufferPos = 0;
	if (sd->state == EMMC_DATA || sd->state == EMMC_RCV || sd->state == EMMC_PRG) {
		sd->state = EMMC_TRAN;
	}
	setFlags(nds, sd, SD_DATAEND);
}

// A block left the FIFO (reads) or filled it (writes).
static int blockBytes(const struct Sdmmc* sd) {
	return sd->blockLength ? (sd->blockLength > 0x200 ? 0x200 : sd->blockLength) : 0x200;
}

// Asks for the next block to write: the FIFO is empty.
static void requestWrite(struct NDS* nds, struct Sdmmc* sd) {
	uint16_t const before32 = sd->data32Irq;
	if (dataMode32(sd)) {
		sd->data32Irq &= ~0x200;
		updateIrq(nds, sd, sd->irqStatus, before32);
	}
	setFlags(nds, sd, SD_TXRQ);
	if (dataMode32(sd)) {
		trigger(nds, sd);
	}
}

// A written block has crossed the bus: it goes to the eMMC, and the next one is asked for.
static void writeBlockDone(struct NDS* nds, struct Sdmmc* sd) {
	uint32_t const length = (uint32_t) blockBytes(sd);
	if (wifiPort(nds, sd)) {
		dsiWifiGive(nds, sd->buffer, (int) length);
	} else if (sd->address + length <= sectorBytes(nds)) {
		dsiNandWriting(nds->dsi, sd->address, length);
		memcpy(nds->dsi->nand + sd->address, sd->buffer, length);
	}
	sd->address += length;
	sd->bufferPos = 0;
	if (sd->blockCountLeft) {
		--sd->blockCountLeft;
	}
	if (dataMode32(sd) && sd->blockCount32 > 1) {
		--sd->blockCount32;
	}
	bool const more = wifiPort(nds, sd) ? dsiWifiLeft(nds) > 0 : (sd->command & 0x3F) == 25 && (sd->blockCountLeft > 0 || !(sd->stopAction & 0x100));
	if (!more) {
		endData(nds, sd);
		return;
	}
	sd->state = EMMC_RCV;
	requestWrite(nds, sd);
}

static void blockDone(struct NDS* nds, struct Sdmmc* sd) {
	bool const multiple = (sd->command & 0x3F) == 18;
	sd->bufferReady = false;
	sd->bufferPos = 0;
	if (sd->blockCountLeft) {
		--sd->blockCountLeft;
	}
	if (dataMode32(sd) && sd->blockCount32 > 1) {
		--sd->blockCount32;
	}
	bool const more = wifiPort(nds, sd) ? dsiWifiLeft(nds) > 0 : multiple && (sd->blockCountLeft > 0 || !(sd->stopAction & 0x100));
	if (!more) {
		endData(nds, sd);
		return;
	}
	sd->phase = PHASE_READ_BLOCK;
	arm(nds, sd, nds->now + 1100 * sdclk(sd));
}

// The command is answered: its data, if any, starts.
static void startData(struct NDS* nds, struct Sdmmc* sd) {
	setFlags(nds, sd, SD_CMDRESPEND);
	if (sd->reading) {
		sd->phase = PHASE_READ_BLOCK;
		arm(nds, sd, nds->now + 1100 * sdclk(sd));
	} else if (sd->writing) {
		// A block may already wait in the FIFO.
		if (sd->bufferPos >= blockBytes(sd)) {
			sd->state = EMMC_PRG;
			sd->phase = PHASE_WRITE_BLOCK;
			arm(nds, sd, nds->now + 1100 * sdclk(sd));
		} else {
			requestWrite(nds, sd);
		}
	}
}

static void command(struct NDS* nds, struct Sdmmc* sd) {
	int const index = sd->command & 0x3F;
	bool const app = (sd->command & 0xC0) == 0x40 || sd->appCommand;
	sd->errorDetail = 0x2000;
	sd->appCommand = false;
	if (wifiPort(nds, sd)) {
		// The wifi chip is on port 0.
		uint32_t answer = 0;
		sd->reading = sd->writing = false;
		if (app || (sd->portSelect & 1) || !dsiWifiCommand(nds, index, sd->argument, &answer)) {
			sd->errorDetail |= 1u << 16;
			setFlags(nds, sd, SD_CMDTIMEOUT);
			return;
		}
		respond32(sd, answer);
		if (index == 53) {
			sd->writing = sd->argument >> 31;
			sd->reading = !sd->writing;
		}
		startData(nds, sd);
		return;
	}
	if (!(sd->portSelect & 1)) {
		// No card in the SD slot.
		sd->errorDetail |= 1u << 16;
		setFlags(nds, sd, SD_CMDTIMEOUT);
		return;
	}
	uint32_t const status = cardStatus(sd);
	// An MMC answers only commands valid in its state; others, the SD-only ones (CMD8 outside
	// transfer state, CMD55 and application commands), get no response.
	int const state = sd->state;
	bool const identifying = state == EMMC_IDLE || state == EMMC_READY || state == EMMC_IDENT;
	bool timeout = false;
	if (app) {
		timeout = true;
	} else {
		switch (index) {
		case 0:
			sd->state = EMMC_IDLE;
			break;
		case 1:
			if (state != EMMC_IDLE && state != EMMC_READY) {
				timeout = true;
				break;
			}
			respond32(sd, ocr);
			sd->state = EMMC_READY;
			break;
		case 2:
			if (state != EMMC_READY) {
				timeout = true;
				break;
			}
			respond128(sd, nds->dsi->cid);
			sd->state = EMMC_IDENT;
			break;
		case 3:
			if (state != EMMC_IDENT) {
				timeout = true;
				break;
			}
			sd->rca = (uint16_t) (sd->argument >> 16);
			respond32(sd, status);
			sd->state = EMMC_STBY;
			break;
		case 6:
		case 16:
			if (state != EMMC_TRAN) {
				timeout = true;
				break;
			}
			if (index == 16) {
				sd->cardBlockLength = sd->argument;
			}
			respond32(sd, status);
			break;
		case 7:
			if (identifying) {
				timeout = true;
				break;
			}
			if ((uint16_t) (sd->argument >> 16) == sd->rca) {
				respond32(sd, status);
				sd->state = EMMC_TRAN;
			} else {
				// Deselected: no response.
				sd->state = EMMC_STBY;
				timeout = true;
			}
			break;
		case 8:
			// EXT_CSD: a 512-byte block of zeroes here.
			if (state != EMMC_TRAN) {
				timeout = true;
				break;
			}
			respond32(sd, status);
			memset(sd->buffer, 0, sizeof(sd->buffer));
			sd->bufferLength = 0x200;
			sd->bufferPos = 0;
			sd->reading = true;
			sd->state = EMMC_DATA;
			sd->blockCountLeft = 1;
			sd->address = sectorBytes(nds);
			break;
		case 9:
		case 10:
			if (state != EMMC_STBY) {
				timeout = true;
				break;
			}
			respond128(sd, index == 9 ? csd : nds->dsi->cid);
			break;
		case 12:
			if (identifying) {
				timeout = true;
				break;
			}
			respond32(sd, status);
			if (sd->reading || sd->writing) {
				endData(nds, sd);
			}
			sd->state = EMMC_TRAN;
			break;
		case 13:
			if (identifying) {
				timeout = true;
				break;
			}
			respond32(sd, status);
			break;
		case 17:
		case 18:
			if (state != EMMC_TRAN) {
				timeout = true;
				break;
			}
			respond32(sd, status);
			sd->address = sd->argument;
			sd->reading = true;
			sd->writing = false;
			sd->blockCountLeft = index == 17 ? 1 : sd->blockCount;
			sd->state = EMMC_DATA;
			break;
		case 24:
		case 25:
			if (state != EMMC_TRAN) {
				timeout = true;
				break;
			}
			respond32(sd, status);
			sd->address = sd->argument;
			sd->writing = true;
			sd->reading = false;
			sd->blockCountLeft = index == 24 ? 1 : sd->blockCount;
			sd->state = EMMC_RCV;
			break;
		default:
			timeout = true;
			break;
		}
	}
	if (timeout) {
		sd->errorDetail |= 1u << 16;
		setFlags(nds, sd, SD_CMDTIMEOUT);
		return;
	}
	startData(nds, sd);
}

bool sdmmcDataRequest(const struct Sdmmc* sd) {
	if (!dataMode32(sd)) {
		return false;
	}
	return (sd->reading && sd->bufferReady) || (sd->writing && !(sd->data32Irq & 0x200));
}

void sdmmcEvent(struct NDS* nds, struct Sdmmc* sd) {
	int const p = sd->phase;
	sd->phase = PHASE_NONE;
	switch (p) {
	case PHASE_RESPONSE:
		sd->busy = false;
		command(nds, sd);
		break;
	case PHASE_READ_BLOCK:
		if (sd->reading) {
			loadBlock(nds, sd);
		}
		break;
	case PHASE_WRITE_BLOCK:
		if (sd->writing) {
			writeBlockDone(nds, sd);
		}
		break;
	}
}

// The registers at power-on.
void sdmmcReset(struct Sdmmc* sd) {
	sd->softReset = 0x0007;
	sd->cardOption = 0x40EE;
	sd->portSelect = 0x0200;
	sd->errorDetail = 0x2000;
	sd->irqMask = 0x8B7F031D;
	sd->cardIrqMask = 0xC007;
	sd->dataControl = 0x1010;
	sd->extIrqMask = 0x00240024;
}

// The card's own interrupt (its Data1 pin, low while it asks), where SD_CARD_IRQ_CTL lets it in:
// SD_CARD_IRQ_STAT bit 0 follows the pin, and rising past the mask it raises both of the port's
// IF2 bits.
void sdmmcCardIrq(struct NDS* nds, struct Sdmmc* sd, bool asking, uint16_t oldMask) {
	bool const was = sd->cardIrqStatus & ~oldMask & 1;
	if (sd->cardIrqControl & 1) {
		sd->cardIrqStatus = (uint16_t) ((sd->cardIrqStatus & ~1) | asking);
	}
	if ((sd->cardIrqStatus & ~sd->cardIrqMask & 1) && !was) {
		ndsRequestIrq7Ext(nds, irqBit(nds, sd) | irqBit(nds, sd) << 1);
	}
}

static uint32_t fifoRead(struct NDS* nds, struct Sdmmc* sd, int bytes) {
	if (!sd->reading || !sd->bufferReady) {
		return 0;
	}
	uint32_t value = 0;
	for (int i = 0; i < bytes && sd->bufferPos < sd->bufferLength; ++i) {
		value |= (uint32_t) sd->buffer[sd->bufferPos++] << (8 * i);
	}
	if (sd->bufferPos >= sd->bufferLength) {
		sd->data32Irq &= ~0x100;
		blockDone(nds, sd);
	}
	return value;
}

// The FIFO takes a block even before the write command ("SD_DATA32_FIFO"); a full block goes out
// once a write is under way.
static void fifoWrite(struct NDS* nds, struct Sdmmc* sd, uint32_t value, int bytes) {
	int const length = blockBytes(sd);
	if (sd->reading || sd->bufferPos >= length) {
		return;
	}
	for (int i = 0; i < bytes && sd->bufferPos < length; ++i) {
		sd->buffer[sd->bufferPos++] = (uint8_t) (value >> (8 * i));
	}
	if (sd->bufferPos >= length) {
		sd->data32Irq |= 0x200;
		if (sd->writing && sd->phase != PHASE_WRITE_BLOCK) {
			sd->state = EMMC_PRG;
			sd->phase = PHASE_WRITE_BLOCK;
			arm(nds, sd, nds->now + 1100 * sdclk(sd));
		}
	}
}

static uint16_t read16(struct NDS* nds, struct Sdmmc* sd, uint32_t a) {
	if (a >= 0x0C && a < 0x1C) {
		return sd->response[(a - 0x0C) / 2];
	}
	switch (a) {
	case 0x00:
		return sd->command;
	case 0x02:
		return sd->portSelect;
	case 0x04:
		return (uint16_t) sd->argument;
	case 0x06:
		return (uint16_t) (sd->argument >> 16);
	case 0x08:
		return sd->stopAction;
	case 0x0A:
		return sd->blockCountLeft ? sd->blockCountLeft : sd->blockCount;
	case 0x1C: {
		// The eMMC (port 1) is always there and writable; the SD slot (port 0) is empty. DATA0 high
		// when idle.
		uint32_t s = sd->irqStatus | (1u << 23);
		if (wifiPort(nds, sd) || (sd->portSelect & 1)) {
			s |= SD_INSERTED | SD_WRITABLE;
		}
		if (!sd->busy) {
			s |= 1u << 29;
		}
		return (uint16_t) s;
	}
	case 0x1E: {
		uint32_t s = sd->irqStatus | (1u << 23);
		if (!sd->busy) {
			s |= 1u << 29;
		}
		return (uint16_t) (s >> 16);
	}
	case 0x20:
		return (uint16_t) sd->irqMask;
	case 0x22:
		return (uint16_t) (sd->irqMask >> 16);
	case 0x24:
		return sd->clockControl;
	case 0x26:
		return sd->blockLength;
	case 0x28:
		return sd->cardOption;
	case 0x2C:
		return (uint16_t) sd->errorDetail;
	case 0x2E:
		return (uint16_t) (sd->errorDetail >> 16);
	case 0x30:
		return dataMode32(sd) ? 0 : (uint16_t) fifoRead(nds, sd, 2);
	case 0x34:
		return sd->cardIrqControl;
	case 0x36:
		return sd->cardIrqStatus;
	case 0x38:
		return sd->cardIrqMask;
	case 0x40:
		return 0x003F;
	case 0x42:
		return 0x002A;
	case 0xB2:
		return 0xFFFF;
	case 0xBA:
		return 0x0200;
	case 0xD8:
		return sd->dataControl;
	case 0xE0:
		return sd->softReset;
	case 0xE2:
		return 0x0009;
	case 0xF8:
		return (uint16_t) (sd->extIrqStatus | (wifiPort(nds, sd) ? 0 : 4));
	case 0xFA:
		return (uint16_t) (sd->extIrqStatus >> 16);
	case 0xFC:
		return (uint16_t) sd->extIrqMask;
	case 0xFE:
		return (uint16_t) (sd->extIrqMask >> 16);
	case 0x100:
		return sd->data32Irq;
	case 0x104:
		return sd->blockLength32;
	case 0x108:
		return sd->blockCount32;
	}
	return 0;
}

uint32_t sdmmcRead(struct NDS* nds, struct Sdmmc* sd, uint32_t address, int size) {
	uint32_t const a = address & 0x1FF & ~(uint32_t) (size - 1);
	if (a == 0x10C) {
		return dataMode32(sd) ? fifoRead(nds, sd, size) : 0;
	}
	if (size == 4) {
		return read16(nds, sd, a) | (uint32_t) read16(nds, sd, a + 2) << 16;
	}
	uint16_t const half = read16(nds, sd, a & ~1u);
	return size == 2 ? half : (a & 1) ? half >> 8 : half & 0xFF;
}

static void softReset(struct Sdmmc* sd) {
	sd->stopAction = 0;
	memset(sd->response, 0, sizeof(sd->response));
	sd->irqStatus = 0;
	sd->errorDetail = 0x2000;
	sd->clockControl &= ~0x0500;
	sd->cardOption = 0x40EE;
	sd->cardIrqStatus = 0;
	sd->bufferPos = 0;
	sd->reading = false;
	sd->writing = false;
	sd->bufferReady = false;
}

// After a change to the card interrupt's registers: a pin still low counts at once.
static void cardLine(struct NDS* nds, struct Sdmmc* sd, uint16_t oldMask) {
	if (wifiPort(nds, sd)) {
		sdmmcCardIrq(nds, sd, dsiWifiAsking(nds), oldMask);
	}
}

static void write16(struct NDS* nds, struct Sdmmc* sd, uint32_t a, uint16_t v, uint16_t mask) {
#define MERGE(reg, writable) ((reg) = (uint16_t) (((reg) & ~((mask) & (writable))) | ((v) & (mask) & (writable))))
	uint16_t oldMask;
	switch (a) {
	case 0x00:
		MERGE(sd->command, 0xFFFF);
		if (sd->busy) {
			setFlags(nds, sd, SD_ILA);
			return;
		}
		sd->busy = true;
		sd->phase = PHASE_RESPONSE;
		arm(nds, sd, nds->now + 128 * sdclk(sd));
		return;
	case 0x02:
		MERGE(sd->portSelect, 0x000F);
		return;
	case 0x04:
		sd->argument = (sd->argument & ~(uint32_t) mask) | (v & mask);
		return;
	case 0x06:
		sd->argument = (sd->argument & ~((uint32_t) mask << 16)) | (uint32_t) (v & mask) << 16;
		return;
	case 0x08:
		MERGE(sd->stopAction, 0x0101);
		return;
	case 0x0A:
		MERGE(sd->blockCount, 0xFFFF);
		sd->blockCountLeft = sd->blockCount;
		return;
	case 0x1C:
	case 0x1E: {
		// Writing 0 acknowledges.
		int const shift = (int) (a & 2) * 8;
		uint32_t const ack = (uint32_t) (~v & mask) << shift;
		sd->irqStatus &= ~ack;
		return;
	}
	case 0x20:
	case 0x22: {
		int const shift = (int) (a & 2) * 8;
		uint32_t const before = sd->irqStatus;
		uint32_t const oldMask = sd->irqMask;
		sd->irqMask = (sd->irqMask & ~((uint32_t) mask << shift)) | ((uint32_t) (v & mask) << shift);
		// Enabling a pending flag is an edge too.
		uint32_t const nowPending = before & ~sd->irqMask & SD_FLAGS;
		uint32_t const wasPending = before & ~oldMask & SD_FLAGS;
		if (nowPending & ~wasPending) {
			ndsRequestIrq7Ext(nds, irqBit(nds, sd));
		}
		return;
	}
	case 0x24:
		MERGE(sd->clockControl, 0x07FF);
		return;
	case 0x26:
		MERGE(sd->blockLength, 0x03FF);
		if (sd->blockLength > 0x200) {
			sd->blockLength = 0x200;
		}
		return;
	case 0x28:
		MERGE(sd->cardOption, 0x80FF);
		return;
	case 0x30:
		if (!dataMode32(sd)) {
			fifoWrite(nds, sd, v, 2);
		}
		return;
	case 0x34:
		MERGE(sd->cardIrqControl, 0x0305);
		cardLine(nds, sd, sd->cardIrqMask);
		return;
	case 0x36:
		sd->cardIrqStatus &= (uint16_t) ~(~v & mask);
		cardLine(nds, sd, sd->cardIrqMask);
		return;
	case 0x38:
		oldMask = sd->cardIrqMask;
		MERGE(sd->cardIrqMask, 0xC007);
		cardLine(nds, sd, oldMask);
		return;
	case 0xD8:
		MERGE(sd->dataControl, 0x0022);
		return;
	case 0xE0:
		MERGE(sd->softReset, 0x0001);
		if (!(sd->softReset & 1)) {
			softReset(sd);
		}
		return;
	case 0xF8:
	case 0xFA: {
		int const shift = (int) (a & 2) * 8;
		sd->extIrqStatus &= ~((uint32_t) (~v & mask) << shift);
		return;
	}
	case 0xFC:
	case 0xFE: {
		int const shift = (int) (a & 2) * 8;
		sd->extIrqMask = (sd->extIrqMask & ~((uint32_t) mask << shift)) | ((uint32_t) (v & mask) << shift);
		return;
	}
	case 0x100: {
		uint16_t const before32 = sd->data32Irq;
		MERGE(sd->data32Irq, 0x1802);
		if (v & mask & 0x400) {
			sd->data32Irq &= ~0x100;
			sd->data32Irq |= 0x200;
			if (!sd->reading) {
				sd->bufferPos = 0;
			}
		}
		updateIrq(nds, sd, sd->irqStatus, before32);
		return;
	}
	case 0x104:
		MERGE(sd->blockLength32, 0x03FF);
		return;
	case 0x108:
		MERGE(sd->blockCount32, 0xFFFF);
		return;
	}
#undef MERGE
}

void sdmmcWrite(struct NDS* nds, struct Sdmmc* sd, uint32_t address, uint32_t value, int size) {
	uint32_t const a = address & 0x1FF & ~(uint32_t) (size - 1);
	if (a == 0x10C) {
		if (dataMode32(sd)) {
			fifoWrite(nds, sd, value, size);
		}
		return;
	}
	if (size == 4) {
		write16(nds, sd, a, (uint16_t) value, 0xFFFF);
		write16(nds, sd, a + 2, (uint16_t) (value >> 16), 0xFFFF);
	} else if (size == 2) {
		write16(nds, sd, a, (uint16_t) value, 0xFFFF);
	} else {
		int const shift = (int) (a & 1) * 8;
		write16(nds, sd, a & ~1u, (uint16_t) (value << shift), (uint16_t) (0xFF << shift));
	}
}
