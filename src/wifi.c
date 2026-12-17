/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 * Licensed under the GNU General Public License, version 2 or (at your option) any later version: see LICENSE. */
#include <stddef.h>
#include <stdio.h>
#include <string.h>

#include "link.h"
#include "online.h"
#include "nds.h"
#include "spu.h"

// The wifi chip, from GBATEK's "DS Wifi" pages: its registers, power states, the baseband and RF
// chips' serial ports, the microsecond counter with the beacon timers, and transmission, timed by
// the frame's length and rate. Alone on the channel, frames that want an acknowledgement fail after
// their retries and nothing is ever received: a game's wireless library starts, looks for partners
// and finds none. Linked with other copies (link.c), frames go between them: what is received goes to
// the RX ring, unicast frames are acknowledged, and multiplay commands get their replies. Unlinked,
// none of that runs, and a run is as it was before there was a link.

enum {
	W_ID = 0x000,
	W_MODE_RST = 0x004,
	W_TXSTATCNT = 0x008,
	W_IF = 0x010,
	W_IE = 0x012,
	W_MACADDR = 0x018,
	W_BSSID = 0x020,
	W_AID_LOW = 0x028,
	W_RETRYLIMIT = 0x02C,
	W_RXCNT = 0x030,
	W_INTERNAL_034 = 0x034,
	W_POWER_US = 0x036,
	W_POWER_TX = 0x038,
	W_POWERSTATE = 0x03C,
	W_POWERFORCE = 0x040,
	W_RANDOM = 0x044,
	W_RXBUF_BEGIN = 0x050,
	W_RXBUF_END = 0x052,
	W_RXBUF_WRCSR = 0x054,
	W_RXBUF_WR_ADDR = 0x056,
	W_RXBUF_RD_ADDR = 0x058,
	W_RXBUF_READCSR = 0x05A,
	W_RXBUF_COUNT = 0x05C,
	W_RXBUF_RD_DATA = 0x060,
	W_RXBUF_GAP = 0x062,
	W_RXBUF_GAPDISP = 0x064,
	W_TXBUF_WR_ADDR = 0x068,
	W_TXBUF_COUNT = 0x06C,
	W_TXBUF_WR_DATA = 0x070,
	W_TXBUF_GAP = 0x074,
	W_TXBUF_GAPDISP = 0x076,
	W_TXBUF_BEACON = 0x080,
	W_LISTENCOUNT = 0x088,
	W_BEACONINT = 0x08C,
	W_LISTENINT = 0x08E,
	W_TXBUF_CMD = 0x090,
	W_TXBUF_REPLY1 = 0x094,
	W_TXBUF_REPLY2 = 0x098,
	W_TXBUF_LOC1 = 0x0A0,
	W_TXREQ_RESET = 0x0AC,
	W_TXREQ_SET = 0x0AE,
	W_TXREQ_READ = 0x0B0,
	W_TXBUF_RESET = 0x0B4,
	W_TXBUSY = 0x0B6,
	W_TXSTAT = 0x0B8,
	W_PREAMBLE = 0x0BC,
	W_CMD_REPLYTIME = 0x0C4,
	W_RXFILTER = 0x0D0,
	W_US_COUNTCNT = 0x0E8,
	W_US_COMPARECNT = 0x0EA,
	W_CMD_COUNTCNT = 0x0EE,
	W_US_COMPARE0 = 0x0F0,
	W_US_COUNT0 = 0x0F8,
	W_CONTENTFREE = 0x10C,
	W_PRE_BEACON = 0x110,
	W_CMD_COUNT = 0x118,
	W_BEACON_COUNT = 0x11C,
	W_POST_BEACON = 0x134,
	W_BB_CNT = 0x158,
	W_BB_WRITE = 0x15A,
	W_BB_READ = 0x15C,
	W_BB_BUSY = 0x15E,
	W_RF_DATA2 = 0x17C,
	W_RF_DATA1 = 0x17E,
	W_RF_BUSY = 0x180,
	W_RF_PINS = 0x19C,
	W_TX_ERR_COUNT = 0x1C0,
	W_TX_SEQNO = 0x210,
	W_RF_STATUS = 0x214,
	W_IF_SET = 0x21C,
	W_X_254 = 0x254,
};

enum {
	IRQ_RX_DONE = 1 << 0,
	IRQ_TX_DONE = 1 << 1,
	IRQ_TX_ERR = 1 << 3,
	IRQ_TX_ERR_HALF = 1 << 5,
	IRQ_RX_START = 1 << 6,
	IRQ_TX_START = 1 << 7,
	IRQ_TXBUF_COUNT = 1 << 8,
	IRQ_RXBUF_COUNT = 1 << 9,
	IRQ_RF_WAKEUP = 1 << 11,
	IRQ_MP_END = 1 << 12,
	IRQ_POST_BEACON = 1 << 13,
	IRQ_BEACON = 1 << 14,
	IRQ_PRE_BEACON = 1 << 15,
};

// The microsecond counter runs from a 22 MHz crystal divided by 22: 1 us is 67.027964 of our
// cycles, 16756991/250000.
enum { US_NUM = 250000, US_DEN = 16756991 };

#define R(nds, offset) ((nds)->wifi.reg[(offset) >> 1])

// The original DS has RF chip type 2; the DS Lite's type 3 (firmware 040h) has another ID.
static bool lite(const struct NDS* nds) {
	return nds->firmware[0x40] == 3;
}

static void logAccess(struct NDS* nds, char what, uint32_t offset, uint32_t value) {
	if (ndsDebug.wifiLog) {
		fprintf(stderr, "wifi: %c %03x %04x, pc %08x, frame %u\n", what, offset, value, nds->arm7.r[15],
			nds->frame);
	}
}

static int64_t armTime(const struct NDS* nds) {
	return nds->arm7.time > nds->now ? nds->arm7.time : nds->now;
}

static void updateLine(struct NDS* nds) {
	bool const line = (R(nds, W_IF) & R(nds, W_IE)) != 0;
	if (line && !nds->wifi.line) {
		ndsRequestIrq7(nds, IRQ_WIFI);
	}
	nds->wifi.line = line;
}

static void irq(struct NDS* nds, uint16_t flags) {
	R(nds, W_IF) |= flags;
	updateLine(nds);
}

// The microsecond counter, W_US_COUNTCNT and W_POWER_US both on.
static bool counting(const struct NDS* nds) {
	return (R(nds, W_US_COUNTCNT) & 1) && !(R(nds, W_POWER_US) & 1);
}

static void sync(struct NDS* nds, int64_t when) {
	struct Wifi* const w = &nds->wifi;
	if (when <= w->usTime) {
		return;
	}
	if (counting(nds)) {
		int64_t const n = (when - w->usTime) * US_NUM + w->usFraction;
		w->us += (uint64_t) (n / US_DEN);
		w->usFraction = n % US_DEN;
	}
	w->usTime = when;
}

// When W_US_COUNT reaches `us` (later than it is).
static int64_t timeOfUs(const struct NDS* nds, uint64_t us) {
	struct Wifi const* const w = &nds->wifi;
	int64_t const need = (int64_t) (us - w->us) * US_DEN - w->usFraction;
	return w->usTime + (need + US_NUM - 1) / US_NUM;
}

static int64_t microseconds(int64_t us) {
	return (us * US_DEN + US_NUM - 1) / US_NUM;
}

static uint32_t ramOffset(uint32_t value) {
	return value & 0x1FFE;
}

static uint16_t ram16(const struct NDS* nds, uint32_t offset) {
	offset = ramOffset(offset);
	return (uint16_t) (nds->wifi.ram[offset] | nds->wifi.ram[offset + 1] << 8);
}

static void ramPut16(struct NDS* nds, uint32_t offset, uint16_t value) {
	offset = ramOffset(offset);
	nds->wifi.ram[offset] = (uint8_t) value;
	nds->wifi.ram[offset + 1] = (uint8_t) (value >> 8);
}

static void reschedule(struct NDS* nds);
static void startTransfer(struct NDS* nds, int64_t when);
static void post(struct NDS* nds, int slot, int64_t when);
static void cmdStep(struct NDS* nds);
static bool linked(const struct NDS* nds);
static bool acknowledged(const struct NDS* nds);
static void listenForAcknowledgement(struct NDS* nds);
static uint16_t cmdCount(struct NDS* nds, int64_t when);

// Power: asleep (W_POWERSTATE bit 9) the radio is idle; awake it listens. Waking raises IRQ11 and
// lets waiting transfers go.
static void sleep(struct NDS* nds) {
	R(nds, W_INTERNAL_034) = 2;
	R(nds, W_POWERSTATE) |= 0x200;
	R(nds, W_RF_PINS) = 0x0046;
	R(nds, W_RF_STATUS) = 9;
}

