/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 * Licensed under the GNU General Public License, version 2 or (at your option) any later version: see LICENSE. */
#include "dsi.h"
#include "online.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// The DSi's own wifi: an Atheros AR6013 (AR6002 on the first consoles) on a second SD controller at 4004A00h ("DSi SDIO", "DSi Atheros
// Wifi"). It is a computer of its own, whose firmware the DSi's launcher uploads before it starts a
// title, and titles talk to that firmware: commands ("WMI") and nearly bare Ethernet packets go into
// a mailbox, and events and packets come out of it. That conversation is what is emulated here, not the
// chip's processor. Its network is the online access point (online.c); without one, scans find nothing.
//
// A message is a 6-byte header (the endpoint, flags, the body's length, two more bytes) and its body,
// padded to 80h bytes. Endpoint 0 carries the start of the conversation (services and their endpoints),
// 1 commands and events, 2 to 5 packets.

enum {
	IN_ROOM = 0x800,
	OUT_ROOM = 0x8000,
	BLOCK = 0x80,
	EEPROM_SIZE = 0x300,
	// Where the firmware keeps its variables for the host, and the EEPROM's copy.
	HOST_AREA_6002 = 0x500400,
	HOST_AREA_6013 = 0x520000,
	BOARD_DATA_6002 = 0x52DC00,
	BOARD_DATA_6013 = 0x53FC00,
};

enum { PHASE_LOADER, PHASE_SERVICES, PHASE_RUNNING };

enum {
	EVENT_READY = 0x1001,
	EVENT_CONNECT = 0x1002,
	EVENT_DISCONNECT = 0x1003,
	EVENT_NETWORK = 0x1004,
	EVENT_ERROR = 0x1005,
	EVENT_REGION = 0x1006,
	EVENT_SCAN_DONE = 0x100A,
	EVENT_EXTENSION = 0x1010,
};

enum { DISCONNECT_NO_NETWORK = 1, DISCONNECT_LOST = 2, DISCONNECT_ASKED = 3 };

struct DsiWifi {
	struct Sdmmc host;
	// When the controller's next step, the messages waiting, a scan's network and end, and a
	// connection's answer are due (INT64_MAX: none).
	int64_t hostWhen, outWhen, networkWhen, scanWhen, connectWhen, beaconWhen;
	// The CMD53 under way: its argument, its address and the bytes left.
	uint32_t transfer, transferAddress, transferLeft;
	// Function 0's registers that keep what is written, and function 1's (400h-4FFh).
	uint8_t common[0x20];
	uint8_t blockSize1[2];
	uint8_t control[0x100];
	uint8_t eeprom[EEPROM_SIZE];
	uint8_t phase;
	uint8_t connected;
	// What the title asked for: which networks it wants to hear of, the names it probes for (a flag
	// of 1 for that name, 2 for any), whether its channels reach the access point's.
	uint8_t filter, onChannel;
	struct {
		uint8_t flag, length, name[32];
	} probe[16];
	uint8_t wanted[33], wantedLength, wantedOpen;
	// The message coming in, and those going out: all of them, and how many bytes the title can see.
	uint32_t inCount;
	uint8_t in[IN_ROOM];
	uint32_t outHead, outCount, outSeen;
	uint8_t last;
	uint8_t out[OUT_ROOM];
};

// It lives beside the machine, as the DSP does (dsidsp.c), so the machine's structs and every state's
// layout are as they were; states hold it in a section of their own once a title has used it.
static struct {
	const struct NDS* nds;
	struct DsiWifi* wifi;
} owners[8];

#define TRACE(...) \
	do { \
		if (ndsDebug.wifiLog) { \
			fprintf(stderr, "dsiwifi: " __VA_ARGS__); \
		} \
	} while (0)

// Console time (2 x 33.513982 MHz).
static int64_t us(int64_t n) {
	return (n * 16756991 + 250000 - 1) / 250000;
}

static struct DsiWifi* find(const struct NDS* nds) {
	for (size_t i = 0; i < sizeof(owners) / sizeof(owners[0]); ++i) {
		if (owners[i].nds == nds) {
			return owners[i].wifi;
		}
	}
	return NULL;
}

void dsiWifiDestroy(struct NDS* nds) {
	for (size_t i = 0; i < sizeof(owners) / sizeof(owners[0]); ++i) {
		if (owners[i].nds == nds) {
			free(owners[i].wifi);
			owners[i].nds = NULL;
			owners[i].wifi = NULL;
		}
	}
}

// The board's kind is in the firmware chip.
static bool older(const struct NDS* nds) {
	return nds->dsi->firmware[0x1FD] == 1;
}

static uint16_t le16(const uint8_t* p) {
	return (uint16_t) (p[0] | p[1] << 8);
}

static uint32_t le32(const uint8_t* p) {
	return p[0] | (uint32_t) p[1] << 8 | (uint32_t) p[2] << 16 | (uint32_t) p[3] << 24;
}

static void put16(uint8_t* p, uint32_t v) {
	p[0] = (uint8_t) v;
	p[1] = (uint8_t) (v >> 8);
}

