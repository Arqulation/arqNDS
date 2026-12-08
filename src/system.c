/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 * Licensed under the GNU General Public License, version 2 or (at your option) any later version: see LICENSE. */
#include "nds.h"

#include "dsi.h"

#include "gpu3d.h"

#include <stdio.h>

// Timers, DMA, IPC and the maths unit ("DS System and Built-in Peripherals"; timers and DMA work as
// GBATEK's GBA chapters describe, with the DS changes it lists).

static struct CpuIo* ioOf(struct NDS* nds, bool arm9) {
	return arm9 ? &nds->io9 : &nds->io7;
}

static int64_t cpuTime(const struct NDS* nds, bool arm9) {
	int64_t t = arm9 ? nds->arm9.time : nds->arm7.time;
	return t > nds->now ? t : nds->now;
}

static void requestIrq(struct NDS* nds, bool arm9, uint32_t flags) {
	if (arm9) {
		ndsRequestIrq9(nds, flags);
	} else {
		ndsRequestIrq7(nds, flags);
	}
}

// Timers: F/1, F/64, F/256 or F/1024 of the bus clock, in ARM9 cycles.

static int64_t timerPeriod(uint16_t control) {
	static const int64_t periods[4] = { 2, 128, 512, 2048 };
	return periods[control & 3];
}

static bool timerFree(const struct CpuIo* io, int index) {
	uint16_t c = io->timers[index].control;
	return (c & 0x80) && !(index > 0 && (c & 4));
}

// Brings a free-running timer's counter up to `now`, without passing its overflow.
static void timerCatchUp(struct Timer* t, int64_t now) {
	int64_t period = timerPeriod(t->control);
	int64_t ticks = (now - t->since) / period;
	if (ticks > 0) {
		t->counter = (uint16_t) (t->counter + ticks);
		t->since += ticks * period;
	}
}

static void timersReschedule(struct NDS* nds, bool arm9) {
	struct CpuIo* io = ioOf(nds, arm9);
	int64_t next = INT64_MAX;
	for (int i = 0; i < 4; ++i) {
		if (!timerFree(io, i)) {
			continue;
		}
		struct Timer* t = &io->timers[i];
		int64_t when = t->since + (int64_t) (0x10000 - t->counter) * timerPeriod(t->control);
		if (when < next) {
			next = when;
		}
	}
	if (next == INT64_MAX) {
		ndsUnschedule(nds, arm9 ? EV_TIMER9 : EV_TIMER7);
	} else {
		ndsSchedule(nds, arm9 ? EV_TIMER9 : EV_TIMER7, next);
	}
}

static void timerOverflow(struct NDS* nds, bool arm9, int index) {
	struct CpuIo* io = ioOf(nds, arm9);
	struct Timer* t = &io->timers[index];
	t->counter = t->reload;
	if (t->control & 0x40) {
		requestIrq(nds, arm9, (uint32_t) IRQ_TIMER0 << index);
	}
	ndmaTrigger(nds, arm9, index);
	if (index < 3) {
		struct Timer* next = &io->timers[index + 1];
		if ((next->control & 0x84) == 0x84) {
			if (++next->counter == 0) {
				timerOverflow(nds, arm9, index + 1);
			}
		}
	}
}

void timersEvent(struct NDS* nds, bool arm9) {
	struct CpuIo* io = ioOf(nds, arm9);
	int64_t now = nds->now;
	for (int i = 0; i < 4; ++i) {
		if (!timerFree(io, i)) {
			continue;
		}
		struct Timer* t = &io->timers[i];
		int64_t period = timerPeriod(t->control);
		int64_t when = t->since + (int64_t) (0x10000 - t->counter) * period;
		while (when <= now) {
			t->since = when;
			timerOverflow(nds, arm9, i);
			when = t->since + (int64_t) (0x10000 - t->counter) * period;
		}
	}
	timersReschedule(nds, arm9);
}

uint16_t timersRead(struct NDS* nds, struct CpuIo* io, bool arm9, int index) {
	struct Timer* t = &io->timers[index];
	if (timerFree(io, index)) {
		timerCatchUp(t, cpuTime(nds, arm9));
	}
	return t->counter;
}