static void wake(struct NDS* nds, int64_t when) {
	R(nds, W_POWERSTATE) &= (uint16_t) ~0x202;
	R(nds, W_RF_STATUS) = 1;
	R(nds, W_RF_PINS) = 0x0084;
	irq(nds, IRQ_RF_WAKEUP);
	startTransfer(nds, when);
}

// Transmission ---------------------------------------------------------------------------------

// A slot's register: 0 LOC1, 1 the multiplay command, 2 LOC2, 3 LOC3 (the bits of W_TXREQ_READ and
// W_TXBUSY), 4 the beacon. Bits 0-11 are the halfword address of the 12-byte TX header in front of
// the frame.
static uint16_t* slotRegister(struct NDS* nds, int slot) {
	return slot == 4 ? &R(nds, W_TXBUF_BEACON)
		: slot == 1 ? &R(nds, W_TXBUF_CMD) : &R(nds, W_TXBUF_LOC1 + 4 * (slot == 0 ? 0 : slot - 1));
}

static uint32_t slotHeader(struct NDS* nds, int slot) {
	return (uint32_t) (*slotRegister(nds, slot) & 0xFFF) * 2;
}

// 2 Mbit/s for rate 14h in the header, else 1 Mbit/s; a long preamble (192 us) unless at 2 Mbit/s
// with W_PREAMBLE bit 2 asking for the short one (96 us). The length counts the checksum.
static bool fastRate(const struct NDS* nds, uint32_t header) {
	return nds->wifi.ram[ramOffset(header + 8)] == 0x14;
}

static int64_t preambleTime(const struct NDS* nds, uint32_t header) {
	return microseconds(fastRate(nds, header) && (R(nds, W_PREAMBLE) & 4) ? 96 : 192);
}

// Whether W_TX_SEQNO goes into a frame sent from a slot.
static bool sequenced(struct NDS* nds, int slot) {
	return slot == 4 || (!(*slotRegister(nds, slot) & 0x2000) && nds->wifi.ram[ramOffset(slotHeader(nds, slot) + 4)] == 0);
}

static int64_t frameTime(const struct NDS* nds, uint32_t header) {
	int64_t const bytes = ram16(nds, header + 0x0A) & 0x3FFF;
	return microseconds(bytes * 8 / (fastRate(nds, header) ? 2 : 1));
}

// Starts the most urgent waiting transfer at `when`: the beacon, then LOC3, LOC2, LOC1 (GBATEK's
// W_TXBUSY order), each needing its W_TXREQ_READ bit and bit 15 of its slot, with transmission
// enabled (W_MODE_RST bit 0) and the chip awake.
static void startTransfer(struct NDS* nds, int64_t when) {
	struct Wifi* const w = &nds->wifi;
	if (w->txSlot >= 0 || !(R(nds, W_MODE_RST) & 1) || (R(nds, W_POWERSTATE) & 0x200)) {
		return;
	}
	// The command only linked: with nobody to answer it, alone it isn't sent.
	static int const order[] = {4, 1, 3, 2, 0};
	for (int i = 0; i < 5; ++i) {
		int const slot = order[i];
		if (slot == 1 && (!linked(nds) || ((R(nds, W_CMD_COUNTCNT) & 1) && cmdCount(nds, when) == 0))) {
			continue;
		}
		bool const wanted = slot == 4 ? (R(nds, W_TXBUSY) & 0x10) != 0
			: slot == 1 ? true : (R(nds, W_TXREQ_READ) & (1u << slot)) != 0;
		if (!wanted || !(*slotRegister(nds, slot) & 0x8000)) {
			continue;
		}
		w->txSlot = slot;
		w->txPhase = 1;
		w->txWhen = when + preambleTime(nds, slotHeader(nds, slot));
		R(nds, W_TXBUSY) |= (uint16_t) (1u << slot);
		R(nds, W_RF_STATUS) = 3;
		R(nds, W_RF_PINS) = 0x0046;
		post(nds, slot, when);
		reschedule(nds);
		return;
	}
}

static void endTransfer(struct NDS* nds, bool ok) {
	struct Wifi* const w = &nds->wifi;
	int const slot = w->txSlot;
	uint32_t const header = slotHeader(nds, slot);
	uint16_t* const loc = slotRegister(nds, slot);
	ramPut16(nds, header, ok ? 0x0001 : 0x0003);
	w->ram[ramOffset(header + 4) + 1] = 0;
	if (slot == 4) {
		// The beacon stays requested, for the next one.
		if (R(nds, W_TXSTATCNT) & 0x8000) {
			R(nds, W_TXSTAT) = 0x0301;
		}
	} else {
		R(nds, W_TXSTAT) = (uint16_t) ((ok ? 1 : 3) | ((*loc & 0x1000) ? 0x0700 : 0) | (slot == 0 ? 0 : slot - 1) << 12);
		*loc &= 0x7FFF;
	}
	R(nds, W_TXBUSY) &= (uint16_t) ~(1u << slot);
	w->txSlot = -1;
	w->txPhase = 0;
}

static void noAcknowledgement(struct NDS* nds, int64_t end);

static void transferStep(struct NDS* nds) {
	struct Wifi* const w = &nds->wifi;
	int const slot = w->txSlot;
	if (slot == 1) {
		cmdStep(nds);
		return;
	}
	uint32_t const header = slotHeader(nds, slot);
	uint32_t const frame = header + 12;
	switch (w->txPhase) {
	case 1:
		// The preamble is out: the sequence number goes in (for a beacon always, else unless the
		// slot's bit 13 keeps the one in RAM or the header's byte 4 isn't 0), and a beacon gets the time.
		if (sequenced(nds, slot)) {
			ramPut16(nds, frame + 22, (uint16_t) (R(nds, W_TX_SEQNO) << 4));
			R(nds, W_TX_SEQNO) = (R(nds, W_TX_SEQNO) + 1) & 0xFFF;
		}
		if (slot == 4) {
			sync(nds, w->txWhen);
			for (uint32_t i = 0; i < 4; ++i) {
				ramPut16(nds, frame + 24 + 2 * i, (uint16_t) (w->us >> (16 * i)));
			}
		}
		irq(nds, IRQ_TX_START);
		w->txPhase = 2;
		w->txWhen += frameTime(nds, header);
		break;
	case 2: {
		int64_t const end = w->txWhen;
		R(nds, W_RF_STATUS) = 1;
		R(nds, W_RF_PINS) = 0x0084;
		// Group-addressed frames and beacons want no acknowledgement; alone, nothing else gets one.
		// Linked, a frame that wants one is done (IRQ1) once it came or the retries ran out.
		bool const group = (w->ram[ramOffset(frame + 4)] & 1) != 0;
		bool const waits = slot != 4 && !group && linked(nds);
		if ((slot != 4 || (R(nds, W_TXSTATCNT) & 0x8000)) && !waits) {
			irq(nds, IRQ_TX_DONE);
		}
		if (slot == 4 || group) {
			endTransfer(nds, true);
			startTransfer(nds, end);
			break;
		}
		if (linked(nds)) {
			// An acknowledgement comes back 10 us after the frame, a 192 us preamble and 14 bytes at
			// 1 Mbit/s later: by 320 us.
			w->txPhase = 4;
			w->txWhen = end + microseconds(320);
			listenForAcknowledgement(nds);
			break;
		}
		noAcknowledgement(nds, end);
		break;
	}
	case 3:
		R(nds, W_RF_STATUS) = 3;
		R(nds, W_RF_PINS) = 0x0046;
		post(nds, slot, w->txWhen);
		w->txPhase = 1;
		w->txWhen += preambleTime(nds, header);
		break;
	case 4:
		if (acknowledged(nds)) {
			int64_t const end = w->txWhen;
			endTransfer(nds, true);
			irq(nds, IRQ_TX_DONE);
			startTransfer(nds, end);
		} else {
			noAcknowledgement(nds, w->txWhen);
		}
		break;
	}
}

