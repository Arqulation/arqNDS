/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 * Licensed under the GNU General Public License, version 2 or (at your option) any later version: see LICENSE. */
#include "nds.h"

#include "dsi.h"

#include <stdio.h>
#include <string.h>

// The ARM7's SPI bus ("DS Serial Peripheral Interface Bus"): the power management device, the
// firmware flash and the touchscreen controller. A transfer completes at once.

enum { DEV_POWER, DEV_FIRMWARE, DEV_TOUCH };

uint8_t* firmwareUserSettings(uint8_t* firmware, uint32_t size) {
	uint32_t const base = (uint32_t) (firmware[0x20] | firmware[0x21] << 8) * 8;
	return firmware + (base + 0x200 <= size ? base : size - 0x200);
}

// The firmware's checksums: CRC16, starting from FFFFh (the user settings) or 0 (the wifi settings).
static uint16_t crc16From(uint16_t crc, const uint8_t* data, uint32_t size) {
	for (uint32_t i = 0; i < size; ++i) {
		crc ^= data[i];
		for (int bit = 0; bit < 8; ++bit) {
			crc = (crc & 1) ? (uint16_t) ((crc >> 1) ^ 0xA001) : (uint16_t) (crc >> 1);
		}
	}
	return crc;
}

static uint16_t crc16(const uint8_t* data, uint32_t size) {
	return crc16From(0xFFFF, data, size);
}

static void putCrc(uint8_t* at, uint16_t crc) {
	at[0] = (uint8_t) crc;
	at[1] = (uint8_t) (crc >> 8);
}

void firmwareSetMac(uint8_t* firmware, const uint8_t mac[6]) {
	bool const intact = crc16From(0, firmware + 0x2C, 0x138) == (firmware[0x2A] | firmware[0x2B] << 8);
	memcpy(firmware + 0x36, mac, 6);
	if (intact) {
		putCrc(firmware + 0x2A, crc16From(0, firmware + 0x2C, 0x138));
	}
}

void firmwareSetMacLow(uint8_t* firmware, uint8_t value) {
	uint8_t mac[6];
	memcpy(mac, firmware + 0x36, sizeof(mac));
	mac[5] = value;
	firmwareSetMac(firmware, mac);
}

void firmwareSetLanguage(uint8_t* settings, int language) {
	for (int i = 0; i < 2; ++i) {
		uint8_t* u = settings + i * 0x100;
		if (crc16(u, 0x70) != (u[0x72] | u[0x73] << 8)) {
			continue;
		}
		// Entry 064h holds 0..5; for Chinese it holds English, and 075h the language.
		u[0x64] = (uint8_t) ((u[0x64] & ~7) | (language < NDS_LANGUAGE_CHINESE ? language : NDS_LANGUAGE_ENGLISH));
		putCrc(u + 0x72, crc16(u, 0x70));
		// The DSi's and iQue's extended settings (074h is 01h): the language, and the mask of those
		// the console offers, which then has it.
		if (u[0x74] == 0x01 && crc16(u + 0x74, 0x8A) == (u[0xFE] | u[0xFF] << 8)) {
			u[0x75] = (uint8_t) language;
			u[0x76] |= (uint8_t) (1u << language);
			putCrc(u + 0xFE, crc16(u + 0x74, 0x8A));
		}
	}
}

int ownerName(const char* utf8, uint16_t out[10]) {
	int n = 0;
	for (const unsigned char* p = (const unsigned char*) utf8; *p && n < 10;) {
		uint32_t c = *p++;
		int more = c >= 0xF0 ? 3 : c >= 0xE0 ? 2 : c >= 0xC0 ? 1 : 0;
		c &= more == 3 ? 0x07 : more == 2 ? 0x0F : more == 1 ? 0x1F : 0x7F;
		for (; more && (*p & 0xC0) == 0x80; --more) {
			c = c << 6 | (*p++ & 0x3F);
		}
		out[n++] = (uint16_t) (more || c > 0xFFFF || (c >= 0xD800 && c < 0xE000) ? '?' : c);
	}
	return n;
}

static bool monthHas(int month, int day) {
	static const int days[12] = { 31, 29, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31 };
	return month >= 1 && month <= 12 && day >= 1 && day <= days[month - 1];
}

void firmwareSetOwner(uint8_t* settings, const struct NdsOwner* owner) {
	uint16_t name[10];
	int const length = ownerName(owner->name, name);
	for (int i = 0; i < 2; ++i) {
		uint8_t* u = settings + i * 0x100;
		if (crc16(u, 0x70) != (u[0x72] | u[0x73] << 8)) {
			continue;
		}
		// 002h the color (0..15), 003h-004h the birthday (binary), 006h the nickname (UTF-16, 10
		// characters) and 01Ah its length.
		if (owner->color >= 0 && owner->color <= 15) {
			u[0x02] = (uint8_t) owner->color;
		}
		if (monthHas(owner->month, owner->day)) {
			u[0x03] = (uint8_t) owner->month;
			u[0x04] = (uint8_t) owner->day;
		}
		if (length) {
			for (int c = 0; c < 10; ++c) {
				u[0x06 + c * 2] = (uint8_t) (c < length ? name[c] : 0);
				u[0x07 + c * 2] = (uint8_t) (c < length ? name[c] >> 8 : 0);
			}
			u[0x1A] = (uint8_t) length;
			u[0x1B] = 0;
		}
		putCrc(u + 0x72, crc16(u, 0x70));
	}
}