static void put32(uint8_t* p, uint32_t v) {
	put16(p, v);
	put16(p + 2, v >> 16);
}

// ---- Time

static void schedule(struct NDS* nds, const struct DsiWifi* w) {
	int64_t const times[] = { w->hostWhen, w->outWhen, w->networkWhen, w->scanWhen, w->connectWhen, w->beaconWhen };
	int64_t next = INT64_MAX;
	for (size_t i = 0; i < sizeof(times) / sizeof(times[0]); ++i) {
		next = times[i] < next ? times[i] : next;
	}
	if (next == INT64_MAX) {
		ndsUnschedule(nds, EV_DSIWIFI);
	} else {
		ndsSchedule(nds, EV_DSIWIFI, next);
	}
}

// ---- Interrupts

// Function 1's interrupt status: a message waiting (bit 0), and a counter that isn't zero (bit 4).
static uint8_t counters(const struct DsiWifi* w) {
	uint8_t bits = 0;
	for (int i = 0; i < 8; ++i) {
		bits |= (uint8_t) ((w->control[0x20 + i] != 0) << i);
	}
	return bits;
}

static uint8_t status(const struct DsiWifi* w) {
	return (uint8_t) ((w->outSeen > 0) | ((counters(w) & w->control[0x1B]) != 0) << 4);
}

static bool asking(const struct DsiWifi* w) {
	return (status(w) & w->control[0x18]) && (w->common[4] & 3) == 3;
}

bool dsiWifiAsking(const struct NDS* nds) {
	const struct DsiWifi* const w = find(nds);
	return w && asking(w);
}

static void line(struct NDS* nds, struct DsiWifi* w) {
	sdmmcCardIrq(nds, &w->host, asking(w), w->host.cardIrqMask);
}

// ---- Messages to the title

static uint32_t roomLeft(const struct DsiWifi* w) {
	return OUT_ROOM - w->outCount;
}

static void outByte(struct DsiWifi* w, uint8_t b) {
	w->out[(w->outHead + w->outCount++) % OUT_ROOM] = b;
}

// Queues a message; the title sees it a moment later.
static void send(struct NDS* nds, struct DsiWifi* w, uint8_t endpoint, uint8_t flags, uint8_t trailer, const uint8_t* body, size_t size) {
	size_t const whole = (6 + size + BLOCK - 1) & ~(size_t) (BLOCK - 1);
	if (whole > roomLeft(w)) {
		TRACE("no room for a message of %zu bytes\n", size);
		return;
	}
	uint8_t const header[6] = { endpoint, flags, (uint8_t) size, (uint8_t) (size >> 8), trailer, 0 };
	for (size_t i = 0; i < whole; ++i) {
		outByte(w, i < 6 ? header[i] : i - 6 < size ? body[i - 6] : 0);
	}
	if (w->outWhen == INT64_MAX) {
		w->outWhen = nds->now + us(100);
		schedule(nds, w);
	}
}

static void event(struct NDS* nds, struct DsiWifi* w, uint16_t id, const uint8_t* data, size_t size) {
	uint8_t body[2 + 512];
	if (size > sizeof(body) - 2) {
		return;
	}
	TRACE("event %04x, %zu bytes\n", id, size);
	put16(body, id);
	memcpy(body + 2, data, size);
	send(nds, w, 1, 0, 0, body, 2 + size);
}

// A command or packet that asked for it is acknowledged: its endpoint gets its credit back.
static void acknowledge(struct NDS* nds, struct DsiWifi* w, uint8_t endpoint) {
	uint8_t const list[4] = { 1, 2, endpoint, 1 };
	send(nds, w, 0, 2, sizeof(list), list, sizeof(list));
}

// The firmware's first message: how many credits of what size, and how many endpoints, there are.
static void firmwareStarted(struct NDS* nds, struct DsiWifi* w) {
	static uint8_t const ready[8] = { 1, 0, 0x0A, 0x00, 0x08, 0x06, 0x16, 0x00 };
	w->phase = PHASE_SERVICES;
	w->outHead = w->outCount = w->outSeen = 0;
	send(nds, w, 0, 0, 0, ready, sizeof(ready));
}

// ---- The network

static void disconnected(struct NDS* nds, struct DsiWifi* w, uint8_t reason) {
	uint8_t data[11] = { 0 };
	uint8_t body[256];
	put16(data, reason == DISCONNECT_NO_NETWORK ? 0 : 3);
	onlineNetwork(nds, data + 2, body);
	data[8] = reason;
	w->connected = 0;
	event(nds, w, EVENT_DISCONNECT, data, sizeof(data));
}

// Whether the title wants to hear of the access point ("WMI_SET_BSS_FILTER_CMD").
static bool wanted(const struct DsiWifi* w, const char* name) {
	size_t const length = strlen(name);
	bool probed = false;
	for (int i = 0; i < 16; ++i) {
		probed = probed || w->probe[i].flag == 2
		    || (w->probe[i].flag == 1 && w->probe[i].length == length && !memcmp(w->probe[i].name, name, length));
	}
	bool const profile = w->wantedLength == length && !memcmp(w->wanted, name, length);
	switch (w->filter) {
	case 0:
		return false;
	case 2:
		return profile;
	case 3:
		return !profile;
	case 4:
		return w->connected;
	case 5:
		return !w->connected;
	case 6:
		return probed;
	default:
		return true;
	}
}

