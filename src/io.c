/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 * Licensed under the GNU General Public License, version 2 or (at your option) any later version: see LICENSE. */
#include "nds.h"

#include "cart.h"
#include "dsi.h"
#include "gpu3d.h"
#include "spu.h"
#include "video.h"

#include <string.h>

// Both CPUs' I/O maps ("DS I/O Maps"). Most registers are handled a halfword at a time with a mask
// of the bits written, so 8- and 32-bit accesses do what the hardware would; the FIFOs, the card's
// data port, and the 3D and sound ports take their accesses whole.

static void merge16(uint16_t* reg, uint16_t value, uint16_t mask, uint16_t writable) {
	mask &= writable;
	*reg = (uint16_t) ((*reg & ~mask) | (value & mask));
}

static void merge32(uint32_t* reg, uint32_t value, uint32_t mask) {
	*reg = (*reg & ~mask) | (value & mask);
}

// The part of a 32-bit register a halfword at `half` (0 or 1) covers.
static uint32_t halfMask(int half, uint16_t mask) {
	return (uint32_t) mask << (16 * half);
}

static uint16_t half32(uint32_t value, uint32_t address) {
	return (uint16_t) (value >> ((address & 2) * 8));
}

static uint16_t half64(int64_t value, uint32_t address) {
	return (uint16_t) ((uint64_t) value >> ((address & 6) * 8));
}

static void merge64(int64_t* reg, uint16_t value, uint16_t mask, uint32_t address) {
	int shift = (int) (address & 6) * 8;
	uint64_t m = (uint64_t) mask << shift;
	*reg = (int64_t) (((uint64_t) *reg & ~m) | (((uint64_t) value << shift) & m));
}

// DMA, timers, IPC and the interrupt registers both CPUs have.
static bool commonRead(struct NDS* nds, struct CpuIo* io, bool arm9, uint32_t a, uint16_t* out) {
	if (a >= 0x0B0 && a < 0x0E0) {
		int ch = (int) (a - 0x0B0) / 12;
		uint32_t r = (a - 0x0B0) % 12;
		struct Dma* d = &io->dma[ch];
		uint32_t v = r < 4 ? d->source : r < 8 ? d->dest : d->control;
		*out = half32(v, r);
		return true;
	}
	if (a >= 0x100 && a < 0x110) {
		int t = (int) (a - 0x100) / 4;
		*out = (a & 2) ? io->timers[t].control : timersRead(nds, io, arm9, t);
		return true;
	}
	switch (a) {
	case 0x130:
		*out = nds->keys;
		return true;
	case 0x132:
		*out = io->keyControl;
		return true;
	case 0x180:
		*out = io->ipcSync;
		return true;
	case 0x184:
		*out = ipcFifoControlRead(nds, arm9);
		return true;
	case 0x208:
		*out = (uint16_t) io->ime;
		return true;
	case 0x20A:
		*out = 0;
		return true;
	case 0x210:
	case 0x212:
		*out = half32(io->ie, a);
		return true;
	case 0x214:
	case 0x216:
		*out = half32(io->irqFlags, a);
		return true;
	case 0x218:
	case 0x21A:
		*out = !arm9 && nds->dsiMode ? half32(nds->ie2, a) : 0;
		return true;
	case 0x21C:
	case 0x21E:
		*out = !arm9 && nds->dsiMode ? half32(nds->irqFlags2, a) : 0;
		return true;
	}
	return false;
}

