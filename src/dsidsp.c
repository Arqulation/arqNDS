/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 * Licensed under the GNU General Public License, version 2 or (at your option) any later version: see LICENSE. */
#include "dsidsp.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "dsi.h"

// The DSP's IRQ lines into its interrupt unit.
enum {
	DSP_IRQ_TIMER1 = 1 << 9,
	DSP_IRQ_TIMER0 = 1 << 10,
	DSP_IRQ_BTDMP0 = 1 << 11,
	DSP_IRQ_APBP = 1 << 14,
	DSP_IRQ_DMA = 1 << 15,
};

// The ARM9's IE/IF bit for the DSP.
enum { IRQ_DSP = 1 << 24 };

// PCFG bits.
enum {
	CFG_RESET = 1 << 0,
	CFG_INCREMENT = 1 << 1,
	CFG_READ_START = 1 << 4,
	CFG_IRQ_READ_FULL = 1 << 5,
	CFG_IRQ_READ_NOT_EMPTY = 1 << 6,
	CFG_IRQ_REPLY0 = 1 << 9,
};

// A transmitted sample every 4096 DSP cycles: 32.7 kHz, the mixer's rate.
enum { SAMPLE_CYCLES = 4096 };

// The DSP lives beside the machine, not in it, so struct NDS and struct Dsi (and so every state's
// layout) are as they were. A machine has at most one.
// The audio port's receive side, the microphone: its FIFO and the cycles to the next sample. Beside
// struct DsiDsp, which states carry as it is, and in a state only once a title has turned it on.
struct DspMic {
	uint16_t fifo[16];
	int32_t count;
	int32_t head;
	int32_t cycles;
	uint8_t used;
};

static struct {
	const struct NDS* nds;
	struct DsiDsp* dsp;
	struct DspMic mic;
} owners[8];

static struct DsiDsp* find(const struct NDS* nds) {
	for (size_t i = 0; i < sizeof(owners) / sizeof(owners[0]); ++i) {
		if (owners[i].nds == nds) {
			return owners[i].dsp;
		}
	}
	return NULL;
}

static struct DspMic* micOf(const struct DsiDsp* d) {
	for (size_t i = 0; i < sizeof(owners) / sizeof(owners[0]); ++i) {
		if (owners[i].dsp == d) {
			return &owners[i].mic;
		}
	}
	return NULL;
}

static void dspReset(struct DsiDsp* d);

static struct DsiDsp* make(struct NDS* nds) {
	struct DsiDsp* d = find(nds);
	if (d) {
		return d;
	}
	for (size_t i = 0; i < sizeof(owners) / sizeof(owners[0]); ++i) {
		if (!owners[i].nds) {
			d = calloc(1, sizeof(*d));
			if (!d) {
				return NULL;
			}
			teakInit();
			owners[i].nds = nds;
			owners[i].dsp = d;
			memset(&owners[i].mic, 0, sizeof(owners[i].mic));
			d->config = CFG_RESET;
			dspReset(d);
			return d;
		}
	}
	return NULL;
}

void dsiDspDestroy(struct NDS* nds) {
	for (size_t i = 0; i < sizeof(owners) / sizeof(owners[0]); ++i) {
		if (owners[i].nds == nds) {
			free(owners[i].dsp);
			owners[i].nds = NULL;
			owners[i].dsp = NULL;
		}
	}
}

// ---- Memory ----

// The DSP's program words are NWRAM-B's banks given to it (MBK2-3 master 2 or 3), 16K words a slot;
// its data words are NWRAM-C's, the same way, under the MMIO window.
static uint8_t* bankWord(struct NDS* nds, bool program, uint32_t word) {
	struct Dsi* dsi = nds->dsi;
	uint32_t const slot = (word >> 14) & 7;
	int const first = program ? 4 : 12;
	for (int b = 0; b < 8; ++b) {
		uint8_t const r = dsi->mbkBank[first + b];
		if ((r & 0x80) && (r & 3) >= 2 && ((r >> 2) & 7) == slot) {
			return &dsi->nwram[(program ? 0x40000u : 0x80000u) + ((uint32_t) b << 15) + ((word & 0x3FFF) << 1)];
		}
	}
	return NULL;
}

static uint16_t load16(const uint8_t* p) {
	return p ? (uint16_t) (p[0] | p[1] << 8) : 0;
}

static void store16(uint8_t* p, uint16_t v) {
	if (p) {
		p[0] = (uint8_t) v;
		p[1] = (uint8_t) (v >> 8);
	}
}

static struct NDS* busNds;
static struct DsiDsp* busDsp;

// DSPTRACE: a debugging aid, off unless ARQ_DSPTRACE is set.
static int traceOn = -1;
static uint16_t traceLast[16];
static bool tracing(void) {
	if (traceOn < 0) {
		traceOn = getenv("ARQ_DSPTRACE") != NULL;
	}
	return traceOn;
}
static unsigned traceReads[16], traceMmio;
static uint64_t traceSteps, traceSpins, traceFrames, traceLoud, traceFifo, traceFifoLoud, traceMic, traceMicLoud;

static void spinStop(struct DsiDsp* d) {
	d->spinning = 0;
	d->spinCount = 0;
}
static uint16_t mmioRead(struct NDS* nds, struct DsiDsp* d, uint16_t offset);
static void mmioWrite(struct NDS* nds, struct DsiDsp* d, uint16_t offset, uint16_t value);