static void noAcknowledgement(struct NDS* nds, int64_t end) {
	struct Wifi* const w = &nds->wifi;
	{
		uint16_t const errors = (R(nds, W_TX_ERR_COUNT) + 1) & 0xFF;
		R(nds, W_TX_ERR_COUNT) = errors;
		irq(nds, (uint16_t) (IRQ_TX_ERR | (errors > 0x7F ? IRQ_TX_ERR_HALF : 0)));
		if (R(nds, W_RETRYLIMIT) & 0xFF) {
			R(nds, W_RETRYLIMIT) = (uint16_t) (R(nds, W_RETRYLIMIT) - 1);
			// GBATEK gives no time for the wait; an acknowledgement would take about 300 us.
			w->txPhase = 3;
			w->txWhen = end + (linked(nds) ? 0 : microseconds(300));
			return;
		}
		endTransfer(nds, false);
		if (linked(nds)) {
			irq(nds, IRQ_TX_DONE);
		}
		startTransfer(nds, end);
	}
}

// Local wireless ---------------------------------------------------------------------------------

// What only a linked copy keeps (link.c refuses states while linked, so none of it is saved): the
// frames heard and still to come, in order of their start, each with whether it was taken when it
// started; whether an acknowledgement came for the frame sent; the multiplay replies heard for the
// command sent; the reply this copy sends as a multiplay slave; and when W_CMD_COUNT was last set.
enum { HEARD = 32 };

static struct {
	struct Heard {
		struct LinkFrame frame;
		bool started, taken, bssid;
	} heard[HEARD];
	int count;
	bool acknowledged;
	uint16_t mask, replied;
	int replyPhase;
	bool replyValid, replyResend;
	uint16_t lastCommandSeq;
	bool haveCommandSeq;
	int64_t replyWhen;
	int64_t cmdCountTime;
} air;

// Linked to other copies, or to the online access point (online.c), which the chip hears as another.
static bool linked(const struct NDS* nds) {
	return linkJoined(nds) || onlineOn(nds);
}

static bool acknowledged(const struct NDS* nds) {
	(void) nds;
	return air.acknowledged;
}

static void listenForAcknowledgement(struct NDS* nds) {
	(void) nds;
	air.acknowledged = false;
}

// W_CMD_COUNT, counting down every 10 us from when it was written while W_CMD_COUNTCNT is on.
static uint16_t cmdCount(struct NDS* nds, int64_t when) {
	if (!(R(nds, W_CMD_COUNTCNT) & 1) || when <= air.cmdCountTime) {
		return R(nds, W_CMD_COUNT);
	}
	int64_t const tens = (when - air.cmdCountTime) * US_NUM / US_DEN / 10;
	int64_t const left = (int64_t) R(nds, W_CMD_COUNT) - tens;
	R(nds, W_CMD_COUNT) = left > 0 ? (uint16_t) left : 0;
	air.cmdCountTime += tens * 10 * US_DEN / US_NUM;
	return R(nds, W_CMD_COUNT);
}

static void address(const struct NDS* nds, uint32_t offset, uint8_t* out) {
	for (int i = 0; i < 3; ++i) {
		out[2 * i] = (uint8_t) R(nds, offset + 2 * i);
		out[2 * i + 1] = (uint8_t) (R(nds, offset + 2 * i) >> 8);
	}
}

static int64_t preambleAt(const struct NDS* nds, uint16_t rate) {
	return microseconds(rate == 0x14 && (R(nds, W_PREAMBLE) & 4) ? 96 : 192);
}

static int64_t bytesAt(uint16_t rate, int64_t bytes) {
	return microseconds(bytes * 8 / (rate == 0x14 ? 2 : 1));
}

static void send(struct NDS* nds, struct LinkFrame* f, int64_t when) {
	f->start = when + preambleAt(nds, f->rate);
	f->end = f->start + bytesAt(f->rate, f->length + 4);
	f->aid = (uint8_t) (R(nds, W_AID_LOW) & 0xF);
	if (onlineOn(nds)) {
		onlineSend(nds, f);
	} else {
		linkSend(nds, f);
	}
}

// A transfer from a slot starts at `when`: the frame goes on the air as it will be once the preamble
// is out, with the sequence number and, in a beacon, the time it will have then.
static void post(struct NDS* nds, int slot, int64_t when) {
	if (!linked(nds)) {
		return;
	}
	static struct LinkFrame f;
	uint32_t const header = slotHeader(nds, slot);
	uint32_t const frame = header + 12;
	uint16_t const length = (uint16_t) (ram16(nds, header + 0x0A) & 0x3FFF);
	f.length = length >= 4 ? (uint16_t) (length - 4) : 0;
	if (f.length > LINK_FRAME_MAX) {
		f.length = LINK_FRAME_MAX;
	}
	f.rate = fastRate(nds, header) ? 0x14 : 0x0A;
	for (uint32_t i = 0; i < f.length; i += 2) {
		uint16_t const h = ram16(nds, frame + i);
		f.data[i] = (uint8_t) h;
		if (i + 1 < f.length) {
			f.data[i + 1] = (uint8_t) (h >> 8);
		}
	}
	if (sequenced(nds, slot) && f.length >= 24) {
		uint16_t const seq = (uint16_t) (R(nds, W_TX_SEQNO) << 4);
		f.data[22] = (uint8_t) seq;
		f.data[23] = (uint8_t) (seq >> 8);
	}
	if (slot == 4 && f.length >= 32) {
		struct Wifi const* const w = &nds->wifi;
		uint64_t us = w->us;
		int64_t const at = when + preambleTime(nds, header);
		if (counting(nds) && at > w->usTime) {
			us += (uint64_t) (((at - w->usTime) * US_NUM + w->usFraction) / US_DEN);
		}
		for (int i = 0; i < 8; ++i) {
			f.data[24 + i] = (uint8_t) (us >> (8 * i));
		}
	}
	send(nds, &f, when);
}

static bool same(const uint8_t* a, const uint8_t* b) {
	return memcmp(a, b, 6) == 0;
}

static uint16_t frameControl(const struct LinkFrame* f) {
	return (uint16_t) (f->data[0] | f->data[1] << 8);
}

// Whether the chip takes a frame in (GBATEK's W_RXFILTER rules): addressed to it, or to a group with
// its BSSID, or with any BSSID if W_RXFILTER bit 0 says so (beacons too with bit 10, and frames with
// no body only with bit 8). bssid says the BSSID is its own (RX header bit 15).
// Data frames by subtype, as W_RXFILTER lets them in: plain data and CF-Poll always; the multiplay
// acknowledgement (CF-Ack to 03:09:BF:00:00:03) with bit 7, a reply (from 03:09:BF:00:00:10) always,
// another CF-Ack with bit 1; CF-Poll other than the command with bit 2; Data+CF-Ack+CF-Poll with bit
// 3; an empty reply (CF-Ack, no data) with bit 8, other CF-Ack without data with bit 4; CF-Poll
// without data bit 5, CF-Ack+CF-Poll without data bit 6; QoS and later subtypes never.
static bool dataWanted(const struct LinkFrame* f, uint16_t filter) {
	static uint8_t const command[6] = { 0x03, 0x09, 0xBF, 0x00, 0x00, 0x00 }, ack[6] = { 0x03, 0x09, 0xBF, 0x00, 0x00, 0x03 },
		reply[6] = { 0x03, 0x09, 0xBF, 0x00, 0x00, 0x10 };
	int const subtype = (frameControl(f) >> 4) & 0xF;
	bool const isReply = memcmp(f->data + 16, reply, 6) == 0;
	switch (subtype) {
	case 0:
	case 4:
		return true;
	case 1:
		return memcmp(f->data + 4, ack, 6) == 0 ? (filter & 0x80) != 0 : isReply || (filter & 0x02);
	case 2:
		return memcmp(f->data + 4, command, 6) == 0 || (filter & 0x04);
	case 3:
		return (filter & 0x08) != 0;
	case 5:
		return isReply ? (filter & 0x100) != 0 : (filter & 0x10) != 0;
	case 6:
		return (filter & 0x20) != 0;
	case 7:
		return (filter & 0x40) != 0;
	}
	return false;
}

static bool take(struct NDS* nds, const struct LinkFrame* f, bool* bssid) {
	*bssid = false;
	if (!(R(nds, W_RXCNT) & 0x8000) || (R(nds, W_POWERSTATE) & 0x200) || f->length < 10) {
		return false;
	}
	uint16_t const fc = frameControl(f);
	int const type = (fc >> 2) & 3;
	if (type == 1 || f->length < 24) {
		return false;
	}
	uint8_t mine[6], ours[6];
	address(nds, W_MACADDR, mine);
	address(nds, W_BSSID, ours);
	const uint8_t* const a1 = f->data + 4;
	const uint8_t* const id = (fc & 0x300) == 0x200 ? f->data + 10 : (fc & 0x300) == 0x100 ? a1 : f->data + 16;
	*bssid = same(id, ours);
	uint16_t const filter = R(nds, W_RXFILTER);
	if (type == 2 && !dataWanted(f, filter)) {
		return false;
	}
	if (same(a1, mine)) {
		return true;
	}
	if (!(a1[0] & 1)) {
		return false;
	}
	bool const beacon = type == 0 && ((fc >> 4) & 0xF) == 8;
	return *bssid || (filter & 1) || (beacon && (filter & 0x400));
}