const uint8_t firmwareMadeMac[6] = { 0x00, 0x09, 0xBF, 0x12, 0x34, 0x56 };

void firmwareMake(uint8_t* f) {
	memset(f, 0xFF, SIZE_FIRMWARE);
	// The header ("DS Firmware Header"): no boot code, as the game is started directly; an original
	// DS; the user settings at 3FE00h.
	memset(f, 0, 0x08);
	memcpy(f + 0x08, "MACP", 4);
	memset(f + 0x0C, 0, 0x0C);
	static const uint8_t built[5] = { 0x00, 0x00, 0x01, 0x01, 0x05 };
	memcpy(f + 0x18, built, sizeof(built));
	f[0x1D] = 0xFF;
	f[0x20] = 0xC0;
	f[0x21] = 0x7F;
	f[0x22] = 0xC0;
	f[0x23] = 0x7E;
	f[0x24] = 0x40;
	f[0x25] = 0x7E;
	f[0x26] = f[0x27] = 0;
	// The wifi settings ("DS Firmware Wifi Calibration Data"): 138h bytes from 2Ch under a CRC from 0;
	// a Nintendo MAC address, channels 1-13, the original DS's RF chip (type 2) with its registers'
	// first values left at zero, which the emulated chip takes as they are.
	memset(f + 0x2C, 0, 0x138);
	f[0x2C] = 0x38;
	f[0x2D] = 0x01;
	memcpy(f + 0x36, firmwareMadeMac, sizeof(firmwareMadeMac));
	f[0x3C] = 0xFE;
	f[0x3D] = 0x3F;
	f[0x3E] = f[0x3F] = 0xFF;
	f[0x40] = 0x02;
	f[0x41] = 0x18;
	f[0x42] = 0x0C;
	f[0x43] = 0x01;
	memset(f + 0x146, 0xB4, 14);
	memset(f + 0x154, 0x10, 14);
	f[0x162] = 0x1A;
	f[0x163] = 0xFF;
	putCrc(f + 0x2A, crc16From(0, f + 0x2C, 0x138));
	// Three access points, none set up ("DS Firmware Wifi Internet Access Points").
	for (uint32_t at = 0x3FA00; at < 0x3FD00; at += 0x100) {
		memset(f + at, 0, 0x100);
		f[at + 0xE7] = 0xFF;
		putCrc(f + at + 0xFE, crc16From(0, f + at, 0xFE));
	}
	// The user settings, twice, the second newer: a new owner's (version 5, favorite color blue, born
	// on January 1st, "Player"), the touchscreen calibrated at (32, 32) and (224, 160), English with
	// the backlight at its brightest and every "settings okay" flag set.
	for (int copy = 0; copy < 2; ++copy) {
		uint8_t* u = f + 0x3FE00 + copy * 0x100;
		memset(u, 0, 0x74);
		u[0x00] = 5;
		u[0x02] = 11;
		u[0x03] = 1;
		u[0x04] = 1;
		static const char name[] = "Player";
		for (int c = 0; name[c]; ++c) {
			u[0x06 + c * 2] = (uint8_t) name[c];
		}
		u[0x1A] = sizeof(name) - 1;
		static const uint8_t calibration[12] = { 0x00, 0x02, 0x00, 0x02, 0x20, 0x20, 0x00, 0x0E, 0x00, 0x08, 0xE0, 0xA0 };
		memcpy(u + 0x58, calibration, sizeof(calibration));
		u[0x64] = 0x31;
		u[0x65] = 0xEC;
		memset(u + 0x6C, 0xFF, 4);
		u[0x70] = (uint8_t) copy;
		putCrc(u + 0x72, crc16(u, 0x70));
	}
}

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

// The firmware flash, an ST serial FLASH ("DS Firmware Serial Flash Memory"): 256K on the DS, the
// DSi's own 128K in DSi mode.
static uint8_t* flash(struct NDS* nds, uint32_t* mask) {
	if (nds->dsiMode) {
		*mask = SIZE_DSI_FIRMWARE - 1;
		return nds->dsi->firmware;
	}
	*mask = SIZE_FIRMWARE - 1;
	return nds->firmware;
}