static uint16_t programRead(void* user, uint32_t address) {
	return load16(bankWord(user, true, address));
}

static void programWrite(void* user, uint32_t address, uint16_t value) {
	busDsp->spinTouched = 1;
	store16(bankWord(user, true, address), value);
}

static uint16_t dataRead(void* user, uint16_t address) {
	uint16_t const offset = (uint16_t) (address - busDsp->mmioBase);
	if (offset < 0x800) {
		if (offset >= 0x20 && offset < 0x40 && (offset & 0xC) == 0x8) {
			// A timer's counter changes on its own.
			busDsp->spinTouched = 1;
		}
		return mmioRead(user, busDsp, offset);
	}
	return load16(bankWord(user, false, address));
}

static void dataWrite(void* user, uint16_t address, uint16_t value) {
	uint16_t const offset = (uint16_t) (address - busDsp->mmioBase);
	if (offset < 0x800) {
		if (tracing() && (offset != 0x2C6 || traceFifo < 40) && traceMmio < 5000) {
			++traceMmio;
			fprintf(stderr, "dsp: mmio W %03X = %04X pc %05X\n", offset, value, busDsp->core.pc);
		}
		busDsp->spinTouched = 1;
		mmioWrite(user, busDsp, offset, value);
		return;
	}
	uint8_t* p = bankWord(user, false, address);
	if (load16(p) != value) {
		busDsp->spinTouched = 1;
		store16(p, value);
	}
}

// ---- Interrupts ----

static void icuSignal(struct DsiDsp* d, uint16_t irqs) {
	if (!irqs) {
		return;
	}
	d->icuPending |= irqs;
	for (int i = 0; i < 3; ++i) {
		if (d->icuConnect[i] & irqs) {
			teakInterrupt(&d->core, i);
		}
	}
	uint16_t const vectored = d->icuConnect[3] & irqs;
	if (vectored) {
		int n = 0;
		while (!(vectored & (1 << n))) {
			++n;
		}
		uint32_t const address = (uint32_t) (d->icuVectorHigh[n] & 3) << 16 | d->icuVectorLow[n];
		teakVectoredInterrupt(&d->core, address, (d->icuVectorHigh[n] >> 15) & 1);
	}
}

// The semaphores' interrupt lines: up when an unmasked bit is set.
static void semaphores(struct NDS* nds, struct DsiDsp* d) {
	uint8_t const cpu = (d->semToCpu & ~d->maskCpu) != 0;
	if (cpu && !d->semCpuLine) {
		ndsRequestIrq9(nds, IRQ_DSP);
	}
	d->semCpuLine = cpu;
	uint8_t const dsp = (d->semToDsp & ~d->maskDsp) != 0;
	if (dsp && !d->semDspLine) {
		icuSignal(d, DSP_IRQ_APBP);
	}
	d->semDspLine = dsp;
}

// ---- Peripherals ----

static void timerRestart(struct DspTimer* tm) {
	if (((tm->control >> 2) & 7) != 2) {
		tm->counter = tm->start;
	}
}

// Counts a timer down by cycles; true when it reached zero on the way.
static bool timerAdvance(struct DspTimer* tm, int64_t cycles) {
	int const mode = (tm->control >> 2) & 7;
	if ((tm->control & 0x100) || mode == 3 || cycles <= 0) {
		return false;
	}
	static const int scales[4] = { 1, 2, 4, 16 };
	int64_t ticks = cycles / scales[tm->control & 3];
	bool fired = false;
	while (ticks > 0) {
		if (tm->counter == 0) {
			if (mode == 1) {
				tm->counter = tm->start;
			} else if (mode == 2) {
				tm->counter = 0xFFFFFFFFu;
			} else {
				return fired;
			}
			--ticks;
			if (tm->counter == 0) {
				// Restarting at zero: an interrupt every count.
				fired = true;
				continue;
			}
			continue;
		}
		if ((int64_t) tm->counter > ticks) {
			tm->counter -= (uint32_t) ticks;
			return fired;
		}
		ticks -= tm->counter;
		tm->counter = 0;
		fired = true;
	}
	return fired;
}

// Cycles until a timer next reaches zero, for skipping while the DSP waits.
static int64_t timerDue(const struct DspTimer* tm) {
	int const mode = (tm->control >> 2) & 7;
	if ((tm->control & 0x100) || mode == 3) {
		return INT64_MAX;
	}
	static const int scales[4] = { 1, 2, 4, 16 };
	int64_t count = tm->counter;
	if (count == 0) {
		if (mode == 1) {
			count = (int64_t) tm->start + 1;
		} else if (mode == 2) {
			count = 0x100000000;
		} else {
			return INT64_MAX;
		}
	}
	return count * scales[tm->control & 3];
}

static uint16_t spaceRead(struct NDS* nds, struct DsiDsp* d, int space, uint32_t address) {
	switch (space) {
	case 0:
		return dataRead(nds, (uint16_t) address);
	case 1:
		return mmioRead(nds, d, (uint16_t) (address & 0x7FF));
	case 5:
		return programRead(nds, address & 0x3FFFF);
	case 7:
		return (uint16_t) ndsBusRead9(nds, address & ~1u, 2);
	}
	return 0;
}

static void spaceWrite(struct NDS* nds, struct DsiDsp* d, int space, uint32_t address, uint16_t value) {
	switch (space) {
	case 0:
		dataWrite(nds, (uint16_t) address, value);
		break;
	case 1:
		mmioWrite(nds, d, (uint16_t) (address & 0x7FF), value);
		break;
	case 5:
		programWrite(nds, address & 0x3FFFF, value);
		break;
	case 7:
		ndsBusWrite9(nds, address & ~1u, value, 2);
		break;
	}
}

