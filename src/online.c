/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 * Licensed under the GNU General Public License, version 2 or (at your option) any later version: see LICENSE. */

// Online play (online.h): an access point of the emulator's own and a small NAT behind it.
//
// The access point beacons ten times a second as "arqNDS" (open, 1 and 2 Mbit/s, channel 6), answers
// probes, authentication and association, and acknowledges each frame sent to it as the hardware
// would, 10 us after it. Its data frames carry Ethernet frames (LLC/SNAP), and behind it is a network
// of its own: the console gets the host's own address on its home network by DHCP, or 10.0.2.15 when
// the host has none, with a router and a DNS server that only it sees, and the access point answers
// ARP for every other address. DNS questions go to the chosen server (falling back to the host's own
// for names it doesn't know), UDP goes out through a host socket for each of the console's ports (so
// a peer that learns the address it comes from reaches it), on the same port of the host's where that
// is free, and TCP through a host connection for each of the console's: what the console sends is
// written to it, what comes back is sent on in segments the console's window takes, sent again from
// the first it hasn't acknowledged when it goes 0.4 s without.
//
// The access point's frames go on the air one after another, each heard (wifiHear) when it would
// be; the host's sockets are looked at every 2 ms of console time while any is open. Online, the
// console isn't repeatable (the network isn't), so states, movies and run-ahead are refused while on.

// memmem
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "dsi.h"
#include "nds.h"
#include "link.h"
#include "online.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// The firmware's three connection entries: [20h] * 8 (the user settings) less 400h. The DSi's are in
// its own, smaller chip; titles in DSi mode use these three too.
uint8_t* onlineSettings(struct NDS* nds) {
	if (nds->dsiMode) {
		uint8_t* const flash = nds->dsi->firmware;
		uint32_t const settings = (uint32_t) (flash[0x20] | flash[0x21] << 8) * 8;
		return flash + (settings >= 0x400 && settings <= SIZE_DSI_FIRMWARE ? settings - 0x400 : 0x1FA00);
	}
	uint32_t const user = (uint32_t) (nds->firmware[0x20] | nds->firmware[0x21] << 8) * 8;
	uint32_t const at = user >= 0x400 && user <= SIZE_FIRMWARE ? user - 0x400 : 0x3FA00;
	return nds->firmware + at;
}

#ifdef _WIN32

bool onlineStart(struct NDS* nds, const char* dns, char* error, size_t size) {
	(void) nds;
	(void) dns;
	snprintf(error, size, "Online play isn't in the Windows build yet");
	return false;
}

void onlineStop(struct NDS* nds) {
	(void) nds;
}

bool onlineOn(const struct NDS* nds) {
	(void) nds;
	return false;
}

void onlineSend(struct NDS* nds, const struct LinkFrame* f) {
	(void) nds;
	(void) f;
}

int64_t onlineNext(const struct NDS* nds) {
	(void) nds;
	return INT64_MAX;
}

void onlineStep(struct NDS* nds, int64_t when) {
	(void) nds;
	(void) when;
}

void onlineRebase(struct NDS* nds) {
	(void) nds;
}

size_t onlineNetwork(const struct NDS* nds, uint8_t mac[6], uint8_t* body) {
	(void) nds;
	(void) body;
	memset(mac, 0, 6);
	return 0;
}

void onlineEthernet(struct NDS* nds, const uint8_t* from, uint16_t type, const uint8_t* data, size_t size) {
	(void) nds;
	(void) from;
	(void) type;
	(void) data;
	(void) size;
}

#else

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#ifndef MSG_NOSIGNAL
#define MSG_NOSIGNAL 0
#endif

// Console time: 16756991 / 250000 of it to a microsecond (as wifi.c counts).
static int64_t us(int64_t n) {
	return (n * 16756991 + 250000 - 1) / 250000;
}

enum {
	OUT = 64,
	FRAME_BYTES = 1600,
	DNS_WAITS = 16,
	UDPS = 16,
	TCPS = 16,
	TCP_BUFFER = 16384,
	TCP_MSS = 1400,
	TCP_WINDOW = 16384,
};

// The addresses when the host's own can't be used (setAddresses).
enum { NET = 0x0A000200, NET_MASK = 0xFFFFFF00 };

static uint8_t const apMac[6] = { 0x02, 0xA7, 0x4E, 0x44, 0x53, 0x01 };
static uint8_t const broadcast[6] = { 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF };
static char const ssid[] = ONLINE_SSID;

enum { TCP_CONNECTING = 1, TCP_SYN_ACK, TCP_OPEN };

struct Out {
	int64_t ready;
	uint16_t length;
	uint8_t rate;
	uint8_t data[FRAME_BYTES];
};

static struct {
	bool on;
	struct NDS* nds;
	uint32_t dns, systemDns;
	// The console's network: its own address, the router's, the DNS server's.
	uint32_t console, router, names, mask;
	// Console time: when the access point's clock started, its next beacon, its next look at the
	// sockets, when the air is next free, the latest time known (what replies are ready at).
	int64_t base, nextBeacon, nextPoll, airFree, now;
	uint16_t seq, ipId;
	unsigned beacons;
	uint8_t station[6];
	bool haveStation;
	// The console is on the network through the DSi's own wifi chip.
	bool dsiChip;
	uint16_t lastSeq;
	bool haveLastSeq;
	struct Out out[OUT];
	int outHead, outCount;
	int dnsFd;
	struct DnsWait {
		bool used;
		uint8_t stage;
		uint16_t id, port;
		uint32_t asked;
		int64_t since;
		uint16_t length;
		uint8_t query[512];
	} dnsWaits[DNS_WAITS];
	struct Udp {
		int fd;
		uint16_t port;
		int64_t last;
	} udp[UDPS];
	struct Tcp {
		int fd;
		int state;
		uint16_t port, remotePort;
		uint32_t remote;
		uint32_t iss, sndUna, sndNxt, rcvNxt;
		uint16_t window, mss;
		bool hostEnded, finSent, consoleEnded;
		int64_t lastSent, since;
		uint32_t length;
		uint8_t buffer[TCP_BUFFER];
	} tcp[TCPS];
} ap = { .dnsFd = -1 };

#define TRACE(...) \
	do { \
		if (ndsDebug.wifiLog) { \
			fprintf(stderr, "online: " __VA_ARGS__); \
		} \
	} while (0)

static uint16_t get16(const uint8_t* p) {
	return (uint16_t) (p[0] << 8 | p[1]);
}