// The access point is heard on its own channel and those beside it, as radios are.
static bool heardOn(uint32_t mhz) {
	return mhz >= ONLINE_MHZ - 5 && mhz <= ONLINE_MHZ + 5;
}

static void network(struct NDS* nds, struct DsiWifi* w) {
	uint8_t data[16 + 256];
	size_t const size = onlineNetwork(nds, data + 6, data + 16);
	if (!size || !w->onChannel || !wanted(w, ONLINE_SSID)) {
		TRACE("nothing to report: network %zu, channel %d, filter %d\n", size, w->onChannel, w->filter);
		return;
	}
	put16(data, ONLINE_MHZ);
	// A beacon, 45 dB over the noise: -50 dBm.
	data[2] = 1;
	data[3] = 45;
	put16(data + 4, (uint32_t) (45 - 95));
	put32(data + 12, 0);
	event(nds, w, EVENT_NETWORK, data, 16 + size);
}

static void connectNow(struct NDS* nds, struct DsiWifi* w) {
	uint8_t data[20 + 64] = { 0 };
	uint8_t body[256];
	size_t const size = onlineNetwork(nds, data + 2, body);
	if (!size || !w->wantedOpen || w->wantedLength != strlen(ONLINE_SSID) || memcmp(w->wanted, ONLINE_SSID, w->wantedLength)) {
		TRACE("no network \"%.32s\"\n", (const char*) w->wanted);
		disconnected(nds, w, DISCONNECT_NO_NETWORK);
		return;
	}
	put16(data, ONLINE_MHZ);
	put16(data + 8, 100);
	put16(data + 10, 100);
	put32(data + 12, 1);
	// The association's request (capabilities, listen interval, the name, the rates) and response
	// (capabilities, status, number, the rates).
	static uint8_t const rates[4] = { 1, 2, 0x82, 0x84 };
	uint8_t* p = data + 19;
	uint8_t* const request = p;
	put16(p, 0x0021);
	put16(p + 2, 100);
	p[4] = 0;
	p[5] = w->wantedLength;
	memcpy(p + 6, w->wanted, w->wantedLength);
	p += 6 + w->wantedLength;
	memcpy(p, rates, 4);
	p += 4;
	data[17] = (uint8_t) (p - request);
	put16(p, 0x0021);
	put16(p + 2, 0);
	put16(p + 4, 0xC001);
	memcpy(p + 6, rates, 4);
	p += 10;
	data[18] = 10;
	w->connected = 1;
	TRACE("connected\n");
	event(nds, w, EVENT_CONNECT, data, (size_t) (p - data));
	if (w->beaconWhen == INT64_MAX) {
		w->beaconWhen = nds->now + us(102400);
	}
}

bool dsiWifiRoom(const struct NDS* nds) {
	const struct DsiWifi* const w = find(nds);
	return w && roomLeft(w) >= 4 * IN_ROOM;
}

void dsiWifiDeliver(struct NDS* nds, const uint8_t* to, const uint8_t* from, uint16_t type, const uint8_t* data, size_t size) {
	struct DsiWifi* const w = find(nds);
	uint8_t body[IN_ROOM];
	if (!w || w->phase != PHASE_RUNNING || !w->connected || size + 24 > sizeof(body)) {
		return;
	}
	body[0] = 45;
	body[1] = 0;
	memcpy(body + 2, to, 6);
	memcpy(body + 8, from, 6);
	body[14] = (uint8_t) ((size + 8) >> 8);
	body[15] = (uint8_t) (size + 8);
	static uint8_t const llc[6] = { 0xAA, 0xAA, 0x03, 0, 0, 0 };
	memcpy(body + 16, llc, 6);
	body[22] = (uint8_t) (type >> 8);
	body[23] = (uint8_t) type;
	memcpy(body + 24, data, size);
	TRACE("packet %04x for the title, %zu bytes\n", type, size);
	send(nds, w, 2, 0, 0, body, 24 + size);
}

static void packet(struct NDS* nds, struct DsiWifi* w, const uint8_t* p, size_t size) {
	// Bits 0-1 of the second byte: 2 for an empty one, sent between changes of key.
	if (!w->connected || size < 24 || (p[1] & 3)) {
		return;
	}
	size_t const length = (size_t) p[14] << 8 | p[15];
	static uint8_t const llc[6] = { 0xAA, 0xAA, 0x03, 0, 0, 0 };
	if (length < 8 || length > size - 16 || memcmp(p + 16, llc, 6)) {
		return;
	}
	uint16_t const type = (uint16_t) (p[22] << 8 | p[23]);
	TRACE("packet %04x from the title, %zu bytes\n", type, length - 8);
	onlineEthernet(nds, p + 8, type, p + 24, length - 8);
}