// A DMA channel's transfer, all at once: a three-dimensional walk of both addresses, each step
// taken by the finest dimension that hasn't ended ("DSP DMA"). Words, or pairs of words in double
// word mode (where an element counts two in dimension 0).
static void dmaRun(struct NDS* nds, struct DsiDsp* d, int channel) {
	struct DspDma* c = &d->dma[channel];
	int const sourceSpace = c->space & 0xF, destSpace = (c->space >> 4) & 0xF;
	bool const pairs = (c->space >> 10) & 1;
	uint32_t const n0 = c->size[0] ? c->size[0] : 1, n1 = c->size[1] ? c->size[1] : 1, n2 = c->size[2] ? c->size[2] : 1;
	uint32_t source = c->source, dest = c->dest;
	for (uint32_t i2 = 0; i2 < n2; ++i2) {
		for (uint32_t i1 = 0; i1 < n1; ++i1) {
			for (uint32_t i0 = 0; i0 < n0; i0 += pairs ? 2 : 1) {
				if (pairs) {
					// External memory steps in bytes, the DSP's in words.
					uint32_t const s = sourceSpace == 7 ? source & ~3u : source & ~1u, t = destSpace == 7 ? dest & ~3u : dest & ~1u;
					uint32_t const sNext = sourceSpace == 7 ? 2 : 1, tNext = destSpace == 7 ? 2 : 1;
					uint16_t const lo = spaceRead(nds, d, sourceSpace, s), hi = spaceRead(nds, d, sourceSpace, s + sNext);
					spaceWrite(nds, d, destSpace, t, lo);
					spaceWrite(nds, d, destSpace, t + tNext, hi);
				} else {
					spaceWrite(nds, d, destSpace, dest, spaceRead(nds, d, sourceSpace, source));
				}
				bool const end0 = i0 + (pairs ? 2 : 1) >= n0, end1 = i1 + 1 >= n1;
				int const dim = !end0 ? 0 : !end1 ? 1 : 2;
				source += (uint32_t) (int32_t) (int16_t) c->sourceStep[dim];
				dest += (uint32_t) (int32_t) (int16_t) c->destStep[dim];
			}
		}
	}
	d->dmaEnd |= (uint16_t) (1 << channel);
}

static void btdmpSample(struct DsiDsp* d) {
	int16_t frame[2] = { 0, 0 };
	for (int i = 0; i < 2; ++i) {
		if (d->txCount > 0) {
			frame[i] = (int16_t) d->txFifo[d->txHead];
			d->txHead = (d->txHead + 1) & 15;
			if (--d->txCount == 0) {
				// Emptied: the interrupt unit decides whether it's taken. Nintendo's firmware leaves
				// the port's own IRQ bit (TIR, 2A0h bit 9) clear and still waits for this.
				icuSignal(d, DSP_IRQ_BTDMP0);
			}
		}
	}
	++traceFrames;
	traceLoud += frame[0] != 0 || frame[1] != 0;
	if (d->outWrite - d->outRead >= DSP_OUT_FRAMES) {
		++d->outRead;
	}
	d->out[d->outWrite % DSP_OUT_FRAMES][0] = frame[0];
	d->out[d->outWrite % DSP_OUT_FRAMES][1] = frame[1];
	++d->outWrite;
}

static bool transmitting(const struct DsiDsp* d) {
	return (d->btdmpTransmit[15] & 0x8000) != 0;
}

static bool receiving(const struct DsiDsp* d) {
	return (d->btdmpReceive[15] & 0x8000) != 0;
}

// The I2S rate's spacing (SNDEXCNT bit 13: 32.73 or 47.61 kHz), as the DSi's own microphone port has it.
static int32_t micCycles(const struct NDS* nds) {
	return (nds->dsi->soundExt & 0x2000) ? 2816 : 4096;
}

// What the microphone hears at a DSP cycle, twice as the port is stereo. With no room it's lost.
static void micSample(const struct NDS* nds, struct DsiDsp* d, struct DspMic* m, int64_t when) {
	int64_t const t = when / 2 - nds->micStart;
	int64_t const at = t < 0 ? 0 : t * NDS_MIC_RATE / (2 * (int64_t) NDS_BUS_HZ);
	uint16_t const sample = (uint16_t) (at < nds->micCount ? nds->mic[at] : 0);
	for (int i = 0; i < 2 && m->count < 16; ++i) {
		m->fifo[(m->head + m->count) & 15] = sample;
		if (++m->count == 16) {
			// Filled: the transmit FIFO's emptying the other way round.
			icuSignal(d, DSP_IRQ_BTDMP0);
		}
	}
}

// The peripherals over cycles of the DSP.
static void advance(const struct NDS* nds, struct DsiDsp* d, int64_t cycles) {
	for (int i = 0; i < 2; ++i) {
		if (timerAdvance(&d->timer[i], cycles)) {
			icuSignal(d, i ? DSP_IRQ_TIMER1 : DSP_IRQ_TIMER0);
		}
	}
	if (transmitting(d)) {
		d->sampleCycles -= (int32_t) cycles;
		while (d->sampleCycles <= 0) {
			d->sampleCycles += SAMPLE_CYCLES;
			btdmpSample(d);
		}
	}
	// Its clock stops with SNDEXCNT bit 15.
	if (receiving(d) && (nds->dsi->soundExt & 0x8000)) {
		struct DspMic* m = micOf(d);
		m->cycles -= (int32_t) cycles;
		while (m->cycles <= 0) {
			micSample(nds, d, m, d->now + m->cycles);
			m->cycles += micCycles(nds);
		}
	}
}