static uint32_t get32(const uint8_t* p) {
	return (uint32_t) p[0] << 24 | (uint32_t) p[1] << 16 | (uint32_t) p[2] << 8 | p[3];
}

static void put16(uint8_t* p, uint32_t v) {
	p[0] = (uint8_t) (v >> 8);
	p[1] = (uint8_t) v;
}

static void put32(uint8_t* p, uint32_t v) {
	p[0] = (uint8_t) (v >> 24);
	p[1] = (uint8_t) (v >> 16);
	p[2] = (uint8_t) (v >> 8);
	p[3] = (uint8_t) v;
}

static bool same(const uint8_t* a, const uint8_t* b) {
	return memcmp(a, b, 6) == 0;
}

// The Internet checksum over data, from sum.
static uint32_t sumOf(uint32_t sum, const uint8_t* data, size_t size) {
	for (size_t i = 0; i + 1 < size; i += 2) {
		sum += get16(data + i);
	}
	if (size & 1) {
		sum += (uint32_t) data[size - 1] << 8;
	}
	return sum;
}

static uint16_t fold(uint32_t sum) {
	while (sum >> 16) {
		sum = (sum & 0xFFFF) + (sum >> 16);
	}
	return (uint16_t) ~sum;
}

// The firmware's CRC16 from 0.
static uint16_t crc16(const uint8_t* data, size_t size) {
	uint16_t crc = 0;
	for (size_t i = 0; i < size; ++i) {
		crc ^= data[i];
		for (int bit = 0; bit < 8; ++bit) {
			crc = (crc & 1) ? (uint16_t) ((crc >> 1) ^ 0xA001) : (uint16_t) (crc >> 1);
		}
	}
	return crc;
}

// The access point in a connection entry: the one that has it already, else the first not set up,
// else the third. What it had of the console's Wi-Fi Connection ID (0EFh-0FDh) stays.
static void setUpEntry(struct NDS* nds) {
	uint8_t* const entries = onlineSettings(nds);
	int pick = -1;
	for (int i = 0; i < 3 && pick < 0; ++i) {
		uint8_t const* e = entries + i * 0x100;
		if (e[0xE7] != 0xFF && !memcmp(e + 0x40, ssid, sizeof(ssid))) {
			pick = i;
		}
	}
	for (int i = 0; i < 3 && pick < 0; ++i) {
		if (entries[i * 0x100 + 0xE7] == 0xFF) {
			pick = i;
		}
	}
	if (pick < 0) {
		pick = 2;
	}
	uint8_t* const e = entries + pick * 0x100;
	memset(e, 0, 0xEF);
	memcpy(e + 0x40, ssid, sizeof(ssid) - 1);
	e[0xEF] |= (uint8_t) (1u << pick);
	uint16_t const crc = crc16(e, 0xFE);
	e[0xFE] = (uint8_t) crc;
	e[0xFF] = (uint8_t) (crc >> 8);
}

static bool anyOpen(void);

// ---- Frames on the air

// The access point's radio channel (its beacons say so too).
enum { AP_CHANNEL = 6 };

static struct Out* frameStart(uint8_t type, uint8_t flags, const uint8_t* to, const uint8_t* from) {
	if (ap.outCount == OUT) {
		return NULL;
	}
	struct Out* const o = &ap.out[(ap.outHead + ap.outCount) % OUT];
	memset(o->data, 0, 24);
	o->data[0] = type;
	o->data[1] = flags;
	memcpy(o->data + 4, to, 6);
	memcpy(o->data + 10, apMac, 6);
	memcpy(o->data + 16, from, 6);
	o->length = 24;
	o->rate = 0x14;
	o->ready = ap.now;
	return o;
}

static void frameSend(struct Out* o) {
	(void) o;
	++ap.outCount;
}

static void put(struct Out* o, const void* data, size_t size) {
	if (o->length + size <= FRAME_BYTES) {
		memcpy(o->data + o->length, data, size);
		o->length = (uint16_t) (o->length + size);
	}
}

static void putByte(struct Out* o, uint8_t b) {
	put(o, &b, 1);
}

static void putLe16(struct Out* o, uint16_t v) {
	uint8_t b[2] = { (uint8_t) v, (uint8_t) (v >> 8) };
	put(o, b, 2);
}

// The beacon's and the probe response's body: time stamp, interval (100 TU), capabilities (ESS,
// short preamble), the SSID, the rates, the channel and, in a beacon, the TIM.
static void networkBody(struct Out* o, bool beacon) {
	o->length = 24 + 8;
	putLe16(o, 100);
	putLe16(o, 0x0021);
	putByte(o, 0);
	putByte(o, sizeof(ssid) - 1);
	put(o, ssid, sizeof(ssid) - 1);
	static uint8_t const rates[] = { 1, 2, 0x82, 0x84 }, channel[] = { 3, 1, AP_CHANNEL }, tim[] = { 5, 4, 0, 1, 0, 0 };
	put(o, rates, sizeof(rates));
	put(o, channel, sizeof(channel));
	if (beacon) {
		put(o, tim, sizeof(tim));
	}
}

// Frames go on the air in turn, each heard once its turn is within 2 ms. A beacon's or probe
// response's time stamp is the access point's clock as the frame starts.
static void toAir(struct NDS* nds, int64_t when) {
	static struct LinkFrame f;
	while (ap.outCount) {
		struct Out* const o = &ap.out[ap.outHead];
		int64_t at = o->ready > ap.airFree ? o->ready : ap.airFree;
		at = at > when ? at : when;
		if (at > when + us(2000)) {
			break;
		}
		f.start = at + us(192);
		f.end = f.start + us((int64_t) (o->length + 4) * 8 / (o->rate == 0x14 ? 2 : 1));
		f.rate = o->rate;
		f.length = o->length;
		f.aid = 0;
		f.from = LINK_PEERS;
		f.channel = AP_CHANNEL;
		memcpy(f.data, o->data, o->length);
		f.data[22] = (uint8_t) (ap.seq << 4);
		f.data[23] = (uint8_t) (ap.seq >> 4);
		ap.seq = (ap.seq + 1) & 0xFFF;
		uint8_t const kind = f.data[0];
		if ((kind == 0x80 || kind == 0x50) && f.length >= 32) {
			uint64_t const stamp = (uint64_t) ((f.start - ap.base) * 250000 / 16756991);
			for (int i = 0; i < 8; ++i) {
				f.data[24 + i] = (uint8_t) (stamp >> (8 * i));
			}
		}
		wifiHear(nds, &f);
		ap.airFree = f.end + us(50);
		ap.outHead = (ap.outHead + 1) % OUT;
		--ap.outCount;
	}
}