// ---- The firmware's commands

static void services(struct NDS* nds, struct DsiWifi* w, const uint8_t* p, size_t size) {
	int const what = size >= 2 ? le16(p) : -1;
	TRACE("service message %d\n", what);
	if (what == 2 && size >= 4) {
		// A service gets an endpoint: 100h (commands) 1, 101h-104h (packets by priority) 2-5.
		uint16_t const service = le16(p + 2);
		bool const known = service >= 0x100 && service <= 0x104;
		uint8_t reply[10] = { 3, 0 };
		put16(reply + 2, service);
		reply[4] = known ? 0 : 1;
		reply[5] = (uint8_t) (known ? (service & 0xFF) + 1 : 0);
		put16(reply + 6, service == 0x100 ? 0x602 : 0x600);
		send(nds, w, 0, 0, 0, reply, sizeof(reply));
	} else if (what == 4) {
		w->phase = PHASE_RUNNING;
		uint8_t ready[12] = { 0 };
		memcpy(ready, nds->dsi->firmware + 0x36, 6);
		ready[6] = 2;
		put32(ready + 8, older(nds) ? 0x2100007B : 0x2300006C);
		event(nds, w, EVENT_READY, ready, sizeof(ready));
		uint8_t region[4];
		put32(region, 0x80000000u | (le16(w->eeprom + 8) & 0xFFF));
		event(nds, w, EVENT_REGION, region, sizeof(region));
	}
}

static void wmi(struct NDS* nds, struct DsiWifi* w, const uint8_t* p, size_t size) {
	if (size < 2) {
		return;
	}
	uint16_t const id = le16(p);
	p += 2;
	size -= 2;
	if (ndsDebug.wifiLog) {
		fprintf(stderr, "dsiwifi: command %04x, %zu bytes:", id, size);
		for (size_t i = 0; i < size && i < 56; ++i) {
			fprintf(stderr, " %02x", p[i]);
		}
		fprintf(stderr, "\n");
	}
	switch (id) {
	case 0x0001: {
		if (size < 0x34) {
			break;
		}
		// An open infrastructure network is all there is.
		w->wantedOpen = p[0] == 1 && p[1] == 1 && p[2] == 1 && p[3] <= 1 && p[5] <= 1;
		w->wantedLength = p[7] <= 32 ? p[7] : 32;
		memset(w->wanted, 0, sizeof(w->wanted));
		memcpy(w->wanted, p + 8, w->wantedLength);
		w->connected = 0;
		w->connectWhen = nds->now + us(50000);
		schedule(nds, w);
		break;
	}
	case 0x0002:
		w->connected = 0;
		w->connectWhen = nds->now + us(50000);
		schedule(nds, w);
		break;
	case 0x0003:
		w->connectWhen = INT64_MAX;
		schedule(nds, w);
		disconnected(nds, w, DISCONNECT_ASKED);
		break;
	case 0x0007: {
		// A scan stays on each channel for a while, and ends with its event.
		uint32_t dwell = size >= 12 ? le32(p + 8) : 0;
		dwell = dwell < 20 ? 20 : dwell > 400 ? 400 : dwell;
		int const channels = size >= 18 ? p[17] : 0;
		if (channels) {
			w->onChannel = 0;
			for (int i = 0; i < channels && 18 + (size_t) i * 2 + 2 <= size; ++i) {
				w->onChannel |= heardOn(le16(p + 18 + i * 2));
			}
		}
		w->networkWhen = nds->now + us(dwell * 2500);
		w->scanWhen = nds->now + us(dwell * 5000);
		schedule(nds, w);
		break;
	}
	case 0x0009:
		if (size >= 1) {
			w->filter = p[0];
		}
		break;
	case 0x000A:
		if (size >= 3 && p[0] < 16) {
			uint8_t const length = p[2] <= 32 ? p[2] : 32;
			w->probe[p[0]].flag = p[1];
			w->probe[p[0]].length = length;
			memset(w->probe[p[0]].name, 0, 32);
			memcpy(w->probe[p[0]].name, p + 3, size - 3 < length ? size - 3 : length);
		}
		break;
	case 0x000E: {
		uint8_t list[2 + 11 * 2 + 2] = { 0, 11 };
		for (int i = 0; i < 11; ++i) {
			put16(list + 2 + i * 2, (uint32_t) (2412 + 5 * i));
		}
		event(nds, w, id, list, sizeof(list));
		break;
	}
	case 0x0011: {
		int const channels = size >= 4 ? p[3] : 0;
		w->onChannel = channels == 0;
		bool allowed = true;
		for (int i = 0; i < channels && 4 + (size_t) i * 2 + 2 <= size; ++i) {
			uint16_t const mhz = le16(p + 4 + i * 2);
			w->onChannel |= heardOn(mhz);
			allowed = allowed && mhz <= 2462;
		}
		if (!allowed) {
			// Channels 12 to 14 aren't this region's.
			uint8_t const error[4] = { 0x11, 0, 1, 0 };
			event(nds, w, EVENT_ERROR, error, sizeof(error));
		}
		break;
	}
	case 0x001C: {
		uint8_t const power = 18;
		event(nds, w, id, &power, 1);
		break;
	}
	case 0x002E:
		// The title asks whether the firmware is still there.
		if (size >= 12 && le32(p) == 0x2008) {
			uint8_t reply[12];
			put32(reply, 0x3007);
			memcpy(reply + 4, p + 4, 8);
			event(nds, w, EVENT_EXTENSION, reply, sizeof(reply));
		}
		break;
	case 0x0035: {
		uint8_t const rates[2] = { 0xFF, 0x0F };
		event(nds, w, id, rates, sizeof(rates));
		break;
	}
	case 0x003E: {
		uint8_t const keepAlive[5] = { 0 };
		event(nds, w, id, keepAlive, sizeof(keepAlive));
		break;
	}
	case 0xF001: {
		uint8_t const automatic = 0xFF;
		event(nds, w, id, &automatic, 1);
		break;
	}
	case 0xF006: {
		uint8_t const none[4] = { 0 };
		event(nds, w, 0x1019, none, sizeof(none));
		break;
	}
	default:
		// The rest tunes a radio there isn't.
		break;
	}
}