static bool commonWrite(struct NDS* nds, struct CpuIo* io, bool arm9, uint32_t a, uint16_t v, uint16_t mask) {
	if (a >= 0x0B0 && a < 0x0E0) {
		int ch = (int) (a - 0x0B0) / 12;
		uint32_t r = (a - 0x0B0) % 12;
		struct Dma* d = &io->dma[ch];
		int half = (r & 2) >> 1;
		if (r < 4) {
			merge32(&d->source, (uint32_t) v << (16 * half), halfMask(half, mask));
		} else if (r < 8) {
			merge32(&d->dest, (uint32_t) v << (16 * half), halfMask(half, mask));
		} else {
			// DMACNT: the word count below, the control above (on the ARM9 the count takes 21 bits);
			// writing the control half is what starts a channel.
			uint32_t control = d->control;
			merge32(&control, (uint32_t) v << (16 * half), halfMask(half, mask));
			if (half) {
				dmaWrite(nds, arm9, ch, control);
			} else {
				d->control = control;
			}
		}
		return true;
	}
	if (a >= 0x100 && a < 0x110) {
		int t = (int) (a - 0x100) / 4;
		if (a & 2) {
			timersWrite(nds, io, arm9, t, io->timers[t].reload, v, mask);
		} else {
			uint16_t reload = io->timers[t].reload;
			merge16(&reload, v, mask, 0xFFFF);
			timersWrite(nds, io, arm9, t, reload, io->timers[t].control, 0);
		}
		return true;
	}
	switch (a) {
	case 0x130:
		return true;
	case 0x132:
		merge16(&io->keyControl, v, mask, 0xC3FF);
		return true;
	case 0x180: {
		uint16_t value = io->ipcSync;
		merge16(&value, v, mask, 0x6F00);
		value |= v & mask & 0x2000;
		ipcSyncWrite(nds, arm9, value);
		return true;
	}
	case 0x184: {
		uint16_t value = io->ipcFifoControl;
		merge16(&value, v, mask, 0xC40C);
		ipcFifoControlWrite(nds, arm9, value);
		return true;
	}
	case 0x208:
		io->ime = (io->ime & ~mask) | (v & mask & 1);
		if (arm9) {
			ndsRequestIrq9(nds, 0);
		} else {
			ndsRequestIrq7(nds, 0);
		}
		return true;
	case 0x20A:
		return true;
	case 0x210:
	case 0x212:
		merge32(&io->ie, (uint32_t) v << ((a & 2) * 8), halfMask((a & 2) >> 1, mask));
		if (arm9) {
			ndsRequestIrq9(nds, 0);
		} else {
			ndsRequestIrq7(nds, 0);
		}
		return true;
	case 0x214:
	case 0x216:
		io->irqFlags &= ~((uint32_t) (v & mask) << ((a & 2) * 8));
		if (arm9) {
			gpu3dCheckIrq(nds);
		}
		return true;
	case 0x218:
	case 0x21A:
		if (!arm9 && nds->dsiMode) {
			// "Trying to set all IE2 bits gives 00007FF7h (DSi7)".
			merge32(&nds->ie2, (uint32_t) v << ((a & 2) * 8), halfMask((a & 2) >> 1, mask) & 0x7FF7);
			ndsRequestIrq7Ext(nds, 0);
		}
		return true;
	case 0x21C:
	case 0x21E:
		if (!arm9 && nds->dsiMode) {
			nds->irqFlags2 &= ~((uint32_t) (v & mask) << ((a & 2) * 8));
		}
		return true;
	}
	return false;
}

// The division and square root units (280h-2BFh), which some games use all the time: io9Read and
// io9Write come here for them straight away.
static uint16_t mathsRead(struct NDS* nds, uint32_t a) {
	switch (a) {
	case 0x280:
		return (uint16_t) (nds->divControl | (nds->arm9.time < nds->divDone ? 0x8000 : 0));
	case 0x282:
		return 0;
	case 0x290:
	case 0x292:
	case 0x294:
	case 0x296:
		return half64(nds->divNumer, a);
	case 0x298:
	case 0x29A:
	case 0x29C:
	case 0x29E:
		return half64(nds->divDenom, a);
	case 0x2A0:
	case 0x2A2:
	case 0x2A4:
	case 0x2A6:
		mathsFinish(nds);
		return half64(nds->divResult, a);
	case 0x2A8:
	case 0x2AA:
	case 0x2AC:
	case 0x2AE:
		mathsFinish(nds);
		return half64(nds->divRemainder, a);
	case 0x2B0:
		return (uint16_t) (nds->sqrtControl | (nds->arm9.time < nds->sqrtDone ? 0x8000 : 0));
	case 0x2B4:
	case 0x2B6:
		sqrtFinish(nds);
		return half32(nds->sqrtResult, a);
	case 0x2B8:
	case 0x2BA:
	case 0x2BC:
	case 0x2BE:
		return half64((int64_t) nds->sqrtParam, a);
	}
	return 0;
}