// ---- The DSP's MMIO ----

static uint16_t hostStatus(const struct DsiDsp* d) {
	uint16_t v = 0;
	if (d->readLeft != 0) {
		v |= 1;
	}
	if (d->readCount == 16) {
		v |= 1 << 5;
	}
	if (d->readCount) {
		v |= 1 << 6;
	}
	v |= 1 << 8;
	if (d->semToCpu & ~d->maskCpu) {
		v |= 1 << 9;
	}
	v |= (uint16_t) (d->replyFull << 10);
	v |= (uint16_t) (d->commandFull << 13);
	return v;
}

static uint16_t mmioRead(struct NDS* nds, struct DsiDsp* d, uint16_t offset) {
	(void) nds;
	offset &= 0x7FE;
	if (offset >= 0x20 && offset < 0x40) {
		struct DspTimer* tm = &d->timer[(offset - 0x20) >> 4];
		switch (offset & 0xF) {
		case 0x0:
			return tm->control;
		case 0x2:
			return tm->event;
		case 0x4:
			return (uint16_t) tm->start;
		case 0x6:
			return (uint16_t) (tm->start >> 16);
		case 0x8:
			return (uint16_t) tm->counter;
		case 0xA:
			return (uint16_t) (tm->counter >> 16);
		case 0xC:
			return (uint16_t) tm->pwm;
		case 0xE:
			return (uint16_t) (tm->pwm >> 16);
		}
	}
	switch (offset) {
	case 0x01A:
		// The chip's ID: firmware checks it before it starts.
		return 0xC902;
	case 0xC0:
	case 0xC4:
	case 0xC8:
		return d->reply[(offset - 0xC0) >> 2];
	case 0xC2:
	case 0xC6:
	case 0xCA: {
		int const n = (offset - 0xC2) >> 2;
		d->commandFull &= (uint8_t) ~(1 << n);
		return d->command[n];
	}
	case 0xCC:
		return d->semToCpu;
	case 0xCE:
		return d->maskDsp;
	case 0xD0:
		return 0;
	case 0xD2:
		return d->semToDsp;
	case 0xD4:
		return d->apbpConfig;
	case 0xD6:
		return (uint16_t) ((d->commandFull & 1) << 8 | (d->commandFull >> 1) << 12 | ((d->semToDsp & ~d->maskDsp) ? 1 << 9 : 0) | d->replyFull << 5);
	case 0xD8:
		return hostStatus(d);
	case 0xE0:
		return 0;
	case 0x184:
		return d->dmaEnable;
	case 0x18C:
		return d->dmaEnd;
	case 0x18E:
	case 0x190:
		return d->dmaSlots[(offset - 0x18E) >> 1];
	case 0x1BE:
		return d->dmaChannel;
	case 0x200:
		return d->icuPending;
	case 0x202:
	case 0x204:
		return 0;
	case 0x206:
	case 0x208:
	case 0x20A:
	case 0x20C:
		return d->icuConnect[(offset - 0x206) >> 1];
	case 0x20E:
		return d->icuMode;
	case 0x210:
		return d->icuPolarity;
	case 0x2C2:
		return (uint16_t) ((d->txCount == 0) << 4 | (d->txCount == 16) << 3);
	case 0x2C0: {
		int const count = micOf(d)->count;
		return (uint16_t) ((count == 0) << 4 | (count == 16) << 3);
	}
	case 0x2C4: {
		struct DspMic* m = micOf(d);
		if (!m->count) {
			return 0;
		}
		uint16_t const v = m->fifo[m->head];
		m->head = (m->head + 1) & 15;
		--m->count;
		++traceMic;
		traceMicLoud += v != 0;
		d->spinTouched = 1;
		return v;
	}
	case 0x2C8:
	case 0x2CA:
		return 0;
	}
	if (offset >= 0xE2 && offset < 0xF6) {
		return d->ahbm[(offset - 0xE2) >> 1];
	}
	if (offset >= 0x100 && offset < 0x124) {
		return d->miu[(offset - 0x100) >> 1];
	}
	if (offset >= 0x1C0 && offset < 0x1E0) {
		struct DspDma* c = &d->dma[d->dmaChannel & 7];
		switch (offset) {
		case 0x1C0:
			return (uint16_t) c->source;
		case 0x1C2:
			return (uint16_t) (c->source >> 16);
		case 0x1C4:
			return (uint16_t) c->dest;
		case 0x1C6:
			return (uint16_t) (c->dest >> 16);
		case 0x1C8:
		case 0x1CA:
		case 0x1CC:
			return c->size[(offset - 0x1C8) >> 1];
		case 0x1CE:
		case 0x1D2:
		case 0x1D6:
			return c->sourceStep[(offset - 0x1CE) >> 2];
		case 0x1D0:
		case 0x1D4:
		case 0x1D8:
			return c->destStep[(offset - 0x1D0) >> 2];
		case 0x1DA:
			return c->space;
		case 0x1DC:
			return c->control1;
		case 0x1DE:
			return c->control2;
		}
	}
	if (offset >= 0x212 && offset < 0x252) {
		int const n = (offset - 0x212) >> 2;
		return (offset - 0x212) & 2 ? d->icuVectorLow[n] : d->icuVectorHigh[n];
	}
	if (offset >= 0x280 && offset < 0x2A0) {
		return d->btdmpReceive[(offset - 0x280) >> 1];
	}
	if (offset >= 0x2A0 && offset < 0x2C0) {
		return d->btdmpTransmit[(offset - 0x2A0) >> 1];
	}
	return d->other[offset >> 1];
}