// ---- The chip's memory, through the window or the boot loader

static uint32_t memoryRead(const struct NDS* nds, const struct DsiWifi* w, uint32_t address) {
	uint32_t const board = older(nds) ? BOARD_DATA_6002 : BOARD_DATA_6013;
	uint32_t const host = older(nds) ? HOST_AREA_6002 : HOST_AREA_6013;
	address &= 0x0FFFFFFC;
	if (address >= board && address < board + EEPROM_SIZE) {
		return le32(w->eeprom + (address - board));
	}
	if (address == host + 0x54) {
		return board;
	}
	if (address == host + 0x58) {
		return w->phase != PHASE_LOADER;
	}
	switch (address) {
	case 0x40C0:
		// Why it last reset.
		return 2;
	case 0x40EC:
		return older(nds) ? 0x02000001 : 0x0D000000;
	}
	return 0;
}

static void memoryWrite(struct NDS* nds, struct DsiWifi* w, uint32_t address, uint32_t value) {
	(void) nds;
	TRACE("chip memory %08x = %08x\n", address, value);
	if ((address & 0x0FFFFFFC) == 0x4000 && (value & 0x100)) {
		// The chip's reset: the boot loader waits for a firmware.
		w->phase = PHASE_LOADER;
		w->connected = 0;
		w->inCount = 0;
		w->outHead = w->outCount = w->outSeen = 0;
		w->outWhen = w->networkWhen = w->scanWhen = w->connectWhen = w->beaconWhen = INT64_MAX;
	}
}

static void answer32(struct DsiWifi* w, uint32_t value) {
	if (roomLeft(w) >= 4) {
		for (int i = 0; i < 4; ++i) {
			outByte(w, (uint8_t) (value >> (8 * i)));
		}
		w->outSeen = w->outCount;
	}
}

// The boot loader's commands ("BMI"): the firmware uploaded isn't kept, as what it does is here.
static void loader(struct NDS* nds, struct DsiWifi* w) {
	const uint8_t* const p = w->in;
	uint32_t const id = w->inCount >= 4 ? le32(p) : 0;
	uint32_t const a = w->inCount >= 8 ? le32(p + 4) : 0, b = w->inCount >= 12 ? le32(p + 8) : 0;
	TRACE("loader command %u: %08x %08x\n", id, a, b);
	switch (id) {
	case 0x01:
		firmwareStarted(nds, w);
		break;
	case 0x02:
		for (uint32_t i = 0; i < b && i < 0x200 && roomLeft(w); ++i) {
			outByte(w, (uint8_t) (memoryRead(nds, w, a + i) >> (8 * ((a + i) & 3))));
		}
		w->outSeen = w->outCount;
		break;
	case 0x04:
		answer32(w, 0);
		break;
	case 0x06:
		answer32(w, memoryRead(nds, w, a));
		break;
	case 0x07:
		memoryWrite(nds, w, a, b);
		break;
	case 0x08:
		answer32(w, 0xFFFFFFFF);
		answer32(w, 12);
		answer32(w, older(nds) ? 0x20000188 : 0x23000024);
		answer32(w, 2);
		break;
	}
}

// The last byte of a mailbox ends a message.
static void messageIn(struct NDS* nds, struct DsiWifi* w) {
	if (w->phase == PHASE_LOADER) {
		loader(nds, w);
	} else if (w->inCount >= 6) {
		uint8_t const endpoint = w->in[0];
		bool const ask = w->in[1] & 1;
		size_t size = le16(w->in + 2);
		size = size < w->inCount - 6 ? size : w->inCount - 6;
		if (endpoint == 0) {
			services(nds, w, w->in + 6, size);
		} else if (w->phase == PHASE_RUNNING && endpoint == 1) {
			wmi(nds, w, w->in + 6, size);
		} else if (w->phase == PHASE_RUNNING && endpoint <= 5) {
			packet(nds, w, w->in + 6, size);
		}
		if (ask && endpoint) {
			acknowledge(nds, w, endpoint);
		}
	}
	w->inCount = 0;
}

