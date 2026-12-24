/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 * Licensed under the GNU General Public License, version 2 or (at your option) any later version: see LICENSE. */
#ifndef ARQ_NDS_DSIDSP_H
#define ARQ_NDS_DSIDSP_H

#include "dsp/teak.h"
#include "nds.h"

// The DSi's DSP ("DSi XpertTeak DSP"): a TeakLite II core (dsp/teak.c) with NWRAM-B as its program
// memory and NWRAM-C as its data memory, its own peripherals in a window of its data space (timers,
// the port to the ARM9, the interrupt unit, DMA, the audio output), and the ARM9's registers at
// 4004300h. It's made the first time a title touches those registers, so the many titles that
// never do run (and save states) exactly as before.

enum { DSP_OUT_FRAMES = 4096 };

struct DspTimer {
	uint16_t control;
	uint16_t event;
	uint32_t start;
	uint32_t counter;
	uint32_t pwm;
};

struct DspDma {
	uint32_t source;
	uint32_t dest;
	uint16_t size[3];
	uint16_t sourceStep[3];
	uint16_t destStep[3];
	uint16_t space;
	uint16_t control1;
	uint16_t control2;
};

struct DsiDsp {
	struct Teak core;
	// DSP cycles (two per ARM9 cycle) it has run up to, and whether it was out of reset then.
	int64_t now;
	uint8_t running;
	// The ARM9 side: PCFG, PADR, the read FIFO and how many words the running read has left (-1
	// with no end), the commands to the DSP and the replies, and the two semaphores.
	uint16_t config;
	uint16_t address;
	uint16_t readFifo[16];
	int32_t readCount;
	int32_t readHead;
	int32_t readLeft;
	uint16_t command[3];
	uint16_t reply[3];
	uint8_t commandFull;
	uint8_t replyFull;
	uint16_t semToDsp;
	uint16_t semToCpu;
	uint16_t maskCpu;
	uint16_t maskDsp;
	uint8_t semCpuLine;
	uint8_t semDspLine;
	uint16_t apbpConfig;
	// The interrupt unit: pending IRQs, their connections to int0-2 and the vectored interrupt,
	// trigger mode and polarity, and the vectors.
	uint16_t icuPending;
	uint16_t icuConnect[4];
	uint16_t icuMode;
	uint16_t icuPolarity;
	uint16_t icuVectorHigh[16];
	uint16_t icuVectorLow[16];
	struct DspTimer timer[2];
	uint16_t dmaEnable;
	uint16_t dmaEnd;
	uint16_t dmaSlots[2];
	uint16_t dmaChannel;
	struct DspDma dma[8];
	uint16_t ahbm[10];
	uint16_t miu[0x12];
	uint16_t mmioBase;
	// The audio port: its receive and transmit settings, the transmit FIFO, the cycles to the next
	// sample, and the samples made, for the mixer.
	uint16_t btdmpReceive[16];
	uint16_t btdmpTransmit[16];
	uint16_t txFifo[16];
	int32_t txCount;
	int32_t txHead;
	int32_t sampleCycles;
	int16_t out[DSP_OUT_FRAMES][2];
	uint32_t outWrite;
	uint32_t outRead;
	// What the other registers last held.
	uint16_t other[0x400];
	// Spotting a wait that polls memory: a backward branch's target, how many times in a row it was
	// reached with nothing written, how many other backward branches came since, the core as it was there, whether anything changed
	// since, the NWRAM mapping it saw, and whether the DSP is waiting (as in a branch to itself).
	uint32_t spinTarget;
	uint32_t spinCount;
	uint32_t spinMiss;
	struct Teak spinCore;
	uint8_t spinTouched;
	uint8_t spinning;
	uint8_t spinMbk[16];
};

// The ARM9's registers at 4004300h-400433Fh (SCFG_EXT9 bit 18).
uint32_t dsiDspRead(struct NDS*, uint32_t address, int size);
void dsiDspWrite(struct NDS*, uint32_t address, uint32_t value, int size);
// Runs the DSP up to the ARM9 cycle target.
void dsiDspRun(struct NDS*, int64_t target);
// One sample of the DSP's output for the mixer, 0 without one.
void dsiDspSample(struct NDS*, int32_t* left, int32_t* right);
// Gone with a reset; made again when the title next touches it.
void dsiDspDestroy(struct NDS*);
// For save states: its size (0 without a DSP), a copy, and a load (NULL for none).
size_t dsiDspStateSize(const struct NDS*);
void dsiDspStateSave(const struct NDS*, uint8_t* at);
void dsiDspStateLoad(struct NDS*, const uint8_t* at);
// The same for the DSP's microphone input, after the DSP itself: size 0 until a title turns it on.
size_t dsiDspMicStateSize(const struct NDS*);
size_t dsiDspMicStateRoom(void);
void dsiDspMicStateSave(const struct NDS*, uint8_t* at);
void dsiDspMicStateLoad(struct NDS*, const uint8_t* at);

#endif