// ---- The network behind it

static void ethernetSend(uint16_t type, const uint8_t* data, size_t size, const uint8_t* to) {
	if (!ap.haveStation || size + 32 > FRAME_BYTES) {
		return;
	}
	if (ap.dsiChip) {
		dsiWifiDeliver(ap.nds, to, apMac, type, data, size);
		return;
	}
	struct Out* const o = frameStart(0x08, 0x02, to, apMac);
	if (!o) {
		return;
	}
	static uint8_t const llc[6] = { 0xAA, 0xAA, 0x03, 0, 0, 0 };
	put(o, llc, 6);
	uint8_t t[2];
	put16(t, type);
	put(o, t, 2);
	put(o, data, size);
	frameSend(o);
}

static void ipSend(uint32_t from, uint32_t to, uint8_t protocol, const uint8_t* data, size_t size) {
	static uint8_t packet[FRAME_BYTES];
	if (size + 20 > sizeof(packet) - 32) {
		return;
	}
	memset(packet, 0, 20);
	packet[0] = 0x45;
	put16(packet + 2, (uint32_t) (20 + size));
	put16(packet + 4, ap.ipId++);
	put16(packet + 6, 0x4000);
	packet[8] = 64;
	packet[9] = protocol;
	put32(packet + 12, from);
	put32(packet + 16, to);
	put16(packet + 10, fold(sumOf(0, packet, 20)));
	memcpy(packet + 20, data, size);
	ethernetSend(0x0800, packet, 20 + size, to == 0xFFFFFFFF ? broadcast : ap.station);
}

static uint32_t pseudoSum(uint32_t from, uint32_t to, uint8_t protocol, size_t size) {
	return (from >> 16) + (from & 0xFFFF) + (to >> 16) + (to & 0xFFFF) + protocol + (uint32_t) size;
}

static void udpSend(uint32_t from, uint16_t fromPort, uint32_t to, uint16_t toPort, const uint8_t* data, size_t size) {
	static uint8_t segment[FRAME_BYTES];
	if (size + 8 > sizeof(segment) - 60) {
		return;
	}
	put16(segment, fromPort);
	put16(segment + 2, toPort);
	put16(segment + 4, (uint32_t) (8 + size));
	put16(segment + 6, 0);
	memcpy(segment + 8, data, size);
	uint16_t sum = fold(sumOf(pseudoSum(from, to, 17, 8 + size), segment, 8 + size));
	put16(segment + 6, sum ? sum : 0xFFFF);
	ipSend(from, to, 17, segment, 8 + size);
}

// Whether an address is one of the console's network's own, which nothing is sent on to.
static bool ours(uint32_t a) {
	return a == ap.console || a == ap.router || a == ap.names;
}

// DHCP: an offer for a discover, an acknowledgement for a request or an inform, always the
// same address.
static void dhcp(const uint8_t* m, size_t size) {
	if (size < 240 || m[0] != 1 || get32(m + 236) != 0x63825363) {
		return;
	}
	int type = 0;
	for (size_t i = 240; i < size && m[i] != 255;) {
		if (m[i] == 0) {
			++i;
			continue;
		}
		if (i + 1 >= size || i + 2 + m[i + 1] > size) {
			break;
		}
		if (m[i] == 53 && m[i + 1] == 1) {
			type = m[i + 2];
		}
		i += 2 + m[i + 1];
	}
	int const reply = type == 1 ? 2 : type == 3 || type == 8 ? 5 : 0;
	TRACE("dhcp %d -> %d\n", type, reply);
	if (!reply) {
		return;
	}
	static uint8_t r[300];
	memset(r, 0, sizeof(r));
	r[0] = 2;
	r[1] = 1;
	r[2] = 6;
	memcpy(r + 4, m + 4, 4);
	memcpy(r + 10, m + 10, 2);
	if (type != 8) {
		put32(r + 16, ap.console);
	}
	put32(r + 20, ap.router);
	memcpy(r + 28, m + 28, 16);
	put32(r + 236, 0x63825363);
	uint8_t* p = r + 240;
	*p++ = 53, *p++ = 1, *p++ = (uint8_t) reply;
	*p++ = 54, *p++ = 4, put32(p, ap.router), p += 4;
	*p++ = 51, *p++ = 4, put32(p, 86400), p += 4;
	*p++ = 1, *p++ = 4, put32(p, ap.mask), p += 4;
	*p++ = 3, *p++ = 4, put32(p, ap.router), p += 4;
	*p++ = 6, *p++ = 4, put32(p, ap.names), p += 4;
	*p++ = 255;
	udpSend(ap.router, 67, 0xFFFFFFFF, 68, r, (size_t) (p - r));
}

static void dnsAsk(struct DnsWait* w, uint32_t server) {
	struct sockaddr_in to = { 0 };
	to.sin_family = AF_INET;
	to.sin_port = htons(53);
	to.sin_addr.s_addr = htonl(server);
	sendto(ap.dnsFd, w->query, w->length, 0, (struct sockaddr*) &to, sizeof(to));
}

static void dnsQuestion(uint32_t asked, uint16_t port, const uint8_t* q, size_t size) {
	if (size < 12 || size > 512 || ap.dnsFd < 0) {
		return;
	}
	struct DnsWait* w = NULL;
	for (int i = 0; i < DNS_WAITS && !w; ++i) {
		if (!ap.dnsWaits[i].used) {
			w = &ap.dnsWaits[i];
		}
	}
	if (!w) {
		return;
	}
	w->used = true;
	w->id = get16(q);
	w->port = port;
	w->asked = asked;
	w->since = ap.now;
	w->length = (uint16_t) size;
	memcpy(w->query, q, size);
	w->stage = 0;
	TRACE("dns question %04x from port %u, %zu bytes\n", w->id, port, size);
	dnsAsk(w, ap.dns);
}