// ---- SDIO

static uint8_t const cis0[0x45] = {
	0x01, 0x03, 0xD9, 0x01, 0xFF, 0x20, 0x04, 0x71, 0x02, 0x00, 0x02, 0x21, 0x02, 0x0C, 0x00, 0x22, 0x04, 0x00, 0x00, 0x08, 0x32,
	0x1A, 0x05, 0x01, 0x01, 0x00, 0x02, 0x07, 0x1B, 0x08, 0xC1, 0x41, 0x30, 0x30, 0xFF, 0xFF, 0x32, 0x00, 0x14, 0x00,
	0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF,
	0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF,
};
static uint8_t const cis1[0x41] = {
	0x20, 0x04, 0x71, 0x02, 0x00, 0x02, 0x21, 0x02, 0x0C, 0x00, 0x22, 0x2A, 0x01, 0x01, 0x11, 0x00, 0x00, 0x00, 0x00,
	0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x08, 0x00, 0x00, 0xFF, 0x80, 0x00, 0x00, 0x00, 0x00, 0x01, 0x0A,
	0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0x00, 0x01, 0x00, 0x01, 0x00, 0x01,
	0x80, 0x01, 0x06, 0x81, 0x01, 0x07, 0x82, 0x01, 0xDF, 0xFF, 0x01,
};

static uint8_t commonRead(const struct NDS* nds, const struct DsiWifi* w, uint32_t a) {
	if (a >= 0x1000 && a < 0x3000) {
		uint32_t const at = a & 0xFF;
		// The chip's model is in both tables: 0200h for the AR6002, 0201h for the AR6013.
		if (at == ((a & 0x100) ? 4u : 9u)) {
			return older(nds) ? 0 : 1;
		}
		return a & 0x100 ? (at < sizeof(cis1) ? cis1[at] : 0) : at < sizeof(cis0) ? cis0[at] : 0;
	}
	switch (a) {
	case 0x00:
		return 0x11;
	case 0x03:
		// Ready as soon as enabled.
		return w->common[2];
	case 0x05:
		return (status(w) & w->control[0x18]) ? 2 : 0;
	case 0x08:
		return 0x17;
	case 0x0A:
		return 0x10;
	case 0x10A:
		return 0x11;
	case 0x110:
	case 0x111:
		return w->blockSize1[a & 1];
	}
	return a < sizeof(w->common) ? w->common[a] : 0;
}

static void commonWrite(struct NDS* nds, struct DsiWifi* w, uint32_t a, uint8_t v) {
	switch (a) {
	case 0x02:
	case 0x04:
	case 0x07:
	case 0x10:
	case 0x11:
	case 0x12:
		w->common[a] = v;
		line(nds, w);
		break;
	case 0x06:
		if (v & 8) {
			w->common[4] = 0;
			line(nds, w);
		}
		break;
	case 0x110:
	case 0x111:
		w->blockSize1[a & 1] = v;
		break;
	}
}

// Mailbox 0, at 0 and in two larger windows; the last byte of each ends a message.
static bool mailbox(uint32_t a, bool* end) {
	*end = a == 0xFF || a == 0xFFF || a == 0x3FFF;
	return a < 0x100 || (a >= 0x800 && a < 0x1000) || (a >= 0x2800 && a < 0x4000);
}

static uint8_t chipRead(struct NDS* nds, struct DsiWifi* w, uint32_t a) {
	bool end;
	if (mailbox(a, &end)) {
		// An empty one repeats its last byte.
		if (w->outSeen) {
			w->last = w->out[w->outHead];
			w->outHead = (w->outHead + 1) % OUT_ROOM;
			--w->outCount;
			if (!--w->outSeen) {
				line(nds, w);
			}
		}
		return w->last;
	}
	if (a >= 0x600 && a < 0x800) {
		return commonRead(nds, w, 0x1000 + (a - 0x600));
	}
	if (a < 0x400 || a >= 0x500) {
		return 0;
	}
	uint8_t const r = (uint8_t) a;
	switch (r) {
	case 0x00:
		return status(w);
	case 0x03:
		return counters(w);
	case 0x04:
		return w->outSeen ? 0x11 : 0;
	case 0x05:
		return w->outSeen >= 4;
	case 0x08:
	case 0x09:
	case 0x0A:
	case 0x0B:
		return w->outSeen > r - 8u ? w->out[(w->outHead + (r - 8u)) % OUT_ROOM] : 0;
	case 0x50:
		// The boot loader's credits: it can always take a command.
		return w->phase == PHASE_LOADER;
	case 0x70:
		// On.
		return 1;
	}
	if (r >= 0x40 && r < 0x60 && !(r & 3)) {
		uint8_t* const count = &w->control[0x20 + (r - 0x40) / 4];
		uint8_t const was = *count;
		*count = (uint8_t) (was - (was != 0));
		line(nds, w);
		return was;
	}
	return w->control[r];
}