void timersWrite(struct NDS* nds, struct CpuIo* io, bool arm9, int index, uint16_t reload, uint16_t control, int mask) {
	struct Timer* t = &io->timers[index];
	int64_t now = cpuTime(nds, arm9);
	if (timerFree(io, index)) {
		timerCatchUp(t, now);
	}
	t->reload = reload;
	if (mask) {
		uint16_t old = t->control;
		uint16_t next = (uint16_t) ((old & ~mask) | (control & mask & 0xC7));
		if (index == 0) {
			next &= ~4;
		}
		t->control = next;
		if (!(old & 0x80) && (next & 0x80)) {
			t->counter = t->reload;
			t->since = now;
		} else if ((old ^ next) & 3) {
			t->since = now;
		}
	}
	timersReschedule(nds, arm9);
}

// DMA.

static uint32_t dmaUnits(bool arm9, int channel, uint32_t control) {
	if (arm9) {
		uint32_t n = control & 0x1FFFFF;
		return n ? n : 0x200000;
	}
	uint32_t n = control & (channel == 3 ? 0xFFFF : 0x3FFF);
	return n ? n : (channel == 3 ? 0x10000 : 0x4000);
}

static int dmaMode(bool arm9, uint32_t control) {
	return arm9 ? (int) ((control >> 27) & 7) : (int) ((control >> 28) & 3);
}

static void dmaRun(struct NDS* nds, bool arm9, int channel);

void dmaWrite(struct NDS* nds, bool arm9, int channel, uint32_t control) {
	struct Dma* d = &ioOf(nds, arm9)->dma[channel];
	bool was = d->control & 0x80000000u;
	d->control = control;
	if (!(control & 0x80000000u)) {
		d->pending = false;
		return;
	}
	if (!was) {
		d->nowSource = d->source & (arm9 ? 0x0FFFFFFE : 0x0FFFFFFE);
		d->nowDest = d->dest & (arm9 ? 0x0FFFFFFE : 0x0FFFFFFE);
		d->nowCount = dmaUnits(arm9, channel, control);
		if (dmaMode(arm9, control) == 0) {
			dmaRun(nds, arm9, channel);
		} else if (arm9 && dmaMode(arm9, control) == 7) {
			gpu3dCheckDma(nds);
		}
	}
}

void dmaTrigger(struct NDS* nds, bool arm9, int mode) {
	struct CpuIo* io = ioOf(nds, arm9);
	for (int i = 0; i < 4; ++i) {
		uint32_t c = io->dma[i].control;
		if ((c & 0x80000000u) && dmaMode(arm9, c) == mode) {
			dmaRun(nds, arm9, i);
		}
	}
	if (nds->dsiMode) {
		// The same events as NDMA start modes ("DSi New DMA (NDMA)").
		static const int modes9[8] = { -1, 0x06, 0x07, 0x08, 0x09, 0x04, -1, 0x0A };
		static const int modes7[4] = { -1, 0x06, 0x04, 0x07 };
		int const ndma = arm9 ? modes9[mode & 7] : modes7[mode & 3];
		if (ndma >= 0) {
			ndmaTrigger(nds, arm9, ndma);
		}
	}
}

void dmaEvent(struct NDS* nds, bool arm9) {
	(void) nds;
	(void) arm9;
}

// The time one unit costs on the bus: the read and the write, nonsequential for the first unit.
int arm9BusCycles(uint32_t address, int size, bool seq);
int arm7BusCycles(uint32_t address, int size, bool seq);