static void dnsAnswers(void) {
	uint8_t a[1500];
	for (;;) {
		ssize_t const n = recv(ap.dnsFd, a, sizeof(a), 0);
		if (n < 12) {
			if (n < 0) {
				break;
			}
			continue;
		}
		uint16_t const id = get16(a);
		for (int i = 0; i < DNS_WAITS; ++i) {
			struct DnsWait* const w = &ap.dnsWaits[i];
			if (!w->used || w->id != id) {
				continue;
			}
			// A name the online server doesn't know goes to the host's own.
			bool const none = (a[3] & 0xF) != 0 || get16(a + 6) == 0;
			if (none && w->stage == 0 && ap.systemDns && ap.systemDns != ap.dns) {
				w->stage = 1;
				dnsAsk(w, ap.systemDns);
				break;
			}
			TRACE("dns answer %04x: rcode %d, %d answers\n", id, a[3] & 0xF, get16(a + 6));
			udpSend(w->asked, 53, ap.console, w->port, a, (size_t) n);
			w->used = false;
			break;
		}
	}
}

static bool nonBlocking(int fd) {
	int const flags = fcntl(fd, F_GETFL, 0);
	return flags >= 0 && fcntl(fd, F_SETFL, flags | O_NONBLOCK) == 0;
}

static void udpOut(uint16_t port, uint32_t to, uint16_t toPort, const uint8_t* data, size_t size) {
	struct Udp* u = NULL;
	for (int i = 0; i < UDPS && !u; ++i) {
		if (ap.udp[i].fd >= 0 && ap.udp[i].port == port) {
			u = &ap.udp[i];
		}
	}
	if (!u) {
		struct Udp* oldest = &ap.udp[0];
		for (int i = 0; i < UDPS && !u; ++i) {
			if (ap.udp[i].fd < 0) {
				u = &ap.udp[i];
			} else if (ap.udp[i].last < oldest->last) {
				oldest = &ap.udp[i];
			}
		}
		if (!u) {
			close(oldest->fd);
			u = oldest;
		}
		u->fd = socket(AF_INET, SOCK_DGRAM, 0);
		if (u->fd < 0 || !nonBlocking(u->fd)) {
			if (u->fd >= 0) {
				close(u->fd);
			}
			u->fd = -1;
			return;
		}
		// Players behind one router are told each other's private address and port, so the host's port is
		// the console's. When it's taken (another copy on this machine), any other does for the rest.
		struct sockaddr_in own = { 0 };
		own.sin_family = AF_INET;
		own.sin_port = htons(port);
		own.sin_addr.s_addr = htonl(INADDR_ANY);
		if (bind(u->fd, (struct sockaddr*) &own, sizeof(own))) {
			TRACE("udp %u: the host's port is taken\n", port);
		}
		u->port = port;
	}
	u->last = ap.now;
	TRACE("udp %u -> %08x:%u, %zu bytes\n", port, to, toPort, size);
	struct sockaddr_in a = { 0 };
	a.sin_family = AF_INET;
	a.sin_port = htons(toPort);
	a.sin_addr.s_addr = htonl(to);
	sendto(u->fd, data, size, 0, (struct sockaddr*) &a, sizeof(a));
}

static void udpIn(struct Udp* u) {
	uint8_t data[1472];
	for (;;) {
		struct sockaddr_in from;
		socklen_t length = sizeof(from);
		ssize_t const n = recvfrom(u->fd, data, sizeof(data), 0, (struct sockaddr*) &from, &length);
		if (n < 0) {
			break;
		}
		if (from.sin_family == AF_INET) {
			udpSend(ntohl(from.sin_addr.s_addr), ntohs(from.sin_port), ap.console, u->port, data, (size_t) n);
			u->last = ap.now;
		}
	}
}

static void udp(uint32_t from, uint32_t to, const uint8_t* s, size_t size) {
	(void) from;
	if (size < 8 || get16(s + 4) < 8 || get16(s + 4) > size) {
		return;
	}
	size = get16(s + 4);
	uint16_t const port = get16(s), toPort = get16(s + 2);
	if (toPort == 67) {
		dhcp(s + 8, size - 8);
	} else if (toPort == 53) {
		dnsQuestion(to, port, s + 8, size - 8);
	} else if (!ours(to) && to != 0xFFFFFFFF && (to >> 28) != 0xE) {
		udpOut(port, to, toPort, s + 8, size - 8);
	}
}

// ---- TCP

static void tcpSend(const struct Tcp* t, uint8_t flags, uint32_t seq, const uint8_t* data, size_t size) {
	static uint8_t s[FRAME_BYTES];
	size_t const header = flags & 0x02 ? 24 : 20;
	if (header + size > sizeof(s) - 60) {
		return;
	}
	memset(s, 0, header);
	put16(s, t->remotePort);
	put16(s + 2, t->port);
	put32(s + 4, seq);
	put32(s + 8, flags & 0x10 ? t->rcvNxt : 0);
	s[12] = (uint8_t) (header / 4 << 4);
	s[13] = flags;
	put16(s + 14, TCP_WINDOW);
	if (header == 24) {
		s[20] = 2;
		s[21] = 4;
		put16(s + 22, TCP_MSS);
	}
	memcpy(s + header, data, size);
	put16(s + 16, fold(sumOf(pseudoSum(t->remote, ap.console, 6, header + size), s, header + size)));
	ipSend(t->remote, ap.console, 6, s, header + size);
}

static void tcpClose(struct Tcp* t) {
	if (t->fd >= 0) {
		close(t->fd);
	}
	t->fd = -1;
	t->state = 0;
}

static void tcpReset(struct Tcp* t) {
	tcpSend(t, 0x14, t->sndNxt, NULL, 0);
	tcpClose(t);
}

// What the host sent, in segments the console's window takes (while the air's queue has room),
// then a FIN once the host is done and all of it is out.
static void tcpPush(struct Tcp* t) {
	if (t->state != TCP_OPEN) {
		return;
	}
	for (;;) {
		uint32_t const sent = t->sndNxt - t->sndUna;
		if (sent >= t->length || sent >= t->window || (ap.dsiChip ? !dsiWifiRoom(ap.nds) : ap.outCount > OUT - 8)) {
			break;
		}
		uint32_t n = t->length - sent;
		n = n < t->mss ? n : t->mss;
		n = n < t->window - sent ? n : t->window - sent;
		tcpSend(t, 0x18, t->sndNxt, t->buffer + sent, n);
		t->sndNxt += n;
		t->lastSent = ap.now;
	}
	if (t->hostEnded && !t->finSent && t->sndNxt - t->sndUna == t->length) {
		tcpSend(t, 0x11, t->sndNxt, NULL, 0);
		++t->sndNxt;
		t->finSent = true;
		t->lastSent = ap.now;
	}
}