static void chipWrite(struct NDS* nds, struct DsiWifi* w, uint32_t a, uint8_t v) {
	bool end;
	if (mailbox(a, &end)) {
		if (w->inCount < IN_ROOM) {
			w->in[w->inCount++] = v;
		}
		if (end) {
			messageIn(nds, w);
			line(nds, w);
		}
		return;
	}
	if (a < 0x400 || a >= 0x500) {
		return;
	}
	uint8_t const r = (uint8_t) a;
	if (r == 0x01 || r == 0x02) {
		// Acknowledged.
		w->control[r] &= (uint8_t) ~v;
	} else if ((r >= 0x18 && r < 0x1C) || (r >= 0x20 && r < 0x28) || (r >= 0x60 && r < 0x6B) || (r >= 0x74 && r < 0x80)) {
		w->control[r] = v;
		// The window works when an address's low byte is written: 478h writes, 47Ch reads.
		if (r == 0x78) {
			memoryWrite(nds, w, le32(w->control + 0x78), le32(w->control + 0x74));
		} else if (r == 0x7C) {
			put32(w->control + 0x74, memoryRead(nds, w, le32(w->control + 0x7C)));
		}
	} else if (r >= 0x40 && r < 0x60 && !(r & 3)) {
		uint8_t* const count = &w->control[0x20 + (r - 0x40) / 4];
		*count = (uint8_t) (*count - (*count != 0));
	}
	line(nds, w);
}

static uint8_t read8(struct NDS* nds, struct DsiWifi* w, uint32_t function, uint32_t a) {
	return function == 0 ? commonRead(nds, w, a) : function == 1 ? chipRead(nds, w, a) : 0;
}

static void write8(struct NDS* nds, struct DsiWifi* w, uint32_t function, uint32_t a, uint8_t v) {
	if (function == 0) {
		commonWrite(nds, w, a, v);
	} else if (function == 1) {
		chipWrite(nds, w, a, v);
	}
}

// ---- The controller's side

static struct DsiWifi* make(struct NDS* nds) {
	struct DsiWifi* w = find(nds);
	for (size_t i = 0; !w && i < sizeof(owners) / sizeof(owners[0]); ++i) {
		if (owners[i].nds) {
			continue;
		}
		w = calloc(1, sizeof(*w));
		if (!w) {
			return NULL;
		}
		owners[i].nds = nds;
		owners[i].wifi = w;
		sdmmcReset(&w->host);
		w->hostWhen = w->outWhen = w->networkWhen = w->scanWhen = w->connectWhen = w->beaconWhen = INT64_MAX;
		w->common[2] = 2;
		w->common[7] = 0x82;
		w->common[0x12] = 3;
		w->blockSize1[0] = BLOCK;
		w->filter = 1;
		w->onChannel = 1;
		// The board's EEPROM ("DSi Atheros Wifi I2C EEPROM"): its size, the country, the
		// console's address, a version, and a checksum that XORs it to FFFFh.
		uint8_t* const e = w->eeprom;
		put32(e, EEPROM_SIZE);
		put16(e + 8, older(nds) ? 0x8188 : 0x8348);
		memcpy(e + 0x0A, nds->dsi->firmware + 0x36, 6);
		put32(e + 0x10, 0x60000000);
		memset(e + 0x3C, 0xFF, 0x70);
		memset(e + 0x140, 0xFF, 8);
		uint16_t sum = 0xFFFF;
		for (int k = 0; k < EEPROM_SIZE; k += 2) {
			sum ^= le16(e + k);
		}
		put16(e + 4, sum);
		// The launcher has uploaded the firmware and started it.
		firmwareStarted(nds, w);
	}
	return w;
}

void dsiWifiArm(struct NDS* nds, int64_t when) {
	struct DsiWifi* const w = find(nds);
	w->hostWhen = when;
	schedule(nds, w);
}

uint32_t dsiWifiLeft(const struct NDS* nds) {
	return find(nds)->transferLeft;
}

bool dsiWifiCommand(struct NDS* nds, int index, uint32_t argument, uint32_t* answer) {
	struct DsiWifi* const w = find(nds);
	uint32_t const function = (argument >> 28) & 7, address = (argument >> 9) & 0x1FFFF;
	*answer = 0;
	switch (index) {
	case 3:
		*answer = 0x00010000;
		return true;
	case 5:
		// Ready, one function, no memory, 3.0 to 3.6 V and more.
		*answer = 0x90FFFF00;
		return true;
	case 7:
	case 12:
		return true;
	case 52: {
		uint8_t v = (uint8_t) argument;
		if (argument >> 31) {
			write8(nds, w, function, address, v);
		}
		if (!(argument >> 31) || (argument & (1u << 27))) {
			v = read8(nds, w, function, address);
		}
		TRACE("byte %s %u:%05x = %02x\n", argument >> 31 ? "write" : "read", function, address, v);
		// The command state (1), no errors.
		*answer = 0x1000 | v;
		return true;
	}
	case 53: {
		uint32_t const count = argument & 0x1FF;
		w->transfer = argument;
		w->transferAddress = address;
		w->transferLeft = (argument & (1u << 27)) ? count * (w->host.blockLength ? w->host.blockLength : BLOCK) : count ? count : 0x200;
		TRACE("%u bytes %s %u:%05x\n", w->transferLeft, argument >> 31 ? "to" : "from", function, address);
		*answer = 0x1000;
		return w->transferLeft != 0;
	}
	}
	return false;
}