static void dmaRun(struct NDS* nds, bool arm9, int channel) {
	struct CpuIo* io = ioOf(nds, arm9);
	struct Dma* d = &io->dma[channel];
	uint32_t const c = d->control;
	int const size = (c & (1u << 26)) ? 4 : 2;
	int const destControl = (c >> 21) & 3;
	int const sourceControl = (c >> 23) & 3;
	int const mode = dmaMode(arm9, c);
	uint32_t units = d->nowCount;
	// A geometry FIFO DMA moves 112 words at a time.
	if (arm9 && mode == 7 && units > 112) {
		units = 112;
	}
	uint32_t const moved = units;
	int64_t cost = 0;
	int const sourceStep = sourceControl == 0 ? size : sourceControl == 1 ? -size : 0;
	int const destStep = (destControl == 0 || destControl == 3) ? size : destControl == 1 ? -size : 0;
	uint32_t const lastSource = d->nowSource + (uint32_t) (sourceStep * (int64_t) (units ? units - 1 : 0));
	uint32_t const lastDest = d->nowDest + (uint32_t) (destStep * (int64_t) (units ? units - 1 : 0));
	// An ARM9 transfer within one region each way (the usual case): its cost worked out at once,
	// main RAM read directly and the geometry engine's ports written directly.
	bool const toGeometry = (d->nowDest >> 24) == 0x04 && (d->nowDest & 0xFFFFFF) >= 0x400 && (d->nowDest & 0xFFFFFF) < 0x700 && (lastDest >> 24) == 0x04 && (lastDest & 0xFFFFFF) >= 0x400 && (lastDest & 0xFFFFFF) < 0x700;
	if (arm9 && units && (d->nowSource >> 24) == (lastSource >> 24) && (d->nowDest >> 24) == (lastDest >> 24) && (d->nowSource >> 24) != 0x04 && ((d->nowDest >> 24) != 0x04 || toGeometry)) {
		uint32_t source = d->nowSource, dest = d->nowDest;
		cost = arm9BusCycles(source, size, false) + arm9BusCycles(dest, size, false) + (int64_t) (units - 1) * (arm9BusCycles(source, size, true) + arm9BusCycles(dest, size, true));
		bool const fromMain = (source >> 24) == 0x02;
		// Words for GXFIFO (040004xxh below 440h) from main RAM, the usual geometry DMA.
		bool const toFifo = toGeometry && (dest & 0xFFF) >= 0x400 && (dest & 0xFFF) < 0x440 && (lastDest & 0xFFF) >= 0x400 && (lastDest & 0xFFF) < 0x440;
		if (toFifo && fromMain && size == 4) {
			gpu3dFifoDma(nds, source, sourceStep, units);
			source += (uint32_t) (sourceStep * (int64_t) units);
			dest += (uint32_t) (destStep * (int64_t) units);
			units = 0;
		}
		for (uint32_t i = 0; i < units; ++i) {
			uint32_t value;
			if (fromMain) {
				const uint8_t* p = &nds->main[source & ~(uint32_t) (size - 1) & nds->mainMask];
				value = size == 4 ? (p[0] | (uint32_t) p[1] << 8 | (uint32_t) p[2] << 16 | (uint32_t) p[3] << 24) : (uint32_t) (p[0] | p[1] << 8);
			} else {
				value = ndsBusRead9(nds, source, size);
			}
			if (toGeometry) {
				gpu3dWrite(nds, dest & ~(uint32_t) (size - 1), value, size);
			} else {
				ndsBusWrite9(nds, dest, value, size);
			}
			source += (uint32_t) sourceStep;
			dest += (uint32_t) destStep;
		}
		d->nowSource = source;
		d->nowDest = dest;
		units = 0;
	}
	for (uint32_t i = 0; i < units; ++i) {
		uint32_t value;
		if (arm9) {
			value = ndsBusRead9(nds, d->nowSource, size);
			ndsBusWrite9(nds, d->nowDest, value, size);
			cost += arm9BusCycles(d->nowSource, size, i > 0) + arm9BusCycles(d->nowDest, size, i > 0);
		} else {
			value = ndsRead7(nds, d->nowSource, size);
			ndsWrite7(nds, d->nowDest, value, size);
			cost += 2 * (arm7BusCycles(d->nowSource, size, i > 0) + arm7BusCycles(d->nowDest, size, i > 0));
		}
		if (sourceControl == 0) {
			d->nowSource += size;
		} else if (sourceControl == 1) {
			d->nowSource -= size;
		}
		if (destControl == 0 || destControl == 3) {
			d->nowDest += size;
		} else if (destControl == 1) {
			d->nowDest -= size;
		}
	}
	// The CPU waits while its DMA has the bus.
	struct ArmCpu* cpu = arm9 ? &nds->arm9 : &nds->arm7;
	if (cpu->time < nds->now) {
		cpu->time = nds->now;
	}
	cpu->time += cost + 4;
	// A geometry FIFO DMA goes on 112 words at a time while the FIFO is less than half full
	// (gpu3dCheckDma).
	if (arm9 && mode == 7) {
		d->nowCount -= moved;
		if (d->nowCount) {
			return;
		}
	}
	if ((c & (1u << 25)) && mode != 0) {
		d->nowCount = dmaUnits(arm9, channel, c);
		if (destControl == 3) {
			d->nowDest = d->dest & 0x0FFFFFFE;
		}
	} else {
		d->control &= ~0x80000000u;
	}
	if (c & (1u << 30)) {
		requestIrq(nds, arm9, (uint32_t) IRQ_DMA0 << channel);
	}
}