static uint16_t read9(struct NDS* nds, uint32_t a) {
	uint16_t value;
	if (a < 0x070 || (a >= 0x1000 && a < 0x1070)) {
		return videoReadRegister(nds, a);
	}
	if (commonRead(nds, &nds->io9, true, a, &value)) {
		return value;
	}
	if (a >= 0x0E0 && a < 0x0F0) {
		return half32(nds->io9.dmaFill[(a - 0x0E0) / 4], a);
	}
	if (a >= 0x240 && a < 0x24A) {
		// VRAMCNT A-I and WRAMCNT read back: GBATEK lists VRAMCNT as write-only, but games save a
		// bank's setting by reading it and restore it after mapping the bank to the LCDC.
		uint8_t bytes[10];
		memcpy(bytes, nds->vramControl, 7);
		bytes[7] = nds->wramControl;
		bytes[8] = nds->vramControl[7];
		bytes[9] = nds->vramControl[8];
		return (uint16_t) (bytes[a - 0x240] | bytes[a - 0x240 + 1] << 8);
	}
	if (a >= 0x280 && a < 0x2C0) {
		return mathsRead(nds, a);
	}
	switch (a) {
	case 0x204:
		return nds->io9.exmem;
	case 0x300:
		return nds->io9.postFlag;
	case 0x304:
		return nds->powcnt1;
	}
	if (a >= 0x320 && a < 0x700) {
		return (uint16_t) gpu3dRead(nds, 0x04000000 | a, 2);
	}
	return 0;
}

static void mathsWriteHalf(struct NDS* nds, uint32_t a, uint16_t v, uint16_t mask) {
	switch (a) {
	case 0x280:
		merge16(&nds->divControl, v, mask, 3);
		mathsWrite(nds);
		return;
	case 0x290:
	case 0x292:
	case 0x294:
	case 0x296:
		merge64(&nds->divNumer, v, mask, a);
		mathsWrite(nds);
		return;
	case 0x298:
	case 0x29A:
	case 0x29C:
	case 0x29E:
		merge64(&nds->divDenom, v, mask, a);
		mathsWrite(nds);
		return;
	case 0x2B0:
		merge16(&nds->sqrtControl, v, mask, 1);
		sqrtWrite(nds);
		return;
	case 0x2B8:
	case 0x2BA:
	case 0x2BC:
	case 0x2BE: {
		int64_t param = (int64_t) nds->sqrtParam;
		merge64(&param, v, mask, a);
		nds->sqrtParam = (uint64_t) param;
		sqrtWrite(nds);
		return;
	}
	}
}