// The RX header's frame type (bits 0-3).
static uint16_t rxType(const struct LinkFrame* f) {
	uint16_t const fc = frameControl(f);
	switch (fc & 0x03FC) {
	case 0x0080:
		return 1;
	case 0x0228:
		return 0xC;
	case 0x0218:
		return 0xD;
	case 0x0118:
		return 0xE;
	case 0x0158:
		return 0xF;
	}
	if (((fc >> 2) & 3) == 2) {
		return f->length == 24 ? 0xF : 8;
	}
	return 0;
}

// Into the RX ring at W_RXBUF_WRCSR, the 12-byte RX header then the frame, rounded up to a word;
// dropped if it would come to W_RXBUF_READCSR.
static bool store(struct NDS* nds, const struct LinkFrame* f, bool bssid) {
	uint32_t const begin = R(nds, W_RXBUF_BEGIN) & 0x1FFE;
	uint32_t const end = R(nds, W_RXBUF_END) & 0x1FFE;
	if (end <= begin) {
		return false;
	}
	uint32_t const size = end - begin;
	uint32_t at = (R(nds, W_RXBUF_WRCSR) & 0xFFFu) * 2;
	uint32_t const read = (R(nds, W_RXBUF_READCSR) & 0xFFFu) * 2;
	if (at < begin || at >= end) {
		at = begin;
	}
	uint32_t const length = f->length;
	uint32_t const bytes = (12u + length + 3) & ~3u;
	uint32_t const used = read >= begin && read < end ? (at + size - read) % size : 0;
	if (bytes >= size - used) {
		return false;
	}
	uint8_t head[12];
	uint16_t const flags = (uint16_t) (rxType(f) | 0x10 | (bssid ? 0x8000 : 0));
	head[0] = (uint8_t) flags;
	head[1] = (uint8_t) (flags >> 8);
	head[2] = 0x40;
	head[3] = 0;
	head[4] = nds->wifi.ram[ramOffset(at + 4)];
	head[5] = nds->wifi.ram[ramOffset(at + 4) + 1];
	head[6] = (uint8_t) f->rate;
	head[7] = 0;
	head[8] = (uint8_t) length;
	head[9] = (uint8_t) (length >> 8);
	// A strong signal: GBATEK gives 82h as high (bit 0 is always set).
	head[10] = 0x83;
	head[11] = 0x40;
	for (uint32_t i = 0; i < bytes; i += 2) {
		uint8_t const lo = i < 12 ? head[i] : i - 12 < f->length ? f->data[i - 12] : 0;
		uint8_t const hi = i + 1 < 12 ? head[i + 1] : i + 1 - 12 < f->length ? f->data[i + 1 - 12] : 0;
		ramPut16(nds, at, (uint16_t) (lo | hi << 8));
		at += 2;
		if (at == end) {
			at = begin;
		}
	}
	R(nds, W_RXBUF_WRCSR) = (uint16_t) (at / 2);
	return true;
}

// The multiplay slave's part: a command for it (its W_AID_LOW in the command's slave bits, body
// halfword 1) moves REPLY1 to REPLY2 and has the reply go out in its slot.
static void command(struct NDS* nds, const struct LinkFrame* f, int64_t end) {
	unsigned const aid = R(nds, W_AID_LOW) & 0xF;
	if (!aid || f->length < 28) {
		return;
	}
	uint16_t const mask = (uint16_t) (f->data[26] | f->data[27] << 8);
	if (!(mask & (1u << aid))) {
		return;
	}
	uint16_t const old = R(nds, W_TXBUF_REPLY2);
	if (old & 0x8000) {
		ramPut16(nds, (old & 0xFFFu) * 2, 0x0001);
	}
	R(nds, W_TXBUF_REPLY2) = R(nds, W_TXBUF_REPLY1);
	R(nds, W_TXBUF_REPLY1) = 0;
	// The time each slave has, the command's first body halfword. A reply that wouldn't fit in it
	// goes out empty.
	uint16_t const time = (uint16_t) (f->data[24] | f->data[25] << 8);
	uint16_t const reply = R(nds, W_TXBUF_REPLY2);
	air.replyValid = false;
	air.replyResend = false;
	if (reply & 0x8000) {
		uint32_t const header = (reply & 0xFFFu) * 2;
		uint16_t const length = (uint16_t) (ram16(nds, header + 0x0A) & 0x3FFF);
		int const preamble = (R(nds, W_PREAMBLE) & 4) ? 96 : 192;
		if (preamble + length * 4 <= time) {
			air.replyValid = true;
			// Taken for sending: the header's count goes up (its next byte cleared). The first time,
			// the frame gets W_TX_SEQNO (unless W_TXHEADER_CNT bit 2 keeps its own); again, it keeps its
			// number and goes as a retry.
			uint8_t* const count = &nds->wifi.ram[ramOffset(header + 4)];
			air.replyResend = *count != 0;
			if (*count != 0xFF) {
				++*count;
			}
			nds->wifi.ram[ramOffset(header + 4) + 1] = 0;
			if (!air.replyResend && !(R(nds, 0x194) & 4)) {
				ramPut16(nds, header + 12 + 22, (uint16_t) (R(nds, W_TX_SEQNO) << 4));
				R(nds, W_TX_SEQNO) = (R(nds, W_TX_SEQNO) + 1) & 0xFFF;
			}
		}
	}
	// Its slot: the slaves before it in the bits each take that time and 10 us.
	int const before = __builtin_popcount(mask & ((1u << aid) - 1) & ~1u);
	air.replyPhase = 1;
	air.replyWhen = end + microseconds(10 + (int64_t) before * (time + 10));
}

static void replyStep(struct NDS* nds) {
	uint16_t const reply = R(nds, W_TXBUF_REPLY2);
	static struct LinkFrame f;
	if (ndsDebug.wifiLog) {
		fprintf(stderr, "wifi: reply phase %d at %lld\n", air.replyPhase, (long long) air.replyWhen);
	}
	switch (air.replyPhase) {
	case 1:
		if (air.replyValid) {
			uint32_t const header = (reply & 0xFFFu) * 2;
			uint16_t const length = (uint16_t) (ram16(nds, header + 0x0A) & 0x3FFF);
			f.length = length >= 4 ? (uint16_t) (length - 4) : 0;
			f.length = f.length > LINK_FRAME_MAX ? LINK_FRAME_MAX : f.length;
			f.rate = fastRate(nds, header) ? 0x14 : 0x0A;
			for (uint32_t i = 0; i < f.length; ++i) {
				f.data[i] = nds->wifi.ram[ramOffset(header + 12 + i) + (i & 1)];
			}
			if (air.replyResend && f.length >= 2) {
				f.data[1] |= 0x08;
			}
		} else {
			// None set up: an empty reply, to the master, from this console.
			memset(f.data, 0, 24);
			f.data[0] = 0x58;
			f.data[1] = 0x01;
			address(nds, W_BSSID, f.data + 4);
			address(nds, W_MACADDR, f.data + 10);
			static uint8_t const group[] = {0x03, 0x09, 0xBF, 0x00, 0x00, 0x10};
			memcpy(f.data + 16, group, 6);
			f.length = 24;
			f.rate = 0x14;
		}
		if (!air.replyValid) {
			uint16_t const seq = (uint16_t) (R(nds, W_TX_SEQNO) << 4);
			f.data[22] = (uint8_t) seq;
			f.data[23] = (uint8_t) (seq >> 8);
		}
		send(nds, &f, air.replyWhen);
		air.replyPhase = 2;
		air.replyWhen = f.start;
		break;
	case 2:
		irq(nds, IRQ_TX_START);
		air.replyPhase = 3;
		air.replyWhen += bytesAt(f.rate, f.length + 4);
		break;
	case 3:
		// A reply from its slot is done (its header's second count byte cleared, W_TXSTAT 0401h and
		// IRQ1 with W_TXSTATCNT bit 12); the empty one says nothing, and takes a sequence number now.
		if (air.replyValid) {
			nds->wifi.ram[ramOffset((reply & 0xFFFu) * 2 + 4) + 1] = 0;
			if (R(nds, W_TXSTATCNT) & 0x1000) {
				R(nds, W_TXSTAT) = 0x0401;
				irq(nds, IRQ_TX_DONE);
			}
		} else {
			R(nds, W_TX_SEQNO) = (R(nds, W_TX_SEQNO) + 1) & 0xFFF;
		}
		air.replyPhase = 0;
		break;
	}
}