static uint8_t firmwareByte(struct NDS* nds, uint8_t value) {
	uint32_t mask;
	uint8_t* memory = flash(nds, &mask);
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
		return memory[nds->flashAddress++ & mask];
	case 0x05:
		return nds->flashStatus;
	case 0x9F: {
		uint8_t const id[3] = { 0x20, 0x40, nds->dsiMode ? 0x11 : 0x12 };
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
			memory[at & mask] = value;
		}
		return 0;
	case 0xDB:
	case 0xD8:
		if (step <= 3) {
			nds->flashAddress = nds->flashAddress << 8 | value;
			if (step == 3 && (nds->flashStatus & 2)) {
				uint32_t length = nds->flashCommand == 0xD8 ? 0x10000 : 0x100;
				uint32_t base = nds->flashAddress & mask & ~(length - 1);
				for (uint32_t i = 0; i < length && base + i <= mask; ++i) {
					memory[base + i] = 0xFF;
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

// The microphone (the AUX channel) through its amplifier, power manager register 2 bit 0: the
// frontend's sound at this moment of the frame, around the middle of the range.
static uint16_t microphone(const struct NDS* nds) {
	if (!(nds->pmRegs[2] & 1)) {
		return 0x800;
	}
	int64_t const t = (nds->arm7.time > nds->now ? nds->arm7.time : nds->now) - nds->micStart;
	int64_t const at = t < 0 ? 0 : t * NDS_MIC_RATE / (2 * (int64_t) NDS_BUS_HZ);
	int const sample = at < nds->micCount ? nds->mic[at] : 0;
	return (uint16_t) (0x800 + sample / 16);
}

// A conversion on one channel, as 12 bits.
static uint16_t convert(struct NDS* nds, int channel) {
	uint8_t settings[0x70];
	uint32_t const at = nds->dsiMode ? 0x02FFFC80 : 0x027FFC80;
	for (uint32_t i = 0; i < 0x70; ++i) {
		settings[i] = nds->main[(at + i) & nds->mainMask];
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
		return microphone(nds);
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

// The touchscreen controller's DSi mode ("DSi Touchscreen Access"): the first byte after chip
// select is the index (bit1-7) and direction (bit0); bytes then go to or from TSC[page:index] with
// the index counting up, and index 0 selects the page. Page FCh holds five X and five Y samples
// (12 bits, state 0 pressed / 7 released in bit12-14, bit15 newly changed); page 3 index 09h
// bit6 is the ADC ready flag, low while pressed. TSC[FFh:05h]=0 goes to NDS mode.
static uint8_t tscDsiRead(struct NDS* nds, uint8_t page, uint8_t index) {
	struct Dsi* dsi = nds->dsi;
	if (page == 0xFC && index >= 1 && index <= 0x14) {
		bool const yAxis = index >= 0x0B;
		uint16_t value = 0x7000;
		if (nds->touching) {
			value = (uint16_t) (convert(nds, yAxis ? 1 : 5) & 0xFFF);
		}
		if (index == 1 && nds->touching != dsi->penWasDown) {
			value |= 0x8000;
			dsi->penWasDown = nds->touching;
		}
		return (index & 1) ? (uint8_t) (value >> 8) : (uint8_t) value;
	}
	uint8_t value = dsi->tsc[page][index & 0x7F];
	if (page == 3 && index == 0x09) {
		value = (uint8_t) ((value & ~0x40) | (nds->touching ? 0 : 0x40));
	} else if (page == 3 && index == 0x0E && nds->touching) {
		value &= ~3;
	}
	return value;
}

static uint8_t tscDsiByte(struct NDS* nds, uint8_t value) {
	struct Dsi* dsi = nds->dsi;
	if (!dsi->tscHaveIndex) {
		dsi->tscHaveIndex = true;
		dsi->tscIndex = value >> 1;
		dsi->tscRead = value & 1;
		return 0;
	}
	uint8_t const index = dsi->tscIndex;
	dsi->tscIndex = (uint8_t) ((index + 1) & 0x7F);
	if (dsi->tscRead) {
		return index == 0 ? dsi->tscPage : tscDsiRead(nds, dsi->tscPage, index);
	}
	if (index == 0) {
		dsi->tscPage = value;
		return 0;
	}
	dsi->tsc[dsi->tscPage][index] = value;
	if (dsi->tscPage == 0xFF && index == 0x05 && value == 0) {
		dsi->tscDsiMode = false;
	}
	return 0;
}

void spiControlWrite(struct NDS* nds, uint16_t value) {
	nds->spiControl = value & (nds->dsiMode ? 0xCF07 : 0xCF03);
	if (nds->dsiMode && !(value & 0x8000)) {
		nds->dsi->tscHaveIndex = false;
	}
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
		if (nds->dsiMode) {
			nds->dsi->tscHaveIndex = false;
		}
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
		out = nds->dsiMode && nds->dsi->tscDsiMode ? tscDsiByte(nds, value) : touchByte(nds, value);
		break;
	}
	nds->spiData = out;
	if (ndsDebug.spiLog) {
		fprintf(stderr, "spi: device %d out %02x in %02x hold %d, arm7 pc %08x, frame %u line %u\n", device, value, out, !!(nds->spiControl & 0x800), nds->arm7.r[15], nds->frame, nds->vcount);
	}
	if (!(nds->spiControl & 0x800)) {
		nds->spiSelected = false;
		if (device == DEV_FIRMWARE) {
			firmwareDeselect(nds);
		}
		nds->pmHaveIndex = false;
		if (nds->dsiMode) {
			nds->dsi->tscHaveIndex = false;
		}
	}
	if (nds->spiControl & 0x4000) {
		ndsRequestIrq7(nds, IRQ_SPI);
	}
}