static void write9(struct NDS* nds, uint32_t a, uint16_t v, uint16_t mask) {
	if (a < 0x070 || (a >= 0x1000 && a < 0x1070)) {
		videoWriteRegister(nds, a, v, mask);
		return;
	}
	if (commonWrite(nds, &nds->io9, true, a, v, mask)) {
		return;
	}
	if (a >= 0x0E0 && a < 0x0F0) {
		merge32(&nds->io9.dmaFill[(a - 0x0E0) / 4], (uint32_t) v << ((a & 2) * 8), halfMask((a & 2) >> 1, mask));
		return;
	}
	if (a >= 0x240 && a < 0x24A) {
		for (int i = 0; i < 2; ++i) {
			if (!(mask & (0xFF << (8 * i)))) {
				continue;
			}
			uint32_t b = a + i;
			uint8_t byte = (uint8_t) (v >> (8 * i));
			if (b == 0x247) {
				nds->wramControl = byte & 3;
				if (nds->jit) {
					jitMemoryChanged(nds);
				}
			} else if (b >= 0x248) {
				vramSetControl(nds, (int) (b - 0x248 + 7), byte);
			} else {
				vramSetControl(nds, (int) (b - 0x240), byte);
			}
		}
		return;
	}
	if (a >= 0x280 && a < 0x2C0) {
		mathsWriteHalf(nds, a, v, mask);
		return;
	}
	switch (a) {
	case 0x204: {
		// Bits 0-6 are this CPU's; 7-15 the ARM9 sets for both.
		merge16(&nds->io9.exmem, v, mask, 0xE8FF);
		nds->io9.exmem |= 0x2000;
		nds->io7.exmem = (uint16_t) ((nds->io7.exmem & 0x7F) | (nds->io9.exmem & 0xFF80));
		return;
	}
	case 0x300:
		// Bit 0 can't be cleared once set; bit 1 is plain R/W on the ARM9.
		if (mask & 0xFF) {
			nds->io9.postFlag = (uint8_t) ((nds->io9.postFlag & 1) | (v & 3));
		}
		return;
	case 0x304:
		merge16(&nds->powcnt1, v, mask, 0x820F);
		return;
	}
	if (a >= 0x320 && a < 0x700) {
		// A byte write to a register reaches its own byte only.
		if (mask == 0xFFFF) {
			gpu3dWrite(nds, 0x04000000 | a, v, 2);
		} else {
			int const high = mask >> 15;
			gpu3dWrite(nds, 0x04000000 | (a + (uint32_t) high), (uint32_t) v >> (8 * high), 1);
		}
		return;
	}
}

static uint16_t read7(struct NDS* nds, uint32_t a) {
	uint16_t value;
	if (commonRead(nds, &nds->io7, false, a, &value)) {
		return value;
	}
	switch (a) {
	case 0x004:
		return nds->dispstat7;
	case 0x006:
		return nds->vcount;
	case 0x134:
		// RCNT: general purpose mode, as the DS leaves it.
		return 0x8000;
	case 0x136:
		// In the touchscreen's DSi mode the PENIRQ bit reads 0 ("DSi Touchscreen Access").
		if (nds->dsiMode && nds->dsi->tscDsiMode) {
			return nds->extKeys & ~0x40;
		}
		return nds->extKeys;
	case 0x138:
		return rtcRead(nds);
	case 0x1C0:
		return nds->spiControl;
	case 0x1C2:
		return nds->spiData;
	case 0x204:
		return nds->io7.exmem;
	case 0x206:
		return (nds->powcnt2 & 2) ? nds->wifiWait : 0;
	case 0x240: {
		// VRAMSTAT: C and D given to the ARM7; WRAMSTAT in the high byte.
		uint16_t stat = 0;
		if ((nds->vramControl[2] & 0x87) == 0x82) {
			stat |= 1;
		}
		if ((nds->vramControl[3] & 0x87) == 0x82) {
			stat |= 2;
		}
		return (uint16_t) (stat | nds->wramControl << 8);
	}
	case 0x300:
		return (uint16_t) (nds->io7.postFlag | nds->haltControl << 8);
	case 0x304:
		return nds->powcnt2;
	case 0x308:
	case 0x30A:
		return 0;
	}
	return 0;
}