// A frame's start: taken in or not (RX start, IRQ6). Its end: into the ring (RX done, IRQ0), and
// what it asks of the chip: a unicast frame is acknowledged 10 us later, a multiplay command
// answered; an acknowledgement or a reply is noted for the transfer waiting for it.
static void heardStart(struct NDS* nds, struct Heard* h) {
	h->started = true;
	h->taken = take(nds, &h->frame, &h->bssid);
	if (h->taken) {
		irq(nds, IRQ_RX_START);
	}
}

static void heardEnd(struct NDS* nds, struct Heard* h) {
	const struct LinkFrame* const f = &h->frame;
	uint16_t const fc = frameControl(f);
	if (ndsDebug.wifiLog) {
		fprintf(stderr, "wifi: frame fc %04x %s, ends %lld\n", fc, h->taken ? "taken" : "not taken", (long long) f->end);
	}
	uint8_t mine[6];
	address(nds, W_MACADDR, mine);
	if ((fc & 0xFC) == 0xD4) {
		// An acknowledgement: for the frame this copy is waiting on, if to it.
		if (f->length >= 10 && same(f->data + 4, mine) && nds->wifi.txSlot >= 0 && nds->wifi.txPhase == 4) {
			air.acknowledged = true;
		}
		return;
	}
	// A slave's reply counts for the master's command whether or not its filter keeps the frame.
	uint16_t const replyKind = fc & 0x03FC;
	if ((replyKind == 0x0118 || replyKind == 0x0158) && nds->wifi.txSlot == 1 && f->aid) {
		air.replied |= (uint16_t) (1u << f->aid);
	}
	if (!h->taken) {
		return;
	}
	// A multiplay command heard again (the master's retry, the same sequence number) isn't stored a
	// second time, but is answered again.
	bool repeated = false;
	if ((fc & 0x03FC) == 0x0228 && f->length >= 24) {
		uint16_t const seq = (uint16_t) (f->data[22] | f->data[23] << 8);
		repeated = air.haveCommandSeq && seq == air.lastCommandSeq;
		air.lastCommandSeq = seq;
		air.haveCommandSeq = true;
	}
	if (!repeated) {
		if (store(nds, f, h->bssid)) {
			irq(nds, IRQ_RX_DONE);
		} else if (ndsDebug.wifiLog) {
			fprintf(stderr, "wifi: frame fc %04x dropped: the RX ring is full\n", fc);
		}
	} else if (ndsDebug.wifiLog) {
		fprintf(stderr, "wifi: command repeated, not stored\n");
	}
	// A beacon from its own network sets the microsecond counter to the sender's: its time stamp,
	// taken as the frame started, and the frame's length since (as 802.11 stations keep time).
	if (rxType(f) == 1 && h->bssid && f->length >= 32 && counting(nds)) {
		struct Wifi* const w = &nds->wifi;
		uint64_t stamp = 0;
		for (int i = 7; i >= 0; --i) {
			stamp = stamp << 8 | f->data[24 + i];
		}
		sync(nds, f->end);
		w->us = stamp + (uint64_t) ((f->length + 4) * 8 / (f->rate == 0x14 ? 2 : 1));
		w->usFraction = 0;
		w->ms = w->us >> 10;
		w->preBeaconDone = false;
	}
	uint16_t const kind = fc & 0x03FC;
	if (kind == 0x0228) {
		command(nds, f, f->end);
	}
	int const type = (fc >> 2) & 3;
	bool const plain = type == 0 || (type == 2 && ((fc >> 4) & 0xF) == 0);
	if (plain && same(f->data + 4, mine)) {
		static struct LinkFrame ack;
		memset(ack.data, 0, 10);
		ack.data[0] = 0xD4;
		memcpy(ack.data + 4, f->data + 10, 6);
		ack.length = 10;
		ack.rate = 0x0A;
		send(nds, &ack, f->end + microseconds(10));
	}
}

void wifiHear(struct NDS* nds, const struct LinkFrame* frame) {
	if (ndsDebug.wifiLog) {
		fprintf(stderr, "wifi: heard fc %04x from %u (aid %u), %u bytes, %lld-%lld, now %lld\n", frameControl(frame),
			frame->from, frame->aid, frame->length, (long long) frame->start, (long long) frame->end, (long long) nds->now);
		// Beacons come ten times a second; the other frames are few, and shown whole (up to 96 bytes).
		if ((frameControl(frame) & 0xFF) != 0x80) {
			fprintf(stderr, "wifi:  ");
			for (unsigned i = 0; i < frame->length && i < 96; ++i) {
				fprintf(stderr, "%02x", frame->data[i]);
			}
			fprintf(stderr, "\n");
		}
	}
	if (air.count == HEARD) {
		return;
	}
	int i = air.count;
	while (i > 0 && (air.heard[i - 1].frame.start > frame->start
		|| (air.heard[i - 1].frame.start == frame->start && air.heard[i - 1].frame.from > frame->from))) {
		--i;
	}
	memmove(&air.heard[i + 1], &air.heard[i], (size_t) (air.count - i) * sizeof(air.heard[0]));
	size_t const bytes = offsetof(struct LinkFrame, data) + frame->length;
	memcpy(&air.heard[i].frame, frame, bytes);
	air.heard[i].started = false;
	air.heard[i].taken = false;
	++air.count;
}

// The multiplay master's command (slot 1), after startTransfer: the preamble (IRQ7), the frame
// (IRQ1 and W_TXSTAT 0800h with W_TXSTATCNT bit 14), the slaves' replies, 16 us and W_CMD_REPLYTIME
// plus 10 for each slave asked, then the acknowledgement to 03:09:BF:00:00:03 with the bits of the
// slaves that didn't reply (IRQ7, then IRQ1 and W_TXSTAT 0B01h with bit 13), and IRQ12.
static void cmdStep(struct NDS* nds) {
	struct Wifi* const w = &nds->wifi;
	uint32_t const header = slotHeader(nds, 1);
	uint32_t const frame = header + 12;
	switch (w->txPhase) {
	case 1:
		if (sequenced(nds, 1)) {
			ramPut16(nds, frame + 22, (uint16_t) (R(nds, W_TX_SEQNO) << 4));
		}
		R(nds, W_TX_SEQNO) = (R(nds, W_TX_SEQNO) + 1) & 0xFFF;
		irq(nds, IRQ_TX_START);
		w->txPhase = 2;
		w->txWhen += frameTime(nds, header);
		break;
	case 2: {
		if (R(nds, W_TXSTATCNT) & 0x4000) {
			R(nds, W_TXSTAT) = 0x0800;
			irq(nds, IRQ_TX_DONE);
		}
		R(nds, W_RF_STATUS) = 5;
		R(nds, W_RF_PINS) = 0x0084;
		air.mask = ram16(nds, frame + 26) & 0xFFFE;
		air.replied = 0;
		w->txPhase = 3;
		w->txWhen += microseconds(16 + (int64_t) (10 + R(nds, W_CMD_REPLYTIME)) * __builtin_popcount(air.mask));
		break;
	}
	case 3: {
		static struct LinkFrame ack;
		memset(ack.data, 0, 28);
		ack.data[0] = 0x18;
		ack.data[1] = 0x02;
		static uint8_t const group[] = {0x03, 0x09, 0xBF, 0x00, 0x00, 0x03};
		memcpy(ack.data + 4, group, 6);
		address(nds, W_MACADDR, ack.data + 10);
		address(nds, W_MACADDR, ack.data + 16);
		uint16_t const seq = (uint16_t) (R(nds, W_TX_SEQNO) << 4);
		ack.data[22] = (uint8_t) seq;
		ack.data[23] = (uint8_t) (seq >> 8);
		uint16_t const missing = air.mask & (uint16_t) ~air.replied;
		// The time the multiplay period has left (W_CMD_COUNT, 10 us units), and the slaves that
		// didn't reply.
		uint16_t const left = cmdCount(nds, w->txWhen);
		ack.data[24] = (uint8_t) left;
		ack.data[25] = (uint8_t) (left >> 8);
		ack.data[26] = (uint8_t) missing;
		ack.data[27] = (uint8_t) (missing >> 8);
		ack.length = 28;
		ack.rate = fastRate(nds, header) ? 0x14 : 0x0A;
		R(nds, W_RF_STATUS) = 8;
		send(nds, &ack, w->txWhen);
		w->txPhase = 4;
		w->txWhen = ack.start;
		break;
	}
	case 4:
		irq(nds, IRQ_TX_START);
		w->txPhase = 5;
		w->txWhen += bytesAt(fastRate(nds, header) ? 0x14 : 0x0A, 32);
		break;
	case 5: {
		int64_t const end = w->txWhen;
		if (R(nds, W_TXSTATCNT) & 0x2000) {
			R(nds, W_TXSTAT) = 0x0B01;
			irq(nds, IRQ_TX_DONE);
		}
		uint16_t const missing = air.mask & (uint16_t) ~air.replied;
		if (ndsDebug.wifiLog) {
			fprintf(stderr, "wifi: command ends at %lld, slaves %04x, missing %04x\n", (long long) end, air.mask, missing);
		}
		ramPut16(nds, header, missing ? 0x0005 : 0x0001);
		ramPut16(nds, header + 2, missing);
		if (!missing && w->ram[ramOffset(header + 4)] != 0xFF) {
			++w->ram[ramOffset(header + 4)];
		}
		R(nds, W_TX_SEQNO) = (R(nds, W_TX_SEQNO) + 1) & 0xFFF;
		R(nds, W_TXBUF_CMD) &= 0x7FFF;
		R(nds, W_TXBUSY) &= (uint16_t) ~2u;
		R(nds, W_RF_STATUS) = 1;
		w->txSlot = -1;
		w->txPhase = 0;
		irq(nds, IRQ_MP_END);
		startTransfer(nds, end);
		break;
	}
	}
}