static void tcp(uint32_t from, uint32_t to, const uint8_t* s, size_t size) {
	(void) from;
	if (size < 20 || (s[12] >> 4) * 4u < 20 || (s[12] >> 4) * 4u > size) {
		return;
	}
	uint16_t const port = get16(s), toPort = get16(s + 2);
	uint32_t const seq = get32(s + 4), ack = get32(s + 8);
	size_t const header = (s[12] >> 4) * 4u;
	uint8_t const flags = s[13];
	const uint8_t* const data = s + header;
	size_t const length = size - header;
	struct Tcp* t = NULL;
	for (int i = 0; i < TCPS && !t; ++i) {
		struct Tcp* const c = &ap.tcp[i];
		if (c->state && c->port == port && c->remote == to && c->remotePort == toPort) {
			t = c;
		}
	}
	if (!t) {
		TRACE("tcp new %u -> %08x:%u flags %02x\n", port, to, toPort, flags);
		if ((flags & 0x12) != 0x02 || ours(to)) {
			return;
		}
		for (int i = 0; i < TCPS && !t; ++i) {
			if (!ap.tcp[i].state) {
				t = &ap.tcp[i];
			}
		}
		if (!t) {
			return;
		}
		memset(t, 0, offsetof(struct Tcp, buffer));
		t->port = port;
		t->remote = to;
		t->remotePort = toPort;
		t->rcvNxt = seq + 1;
		t->mss = 536;
		for (size_t i = 20; i + 1 < header;) {
			if (s[i] == 0) {
				break;
			}
			if (s[i] == 1) {
				++i;
				continue;
			}
			if (s[i] == 2 && s[i + 1] == 4 && i + 4 <= header) {
				t->mss = get16(s + i + 2);
			}
			i += s[i + 1] ? s[i + 1] : 1;
		}
		t->mss = t->mss < TCP_MSS ? t->mss : TCP_MSS;
		t->window = get16(s + 14);
		t->since = ap.now;
		t->fd = socket(AF_INET, SOCK_STREAM, 0);
		if (t->fd < 0 || !nonBlocking(t->fd)) {
			tcpReset(t);
			return;
		}
		struct sockaddr_in a = { 0 };
		a.sin_family = AF_INET;
		a.sin_port = htons(toPort);
		a.sin_addr.s_addr = htonl(to);
		if (connect(t->fd, (struct sockaddr*) &a, sizeof(a)) < 0 && errno != EINPROGRESS) {
			tcpReset(t);
			return;
		}
		t->state = TCP_CONNECTING;
		return;
	}
	TRACE("tcp %u flags %02x seq %08x ack %08x, %zu bytes, state %d\n", port, flags, seq, ack, length, t->state);
	if (flags & 0x04) {
		tcpClose(t);
		return;
	}
	if (flags & 0x02) {
		if (t->state == TCP_SYN_ACK) {
			tcpSend(t, 0x12, t->iss, NULL, 0);
		}
		return;
	}
	t->window = get16(s + 14);
	if (flags & 0x10) {
		if (t->state == TCP_SYN_ACK && ack == t->iss + 1) {
			t->state = TCP_OPEN;
			t->sndUna = t->sndNxt = ack;
		} else if (t->state == TCP_OPEN) {
			uint32_t const taken = ack - t->sndUna, out = t->sndNxt - t->sndUna;
			if (taken && taken <= out) {
				uint32_t const bytes = taken < t->length ? taken : t->length;
				memmove(t->buffer, t->buffer + bytes, t->length - bytes);
				t->length -= bytes;
				t->sndUna = ack;
				t->lastSent = ap.now;
			}
		}
	}
	if (t->state != TCP_OPEN) {
		return;
	}
	bool acknowledge = false;
	bool whole = true;
	if (length) {
		acknowledge = true;
		if (ndsDebug.wifiLog) {
			fprintf(stderr, "online: tcp %u to the host:", port);
			for (size_t i = 0; i < length && i < 64; ++i) {
				fprintf(stderr, " %02x", data[i]);
			}
			fprintf(stderr, "\n");
		}
		if (seq == t->rcvNxt && !t->consoleEnded) {
			ssize_t n = send(t->fd, data, length, MSG_NOSIGNAL);
			if (n < 0) {
				if (errno != EAGAIN && errno != EWOULDBLOCK) {
					tcpReset(t);
					return;
				}
				n = 0;
			}
			t->rcvNxt += (uint32_t) n;
			whole = (size_t) n == length;
		} else {
			whole = false;
		}
	}
	if ((flags & 0x01) && whole && seq + length == t->rcvNxt && !t->consoleEnded) {
		++t->rcvNxt;
		t->consoleEnded = true;
		shutdown(t->fd, SHUT_WR);
		acknowledge = true;
	}
	if (acknowledge) {
		tcpSend(t, 0x10, t->sndNxt, NULL, 0);
	}
	if (t->finSent && t->consoleEnded && t->sndUna == t->sndNxt) {
		tcpClose(t);
		return;
	}
	tcpPush(t);
}

static void tcpPoll(struct Tcp* t, short events) {
	if (t->state == TCP_CONNECTING) {
		if (!(events & (POLLOUT | POLLERR | POLLHUP))) {
			if (ap.now - t->since > us(20000000)) {
				tcpReset(t);
			}
			return;
		}
		int error = 0;
		socklen_t size = sizeof(error);
		bool const failed = getsockopt(t->fd, SOL_SOCKET, SO_ERROR, &error, &size) < 0 || error;
		TRACE("tcp %u connect: %s\n", t->port, error ? strerror(error) : failed ? "failed" : "ok");
		if (failed) {
			tcpReset(t);
			return;
		}
		t->iss = (uint32_t) (ap.now * 2654435761u) ^ (uint32_t) t->port << 16;
		t->sndUna = t->iss;
		t->sndNxt = t->iss + 1;
		t->state = TCP_SYN_ACK;
		t->lastSent = ap.now;
		tcpSend(t, 0x12, t->iss, NULL, 0);
		return;
	}
	if (t->state == TCP_SYN_ACK) {
		if (ap.now - t->lastSent > us(1000000)) {
			t->lastSent = ap.now;
			tcpSend(t, 0x12, t->iss, NULL, 0);
		}
		if (ap.now - t->since > us(30000000)) {
			tcpReset(t);
		}
		return;
	}
	if ((events & (POLLIN | POLLHUP | POLLERR)) && !t->hostEnded) {
		while (t->length < TCP_BUFFER) {
			ssize_t const n = recv(t->fd, t->buffer + t->length, TCP_BUFFER - t->length, 0);
			if (n > 0) {
				if (ndsDebug.wifiLog) {
					fprintf(stderr, "online: tcp %u from the host, %zd bytes:", t->port, n);
					for (ssize_t i = 0; i < n && i < 48; ++i) {
						fprintf(stderr, " %02x", t->buffer[t->length + i]);
					}
					fprintf(stderr, "\n");
				}
				t->length += (uint32_t) n;
				continue;
			}
			if (n == 0) {
				t->hostEnded = true;
			} else if (errno != EAGAIN && errno != EWOULDBLOCK) {
				tcpReset(t);
				return;
			}
			break;
		}
	}
	// Nothing acknowledged for 0.4 s: everything from the first byte not acknowledged goes again.
	if (t->sndNxt != t->sndUna && ap.now - t->lastSent > us(400000)) {
		t->sndNxt = t->sndUna;
		t->finSent = false;
		t->lastSent = ap.now;
	}
	tcpPush(t);
	if (t->finSent && t->consoleEnded && t->sndUna == t->sndNxt) {
		tcpClose(t);
	}
}