static void write7(struct NDS* nds, uint32_t a, uint16_t v, uint16_t mask) {
	if (commonWrite(nds, &nds->io7, false, a, v, mask)) {
		return;
	}
	switch (a) {
	case 0x004:
		merge16(&nds->dispstat7, v, mask, 0xFFB8);
		return;
	case 0x138:
		if (mask & 0xFF) {
			rtcWrite(nds, (uint8_t) v);
		}
		return;
	case 0x1C0:
		if (mask == 0xFFFF || mask == 0xFF00 || mask == 0x00FF) {
			uint16_t value = nds->spiControl;
			merge16(&value, v, mask, 0xCF03);
			spiControlWrite(nds, value);
		}
		return;
	case 0x1C2:
		if (mask & 0xFF) {
			spiWrite(nds, (uint8_t) v);
		}
		return;
	case 0x204:
		merge16(&nds->io7.exmem, v, mask, 0x7F);
		return;
	case 0x206:
		if (nds->powcnt2 & 2) {
			merge16(&nds->wifiWait, v, mask, 0x3F);
		}
		return;
	case 0x300:
		if (mask & 0xFF) {
			// The ARM7's POSTFLG can only be set from code in the BIOS.
			if (nds->arm7.r[15] < (nds->dsiMode ? (uint32_t) SIZE_DSI_BIOS : (uint32_t) SIZE_BIOS7)) {
				nds->io7.postFlag |= v & 1;
			}
		}
		if (mask & 0xFF00) {
			nds->haltControl = (uint8_t) ((v >> 8) & 0xC0);
			// Halt, and Sleep, which also waits for an interrupt. The wait is for IE & IF, a level:
			// with an enabled interrupt already requested, it ends at once (code that halts with IRQs
			// off in CPSR, as the BIOS's Halt does, would otherwise miss one that came just before).
			if ((nds->haltControl >> 6) >= 2) {
				nds->arm7.halted = !ndsIrqPending7(nds);
			}
		}
		return;
	case 0x304:
		merge16(&nds->powcnt2, v, mask, 3);
		return;
	case 0x308:
		// BIOSPROT is set once.
		return;
	}
}

static bool isCart(uint32_t a) {
	return a >= 0x1A0 && a < 0x1BC;
}

uint32_t io9Read(struct NDS* nds, uint32_t address, int size) {
	if (address >= 0x04100000) {
		if (address == 0x04100000) {
			return ipcFifoReceive(nds, true);
		}
		if (address == 0x04100010) {
			return (nds->io9.exmem & (1u << 11)) ? 0 : cartReadData(nds);
		}
		return 0;
	}
	uint32_t a = address & 0xFFFF;
	if (address >= 0x04010000) {
		return 0;
	}
	if (nds->dsiMode && (address & 0xFFFFF000) == 0x04004000) {
		uint32_t value = 0;
		dsiIo9Read(nds, address, size, &value);
		return value;
	}
	if (isCart(a)) {
		return (nds->io9.exmem & (1u << 11)) ? 0 : cartRead(nds, address, size);
	}
	uint16_t (*const reader)(struct NDS*, uint32_t) = a >= 0x280 && a < 0x2C0 ? mathsRead : read9;
	if (size == 4) {
		return reader(nds, a) | (uint32_t) reader(nds, a + 2) << 16;
	}
	uint16_t half = reader(nds, a & ~1u);
	return size == 2 ? half : (a & 1) ? half >> 8 : half & 0xFF;
}

void io9Write(struct NDS* nds, uint32_t address, uint32_t value, int size) {
	if (address == 0x04100010) {
		if (!(nds->io9.exmem & (1u << 11))) {
			cartWriteData(nds, value);
		}
		return;
	}
	if (address >= 0x04010000) {
		return;
	}
	if (nds->dsiMode && (address & 0xFFFFF000) == 0x04004000) {
		dsiIo9Write(nds, address, value, size);
		return;
	}
	uint32_t a = address & 0xFFFF;
	if (a == 0x188) {
		ipcFifoSend(nds, true, value);
		return;
	}
	if (isCart(a)) {
		if (!(nds->io9.exmem & (1u << 11))) {
			cartWrite(nds, address, value, size, nds->arm9.r[15]);
		}
		return;
	}
	if (a >= 0x400 && a < 0x700) {
		gpu3dWrite(nds, address, value, size);
		return;
	}
	void (*const writer)(struct NDS*, uint32_t, uint16_t, uint16_t) = a >= 0x280 && a < 0x2C0 ? mathsWriteHalf : write9;
	if (size == 4) {
		writer(nds, a, (uint16_t) value, 0xFFFF);
		writer(nds, a + 2, (uint16_t) (value >> 16), 0xFFFF);
	} else if (size == 2) {
		writer(nds, a, (uint16_t) value, 0xFFFF);
	} else {
		int shift = (a & 1) * 8;
		writer(nds, a & ~1u, (uint16_t) (value << shift), (uint16_t) (0xFF << shift));
	}
}