static void mmioWrite(struct NDS* nds, struct DsiDsp* d, uint16_t offset, uint16_t value) {
	offset &= 0x7FE;
	if (offset >= 0x20 && offset < 0x40) {
		struct DspTimer* tm = &d->timer[(offset - 0x20) >> 4];
		switch (offset & 0xF) {
		case 0x0:
			tm->control = value & ~0x400;
			if (value & 0x400) {
				timerRestart(tm);
			}
			break;
		case 0x2:
			tm->event = value;
			if ((value & 1) && ((tm->control >> 2) & 7) == 3 && !(tm->control & 0x100) && tm->counter && --tm->counter == 0) {
				icuSignal(d, offset < 0x30 ? DSP_IRQ_TIMER0 : DSP_IRQ_TIMER1);
			}
			break;
		case 0x4:
			tm->start = (tm->start & 0xFFFF0000u) | value;
			break;
		case 0x6:
			tm->start = (tm->start & 0xFFFFu) | (uint32_t) value << 16;
			break;
		case 0xC:
			tm->pwm = (tm->pwm & 0xFFFF0000u) | value;
			break;
		case 0xE:
			tm->pwm = (tm->pwm & 0xFFFFu) | (uint32_t) value << 16;
			break;
		}
		return;
	}
	switch (offset) {
	case 0xC0:
	case 0xC4:
	case 0xC8: {
		int const n = (offset - 0xC0) >> 2;
		d->reply[n] = value;
		d->replyFull |= (uint8_t) (1 << n);
		if (d->config & (CFG_IRQ_REPLY0 << n)) {
			ndsRequestIrq9(nds, IRQ_DSP);
		}
		return;
	}
	case 0xCC:
		d->semToCpu = value;
		semaphores(nds, d);
		return;
	case 0xCE:
		d->maskDsp = value;
		semaphores(nds, d);
		return;
	case 0xD0:
		d->semToDsp &= (uint16_t) ~value;
		semaphores(nds, d);
		return;
	case 0xD4:
		d->apbpConfig = value;
		return;
	case 0x184:
		d->dmaEnable = value;
		return;
	case 0x18C:
		d->dmaEnd &= (uint16_t) ~value;
		return;
	case 0x18E:
	case 0x190:
		d->dmaSlots[(offset - 0x18E) >> 1] = value;
		return;
	case 0x1BE:
		d->dmaChannel = value & 7;
		return;
	case 0x202:
		d->icuPending &= (uint16_t) ~value;
		return;
	case 0x204:
		icuSignal(d, value);
		return;
	case 0x206:
	case 0x208:
	case 0x20A:
	case 0x20C:
		d->icuConnect[(offset - 0x206) >> 1] = value;
		return;
	case 0x20E:
		d->icuMode = value;
		return;
	case 0x210:
		d->icuPolarity = value;
		return;
	case 0x11E:
		d->miu[(offset - 0x100) >> 1] = value;
		d->mmioBase = value & 0xFC00;
		return;
	case 0x2C6:
		traceFifo++;
		traceFifoLoud += value != 0;
		if (d->txCount < 16) {
			d->txFifo[(d->txHead + d->txCount) & 15] = value;
			++d->txCount;
		}
		return;
	case 0x2C8:
		if (value & 4) {
			micOf(d)->count = 0;
			micOf(d)->head = 0;
		}
		return;
	case 0x2CA:
		if (value & 4) {
			d->txCount = 0;
			d->txHead = 0;
		}
		return;
	}
	if (offset >= 0xE2 && offset < 0xF6) {
		d->ahbm[(offset - 0xE2) >> 1] = value;
		return;
	}
	if (offset >= 0x100 && offset < 0x124) {
		d->miu[(offset - 0x100) >> 1] = value;
		return;
	}
	if (offset >= 0x1C0 && offset < 0x1E0) {
		struct DspDma* c = &d->dma[d->dmaChannel & 7];
		switch (offset) {
		case 0x1C0:
			c->source = (c->source & 0xFFFF0000u) | value;
			break;
		case 0x1C2:
			c->source = (c->source & 0xFFFFu) | (uint32_t) value << 16;
			break;
		case 0x1C4:
			c->dest = (c->dest & 0xFFFF0000u) | value;
			break;
		case 0x1C6:
			c->dest = (c->dest & 0xFFFFu) | (uint32_t) value << 16;
			break;
		case 0x1C8:
		case 0x1CA:
		case 0x1CC:
			c->size[(offset - 0x1C8) >> 1] = value;
			break;
		case 0x1CE:
		case 0x1D2:
		case 0x1D6:
			c->sourceStep[(offset - 0x1CE) >> 2] = value;
			break;
		case 0x1D0:
		case 0x1D4:
		case 0x1D8:
			c->destStep[(offset - 0x1D0) >> 2] = value;
			break;
		case 0x1DA:
			c->space = value;
			break;
		case 0x1DC:
			c->control1 = value;
			break;
		case 0x1DE:
			c->control2 = value;
			if (value & 0x4000) {
				// The start bit (Nintendo's firmware writes 40C0h) runs the channel's transfer.
				dmaRun(nds, d, d->dmaChannel & 7);
				icuSignal(d, DSP_IRQ_DMA);
			}
			break;
		}
		return;
	}
	if (offset >= 0x212 && offset < 0x252) {
		int const n = (offset - 0x212) >> 2;
		if ((offset - 0x212) & 2) {
			d->icuVectorLow[n] = value;
		} else {
			d->icuVectorHigh[n] = value;
		}
		return;
	}
	if (offset >= 0x280 && offset < 0x2A0) {
		bool const was = receiving(d);
		d->btdmpReceive[(offset - 0x280) >> 1] = value;
		if (!was && receiving(d)) {
			micOf(d)->cycles = micCycles(nds);
			micOf(d)->used = 1;
		}
		return;
	}
	if (offset >= 0x2A0 && offset < 0x2C0) {
		bool const was = transmitting(d);
		d->btdmpTransmit[(offset - 0x2A0) >> 1] = value;
		if (!was && transmitting(d)) {
			d->sampleCycles = SAMPLE_CYCLES;
		}
		return;
	}
	d->other[offset >> 1] = value;
}