int dsiWifiTake(struct NDS* nds, uint8_t* out, int length) {
	struct DsiWifi* const w = find(nds);
	uint32_t const function = (w->transfer >> 28) & 7;
	int n = 0;
	for (; n < length && w->transferLeft; ++n) {
		out[n] = read8(nds, w, function, w->transferAddress);
		--w->transferLeft;
		if (w->transfer & (1u << 26)) {
			w->transferAddress = (w->transferAddress + 1) & 0x1FFFF;
		}
	}
	return n;
}

void dsiWifiGive(struct NDS* nds, const uint8_t* data, int length) {
	struct DsiWifi* const w = find(nds);
	uint32_t const function = (w->transfer >> 28) & 7;
	for (int n = 0; n < length && w->transferLeft; ++n) {
		--w->transferLeft;
		uint32_t const at = w->transferAddress;
		if (w->transfer & (1u << 26)) {
			w->transferAddress = (at + 1) & 0x1FFFF;
		}
		write8(nds, w, function, at, data[n]);
	}
}

uint32_t dsiWifiRead(struct NDS* nds, uint32_t address, int size) {
	struct DsiWifi* const w = make(nds);
	return w ? sdmmcRead(nds, &w->host, address, size) : 0;
}

void dsiWifiWrite(struct NDS* nds, uint32_t address, uint32_t value, int size) {
	struct DsiWifi* const w = make(nds);
	if (w) {
		sdmmcWrite(nds, &w->host, address, value, size);
	}
}

bool dsiWifiDataRequest(const struct NDS* nds) {
	const struct DsiWifi* const w = find(nds);
	return w && sdmmcDataRequest(&w->host);
}

void dsiWifiEvent(struct NDS* nds, int64_t when) {
	struct DsiWifi* const w = nds->dsiMode ? find(nds) : NULL;
	if (!w) {
		return;
	}
	if (w->hostWhen <= when) {
		w->hostWhen = INT64_MAX;
		sdmmcEvent(nds, &w->host);
	}
	if (w->networkWhen <= when) {
		w->networkWhen = INT64_MAX;
		network(nds, w);
	}
	if (w->scanWhen <= when) {
		w->scanWhen = INT64_MAX;
		uint8_t const done[4] = { 0 };
		event(nds, w, EVENT_SCAN_DONE, done, sizeof(done));
	}
	if (w->connectWhen <= when) {
		w->connectWhen = INT64_MAX;
		connectNow(nds, w);
	}
	if (w->beaconWhen <= when) {
		// Once online play stops, the access point is gone.
		w->beaconWhen = w->connected ? when + us(102400) : INT64_MAX;
		if (w->connected && !onlineOn(nds)) {
			disconnected(nds, w, DISCONNECT_LOST);
			w->beaconWhen = INT64_MAX;
		}
	}
	if (w->outWhen <= when) {
		w->outWhen = INT64_MAX;
		w->outSeen = w->outCount;
		line(nds, w);
	}
	schedule(nds, w);
}

// ---- Save states

size_t dsiWifiStateRoom(void) {
	return sizeof(struct DsiWifi);
}

size_t dsiWifiStateSize(const struct NDS* nds) {
	return find(nds) ? sizeof(struct DsiWifi) : 0;
}

void dsiWifiStateSave(const struct NDS* nds, uint8_t* at) {
	memcpy(at, find(nds), sizeof(struct DsiWifi));
}

// A state without the section is from before a title used the chip, or before it was emulated.
void dsiWifiStateLoad(struct NDS* nds, const uint8_t* at) {
	if (!at) {
		dsiWifiDestroy(nds);
		ndsUnschedule(nds, EV_DSIWIFI);
		return;
	}
	struct DsiWifi* const w = make(nds);
	if (!w) {
		return;
	}
	memcpy(w, at, sizeof(*w));
	// Whatever a damaged state says, the queues stay within bounds.
	w->outHead %= OUT_ROOM;
	w->outCount = w->outCount <= OUT_ROOM ? w->outCount : 0;
	w->outSeen = w->outSeen <= w->outCount ? w->outSeen : w->outCount;
	w->inCount = w->inCount <= IN_ROOM ? w->inCount : 0;
	w->wantedLength = w->wantedLength <= 32 ? w->wantedLength : 32;
	struct Sdmmc* const sd = &w->host;
	if (sd->bufferLength < 0 || sd->bufferLength > 0x200 || sd->bufferPos < 0 || sd->bufferPos > 0x200) {
		sd->bufferLength = sd->bufferPos = 0;
	}
	schedule(nds, w);
}