// The maths unit's registers as io9Read and io9Write have them, for the ARM9's recompiled loads and
// stores, which come here straight away (some games save and restore them on every thread switch).
uint32_t io9MathsRead(struct NDS* nds, uint32_t address, int size) {
	uint32_t const a = address & 0xFFFF;
	if (size == 4) {
		return mathsRead(nds, a) | (uint32_t) mathsRead(nds, a + 2) << 16;
	}
	uint16_t half = mathsRead(nds, a & ~1u);
	return size == 2 ? half : (a & 1) ? half >> 8 : half & 0xFF;
}

void io9MathsWrite(struct NDS* nds, uint32_t address, uint32_t value, int size) {
	uint32_t const a = address & 0xFFFF;
	if (size == 4) {
		mathsWriteHalf(nds, a, (uint16_t) value, 0xFFFF);
		mathsWriteHalf(nds, a + 2, (uint16_t) (value >> 16), 0xFFFF);
	} else if (size == 2) {
		mathsWriteHalf(nds, a, (uint16_t) value, 0xFFFF);
	} else {
		int shift = (a & 1) * 8;
		mathsWriteHalf(nds, a & ~1u, (uint16_t) (value << shift), (uint16_t) (0xFF << shift));
	}
}

uint32_t io7Read(struct NDS* nds, uint32_t address, int size) {
	if (address >= 0x04800000 && address < 0x04810000) {
		return (nds->powcnt2 & 2) ? wifiRead(nds, address, size) : 0;
	}
	if (address >= 0x04100000) {
		if (address == 0x04100000) {
			return ipcFifoReceive(nds, false);
		}
		if (address == 0x04100010) {
			return (nds->io9.exmem & (1u << 11)) ? cartReadData(nds) : 0;
		}
		return 0;
	}
	uint32_t a = address & 0xFFFF;
	if (address >= 0x04010000) {
		return 0;
	}
	if (nds->dsiMode && (address & 0xFFFFF000) == 0x04004000) {
		uint32_t value = 0;
		dsiIo7Read(nds, address, size, &value);
		return value;
	}
	if (isCart(a)) {
		return (nds->io9.exmem & (1u << 11)) ? cartRead(nds, address, size) : 0;
	}
	if (a >= 0x400 && a < 0x520) {
		return spuRead(nds, address, size);
	}
	if (size == 4) {
		return read7(nds, a) | (uint32_t) read7(nds, a + 2) << 16;
	}
	uint16_t half = read7(nds, a & ~1u);
	return size == 2 ? half : (a & 1) ? half >> 8 : half & 0xFF;
}

void io7Write(struct NDS* nds, uint32_t address, uint32_t value, int size) {
	if (address >= 0x04800000 && address < 0x04810000) {
		if (nds->powcnt2 & 2) {
			wifiWrite(nds, address, value, size);
		}
		return;
	}
	if (address == 0x04100010) {
		if (nds->io9.exmem & (1u << 11)) {
			cartWriteData(nds, value);
		}
		return;
	}
	if (address >= 0x04010000) {
		return;
	}
	if (nds->dsiMode && (address & 0xFFFFF000) == 0x04004000) {
		dsiIo7Write(nds, address, value, size);
		return;
	}
	uint32_t a = address & 0xFFFF;
	if (a == 0x188) {
		ipcFifoSend(nds, false, value);
		return;
	}
	if (isCart(a)) {
		if (nds->io9.exmem & (1u << 11)) {
			cartWrite(nds, address, value, size, nds->arm7.r[15]);
		}
		return;
	}
	if (a >= 0x400 && a < 0x520) {
		spuWrite(nds, address, value, size);
		return;
	}
	if (size == 4) {
		write7(nds, a, (uint16_t) value, 0xFFFF);
		write7(nds, a + 2, (uint16_t) (value >> 16), 0xFFFF);
	} else if (size == 2) {
		write7(nds, a, (uint16_t) value, 0xFFFF);
	} else {
		int shift = (a & 1) * 8;
		write7(nds, a & ~1u, (uint16_t) (value << shift), (uint16_t) (0xFF << shift));
	}
}