// The next time something on the air is due: a heard frame's start or end, the reply, the link's step.
static int64_t airNext(const struct NDS* nds) {
	int64_t next = onlineOn(nds) ? onlineNext(nds) : linkNext(nds);
	for (int i = 0; i < air.count; ++i) {
		int64_t const t = air.heard[i].started ? air.heard[i].frame.end : air.heard[i].frame.start;
		next = t < next ? t : next;
	}
	if (air.replyPhase && air.replyWhen < next) {
		next = air.replyWhen;
	}
	return next;
}

static void airEvent(struct NDS* nds, int64_t when) {
	if (air.replyPhase && air.replyWhen <= when) {
		replyStep(nds);
	}
	for (int i = 0; i < air.count;) {
		struct Heard* const h = &air.heard[i];
		if (!h->started && h->frame.start <= when) {
			heardStart(nds, h);
		}
		if (h->started && h->frame.end <= when) {
			heardEnd(nds, h);
			memmove(h, h + 1, (size_t) (air.count - i - 1) * sizeof(*h));
			--air.count;
			continue;
		}
		++i;
	}
	if (onlineOn(nds)) {
		if (onlineNext(nds) <= when) {
			onlineStep(nds, when);
		}
	} else if (linkNext(nds) <= when) {
		linkStep(nds, when);
	}
}

void wifiLinkChanged(struct NDS* nds) {
	memset(&air, 0, sizeof(air));
	air.cmdCountTime = nds->now;
	reschedule(nds);
}

// Timers -------------------------------------------------------------------------------------

// IRQ14: from W_BEACON_COUNT (which reloads whether or not the interrupt is on), a W_US_COMPARE
// match, or forced by W_US_COMPARECNT bit 1.
static void beacon(struct NDS* nds, bool forced, int64_t when) {
	struct Wifi* const w = &nds->wifi;
	if (!forced) {
		R(nds, W_BEACON_COUNT) = R(nds, W_BEACONINT) & 0x3FF;
	}
	w->preBeaconDone = false;
	if (!forced && !(R(nds, W_US_COMPARECNT) & 1)) {
		return;
	}
	R(nds, W_POST_BEACON) = 0xFFFF;
	R(nds, W_TXREQ_READ) &= 0xFFF2;
	if (R(nds, W_LISTENCOUNT) == 0) {
		R(nds, W_LISTENCOUNT) = R(nds, W_LISTENINT) & 0xFF;
	}
	R(nds, W_LISTENCOUNT) = (R(nds, W_LISTENCOUNT) - 1) & 0xFF;
	irq(nds, IRQ_BEACON);
	if ((R(nds, W_TXBUF_BEACON) & 0x8000) && (R(nds, W_MODE_RST) & 1)) {
		R(nds, W_TXBUSY) |= 0x10;
		startTransfer(nds, when);
	}
}

// The microsecond IRQ15 is due at: W_PRE_BEACON before the millisecond boundary where
// W_BEACON_COUNT reaches 0 (UINT64_MAX when there is none to come).
static uint64_t preBeaconUs(const struct NDS* nds) {
	struct Wifi const* const w = &nds->wifi;
	uint16_t const count = R(nds, W_BEACON_COUNT);
	if (w->preBeaconDone || !(R(nds, W_US_COMPARECNT) & 1) || count == 0) {
		return UINT64_MAX;
	}
	uint64_t const at = ((w->us >> 10) + count) << 10;
	uint64_t const pre = R(nds, W_PRE_BEACON);
	return pre < at ? at - pre : 0;
}

static void preBeacon(struct NDS* nds) {
	nds->wifi.preBeaconDone = true;
	irq(nds, IRQ_PRE_BEACON);
	// W_POWER_TX bit 0: wake for the beacon.
	if ((R(nds, W_POWER_TX) & 1) && (R(nds, W_POWERSTATE) & 0x200)) {
		wake(nds, nds->wifi.usTime);
	}
}

// A millisecond boundary of W_US_COUNT (its low 10 bits wrapping): the beacon and post-beacon
// counters move.
static void millisecond(struct NDS* nds, int64_t when) {
	struct Wifi* const w = &nds->wifi;
	uint64_t const compare = ((uint64_t) R(nds, W_US_COMPARE0) | (uint64_t) R(nds, W_US_COMPARE0 + 2) << 16
		| (uint64_t) R(nds, W_US_COMPARE0 + 4) << 32 | (uint64_t) R(nds, W_US_COMPARE0 + 6) << 48) >> 10;
	if ((R(nds, W_US_COMPARECNT) & 1) && compare == (w->us >> 10)) {
		beacon(nds, false, when);
	}
	uint16_t const count = R(nds, W_BEACON_COUNT);
	if (count == 1) {
		if (!w->preBeaconDone && (R(nds, W_US_COMPARECNT) & 1)) {
			preBeacon(nds);
		}
		beacon(nds, false, when);
	} else if (count) {
		R(nds, W_BEACON_COUNT) = count - 1;
	}
	uint16_t const post = R(nds, W_POST_BEACON);
	if (post) {
		R(nds, W_POST_BEACON) = post - 1;
		if (post == 1) {
			irq(nds, IRQ_POST_BEACON);
			// W_POWER_TX bit 1 clear: back to sleep after the beacon.
			if (!(R(nds, W_POWER_TX) & 2)) {
				sleep(nds);
			}
		}
	}
}

static void reschedule(struct NDS* nds) {
	struct Wifi* const w = &nds->wifi;
	int64_t next = INT64_MAX;
	if (counting(nds)) {
		next = timeOfUs(nds, ((w->us >> 10) + 1) << 10);
		uint64_t const pre = preBeaconUs(nds);
		if (pre != UINT64_MAX) {
			int64_t const t = pre <= w->us ? w->usTime : timeOfUs(nds, pre);
			if (t < next) {
				next = t;
			}
		}
	}
	if (w->txSlot >= 0 && w->txWhen < next) {
		next = w->txWhen;
	}
	if (linked(nds)) {
		int64_t const t = airNext(nds);
		next = t < next ? t : next;
	}
	if (next == INT64_MAX) {
		ndsUnschedule(nds, EV_WIFI);
	} else {
		ndsSchedule(nds, EV_WIFI, next);
	}
}

void wifiEvent(struct NDS* nds, int64_t when) {
	struct Wifi* const w = &nds->wifi;
	sync(nds, when);
	if (w->txSlot >= 0 && w->txWhen <= when) {
		transferStep(nds);
	}
	if (linked(nds)) {
		airEvent(nds, when);
	}
	if (counting(nds)) {
		while (w->ms != w->us >> 10) {
			w->ms = w->us >> 10;
			millisecond(nds, when);
		}
		if (preBeaconUs(nds) <= w->us) {
			preBeacon(nds);
		}
	}
	reschedule(nds);
}

// Power ---------------------------------------------------------------------------------------