// ---- The console's frames

static void ipv4(const uint8_t* p, size_t size) {
	if (size < 20 || (p[0] >> 4) != 4) {
		return;
	}
	size_t const header = (p[0] & 0xF) * 4u, total = get16(p + 2);
	if (header < 20 || total < header || total > size || (get16(p + 6) & 0x3FFF)) {
		return;
	}
	uint32_t const from = get32(p + 12), to = get32(p + 16);
	const uint8_t* const body = p + header;
	size_t const length = total - header;
	switch (p[9]) {
	case 1:
		// Pings to the router and the DNS server.
		if ((to == ap.router || to == ap.names) && length >= 8 && body[0] == 8) {
			static uint8_t echo[FRAME_BYTES];
			if (length <= sizeof(echo) - 60) {
				memcpy(echo, body, length);
				echo[0] = 0;
				put16(echo + 2, 0);
				put16(echo + 2, fold(sumOf(0, echo, length)));
				ipSend(to, from, 1, echo, length);
			}
		}
		break;
	case 6:
		tcp(from, to, body, length);
		break;
	case 17:
		udp(from, to, body, length);
		break;
	}
}

static void arp(const uint8_t* p, size_t size) {
	if (size < 28 || get16(p) != 1 || get16(p + 2) != 0x0800 || get16(p + 6) != 1) {
		return;
	}
	uint32_t const asker = get32(p + 14), wanted = get32(p + 24);
	TRACE("arp %08x asks for %08x\n", asker, wanted);
	if (wanted == ap.console || wanted == asker || !wanted) {
		return;
	}
	uint8_t r[28];
	memcpy(r, p, 6);
	put16(r + 6, 2);
	memcpy(r + 8, apMac, 6);
	put32(r + 14, wanted);
	memcpy(r + 18, p + 8, 6);
	put32(r + 24, asker);
	ethernetSend(0x0806, r, sizeof(r), p + 8);
}

// A frame for the access point is acknowledged 10 us after it ends.
static void acknowledge(struct NDS* nds, const struct LinkFrame* f) {
	static struct LinkFrame a;
	memset(a.data, 0, 10);
	a.data[0] = 0xD4;
	memcpy(a.data + 4, f->data + 10, 6);
	a.length = 10;
	a.rate = 0x0A;
	a.aid = 0;
	a.from = LINK_PEERS;
	a.channel = AP_CHANNEL;
	a.start = f->end + us(10 + 192);
	a.end = a.start + us(14 * 8);
	wifiHear(nds, &a);
	ap.airFree = a.end + us(50) > ap.airFree ? a.end + us(50) : ap.airFree;
}

static void management(const struct LinkFrame* f, int subtype) {
	const uint8_t* const from = f->data + 10;
	struct Out* o;
	switch (subtype) {
	case 4: {
		// A probe: answered when for any network or for this one.
		const uint8_t* const ie = f->data + 24;
		if (f->length < 26 || ie[0] != 0 || (ie[1] && (ie[1] != sizeof(ssid) - 1 || memcmp(ie + 2, ssid, ie[1])))) {
			return;
		}
		if ((o = frameStart(0x50, 0, from, apMac))) {
			o->rate = 0x0A;
			networkBody(o, false);
			frameSend(o);
		}
		return;
	}
	case 0xB:
		if ((o = frameStart(0xB0, 0, from, apMac))) {
			o->rate = 0x0A;
			putLe16(o, 0);
			putLe16(o, 2);
			putLe16(o, 0);
			frameSend(o);
		}
		return;
	case 0:
	case 2:
		memcpy(ap.station, from, 6);
		ap.haveStation = true;
		if ((o = frameStart(subtype ? 0x30 : 0x10, 0, from, apMac))) {
			o->rate = 0x0A;
			putLe16(o, 0x0021);
			putLe16(o, 0);
			putLe16(o, 0xC001);
			static uint8_t const rates[] = { 1, 2, 0x82, 0x84 };
			put(o, rates, sizeof(rates));
			frameSend(o);
		}
		return;
	case 0xA:
	case 0xC:
		ap.haveStation = false;
		return;
	}
}

void onlineSend(struct NDS* nds, const struct LinkFrame* f) {
	// Only what the console sends on the access point's channel reaches it.
	if (!ap.on || f->length < 24 || (f->channel != 0 && f->channel != AP_CHANNEL)) {
		return;
	}
	uint16_t const fc = (uint16_t) (f->data[0] | f->data[1] << 8);
	int const type = (fc >> 2) & 3, subtype = (fc >> 4) & 0xF;
	if (type == 1 || type == 3) {
		return;
	}
	bool const forUs = same(f->data + 4, apMac);
	if (!forUs && !(f->data[4] & 1)) {
		return;
	}
	ap.now = f->end + us(300);
	if (forUs) {
		acknowledge(nds, f);
		uint16_t const seq = (uint16_t) (f->data[22] | f->data[23] << 8);
		if ((fc & 0x0800) && ap.haveLastSeq && seq == ap.lastSeq) {
			return;
		}
		ap.lastSeq = seq;
		ap.haveLastSeq = true;
	}
	if (type == 0) {
		TRACE("management %x from %02x:%02x\n", subtype, f->data[14], f->data[15]);
		management(f, subtype);
	} else if (type == 2 && subtype == 0 && (fc & 0x0100) && !(fc & 0x4000) && f->length >= 32 && forUs) {
		static uint8_t const llc[6] = { 0xAA, 0xAA, 0x03, 0, 0, 0 };
		if (memcmp(f->data + 24, llc, 6)) {
			return;
		}
		memcpy(ap.station, f->data + 10, 6);
		ap.haveStation = true;
		ap.dsiChip = false;
		uint16_t const ether = get16(f->data + 30);
		TRACE("data %04x, %u bytes\n", ether, f->length - 32u);
		if (ether == 0x0800) {
			ipv4(f->data + 32, f->length - 32u);
		} else if (ether == 0x0806) {
			arp(f->data + 32, f->length - 32u);
		}
	}
	if (ap.nextPoll == INT64_MAX && anyOpen()) {
		ap.nextPoll = nds->now + us(2000);
	}
	toAir(nds, nds->now);
}