// Back to power-up, apart from the ARM9's settings (PCFG, PADR) and the commands and replies.
static void dspReset(struct DsiDsp* d) {
	teakReset(&d->core);
	d->running = 0;
	d->semToDsp = 0;
	d->semToCpu = 0;
	d->maskDsp = 0;
	d->semCpuLine = 0;
	d->semDspLine = 0;
	d->apbpConfig = 0;
	d->icuPending = 0;
	memset(d->icuConnect, 0, sizeof(d->icuConnect));
	d->icuMode = 0;
	d->icuPolarity = 0;
	memset(d->icuVectorHigh, 0, sizeof(d->icuVectorHigh));
	memset(d->icuVectorLow, 0, sizeof(d->icuVectorLow));
	memset(d->timer, 0, sizeof(d->timer));
	d->dmaEnable = 0;
	d->dmaEnd = 0;
	d->dmaSlots[0] = 0x3210;
	d->dmaSlots[1] = 0x7654;
	d->dmaChannel = 0;
	memset(d->dma, 0, sizeof(d->dma));
	memset(d->ahbm, 0, sizeof(d->ahbm));
	memset(d->miu, 0, sizeof(d->miu));
	d->miu[(0x11E - 0x100) >> 1] = 0x8000;
	d->mmioBase = 0x8000;
	memset(d->btdmpReceive, 0, sizeof(d->btdmpReceive));
	memset(d->btdmpTransmit, 0, sizeof(d->btdmpTransmit));
	d->txCount = 0;
	d->txHead = 0;
	d->sampleCycles = SAMPLE_CYCLES;
	micOf(d)->count = 0;
	micOf(d)->head = 0;
	memset(d->other, 0, sizeof(d->other));
	spinStop(d);
	d->spinTarget = 0;
	d->spinMiss = 0;
	d->spinTouched = 0;
	memset(&d->spinCore, 0, sizeof(d->spinCore));
}

// ---- The ARM9's side ----

static int dataSpace(const struct DsiDsp* d) {
	return d->config >> 12;
}

static void readFill(struct NDS* nds, struct DsiDsp* d) {
	while (d->readCount < 16 && d->readLeft != 0) {
		d->readFifo[(d->readHead + d->readCount) & 15] = spaceRead(nds, d, dataSpace(d), d->address);
		++d->readCount;
		if (d->config & CFG_INCREMENT) {
			++d->address;
		}
		if (d->readLeft > 0) {
			--d->readLeft;
		}
		if (d->readCount == 1 && (d->config & CFG_IRQ_READ_NOT_EMPTY)) {
			ndsRequestIrq9(nds, IRQ_DSP);
		}
	}
	if (d->readCount == 16 && (d->config & CFG_IRQ_READ_FULL)) {
		ndsRequestIrq9(nds, IRQ_DSP);
	}
}

static uint16_t hostRead16(struct NDS* nds, struct DsiDsp* d, uint32_t a) {
	switch (a) {
	case 0x00: {
		if (!d->readCount) {
			return 0;
		}
		uint16_t const v = d->readFifo[d->readHead];
		d->readHead = (d->readHead + 1) & 15;
		--d->readCount;
		readFill(nds, d);
		return v;
	}
	case 0x04:
		return d->address;
	case 0x08:
		return d->config;
	case 0x0C:
		return hostStatus(d);
	case 0x10:
		return d->semToDsp;
	case 0x14:
		return d->maskCpu;
	case 0x18:
		return 0;
	case 0x1C:
		return d->semToCpu;
	case 0x20:
	case 0x28:
	case 0x30:
		return d->command[(a - 0x20) >> 3];
	case 0x24:
	case 0x2C:
	case 0x34: {
		int const n = (int) (a - 0x24) >> 3;
		d->replyFull &= (uint8_t) ~(1 << n);
		return d->reply[n];
	}
	}
	return 0;
}