// A queued power-on request (W_POWERSTATE bit 1) goes through once the counter's crystal runs and
// transmission is enabled.
static void powerCheck(struct NDS* nds) {
	if ((R(nds, W_POWERSTATE) & 0x202) == 0x202 && !(R(nds, W_POWER_US) & 1) && (R(nds, W_MODE_RST) & 1)) {
		wake(nds, armTime(nds));
	}
}

// Baseband and RF ports -------------------------------------------------------------------------

static void basebandTransfer(struct NDS* nds, uint16_t control) {
	uint8_t const index = (uint8_t) control;
	uint8_t* const bb = nds->wifi.bb;
	if ((control >> 12) == 5) {
		// Registers 00h (the chip's ID, 6Dh), 0Dh-12h, 16h-1Ah, 27h, 5Dh-61h, 64h, 66h and 69h up keep
		// their values whatever is written.
		bool const fixed = index == 0 || (index >= 0x0D && index <= 0x12) || (index >= 0x16 && index <= 0x1A)
			|| index == 0x27 || (index >= 0x5D && index <= 0x61) || index == 0x64 || index == 0x66 || index >= 0x69;
		if (!fixed) {
			bb[index] = (uint8_t) R(nds, W_BB_WRITE);
		}
	} else if ((control >> 12) == 6) {
		R(nds, W_BB_READ) = bb[index];
	}
}

static void rfTransfer(struct NDS* nds) {
	uint16_t const data2 = R(nds, W_RF_DATA2);
	uint16_t const data1 = R(nds, W_RF_DATA1);
	uint32_t* const rf = nds->wifi.rf;
	if (lite(nds)) {
		uint8_t const index = (uint8_t) (data1 >> 8) & 0x3F;
		if ((data2 & 0xF) == 5) {
			rf[index] = data1 & 0xFF;
		} else if ((data2 & 0xF) == 6) {
			R(nds, W_RF_DATA1) = (uint16_t) ((data1 & 0xFF00) | (rf[index] & 0xFF));
		}
	} else {
		uint8_t const index = (data2 >> 2) & 0x1F;
		if (data2 & 0x80) {
			R(nds, W_RF_DATA1) = (uint16_t) rf[index];
			R(nds, W_RF_DATA2) = (uint16_t) ((data2 & ~3u) | ((rf[index] >> 16) & 3));
		} else {
			rf[index] = (uint32_t) data1 | (uint32_t) (data2 & 3) << 16;
		}
	}
}

// Reset ----------------------------------------------------------------------------------------

// What writing bit 14 of W_MODE_RST puts back, part of the power-on state.
static void resetBit14(struct NDS* nds) {
	static uint16_t const zero[] = {0x006, 0x008, 0x00A, 0x018, 0x01A, 0x01C, 0x020, 0x022, 0x024, 0x028, 0x02A,
		0x084, 0x194, 0x198};
	for (size_t i = 0; i < sizeof(zero) / sizeof(zero[0]); ++i) {
		R(nds, zero[i]) = 0;
	}
	R(nds, W_RETRYLIMIT) = 0x0707;
	R(nds, W_RXBUF_BEGIN) = 0x4000;
	R(nds, W_RXBUF_END) = 0x4800;
	R(nds, W_PREAMBLE) = 0x0001;
	R(nds, 0x0D0) = 0x0401;
	R(nds, 0x0D4) = 0x0001;
	R(nds, 0x0E0) = 0x0008;
	R(nds, 0x0EC) = 0x3F03;
	R(nds, 0x1A2) = 0x0001;
	R(nds, 0x224) = 0x0003;
	R(nds, 0x230) = 0x0047;
}

void wifiReset(struct NDS* nds) {
	struct Wifi* const w = &nds->wifi;
	memset(w, 0, sizeof(*w));
	resetBit14(nds);
	static uint16_t const values[][2] = {
		{W_POWER_US, 0x0001}, {W_POWER_TX, 0x0003}, {W_POWERSTATE, 0x0200}, {W_BEACONINT, 0x0064},
		{0x09C, 0x0050}, {W_TXREQ_READ, 0x0010}, {0x0D8, 0x0004}, {0x0DA, 0x0602}, {0x0EE, 0x0001},
		{W_US_COMPARE0, 0xFC00}, {W_US_COMPARE0 + 2, 0xFFFF}, {W_US_COMPARE0 + 4, 0xFFFF},
		{W_US_COMPARE0 + 6, 0xFFFF}, {W_POST_BEACON, 0xFFFF}, {0x120, 0x0048}, {0x122, 0x4840}, {0x130, 0x0142},
		{0x132, 0x8064}, {0x142, 0x2443}, {0x144, 0x0042}, {0x14A, 0x0016}, {0x14C, 0x162C}, {0x150, 0x0204},
		{0x154, 0x0058}, {0x168, 0x800D}, {0x184, 0x0018}, {W_RF_PINS, 0x0004}, {W_RF_STATUS, 0x0009},
		{0x268, 0x0005},
	};
	for (size_t i = 0; i < sizeof(values) / sizeof(values[0]); ++i) {
		R(nds, values[i][0]) = values[i][1];
	}
	w->bb[0x00] = 0x6D;
	w->bb[0x5D] = lite(nds) ? 0x00 : 0x01;
	w->bb[0x64] = 0xFF;
	w->random = 0x7FF;
	w->txSlot = -1;
	w->usTime = nds->now;
	if (linked(nds)) {
		if (linkJoined(nds)) {
			linkRebase(nds);
		}
		onlineRebase(nds);
		wifiLinkChanged(nds);
	}
}

// Registers -------------------------------------------------------------------------------------

static uint16_t readRegister(struct NDS* nds, uint32_t offset) {
	struct Wifi* const w = &nds->wifi;
	switch (offset) {
	case W_ID:
		return lite(nds) ? 0xC340 : 0x1440;
	case W_RANDOM: {
		uint16_t const x = w->random;
		w->random = (uint16_t) ((x & 1) ^ (((x << 1) | (x >> 10)) & 0x7FF));
		return x;
	}
	case W_US_COUNT0:
	case W_US_COUNT0 + 2:
	case W_US_COUNT0 + 4:
	case W_US_COUNT0 + 6:
		sync(nds, armTime(nds));
		return (uint16_t) (w->us >> (8 * (offset - W_US_COUNT0)));
	case W_CONTENTFREE: {
		int64_t const left = (int64_t) R(nds, W_CONTENTFREE) - (armTime(nds) - w->contentFreeTime) * US_NUM / US_DEN;
		return left > 0 ? (uint16_t) left : 0;
	}
	case W_RXBUF_RD_DATA: {
		uint16_t const value = ram16(nds, R(nds, W_RXBUF_RD_ADDR));
		uint32_t address = (R(nds, W_RXBUF_RD_ADDR) + 2u) & 0x1FFE;
		uint32_t const begin = R(nds, W_RXBUF_BEGIN) & 0x1FFE;
		uint32_t const end = R(nds, W_RXBUF_END) & 0x1FFE;
		if (address == end) {
			address = begin;
		}
		uint32_t const gap = R(nds, W_RXBUF_GAP) & 0x1FFE;
		if (gap && address == gap) {
			address = gap + (R(nds, W_RXBUF_GAPDISP) & 0xFFFu) * 2;
			if (address >= end) {
				address = address + begin - end;
			}
			address &= 0x1FFE;
		}
		R(nds, W_RXBUF_RD_ADDR) = (uint16_t) address;
		if (R(nds, W_RXBUF_COUNT)) {
			R(nds, W_RXBUF_COUNT) = (uint16_t) (R(nds, W_RXBUF_COUNT) - 1);
			if (R(nds, W_RXBUF_COUNT) == 0) {
				irq(nds, IRQ_RXBUF_COUNT);
			}
		}
		return value;
	}
	case W_CMD_COUNT:
		return linked(nds) ? cmdCount(nds, armTime(nds)) : R(nds, W_CMD_COUNT);
	case W_TX_ERR_COUNT: {
		uint16_t const value = R(nds, W_TX_ERR_COUNT);
		R(nds, W_TX_ERR_COUNT) = 0;
		return value;
	}
	case W_BB_BUSY:
	case W_RF_BUSY:
		return 0;
	case W_IF_SET:
		return R(nds, W_IF);
	case W_X_254:
		return lite(nds) ? 0xEEEE : 0xFFFF;
	case W_TXBUF_WR_DATA:
	case W_TXREQ_RESET:
	case W_TXREQ_SET:
	case W_TXBUF_RESET:
		return 0;
	default:
		return w->reg[offset >> 1];
	}
}