// IPC ("DS Inter Process Communication"): each CPU's FIFO is the one it sends into; the other
// receives from it.

void ipcSyncWrite(struct NDS* nds, bool arm9, uint16_t value) {
	struct CpuIo* own = ioOf(nds, arm9);
	struct CpuIo* other = ioOf(nds, !arm9);
	own->ipcSync = (uint16_t) ((own->ipcSync & 0x000F) | (value & 0x4F00));
	other->ipcSync = (uint16_t) ((other->ipcSync & 0xFFF0) | ((value >> 8) & 0xF));
	if ((value & 0x2000) && (other->ipcSync & 0x4000)) {
		requestIrq(nds, !arm9, IRQ_IPC_SYNC);
	}
}

uint16_t ipcFifoControlRead(const struct NDS* nds, bool arm9) {
	const struct CpuIo* own = arm9 ? &nds->io9 : &nds->io7;
	const struct CpuIo* other = arm9 ? &nds->io7 : &nds->io9;
	uint16_t v = own->ipcFifoControl & 0xC40C;
	v &= ~8;
	if (own->ipcFifoCount == 0) {
		v |= 1;
	}
	if (own->ipcFifoCount == 16) {
		v |= 2;
	}
	if (other->ipcFifoCount == 0) {
		v |= 0x100;
	}
	if (other->ipcFifoCount == 16) {
		v |= 0x200;
	}
	return v;
}

// The two FIFO IRQ conditions, raised on their 0-to-1 edges.
static bool sendEmptyCondition(const struct CpuIo* own) {
	return (own->ipcFifoControl & 4) && own->ipcFifoCount == 0;
}

static bool receiveCondition(const struct CpuIo* own, const struct CpuIo* other) {
	return (own->ipcFifoControl & 0x400) && other->ipcFifoCount != 0;
}

void ipcFifoControlWrite(struct NDS* nds, bool arm9, uint16_t value) {
	struct CpuIo* own = ioOf(nds, arm9);
	struct CpuIo* other = ioOf(nds, !arm9);
	bool sendBefore = sendEmptyCondition(own);
	bool receiveBefore = receiveCondition(own, other);
	bool otherReceiveBefore = receiveCondition(other, own);
	if (value & 8) {
		own->ipcFifoCount = 0;
		own->ipcFifoHead = 0;
		other->ipcLastRead = 0;
	}
	uint16_t error = own->ipcFifoControl & 0x4000;
	if (value & 0x4000) {
		error = 0;
	}
	own->ipcFifoControl = (uint16_t) ((value & 0x8404) | error);
	if (!sendBefore && sendEmptyCondition(own)) {
		requestIrq(nds, arm9, IRQ_IPC_SEND_EMPTY);
	}
	if (!receiveBefore && receiveCondition(own, other)) {
		requestIrq(nds, arm9, IRQ_IPC_RECV);
	}
	(void) otherReceiveBefore;
}

