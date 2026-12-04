/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 * Licensed under the GNU General Public License, version 2 or (at your option) any later version: see LICENSE. */
#include "nds.h"

#include <time.h>

// The real-time clock, a Seiko S-35180 on three wires at 4000138h ("DS Real-Time Clock (RTC)"):
// bits go LSB first, latched on the rising clock edge, a command byte then its parameter bytes.
// The time is nds->rtcBase (seconds since 1970) plus the emulated time since reset.

static uint8_t bcd(int value) {
	return (uint8_t) ((value / 10) << 4 | (value % 10));
}

static void currentTime(struct NDS* nds, uint8_t out[7]) {
	time_t t = (time_t) (nds->rtcBase + nds->now / (2 * (int64_t) NDS_BUS_HZ));
	struct tm tm;
	gmtime_r(&t, &tm);
	int hour = tm.tm_hour;
	uint8_t hourByte;
	if (nds->rtcStatus1 & 2) {
		hourByte = (uint8_t) (bcd(hour) | (hour >= 12 ? 0x40 : 0));
	} else {
		hourByte = (uint8_t) (bcd(hour % 12) | (hour >= 12 ? 0x40 : 0));
	}
	out[0] = bcd(tm.tm_year % 100);
	out[1] = bcd(tm.tm_mon + 1);
	out[2] = bcd(tm.tm_mday);
	out[3] = (uint8_t) ((tm.tm_wday + 6) % 7);
	out[4] = hourByte;
	out[5] = bcd(tm.tm_min);
	out[6] = bcd(tm.tm_sec);
}

// The command's parameter bytes: for reads they are prepared when the command arrives.
static int parameterCount(int command) {
	switch (command) {
	case 2:
		return 7;
	case 6:
		return 3;
	case 1:
		return 3;
	case 5:
		return 3;
	default:
		return 1;
	}
}

static void startCommand(struct NDS* nds, uint8_t byte) {
	// Forward order: fixed code 0110 in bits 0-3; reversed, in bits 7-4 ("Command Register").
	int command;
	bool read;
	if ((byte & 0x0F) == 0x06) {
		command = (byte >> 4) & 7;
		read = byte & 0x80;
	} else if ((byte >> 4) == 0x06) {
		int rev = (byte >> 1) & 7;
		command = ((rev & 1) << 2) | (rev & 2) | ((rev >> 2) & 1);
		read = byte & 1;
	} else {
		nds->rtcCommand = 0xFF;
		return;
	}
	nds->rtcCommand = (uint8_t) command;
	nds->rtcReading = read;
	nds->rtcByte = 0;
	if (!read) {
		return;
	}
	switch (command) {
	case 0:
		nds->rtcData[0] = nds->rtcStatus1;
		// The interrupt and power flags clear when read.
		nds->rtcStatus1 &= 0x0F;
		break;
	case 4:
		nds->rtcData[0] = nds->rtcStatus2;
		break;
	case 2:
		currentTime(nds, nds->rtcData);
		break;
	case 6: {
		uint8_t all[7];
		currentTime(nds, all);
		nds->rtcData[0] = all[4];
		nds->rtcData[1] = all[5];
		nds->rtcData[2] = all[6];
		break;
	}
	case 1:
		if (nds->rtcStatus2 & 4) {
			nds->rtcData[0] = nds->rtcAlarm1[0];
			nds->rtcData[1] = nds->rtcAlarm1[1];
			nds->rtcData[2] = nds->rtcAlarm1[2];
		} else {
			nds->rtcData[0] = nds->rtcAlarm1[2];
		}
		break;
	case 5:
		nds->rtcData[0] = nds->rtcAlarm2[0];
		nds->rtcData[1] = nds->rtcAlarm2[1];
		nds->rtcData[2] = nds->rtcAlarm2[2];
		break;
	case 3:
		nds->rtcData[0] = nds->rtcClockAdjust;
		break;
	case 7:
		nds->rtcData[0] = nds->rtcFree;
		break;
	}
}

static void writeParameter(struct NDS* nds, uint8_t byte) {
	int index = nds->rtcByte;
	switch (nds->rtcCommand) {
	case 0:
		if (byte & 1) {
			// Reset.
			nds->rtcStatus1 = 0;
			nds->rtcStatus2 = 0;
		}
		nds->rtcStatus1 = (uint8_t) ((nds->rtcStatus1 & 0xF0) | (byte & 0x0E));
		break;
	case 4:
		nds->rtcStatus2 = byte;
		break;
	case 2:
	case 6:
		// Setting the clock: kept as the date and time the game reads back.
		(void) index;
		break;
	case 1:
		if (nds->rtcStatus2 & 4) {
			if (index < 3) {
				nds->rtcAlarm1[index] = byte;
			}
		} else if (index == 0) {
			nds->rtcAlarm1[2] = byte;
		}
		break;
	case 5:
		if (index < 3) {
			nds->rtcAlarm2[index] = byte;
		}
		break;
	case 3:
		nds->rtcClockAdjust = byte;
		break;
	case 7:
		nds->rtcFree = byte;
		break;
	}
}

void rtcWrite(struct NDS* nds, uint8_t value) {
	uint8_t const old = nds->rtcPins;
	// Bits 4-6 set which of bits 0-2 the CPU drives.
	uint8_t pins = (uint8_t) ((value & 0x77) | (old & 0x07 & ~(value >> 4)));
	nds->rtcPins = pins;
	bool cs = pins & 4;
	if (!cs) {
		nds->rtcBit = 0;
		nds->rtcCommand = 0xFE;
		return;
	}
	if (!(old & 4)) {
		nds->rtcBit = 0;
		nds->rtcCommand = 0xFE;
		return;
	}
	bool const reading = nds->rtcCommand < 8 && nds->rtcReading;
	if (reading) {
		// The clock outputs the next bit on each falling edge.
		if ((old & 2) && !(pins & 2)) {
			int index = nds->rtcByte;
			uint8_t byte = index < parameterCount(nds->rtcCommand) ? nds->rtcData[index] : 0;
			nds->rtcOut = (byte >> nds->rtcBit) & 1;
			if (++nds->rtcBit == 8) {
				nds->rtcBit = 0;
				nds->rtcByte++;
			}
		}
		return;
	}
	if (!(!(old & 2) && (pins & 2))) {
		return;
	}
	// A bit in, on the rising edge.
	if (nds->rtcBit == 0) {
		nds->rtcShift = 0;
	}
	nds->rtcShift |= (uint8_t) ((pins & 1) << nds->rtcBit);
	if (++nds->rtcBit == 8) {
		nds->rtcBit = 0;
		if (nds->rtcCommand == 0xFE) {
			startCommand(nds, nds->rtcShift);
		} else if (nds->rtcCommand != 0xFF) {
			if (nds->rtcByte < parameterCount(nds->rtcCommand)) {
				writeParameter(nds, nds->rtcShift);
			}
			nds->rtcByte++;
		}
	}
}

uint8_t rtcRead(struct NDS* nds) {
	uint8_t pins = nds->rtcPins;
	if ((pins & 4) && nds->rtcCommand < 8 && nds->rtcReading && !(pins & 0x10)) {
		pins = (uint8_t) ((pins & ~1) | nds->rtcOut);
	}
	return pins;
}