static void hostWrite16(struct NDS* nds, struct DsiDsp* d, uint32_t a, uint16_t v) {
	switch (a) {
	case 0x00:
		spaceWrite(nds, d, dataSpace(d), d->address, v);
		if (d->config & CFG_INCREMENT) {
			++d->address;
		}
		return;
	case 0x04:
		d->address = v;
		return;
	case 0x08: {
		bool const wasReset = d->config & CFG_RESET;
		d->config = v;
		if ((v & CFG_RESET) && !wasReset) {
			dspReset(d);
		}
		d->readCount = 0;
		d->readHead = 0;
		d->readLeft = 0;
		if (v & CFG_READ_START) {
			static const int lengths[4] = { 1, 8, 16, -1 };
			d->readLeft = lengths[(v >> 2) & 3];
			readFill(nds, d);
		}
		// Written with the start flag clear, a read (a free-running one above all) stops and its
		// FIFO empties: firmware stops one that way and then waits for the port to be idle.
		return;
	}
	case 0x10:
		d->semToDsp |= v;
		semaphores(nds, d);
		return;
	case 0x14:
		d->maskCpu = v;
		semaphores(nds, d);
		return;
	case 0x18:
		d->semToCpu &= (uint16_t) ~v;
		semaphores(nds, d);
		return;
	case 0x20:
	case 0x28:
	case 0x30: {
		int const n = (int) (a - 0x20) >> 3;
		d->command[n] = v;
		d->commandFull |= (uint8_t) (1 << n);
		static const uint16_t quiet[3] = { 1 << 8, 1 << 12, 1 << 13 };
		if (!(d->apbpConfig & quiet[n])) {
			icuSignal(d, DSP_IRQ_APBP);
		}
		return;
	}
	}
}

static bool enabled(const struct NDS* nds) {
	return (nds->dsi->scfgExt9 & (1u << 18)) != 0;
}


uint32_t dsiDspRead(struct NDS* nds, uint32_t address, int size) {
	if (!enabled(nds)) {
		if (tracing()) {
			fprintf(stderr, "dsp: read %08X while disabled\n", address);
		}
		return 0;
	}
	struct DsiDsp* d = make(nds);
	if (!d) {
		return 0;
	}
	busDsp = d;
	uint32_t const a = address & 0x3C;
	if (a == 0x00 || a == 0x24 || a == 0x2C || a == 0x34) {
		// Reading data or a reply changes what the DSP sees: any wait it's in may end.
		spinStop(d);
	}
	uint32_t const v = hostRead16(nds, d, a);
	if (tracing()) {
		++traceReads[a >> 2];
	}
	if (tracing() && traceLast[a >> 2] != v) {
		traceLast[a >> 2] = (uint16_t) v;
		fprintf(stderr, "dsp: R %02X = %04X pc %05X\n", a, v, d->core.pc);
	}
	if (size == 1) {
		return (address & 1) ? v >> 8 : v & 0xFF;
	}
	// The registers sit at word steps; the upper halfword reads as zero.
	return (address & 2) ? 0 : v;
}

void dsiDspWrite(struct NDS* nds, uint32_t address, uint32_t value, int size) {
	if (!enabled(nds)) {
		return;
	}
	struct DsiDsp* d = make(nds);
	if (!d) {
		return;
	}
	busDsp = d;
	if (address & 2) {
		return;
	}
	uint32_t const a = address & 0x3C;
	uint16_t v = (uint16_t) value;
	if (size == 1) {
		// A byte merges into the halfword it's in. PCFG's upper byte (interrupt enables and the
		// memory space) changes nothing else: the read and the reset are in its lower byte.
		uint16_t const old = a == 0x08 ? d->config : a == 0x04 ? d->address : 0;
		v = (address & 1) ? (uint16_t) ((old & 0xFF) | (value & 0xFF) << 8) : (uint16_t) ((old & 0xFF00) | (value & 0xFF));
		if (a == 0x08 && (address & 1)) {
			spinStop(d);
			d->config = v;
			return;
		}
	}
	if (tracing()) {
		fprintf(stderr, "dsp: W %02X = %04X (size %d) pc %05X run %d\n", a, v, size, d->core.pc, d->running);
	}
	spinStop(d);
	hostWrite16(nds, d, a, v);
}

// ---- Running ----

// A wait that polls memory, as a branch to itself waits for an interrupt: the same backward branch
// taken again with the core exactly as it was and nothing written in between repeats forever, until
// an interrupt, a timer, the audio port or the ARM9 changes something.
static void spinCheck(struct DsiDsp* d, const struct Teak* t) {
	if (t->pc != d->spinTarget) {
		// Calls and inner loops branch back too; a target not seen again for a while is dropped
		// for the latest one.
		if (++d->spinMiss < 64) {
			return;
		}
		d->spinTarget = t->pc;
		d->spinMiss = 0;
		d->spinCount = 0;
		d->spinTouched = 0;
		return;
	}
	d->spinMiss = 0;
	if (d->spinTouched) {
		d->spinCount = 0;
		d->spinTouched = 0;
		return;
	}
	++d->spinCount;
	if (d->spinCount == 8) {
		d->spinCore = *t;
	} else if (d->spinCount > 8) {
		if (!memcmp(&d->spinCore, t, sizeof(*t))) {
			d->spinning = 1;
		}
		d->spinCount = 0;
	}
}