size_t onlineNetwork(const struct NDS* nds, uint8_t mac[6], uint8_t* body) {
	memcpy(mac, apMac, 6);
	if (!ap.on) {
		return 0;
	}
	uint64_t const stamp = (uint64_t) ((nds->now - ap.base) * 250000 / 16756991);
	for (int i = 0; i < 8; ++i) {
		body[i] = (uint8_t) (stamp >> (8 * i));
	}
	struct Out o = { .length = 0 };
	networkBody(&o, true);
	memcpy(body + 8, o.data + 32, o.length - 32u);
	return o.length - 24u;
}

void onlineEthernet(struct NDS* nds, const uint8_t* from, uint16_t type, const uint8_t* data, size_t size) {
	if (!ap.on) {
		return;
	}
	ap.now = nds->now;
	memcpy(ap.station, from, 6);
	ap.haveStation = true;
	ap.dsiChip = true;
	if (type == 0x0800) {
		ipv4(data, size);
	} else if (type == 0x0806) {
		arp(data, size);
	}
	if (ap.nextPoll == INT64_MAX && anyOpen()) {
		ap.nextPoll = nds->now + us(2000);
		wifiOnlineChanged(nds);
	}
}

// ---- The game's addresses

// Nintendo's servers took the games' logins over SSL 3.0 with RC4, which the community servers don't
// speak; they take them over plain HTTP, as their patchers make the games do. So the same here: an
// "https://" address of Nintendo's Wi-Fi Connection in main memory loses its "s" (the rest of the
// string moving up one, a zero after it), looked for once a second while online, which finds it
// once the game has unpacked it or loaded the overlay it is in. Written through the ARM9's bus, as
// the game's own writes are.
static void patchAddresses(struct NDS* nds) {
	static char const https[] = "https://";
	uint8_t const* const ram = nds->main;
	size_t const size = (size_t) nds->mainMask + 1;
	size_t at = 0;
	for (;;) {
		uint8_t const* const found = memmem(ram + at, size - at, https, sizeof(https) - 1);
		if (!found) {
			break;
		}
		size_t const start = (size_t) (found - ram);
		size_t end = start;
		while (end < size && end - start < 256 && ram[end] >= 0x20 && ram[end] < 0x7F) {
			++end;
		}
		at = start + 1;
		if (end >= size || ram[end] != 0 || !memmem(found, end - start, "nintendowifi.net", 16)) {
			continue;
		}
		TRACE("http instead of https at %08zx: %.*s\n", 0x02000000 + start, (int) (end - start), (const char*) found);
		for (size_t i = start + 4; i < end; ++i) {
			ndsWrite9(nds, (uint32_t) (0x02000000 + i), ram[i + 1], 1);
		}
		ndsWrite9(nds, (uint32_t) (0x02000000 + end - 1), 0, 1);
	}
}

// ---- Time

static bool anyOpen(void) {
	for (int i = 0; i < DNS_WAITS; ++i) {
		if (ap.dnsWaits[i].used) {
			return true;
		}
	}
	for (int i = 0; i < UDPS; ++i) {
		if (ap.udp[i].fd >= 0) {
			return true;
		}
	}
	for (int i = 0; i < TCPS; ++i) {
		if (ap.tcp[i].state) {
			return true;
		}
	}
	return false;
}

static void lookAtSockets(void) {
	struct pollfd fds[1 + UDPS + TCPS];
	int which[1 + UDPS + TCPS];
	int n = 0;
	fds[n] = (struct pollfd) { ap.dnsFd, POLLIN, 0 };
	which[n++] = -1;
	for (int i = 0; i < UDPS; ++i) {
		if (ap.udp[i].fd >= 0) {
			fds[n] = (struct pollfd) { ap.udp[i].fd, POLLIN, 0 };
			which[n++] = i;
		}
	}
	for (int i = 0; i < TCPS; ++i) {
		struct Tcp* const t = &ap.tcp[i];
		if (t->state) {
			short const want = t->state == TCP_CONNECTING ? POLLOUT : t->length < TCP_BUFFER && !t->hostEnded ? POLLIN : 0;
			fds[n] = (struct pollfd) { t->fd, want, 0 };
			which[n++] = 100 + i;
		}
	}
	if (poll(fds, (nfds_t) n, 0) < 0) {
		return;
	}
	for (int k = 0; k < n; ++k) {
		if (which[k] < 0) {
			if (fds[k].revents & POLLIN) {
				dnsAnswers();
			}
		} else if (which[k] < 100) {
			struct Udp* const u = &ap.udp[which[k]];
			if (fds[k].revents & POLLIN) {
				udpIn(u);
			}
			if (ap.now - u->last > us(120000000)) {
				close(u->fd);
				u->fd = -1;
			}
		} else {
			tcpPoll(&ap.tcp[which[k] - 100], fds[k].revents);
		}
	}
	for (int i = 0; i < DNS_WAITS; ++i) {
		if (ap.dnsWaits[i].used && ap.now - ap.dnsWaits[i].since > us(5000000)) {
			ap.dnsWaits[i].used = false;
		}
	}
}

int64_t onlineNext(const struct NDS* nds) {
	(void) nds;
	if (!ap.on) {
		return INT64_MAX;
	}
	int64_t next = ap.nextBeacon;
	if (ap.outCount) {
		struct Out const* const o = &ap.out[ap.outHead];
		int64_t const at = (o->ready > ap.airFree ? o->ready : ap.airFree) - us(2000);
		next = at < next ? at : next;
	}
	if (ap.nextPoll < next) {
		next = ap.nextPoll;
	}
	return next;
}

