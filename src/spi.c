/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 * Licensed under the GNU General Public License, version 2 or (at your option) any later version: see LICENSE. */
#include "nds.h"

// The ARM7's SPI bus ("DS Serial Peripheral Interface Bus"): the power management device, the
// firmware flash and the touchscreen controller. A transfer completes at once.

enum { DEV_POWER, DEV_FIRMWARE, DEV_TOUCH };

static uint8_t powerByte(struct NDS* nds, uint8_t value) {
	if (!nds->pmHaveIndex) {
		nds->pmIndex = value;
		nds->pmHaveIndex = true;
		return 0;
	}
	unsigned reg = nds->pmIndex & 7;
	if (nds->pmIndex & 0x80) {
		// Register 1 is the battery: bit 0 low battery. Unused registers read 0.
		return reg <= 4 ? nds->pmRegs[reg] : 0;
	}
	switch (reg) {
	case 0:
		nds->pmRegs[0] = value & 0x7F;
		break;
	case 2:
		nds->pmRegs[2] = value & 1;
		break;
	case 3:
		nds->pmRegs[3] = value & 3;
		break;
	case 4:
		nds->pmRegs[4] = value;
		break;
	}
	return 0;
}

// The firmware flash, an ST serial FLASH ("DS Firmware Serial Flash Memory").
static uint8_t firmwareByte(struct NDS* nds, uint8_t value) {
	if (nds->flashStep == 0) {
		nds->flashCommand = value;
		nds->flashAddress = 0;
		nds->flashStep = 1;
		switch (value) {
		case 0x06:
			nds->flashStatus |= 2;
			break;
		case 0x04:
			nds->flashStatus &= ~2;
			break;
		}
		return 0;
	}
	int const step = nds->flashStep++;
	switch (nds->flashCommand) {
	case 0x03:
	case 0x0B:
		if (step <= 3) {
			nds->flashAddress = nds->flashAddress << 8 | value;
			return 0;
		}
		if (nds->flashCommand == 0x0B && step == 4) {
			return 0;
		}
		return nds->firmware[nds->flashAddress++ & (SIZE_FIRMWARE - 1)];
	case 0x05:
		return nds->flashStatus;
	case 0x9F: {
		static const uint8_t id[3] = { 0x20, 0x40, 0x12 };
		return step <= 3 ? id[step - 1] : 0xFF;
	}
	case 0x02:
	case 0x0A:
		if (step <= 3) {
			nds->flashAddress = nds->flashAddress << 8 | value;
			return 0;
		}
		if (nds->flashStatus & 2) {
			uint32_t page = nds->flashAddress & ~0xFFu;
			uint32_t at = page | ((nds->flashAddress + (uint32_t) (step - 4)) & 0xFF);
			nds->firmware[at & (SIZE_FIRMWARE - 1)] = value;
		}
		return 0;
	case 0xDB:
	case 0xD8:
		if (step <= 3) {
			nds->flashAddress = nds->flashAddress << 8 | value;
			if (step == 3 && (nds->flashStatus & 2)) {
				uint32_t length = nds->flashCommand == 0xD8 ? 0x10000 : 0x100;
				uint32_t base = nds->flashAddress & (SIZE_FIRMWARE - 1) & ~(length - 1);
				for (uint32_t i = 0; i < length; ++i) {
					nds->firmware[base + i] = 0xFF;
				}
			}
		}
		return 0;
	}
	return 0;
}

static void firmwareDeselect(struct NDS* nds) {
	uint8_t c = nds->flashCommand;
	if ((c == 0x02 || c == 0x0A || c == 0xDB || c == 0xD8) && nds->flashStep > 1) {
		nds->flashStatus &= ~2;
	}
	nds->flashStep = 0;
}

static uint16_t calibrated(const uint8_t* settings, bool y, int screen) {
	int adc1 = settings[0x58 + (y ? 2 : 0)] | settings[0x59 + (y ? 2 : 0)] << 8;
	int scr1 = settings[0x5C + (y ? 1 : 0)];
	int adc2 = settings[0x5E + (y ? 2 : 0)] | settings[0x5F + (y ? 2 : 0)] << 8;
	int scr2 = settings[0x62 + (y ? 1 : 0)];
	if (scr2 == scr1) {
		return (uint16_t) (screen << 4);
	}
	// The inverse of "Touchscreen Position": scr = (adc-adc1)*(scr2-scr1)/(adc2-adc1)+(scr1-1).
	int adc = (screen - (scr1 - 1)) * (adc2 - adc1) / (scr2 - scr1) + adc1;
	return (uint16_t) (adc < 0 ? 0 : adc > 0xFFF ? 0xFFF : adc);
}

// A conversion on one channel, as 12 bits.
static uint16_t convert(struct NDS* nds, int channel) {
	uint8_t settings[0x70];
	for (int i = 0; i < 0x70; ++i) {
		settings[i] = nds->main[(0x027FFC80 + i) & (SIZE_MAIN - 1)];
	}
	switch (channel) {
	case 1:
		return nds->touching ? calibrated(settings, true, nds->touchY) : 0xFFF;
	case 5:
		return nds->touching ? calibrated(settings, false, nds->touchX) : 0;
	case 3:
		return nds->touching ? 0x200 : 0;
	case 4:
		return nds->touching ? 0xE00 : 0xFFF;
	case 6:
		// The microphone at rest.
		return 0x800;
	case 0:
		return 0x34C;
	case 7:
		return 0x3D0;
	default:
		return 0;
	}
}

static uint8_t touchByte(struct NDS* nds, uint8_t value) {
	// Bits shift out after the command byte: a zero, then the result MSB first, then zeros.
	uint8_t out = (uint8_t) (nds->tscValue >> 8);
	nds->tscValue = (uint16_t) (nds->tscValue << 8);
	if (value & 0x80) {
		nds->tscControl = value;
		uint16_t result = convert(nds, (value >> 4) & 7);
		if (value & 8) {
			nds->tscValue = (uint16_t) ((result >> 4) << 7);
		} else {
			nds->tscValue = (uint16_t) (result << 3);
		}
	}
	return out;
}

void spiControlWrite(struct NDS* nds, uint16_t value) {
	nds->spiControl = value & 0xCF03;
	if (!(value & 0x8000) && nds->spiSelected) {
		nds->spiSelected = false;
		if (nds->spiDevice == DEV_FIRMWARE) {
			firmwareDeselect(nds);
		}
		nds->pmHaveIndex = false;
	}
}

void spiWrite(struct NDS* nds, uint8_t value) {
	if (!(nds->spiControl & 0x8000)) {
		return;
	}
	int device = (nds->spiControl >> 8) & 3;
	if (!nds->spiSelected || device != nds->spiDevice) {
		if (nds->spiSelected && nds->spiDevice == DEV_FIRMWARE) {
			firmwareDeselect(nds);
		}
		nds->spiSelected = true;
		nds->spiDevice = (uint8_t) device;
		nds->pmHaveIndex = false;
	}
	uint8_t out = 0;
	switch (device) {
	case DEV_POWER:
		out = powerByte(nds, value);
		break;
	case DEV_FIRMWARE:
		out = firmwareByte(nds, value);
		break;
	case DEV_TOUCH:
		out = touchByte(nds, value);
		break;
	}
	nds->spiData = out;
	if (!(nds->spiControl & 0x800)) {
		nds->spiSelected = false;
		if (device == DEV_FIRMWARE) {
			firmwareDeselect(nds);
		}
		nds->pmHaveIndex = false;
	}
	if (nds->spiControl & 0x4000) {
		ndsRequestIrq7(nds, IRQ_SPI);
	}
}