void dsiDspRun(struct NDS* nds, int64_t target) {
	struct DsiDsp* d = find(nds);
	if (!d) {
		return;
	}
	int64_t const end = target * 2;
	bool const run = !(d->config & CFG_RESET) && (nds->dsi->scfgReset9 & 1);
	if (!run) {
		if (d->running) {
			dspReset(d);
		}
		d->now = end;
		return;
	}
	if (!d->running) {
		// Out of reset: from address 0.
		teakReset(&d->core);
		d->running = 1;
		spinStop(d);
		if (d->now > end || d->now < end - 0x100000) {
			d->now = end;
		}
	}
	busNds = nds;
	busDsp = d;
	if (memcmp(d->spinMbk, &nds->dsi->mbkBank[4], sizeof(d->spinMbk))) {
		// The DSP's memory was mapped anew: a wait may see something else now.
		memcpy(d->spinMbk, &nds->dsi->mbkBank[4], sizeof(d->spinMbk));
		spinStop(d);
	}
	struct TeakBus const bus = { nds, programRead, programWrite, dataRead, dataWrite };
	while (d->now < end) {
		struct Teak* t = &d->core;
		if (t->idle || d->spinning) {
			// Waiting in a branch to itself for an interrupt: skip to the next thing that can make one.
			int64_t skip = end - d->now;
			for (int i = 0; i < 2; ++i) {
				int64_t const due = timerDue(&d->timer[i]);
				if (due < skip) {
					skip = due;
				}
			}
			if (transmitting(d) && d->sampleCycles < skip) {
				skip = d->sampleCycles;
			}
			if (receiving(d) && (nds->dsi->soundExt & 0x8000) && micOf(d)->cycles < skip) {
				skip = micOf(d)->cycles;
			}
			if (skip < 1) {
				skip = 1;
			}
			bool const event = skip < end - d->now;
			d->now += skip;
			advance(nds, d, skip);
			if (d->spinning) {
				// Nothing changes before an event: at one, the loop runs again to see it.
				if (event) {
					spinStop(d);
				}
				continue;
			}
			// One step either takes the interrupt (ending the wait) or branches again.
			teakStep(t, &bus);
			d->now += 1;
			advance(nds, d, 1);
			continue;
		}
		int64_t batch = end - d->now;
		if (batch > 32) {
			batch = 32;
		}
		int64_t i = 0;
		for (; i < batch && !t->idle && !d->spinning; ++i) {
			uint32_t const before = t->pc;
			teakStep(t, &bus);
			if (t->pc <= before) {
				spinCheck(d, t);
			}
		}
		traceSteps += (uint64_t) i;
		traceSpins += d->spinning;
		d->now += batch;
		advance(nds, d, batch);
	}
	if (tracing()) {
		static int64_t next;
		if (d->now >= next) {
			next = d->now + (1 << 22);
			fprintf(stderr, "dsp: now %lld pc %05X idle %d spin %d steps %llu spins %llu bad %d reads", (long long) d->now, d->core.pc, d->core.idle, d->spinning, (unsigned long long) traceSteps, (unsigned long long) traceSpins, d->core.bad);
			for (int i = 0; i < 14; ++i) {
				fprintf(stderr, " %u", traceReads[i]);
			}
			fprintf(stderr, " st %04X frames %llu loud %llu fifo %llu/%llu mic %llu/%llu sndext %04X tx %04X\n", hostStatus(d), (unsigned long long) traceFrames, (unsigned long long) traceLoud, (unsigned long long) traceFifo, (unsigned long long) traceFifoLoud, (unsigned long long) traceMic, (unsigned long long) traceMicLoud, nds->dsi->soundExt, d->btdmpTransmit[0]);
		}
	}
}

void dsiDspSample(struct NDS* nds, int32_t* left, int32_t* right) {
	struct DsiDsp* d = find(nds);
	*left = 0;
	*right = 0;
	if (!d || d->outRead == d->outWrite) {
		return;
	}
	*left = d->out[d->outRead % DSP_OUT_FRAMES][0];
	*right = d->out[d->outRead % DSP_OUT_FRAMES][1];
	++d->outRead;
}

size_t dsiDspStateSize(const struct NDS* nds) {
	return find(nds) ? sizeof(struct DsiDsp) : 0;
}

void dsiDspStateSave(const struct NDS* nds, uint8_t* at) {
	const struct DsiDsp* d = find(nds);
	if (d) {
		memcpy(at, d, sizeof(*d));
	}
}

void dsiDspStateLoad(struct NDS* nds, const uint8_t* at) {
	if (!at) {
		dsiDspDestroy(nds);
		return;
	}
	struct DsiDsp* d = make(nds);
	if (d) {
		memcpy(d, at, sizeof(*d));
	}
}

size_t dsiDspMicStateSize(const struct NDS* nds) {
	const struct DsiDsp* d = find(nds);
	return d && micOf(d)->used ? sizeof(struct DspMic) : 0;
}

size_t dsiDspMicStateRoom(void) {
	return sizeof(struct DspMic);
}

void dsiDspMicStateSave(const struct NDS* nds, uint8_t* at) {
	memcpy(at, micOf(find(nds)), sizeof(struct DspMic));
}

void dsiDspMicStateLoad(struct NDS* nds, const uint8_t* at) {
	struct DsiDsp* d = find(nds);
	if (!d) {
		return;
	}
	struct DspMic* m = micOf(d);
	memset(m, 0, sizeof(*m));
	if (at) {
		memcpy(m, at, sizeof(*m));
		m->head &= 15;
		m->count = m->count < 0 || m->count > 16 ? 0 : m->count;
	} else if (receiving(d)) {
		// A state from before the port took samples, of a title that had turned it on.
		m->cycles = micCycles(nds);
		m->used = 1;
	}
}