void onlineStep(struct NDS* nds, int64_t when) {
	if (!ap.on) {
		return;
	}
	ap.now = when;
	if (ap.nextBeacon <= when) {
		struct Out* const o = frameStart(0x80, 0, broadcast, apMac);
		if (o) {
			o->rate = 0x0A;
			networkBody(o, true);
			frameSend(o);
		}
		ap.nextBeacon += us(102400);
		if (++ap.beacons % 10 == 1) {
			patchAddresses(nds);
		}
		if (ap.nextBeacon <= when) {
			ap.nextBeacon = when + us(102400);
		}
	}
	if (ap.nextPoll <= when) {
		bool const open = anyOpen();
		if (open) {
			lookAtSockets();
		}
		ap.nextPoll = anyOpen() ? when + us(2000) : INT64_MAX;
	}
	toAir(nds, when);
}

static void forget(void) {
	for (int i = 0; i < UDPS; ++i) {
		if (ap.udp[i].fd >= 0) {
			close(ap.udp[i].fd);
		}
		ap.udp[i].fd = -1;
	}
	for (int i = 0; i < TCPS; ++i) {
		tcpClose(&ap.tcp[i]);
	}
	memset(ap.dnsWaits, 0, sizeof(ap.dnsWaits));
	ap.outCount = 0;
	ap.outHead = 0;
	ap.haveStation = false;
	ap.dsiChip = false;
	ap.haveLastSeq = false;
}

void onlineRebase(struct NDS* nds) {
	if (!ap.on) {
		return;
	}
	forget();
	ap.base = ap.airFree = ap.now = nds->now;
	ap.nextBeacon = nds->now + us(1000);
	ap.nextPoll = INT64_MAX;
}

// The host's DNS server: the first IPv4 nameserver in /etc/resolv.conf (0 when there is none).
static uint32_t hostDns(void) {
	FILE* const f = fopen("/etc/resolv.conf", "r");
	if (!f) {
		return 0;
	}
	char line[256];
	uint32_t found = 0;
	while (!found && fgets(line, sizeof(line), f)) {
		char address[64];
		struct in_addr a;
		if (sscanf(line, " nameserver %63s", address) == 1 && inet_pton(AF_INET, address, &a) == 1) {
			found = ntohl(a.s_addr);
		}
	}
	fclose(f);
	return found;
}

// The console's addresses. A game tells the online server its own address, and the server gives it to
// a player behind the same router, who then sends to it: so it is the host's on its home network. The
// router and the DNS server are the last addresses of the private range, which home networks don't use.
static void setAddresses(void) {
	ap.console = NET | 15;
	ap.router = NET | 2;
	ap.names = NET | 3;
	ap.mask = NET_MASK;
	int const fd = socket(AF_INET, SOCK_DGRAM, 0);
	if (fd < 0) {
		return;
	}
	// Connecting a UDP socket sends nothing; it picks the address that packets to the
	// internet leave from (not to the DNS server, which can be one on this machine).
	struct sockaddr_in a = { 0 };
	socklen_t length = sizeof(a);
	a.sin_family = AF_INET;
	a.sin_port = htons(53);
	inet_pton(AF_INET, ONLINE_WIIMMFI_DNS, &a.sin_addr);
	uint32_t host = 0;
	if (!connect(fd, (struct sockaddr*) &a, sizeof(a)) && !getsockname(fd, (struct sockaddr*) &a, &length)) {
		host = ntohl(a.sin_addr.s_addr);
	}
	close(fd);
	uint32_t const mask = (host >> 24) == 10 ? 0xFF000000 : (host >> 20) == 0xAC1 ? 0xFFF00000
		: (host >> 16) == 0xC0A8 ? 0xFFFF0000 : 0;
	uint32_t const last = host | ~mask;
	if (mask && host < last - 3) {
		ap.console = host;
		ap.router = last - 2;
		ap.names = last - 3;
		ap.mask = mask;
	}
}

bool onlineStart(struct NDS* nds, const char* dns, char* error, size_t size) {
	onlineStop(nds);
	if (linkJoined(nds)) {
		snprintf(error, size, "Not while local wireless is on");
		return false;
	}
	// A DSi title finds the access point through its firmware chip's connection entries. The header puts
	// them in the chip's last 4 KB; a file that says otherwise is something else under that name.
	if (nds->dsiMode) {
		uint32_t const settings = (uint32_t) (nds->dsi->firmware[0x20] | nds->dsi->firmware[0x21] << 8) * 8;
		if (settings < SIZE_DSI_FIRMWARE - 0x1000 || settings > SIZE_DSI_FIRMWARE - 0x200) {
			snprintf(error, size, "dsi_firmware.bin isn't a DSi's firmware (a 128 KB file)");
			return false;
		}
	}
	uint32_t const system = hostDns();
	uint32_t server = 0;
	struct in_addr a;
	if (!strcmp(dns, "system")) {
		if (!system) {
			snprintf(error, size, "No DNS server of the host's found (/etc/resolv.conf)");
			return false;
		}
		server = system;
	} else if (inet_pton(AF_INET, dns, &a) == 1) {
		server = ntohl(a.s_addr);
	} else {
		snprintf(error, size, "\"%s\" isn't an IPv4 address", dns);
		return false;
	}
	int const fd = socket(AF_INET, SOCK_DGRAM, 0);
	if (fd < 0 || !nonBlocking(fd)) {
		if (fd >= 0) {
			close(fd);
		}
		snprintf(error, size, "No socket: %s", strerror(errno));
		return false;
	}
	ap.dnsFd = fd;
	ap.dns = server;
	ap.systemDns = system;
	setAddresses();
	TRACE("the console is %08x, its router %08x\n", ap.console, ap.router);
	ap.nds = nds;
	for (int i = 0; i < UDPS; ++i) {
		ap.udp[i].fd = -1;
	}
	for (int i = 0; i < TCPS; ++i) {
		ap.tcp[i].fd = -1;
		ap.tcp[i].state = 0;
	}
	setUpEntry(nds);
	if (nds->dsiMode) {
		dsiAllowNetwork(nds);
	}
	ap.on = true;
	onlineRebase(nds);
	wifiLinkChanged(nds);
	return true;
}

void onlineStop(struct NDS* nds) {
	if (!ap.on) {
		return;
	}
	forget();
	if (ap.dnsFd >= 0) {
		close(ap.dnsFd);
	}
	ap.dnsFd = -1;
	ap.on = false;
	ap.nds = NULL;
	wifiLinkChanged(nds);
}

bool onlineOn(const struct NDS* nds) {
	(void) nds;
	return ap.on;
}

#endif