void ipcFifoSend(struct NDS* nds, bool arm9, uint32_t value) {
	struct CpuIo* own = ioOf(nds, arm9);
	struct CpuIo* other = ioOf(nds, !arm9);
	if (!(own->ipcFifoControl & 0x8000)) {
		return;
	}
	if (own->ipcFifoCount == 16) {
		own->ipcFifoControl |= 0x4000;
		return;
	}
	if (ndsDebug.ipcLog) {
		fprintf(stderr, "ipc: arm%d sends %08x, pc %08x, frame %u\n", arm9 ? 9 : 7, value, arm9 ? nds->arm9.r[15] : nds->arm7.r[15], nds->frame);
	}
	bool otherBefore = receiveCondition(other, own);
	own->ipcFifo[(own->ipcFifoHead + own->ipcFifoCount) & 15] = value;
	own->ipcFifoCount++;
	if (!otherBefore && receiveCondition(other, own)) {
		requestIrq(nds, !arm9, IRQ_IPC_RECV);
	}
}

uint32_t ipcFifoReceive(struct NDS* nds, bool arm9) {
	struct CpuIo* own = ioOf(nds, arm9);
	struct CpuIo* other = ioOf(nds, !arm9);
	if (other->ipcFifoCount == 0) {
		own->ipcFifoControl |= 0x4000;
		return own->ipcLastRead;
	}
	uint32_t value = other->ipcFifo[other->ipcFifoHead];
	if (!(own->ipcFifoControl & 0x8000)) {
		return value;
	}
	bool senderBefore = sendEmptyCondition(other);
	other->ipcFifoHead = (other->ipcFifoHead + 1) & 15;
	other->ipcFifoCount--;
	own->ipcLastRead = value;
	if (!senderBefore && sendEmptyCondition(other)) {
		requestIrq(nds, !arm9, IRQ_IPC_SEND_EMPTY);
	}
	return value;
}

// The maths unit ("DS Maths").

void mathsWrite(struct NDS* nds) {
	nds->divControl = (uint16_t) ((nds->divControl & 3) | (nds->divDenom == 0 ? 0x4000 : 0));
	nds->divDone = cpuTime(nds, true) + ((nds->divControl & 3) == 0 ? 36 : 68);
	nds->divStale = true;
}

// The results are worked out when they're read, once for all the writes that set the operands.
void mathsFinish(struct NDS* nds) {
	if (!nds->divStale) {
		return;
	}
	nds->divStale = false;
	int mode = nds->divControl & 3;
	int64_t numer = nds->divNumer;
	int64_t denom = nds->divDenom;
	if (mode == 0) {
		int32_t n = (int32_t) numer;
		int32_t dv = (int32_t) denom;
		int32_t q, r;
		bool overflow = false;
		if (dv == 0) {
			q = n >= 0 ? -1 : 1;
			r = n;
			overflow = true;
		} else if (n == INT32_MIN && dv == -1) {
			q = INT32_MIN;
			r = 0;
			overflow = true;
		} else {
			q = n / dv;
			r = n % dv;
		}
		int64_t q64 = q;
		// On overflow, the sign-expanded result's upper half is inverted.
		if (overflow) {
			q64 = (int64_t) ((uint64_t) q64 ^ 0xFFFFFFFF00000000ull);
		}
		nds->divResult = q64;
		nds->divRemainder = r;
		return;
	}
	if (mode != 2) {
		denom = (int32_t) denom;
	}
	if (denom == 0) {
		nds->divResult = numer >= 0 ? -1 : 1;
		nds->divRemainder = numer;
	} else if (numer == INT64_MIN && denom == -1) {
		nds->divResult = INT64_MIN;
		nds->divRemainder = 0;
	} else {
		nds->divResult = numer / denom;
		nds->divRemainder = numer % denom;
	}
}

void sqrtWrite(struct NDS* nds) {
	nds->sqrtDone = cpuTime(nds, true) + 26;
	nds->sqrtStale = true;
}

void sqrtFinish(struct NDS* nds) {
	if (!nds->sqrtStale) {
		return;
	}
	nds->sqrtStale = false;
	uint64_t v = (nds->sqrtControl & 1) ? nds->sqrtParam : (uint32_t) nds->sqrtParam;
	uint64_t r = 0;
	for (uint64_t bit = 1ull << 62; bit; bit >>= 2) {
		if (v >= r + bit) {
			v -= r + bit;
			r = (r >> 1) + bit;
		} else {
			r >>= 1;
		}
	}
	nds->sqrtResult = (uint32_t) r;
}