static void writeRegister(struct NDS* nds, uint32_t offset, uint16_t value) {
	struct Wifi* const w = &nds->wifi;
	uint16_t const old = w->reg[offset >> 1];
	switch (offset) {
	case W_ID:
	case W_RXBUF_WRCSR:
	case W_TXREQ_READ:
	case W_TXBUSY:
	case W_TXSTAT:
	case W_BB_READ:
	case W_BB_BUSY:
	case W_RF_BUSY:
	case W_RF_PINS:
	case W_RF_STATUS:
	case W_X_254:
	case W_RANDOM:
		return;
	case W_MODE_RST:
		R(nds, W_MODE_RST) = value & 0x1FFF;
		if ((value & 1) && !(old & 1)) {
			R(nds, W_INTERNAL_034) = 2;
			R(nds, W_RF_PINS) = 0x0046;
			R(nds, W_RF_STATUS) = 9;
			R(nds, 0x27C) = 5;
		} else if (!(value & 1) && (old & 1)) {
			R(nds, 0x27C) = 0xA;
		}
		if (value & 0x2000) {
			R(nds, W_RXBUF_WR_ADDR) = 0;
			R(nds, 0x0C0) = 0;
			R(nds, 0x0C4) = 0;
			R(nds, 0x1A4) = 0;
			R(nds, 0x278) = 0xF;
		}
		if (value & 0x4000) {
			resetBit14(nds);
		}
		powerCheck(nds);
		startTransfer(nds, armTime(nds));
		return;
	case W_IF:
		R(nds, W_IF) &= (uint16_t) ~value;
		updateLine(nds);
		return;
	case W_IE:
		R(nds, W_IE) = value;
		updateLine(nds);
		return;
	case W_IF_SET:
		irq(nds, value);
		return;
	case W_RXCNT:
		R(nds, W_RXCNT) = value & 0xFF0E;
		if (value & 1) {
			R(nds, W_RXBUF_WRCSR) = R(nds, W_RXBUF_WR_ADDR);
		}
		if ((value & 0x80) && linked(nds)) {
			R(nds, W_TXBUF_REPLY2) = R(nds, W_TXBUF_REPLY1);
			R(nds, W_TXBUF_REPLY1) = 0;
		}
		return;
	case W_TXBUF_CMD:
		R(nds, W_TXBUF_CMD) = value;
		if (linked(nds)) {
			startTransfer(nds, armTime(nds));
		}
		return;
	case W_CMD_COUNT:
	case W_CMD_COUNTCNT:
		if (linked(nds)) {
			cmdCount(nds, armTime(nds));
			air.cmdCountTime = armTime(nds);
			value = offset == W_CMD_COUNTCNT ? value & 1 : value;
		}
		R(nds, offset) = value;
		return;
	case W_POWER_US:
	case W_US_COUNTCNT:
		sync(nds, armTime(nds));
		R(nds, offset) = value & 1;
		w->ms = w->us >> 10;
		if (offset == W_POWER_US) {
			powerCheck(nds);
		}
		reschedule(nds);
		return;
	case W_POWERSTATE:
		R(nds, W_POWERSTATE) = (uint16_t) ((old & ~2u) | (value & 2));
		powerCheck(nds);
		return;
	case W_POWERFORCE:
		R(nds, W_POWERFORCE) = value & 0x8001;
		if (value & 0x8000) {
			if (value & 1) {
				sleep(nds);
				R(nds, W_TXREQ_READ) &= (uint16_t) ~0x10;
			} else if (R(nds, W_POWERSTATE) & 0x200) {
				wake(nds, armTime(nds));
			}
		}
		return;
	case W_TXBUF_WR_DATA: {
		uint32_t address = R(nds, W_TXBUF_WR_ADDR) & 0x1FFE;
		ramPut16(nds, address, value);
		address = (address + 2) & 0x1FFE;
		if (address == (R(nds, W_TXBUF_GAP) & 0x1FFEu)) {
			address = (address + (R(nds, W_TXBUF_GAPDISP) & 0xFFFu) * 2) & 0x1FFE;
		}
		R(nds, W_TXBUF_WR_ADDR) = (uint16_t) address;
		if (R(nds, W_TXBUF_COUNT)) {
			R(nds, W_TXBUF_COUNT) = (uint16_t) (R(nds, W_TXBUF_COUNT) - 1);
			if (R(nds, W_TXBUF_COUNT) == 0) {
				irq(nds, IRQ_TXBUF_COUNT);
			}
		}
		return;
	}
	case W_TXREQ_RESET:
		R(nds, W_TXREQ_READ) &= (uint16_t) ~(value & 0xF);
		return;
	case W_TXREQ_SET:
		R(nds, W_TXREQ_READ) |= value & 0xF;
		startTransfer(nds, armTime(nds));
		return;
	case W_TXBUF_RESET:
		if (value & 1) {
			R(nds, W_TXBUF_LOC1) &= 0x7FFF;
		}
		if (value & 2) {
			R(nds, W_TXBUF_CMD) &= 0x7FFF;
		}
		if (value & 4) {
			R(nds, W_TXBUF_LOC1 + 4) &= 0x7FFF;
		}
		if (value & 8) {
			R(nds, W_TXBUF_LOC1 + 8) &= 0x7FFF;
		}
		if (value & 0x80) {
			R(nds, W_TXBUF_REPLY1) &= 0x7FFF;
		}
		return;
	case W_TXBUF_LOC1:
	case W_TXBUF_LOC1 + 4:
	case W_TXBUF_LOC1 + 8:
		R(nds, offset) = value;
		startTransfer(nds, armTime(nds));
		return;
	case W_US_COMPARECNT:
		sync(nds, armTime(nds));
		R(nds, W_US_COMPARECNT) = value & 1;
		if (value & 2) {
			beacon(nds, true, armTime(nds));
		}
		reschedule(nds);
		return;
	case W_US_COMPARE0:
		R(nds, W_US_COMPARE0) = value & 0xFC00;
		return;
	case W_US_COUNT0:
	case W_US_COUNT0 + 2:
	case W_US_COUNT0 + 4:
	case W_US_COUNT0 + 6: {
		sync(nds, armTime(nds));
		int const shift = 8 * (int) (offset - W_US_COUNT0);
		w->us = (w->us & ~((uint64_t) 0xFFFF << shift)) | (uint64_t) value << shift;
		w->ms = w->us >> 10;
		reschedule(nds);
		return;
	}
	case W_CONTENTFREE:
		R(nds, W_CONTENTFREE) = value;
		w->contentFreeTime = armTime(nds);
		return;
	case W_BEACON_COUNT:
	case W_PRE_BEACON:
		sync(nds, armTime(nds));
		R(nds, offset) = value;
		reschedule(nds);
		return;
	case W_BB_CNT:
		R(nds, W_BB_CNT) = value;
		basebandTransfer(nds, value);
		return;
	case W_RF_DATA2:
		R(nds, W_RF_DATA2) = value;
		rfTransfer(nds);
		return;
	default:
		w->reg[offset >> 1] = value;
		return;
	}
}

// The chip's 32K (seen twice, at 4800000h and 4808000h): registers at 0000h-0FFFh (mirrored up to
// 3FFFh), the RAM at 4000h-5FFFh. It is a 16-bit device: a word is two halfwords, a byte read takes
// its half of one, and byte writes do nothing.
static uint16_t read16(struct NDS* nds, uint32_t offset) {
	if (offset < 0x4000) {
		uint16_t const value = readRegister(nds, offset & 0xFFE);
		logAccess(nds, 'r', offset & 0xFFE, value);
		return value;
	}
	return offset < 0x6000 ? ram16(nds, offset) : 0xFFFF;
}

static void write16(struct NDS* nds, uint32_t offset, uint16_t value) {
	if (offset < 0x4000) {
		logAccess(nds, 'w', offset & 0xFFE, value);
		writeRegister(nds, offset & 0xFFE, value);
	} else if (offset < 0x6000) {
		ramPut16(nds, offset, value);
	}
}

uint32_t wifiRead(struct NDS* nds, uint32_t address, int size) {
	uint32_t const o = address & 0x7FFE;
	if (size == 4) {
		return read16(nds, o) | (uint32_t) read16(nds, o + 2) << 16;
	}
	uint16_t const value = read16(nds, o);
	return size == 1 ? (address & 1 ? value >> 8 : value & 0xFFu) : value;
}

void wifiWrite(struct NDS* nds, uint32_t address, uint32_t value, int size) {
	uint32_t const o = address & 0x7FFE;
	if (size == 4) {
		write16(nds, o, (uint16_t) value);
		write16(nds, o + 2, (uint16_t) (value >> 16));
	} else if (size == 2) {
		write16(nds, o, (uint16_t) value);
	}
}
