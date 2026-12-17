/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 * Licensed under the GNU General Public License, version 2 or (at your option) any later version: see LICENSE. */
#include "link.h"

#include <stdio.h>
#include <string.h>

#include "nds.h"

#if defined(_WIN32)

bool linkJoin(struct NDS* nds, const char* path, char* error, size_t errorSize) {
	(void) nds;
	(void) path;
	snprintf(error, errorSize, "local wireless isn't in Windows builds yet");
	return false;
}

void linkLeave(struct NDS* nds) {
	(void) nds;
}

bool linkJoined(const struct NDS* nds) {
	(void) nds;
	return false;
}

int linkPeers(const struct NDS* nds) {
	(void) nds;
	return 0;
}

void linkSend(struct NDS* nds, const struct LinkFrame* frame) {
	(void) nds;
	(void) frame;
}

int64_t linkNext(const struct NDS* nds) {
	(void) nds;
	return INT64_MAX;
}

void linkRebase(struct NDS* nds) {
	(void) nds;
}

void linkStep(struct NDS* nds, int64_t when) {
	(void) nds;
	(void) when;
}

bool linkJoinNet(struct NDS* nds, bool host, const char* address, int port, char* error, size_t errorSize) {
	(void) nds;
	(void) host;
	(void) address;
	(void) port;
	snprintf(error, errorSize, "linking over the network isn't in Windows builds yet");
	return false;
}

int64_t linkChannelTime(const struct NDS* nds) {
	return nds->now;
}

void linkBarrier(struct NDS* nds, int64_t until) {
	(void) nds;
	(void) until;
}

#else

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <stdlib.h>
#include <sys/socket.h>
#include <sched.h>
#include <signal.h>
#include <stdatomic.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

// The shared file: the copies on the channel, each with the time it has come to (in channel time, its
// own nds->now plus an offset fixed when it joined), and the frames sent, in a ring each copy reads at
// its own pace. A slot's seq is its frame's number plus 1 once written (0 while being written).
enum { MAGIC = 0x4B4E4C41, VERSION = 3, SLOTS = 128 };

// Each copy's on its own cache line: one writes it every step while the others read it.
struct Peer {
	_Atomic int32_t active;
	int32_t pid;
	_Atomic int64_t time;
	uint8_t pad[48];
};

struct Slot {
	_Atomic uint64_t seq;
	int32_t from;
	int32_t unused;
	struct LinkFrame frame;
};

struct Shared {
	uint32_t magic, version;
	_Atomic uint32_t lock;
	uint32_t unused;
	struct Peer peers[LINK_PEERS];
	_Atomic uint64_t next;
	struct Slot slots[SLOTS];
};

// The network link's messages, each a header then its body: HELLO (the host to a copy that came: its
// place, the host's time), TIME (the sender's time), FRAME (a LinkFrame, channel time), JOIN (a copy
// on the channel, its time), LEAVE (one gone). The host passes each copy's TIME, FRAME and LEAVE on
// to the others.
enum { MSG_HELLO = 1, MSG_TIME, MSG_FRAME, MSG_JOIN, MSG_LEAVE, MSG_SYNC };
enum { QUEUE = 64, INBOX = 16384 };

struct Message {
	uint8_t type, from;
	uint16_t size;
};

struct Net {
	bool on, host;
	// The host's listening socket and its copies' sockets by place; a copy's socket to the host is
	// sockets[0].
	int listener, beacon;
	int sockets[LINK_PEERS];
	uint8_t inbox[LINK_PEERS][INBOX];
	size_t inboxUsed[LINK_PEERS];
	bool active[LINK_PEERS];
	int64_t time[LINK_PEERS];
	int64_t sent;
	double lastBeacon;
	int port;
	// Frames come in as they're sent and wait here for the next step.
	struct LinkFrame queue[QUEUE];
	int queued;
	// Answers over the network: a copy that sends a frame wanting answers waits, once its answer window
	// is over, until each other copy says it has run past the window as it heard the frame (a copy ahead
	// in time hears it late). waitId is the frame's start in channel time; synced, who has said so.
	// owed: what this copy has yet to say, to whom, once its time passes due.
	int64_t waitId;
	bool waiting;
	bool synced[LINK_PEERS];
	bool owed[LINK_PEERS];
	int64_t owedId[LINK_PEERS], owedDue[LINK_PEERS];
};

static struct {
	struct NDS* nds;
	struct Shared* shared;
	struct Net net;
	int fd;
	int me;
	int64_t offset;
	int64_t next;
	uint64_t read;
	uint8_t mac;
	// Copies that stopped for longer than the wait allows: not waited for until they catch up.
	bool lagging[LINK_PEERS];
} link_;

// In cycles (1 us is 16756991/250000 of them, wifi.c), rounded down. A step is LINK_STEP us. Before
// running a step, a copy needs the others only to have come to within LINK_SLACK us of its start:
// any frame starting in the step was sent at least a preamble (96 us) before, so by a time they have
// passed. LINK_STEP + LINK_SLACK is at most 96.
static int64_t cycles(int64_t us) {
	return us * 16756991 / 250000;
}

static int64_t step(void) {
	return cycles(LINK_STEP);
}

static void relax(void) {
#if defined(__x86_64__) || defined(__i386__)
	__builtin_ia32_pause();
#elif defined(__aarch64__) || (defined(__arm__) && defined(__ARM_ARCH) && __ARM_ARCH >= 7)
	__asm__ volatile("yield");
#endif
}

static void lock(struct Shared* s) {
	uint32_t expected = 0;
	while (!atomic_compare_exchange_weak_explicit(&s->lock, &expected, 1, memory_order_acquire, memory_order_relaxed)) {
		expected = 0;
		sched_yield();
	}
}

static void unlock(struct Shared* s) {
	atomic_store_explicit(&s->lock, 0, memory_order_release);
}

static double seconds(void) {
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (double) ts.tv_sec + (double) ts.tv_nsec * 1e-9;
}

static bool alive(const struct Peer* p) {
	return atomic_load_explicit(&p->active, memory_order_acquire) && (kill(p->pid, 0) == 0 || errno != ESRCH);
}

// ---- The network link

static int64_t netSlack(void) {
	return cycles(LINK_NET_SLACK);
}

static void netClose(int i) {
	struct Net* const n = &link_.net;
	if (n->sockets[i] >= 0) {
		close(n->sockets[i]);
		n->sockets[i] = -1;
	}
	n->inboxUsed[i] = 0;
}

// Sends a message on one socket; a socket that fails is closed (its copy gone).
static void netWrite(int i, uint8_t type, uint8_t from, const void* body, size_t size) {
	struct Net* const n = &link_.net;
	if (n->sockets[i] < 0) {
		return;
	}
	uint8_t buffer[sizeof(struct Message) + sizeof(struct LinkFrame)];
	struct Message const m = { type, from, (uint16_t) size };
	memcpy(buffer, &m, sizeof(m));
	memcpy(buffer + sizeof(m), body, size);
	size_t done = 0, total = sizeof(m) + size;
	while (done < total) {
		ssize_t const r = send(n->sockets[i], buffer + done, total - done, MSG_NOSIGNAL);
		if (r < 0 && errno == EINTR) {
			continue;
		}
		if (r <= 0) {
			netClose(i);
			return;
		}
		done += (size_t) r;
	}
}

// To every other copy: the host writes to each copy's socket (but the one it came from), a copy to the host.
static void netSendAll(uint8_t type, uint8_t from, const void* body, size_t size, int except) {
	struct Net* const n = &link_.net;
	if (!n->host) {
		netWrite(0, type, from, body, size);
		return;
	}
	for (int i = 1; i < LINK_PEERS; ++i) {
		if (i != except && n->sockets[i] >= 0) {
			netWrite(i, type, from, body, size);
		}
	}
}

static void netGone(int peer) {
	struct Net* const n = &link_.net;
	if (!n->active[peer]) {
		return;
	}
	n->active[peer] = false;
	if (n->host) {
		netSendAll(MSG_LEAVE, (uint8_t) peer, NULL, 0, peer);
	}
}

static void netMessage(int socket, const struct Message* m, const uint8_t* body) {
	struct Net* const n = &link_.net;
	int const from = m->from < LINK_PEERS ? m->from : 0;
	switch (m->type) {
	case MSG_HELLO:
		break;
	case MSG_JOIN:
	case MSG_TIME:
		if (m->size >= 8 && from != link_.me) {
			memcpy(&n->time[from], body, 8);
			n->active[from] = true;
		}
		break;
	case MSG_FRAME:
		if (from != link_.me && m->size >= offsetof(struct LinkFrame, data) && n->queued < QUEUE) {
			struct LinkFrame* const f = &n->queue[n->queued++];
			memcpy(f, body, m->size);
			f->from = (uint8_t) from;
			n->active[from] = true;
		}
		break;
	case MSG_LEAVE:
		if (from != link_.me) {
			n->active[from] = false;
		}
		break;
	case MSG_SYNC: {
		int64_t id;
		if (m->size >= 9 && from != link_.me && body[8] == link_.me) {
			memcpy(&id, body, 8);
			if (n->waiting && id == n->waitId) {
				n->synced[from] = true;
			}
		}
		break;
	}
	}
	// The host passes what a copy says on to the others.
	if (n->host && socket > 0 && m->type != MSG_HELLO && m->type != MSG_JOIN) {
		netSendAll(m->type, (uint8_t) from, body, m->size, socket);
	}
}

// Takes in what has come, waiting up to `ms` for something (and a copy that wants to join, on the host).
static void netPump(int ms) {
	struct Net* const n = &link_.net;
	struct pollfd fds[LINK_PEERS + 1];
	int map[LINK_PEERS + 1], count = 0;
	for (int i = 0; i < LINK_PEERS; ++i) {
		if (n->sockets[i] >= 0) {
			fds[count] = (struct pollfd) { n->sockets[i], POLLIN, 0 };
			map[count++] = i;
		}
	}
	if (n->host && n->listener >= 0) {
		fds[count] = (struct pollfd) { n->listener, POLLIN, 0 };
		map[count++] = -1;
	}
	if (count == 0 || poll(fds, (nfds_t) count, ms) <= 0) {
		return;
	}
	for (int k = 0; k < count; ++k) {
		if (!(fds[k].revents & (POLLIN | POLLHUP | POLLERR))) {
			continue;
		}
		int const i = map[k];
		if (i < 0) {
			int const s = accept(n->listener, NULL, NULL);
			if (s < 0) {
				continue;
			}
			int place = -1;
			for (int p = 1; p < LINK_PEERS && place < 0; ++p) {
				if (n->sockets[p] < 0 && !n->active[p]) {
					place = p;
				}
			}
			if (place < 0) {
				close(s);
				continue;
			}
			int const one = 1;
			setsockopt(s, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
			n->sockets[place] = s;
			n->active[place] = true;
			n->time[place] = n->time[0];
			// Its place and the host's time, then who else is on the channel; the others hear of it.
			uint8_t hello[16] = { (uint8_t) place };
			memcpy(hello + 8, &n->time[0], 8);
			netWrite(place, MSG_HELLO, 0, hello, sizeof(hello));
			for (int p = 0; p < LINK_PEERS; ++p) {
				if (p != place && n->active[p]) {
					netWrite(place, MSG_JOIN, (uint8_t) p, &n->time[p], 8);
				}
			}
			netSendAll(MSG_JOIN, (uint8_t) place, &n->time[place], 8, place);
			continue;
		}
		ssize_t const r = recv(n->sockets[i], n->inbox[i] + n->inboxUsed[i], INBOX - n->inboxUsed[i], MSG_DONTWAIT);
		if (r <= 0) {
			if (r < 0 && (errno == EAGAIN || errno == EINTR)) {
				continue;
			}
			netClose(i);
			if (n->host) {
				netGone(i);
			} else {
				// The host is gone: alone now.
				for (int p = 0; p < LINK_PEERS; ++p) {
					if (p != link_.me) {
						n->active[p] = false;
					}
				}
			}
			continue;
		}
		n->inboxUsed[i] += (size_t) r;
		size_t at = 0;
		while (n->inboxUsed[i] - at >= sizeof(struct Message)) {
			struct Message m;
			memcpy(&m, n->inbox[i] + at, sizeof(m));
			if (m.size > sizeof(struct LinkFrame)) {
				netClose(i);
				netGone(i);
				break;
			}
			if (n->inboxUsed[i] - at < sizeof(m) + m.size) {
				break;
			}
			netMessage(n->host ? i : 0, &m, n->inbox[i] + at + sizeof(m));
			at += sizeof(m) + m.size;
		}
		if (n->sockets[i] >= 0) {
			memmove(n->inbox[i], n->inbox[i] + at, n->inboxUsed[i] - at);
			n->inboxUsed[i] -= at;
		}
	}
}

// The host says where it is to the local network once a second.
static void netBeacon(void) {
	struct Net* const n = &link_.net;
	double const now = seconds();
	if (!n->host || n->beacon < 0 || now - n->lastBeacon < 1.0) {
		return;
	}
	n->lastBeacon = now;
	char text[32];
	int const size = snprintf(text, sizeof(text), "ARQNDS-LINK1 %d", n->port);
	// To each interface's broadcast address, and to this machine itself.
	struct sockaddr_in to = { .sin_family = AF_INET, .sin_port = htons(LINK_PORT + 1), .sin_addr.s_addr = htonl(INADDR_LOOPBACK) };
	sendto(n->beacon, text, (size_t) size, 0, (struct sockaddr*) &to, sizeof(to));
	struct ifaddrs* list = NULL;
	if (getifaddrs(&list) == 0) {
		for (struct ifaddrs* a = list; a; a = a->ifa_next) {
			if (a->ifa_addr && a->ifa_addr->sa_family == AF_INET && (a->ifa_flags & IFF_BROADCAST) && a->ifa_broadaddr) {
				to.sin_addr = ((struct sockaddr_in*) a->ifa_broadaddr)->sin_addr;
				sendto(n->beacon, text, (size_t) size, 0, (struct sockaddr*) &to, sizeof(to));
			}
		}
		freeifaddrs(list);
	}
}

static void netTime(int64_t t) {
	struct Net* const n = &link_.net;
	n->time[link_.me] = t > n->time[link_.me] ? t : n->time[link_.me];
	if (t > n->sent) {
		n->sent = t;
		netSendAll(MSG_TIME, (uint8_t) link_.me, &t, 8, -1);
	}
}

static void netOwed(int64_t now);

// Waits until each other copy has come to t less its slack: LINK_SLACK for the copy this one follows,
// none at a barrier, else LINK_NET_SLACK. Like the file's channel, a copy away for two seconds isn't
// waited for until it catches up.
static void netWait(struct NDS* nds, int64_t t, bool barrier) {
	struct Net* const n = &link_.net;
	int const master = wifiLinkMaster(nds);
	netPump(0);
	for (int i = 0; i < LINK_PEERS; ++i) {
		// Nor a copy waiting for this one to say it has run past its frame's answer window (owed): it
		// can't move until this one gets there.
		if (i == link_.me || n->owed[i]) {
			continue;
		}
		int64_t const need = t - (barrier ? 0 : i == master ? cycles(LINK_SLACK) : netSlack());
		double started = 0;
		while (n->active[i] && n->time[i] < need && !link_.lagging[i]) {
			if (started == 0) {
				started = seconds();
				// What it waits for may wait on this copy's time: it goes out first.
				netTime(t);
			}
			netOwed(nds->now);
			netPump(1);
			netBeacon();
			if (seconds() - started > 2.0) {
				link_.lagging[i] = true;
				fprintf(stderr, "link: copy %d away over two seconds; going on without it\n", i);
			}
		}
		if (link_.lagging[i] && n->time[i] >= need) {
			link_.lagging[i] = false;
		}
	}
}

static bool netListen(int port, char* error, size_t errorSize) {
	struct Net* const n = &link_.net;
	int const s = socket(AF_INET6, SOCK_STREAM, 0);
	if (s < 0) {
		snprintf(error, errorSize, "can't open a socket: %s", strerror(errno));
		return false;
	}
	int const one = 1, zero = 0;
	setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
	setsockopt(s, IPPROTO_IPV6, IPV6_V6ONLY, &zero, sizeof(zero));
	struct sockaddr_in6 at = { .sin6_family = AF_INET6, .sin6_port = htons((uint16_t) port), .sin6_addr = in6addr_any };
	if (bind(s, (struct sockaddr*) &at, sizeof(at)) != 0 || listen(s, 4) != 0) {
		snprintf(error, errorSize, "can't take others in on port %d: %s", port, strerror(errno));
		close(s);
		return false;
	}
	n->listener = s;
	n->port = port;
	n->beacon = socket(AF_INET, SOCK_DGRAM, 0);
	if (n->beacon >= 0) {
		setsockopt(n->beacon, SOL_SOCKET, SO_BROADCAST, &one, sizeof(one));
	}
	return true;
}

// "auto": the first host heard on the local network within ten seconds.
static bool netFind(char* host, size_t hostSize, int* port, char* error, size_t errorSize) {
	int const s = socket(AF_INET, SOCK_DGRAM, 0);
	if (s < 0) {
		snprintf(error, errorSize, "can't open a socket: %s", strerror(errno));
		return false;
	}
	int const one = 1;
	setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
	struct sockaddr_in at = { .sin_family = AF_INET, .sin_port = htons(LINK_PORT + 1), .sin_addr.s_addr = htonl(INADDR_ANY) };
	if (bind(s, (struct sockaddr*) &at, sizeof(at)) != 0) {
		snprintf(error, errorSize, "can't listen for a host: %s", strerror(errno));
		close(s);
		return false;
	}
	double const until = seconds() + 10;
	while (seconds() < until) {
		struct pollfd fd = { s, POLLIN, 0 };
		if (poll(&fd, 1, 200) <= 0) {
			continue;
		}
		char text[64];
		struct sockaddr_in from;
		socklen_t fromSize = sizeof(from);
		ssize_t const r = recvfrom(s, text, sizeof(text) - 1, 0, (struct sockaddr*) &from, &fromSize);
		if (r <= 0) {
			continue;
		}
		text[r] = 0;
		if (sscanf(text, "ARQNDS-LINK1 %d", port) == 1) {
			inet_ntop(AF_INET, &from.sin_addr, host, (socklen_t) hostSize);
			close(s);
			return true;
		}
	}
	close(s);
	snprintf(error, errorSize, "no copy is hosting on the local network");
	return false;
}

static bool netConnect(const char* host, int port, char* error, size_t errorSize) {
	char service[16];
	snprintf(service, sizeof(service), "%d", port);
	struct addrinfo hints = { .ai_family = AF_UNSPEC, .ai_socktype = SOCK_STREAM }, *found = NULL;
	int const r = getaddrinfo(host, service, &hints, &found);
	if (r != 0) {
		snprintf(error, errorSize, "can't find %s: %s", host, gai_strerror(r));
		return false;
	}
	int s = -1;
	for (struct addrinfo* a = found; a && s < 0; a = a->ai_next) {
		s = socket(a->ai_family, a->ai_socktype, a->ai_protocol);
		if (s >= 0 && connect(s, a->ai_addr, a->ai_addrlen) != 0) {
			close(s);
			s = -1;
		}
	}
	freeaddrinfo(found);
	if (s < 0) {
		snprintf(error, errorSize, "can't reach %s:%d: %s", host, port, strerror(errno));
		return false;
	}
	int const one = 1;
	setsockopt(s, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
	link_.net.sockets[0] = s;
	return true;
}

bool linkJoinNet(struct NDS* nds, bool host, const char* address, int port, char* error, size_t errorSize) {
	linkLeave(nds);
	struct Net* const n = &link_.net;
	memset(n, 0, offsetof(struct Net, queue));
	n->queued = 0;
	n->listener = n->beacon = -1;
	for (int i = 0; i < LINK_PEERS; ++i) {
		n->sockets[i] = -1;
	}
	port = port > 0 ? port : LINK_PORT;
	int64_t const now = nds->now;
	n->host = host;
	if (host) {
		if (!netListen(port, error, errorSize)) {
			return false;
		}
		link_.me = 0;
		link_.offset = -now;
	} else {
		char found[64];
		const char* where = address;
		if (!address || !*address || !strcmp(address, "auto")) {
			if (!netFind(found, sizeof(found), &port, error, errorSize)) {
				return false;
			}
			where = found;
		}
		char name[256];
		snprintf(name, sizeof(name), "%s", where);
		// "host:port" (an IPv6 address in brackets).
		char* colon = strrchr(name, ':');
		if (name[0] == '[') {
			char* const close = strchr(name, ']');
			colon = close && close[1] == ':' ? close + 1 : NULL;
			if (close) {
				*close = 0;
			}
			memmove(name, name + 1, strlen(name));
			colon = colon ? colon - 1 : NULL;
		} else if (colon && strchr(name, ':') != colon) {
			colon = NULL;
		}
		if (colon) {
			*colon = 0;
			port = atoi(colon + 1);
		}
		if (!netConnect(name, port, error, errorSize)) {
			return false;
		}
		// The host's hello: this copy's place and the time to start from.
		double const until = seconds() + 5;
		uint8_t hello[16];
		size_t got = 0;
		struct Message m;
		while (got < sizeof(m) + sizeof(hello) && seconds() < until) {
			struct pollfd fd = { n->sockets[0], POLLIN, 0 };
			if (poll(&fd, 1, 100) <= 0) {
				continue;
			}
			uint8_t buffer[sizeof(m) + sizeof(hello)];
			ssize_t const r = recv(n->sockets[0], buffer, sizeof(buffer) - got, 0);
			if (r <= 0) {
				break;
			}
			memcpy(n->inbox[0] + got, buffer, (size_t) r);
			got += (size_t) r;
		}
		memcpy(&m, n->inbox[0], sizeof(m));
		if (got < sizeof(m) + sizeof(hello) || m.type != MSG_HELLO) {
			snprintf(error, errorSize, "the host didn't take this copy in");
			netClose(0);
			return false;
		}
		memcpy(hello, n->inbox[0] + sizeof(m), sizeof(hello));
		link_.me = hello[0] % LINK_PEERS;
		int64_t front;
		memcpy(&front, hello + 8, 8);
		link_.offset = front - now;
		n->active[0] = true;
		n->time[0] = front;
	}
	n->on = true;
	n->active[link_.me] = true;
	n->time[link_.me] = now + link_.offset;
	n->sent = n->time[link_.me];
	link_.nds = nds;
	memset(link_.lagging, 0, sizeof(link_.lagging));
	link_.next = now + step();
	link_.mac = nds->firmware[0x3B];
	firmwareSetMacLow(nds->firmware, (uint8_t) (link_.mac ^ link_.me));
	wifiLinkChanged(nds);
	return true;
}

static void netLeave(void) {
	struct Net* const n = &link_.net;
	netSendAll(MSG_LEAVE, (uint8_t) link_.me, NULL, 0, -1);
	for (int i = 0; i < LINK_PEERS; ++i) {
		netClose(i);
	}
	if (n->listener >= 0) {
		close(n->listener);
	}
	if (n->beacon >= 0) {
		close(n->beacon);
	}
	n->listener = n->beacon = -1;
	n->on = false;
	n->waiting = false;
	n->queued = 0;
	memset(n->owed, 0, sizeof(n->owed));
}

// Says to each copy owed it that this one has run past its frame's answer window (now, local time).
static void netOwed(int64_t now) {
	struct Net* const n = &link_.net;
	for (int i = 0; i < LINK_PEERS; ++i) {
		if (n->owed[i] && now >= n->owedDue[i]) {
			uint8_t body[9];
			memcpy(body, &n->owedId[i], 8);
			body[8] = (uint8_t) i;
			n->owed[i] = false;
			netSendAll(MSG_SYNC, (uint8_t) link_.me, body, sizeof(body), -1);
		}
	}
}

// The frames come so far, heard from `when` at the earliest.
static void netDeliver(struct NDS* nds, int64_t when) {
	struct Net* const n = &link_.net;
	for (int k = 0; k < n->queued; ++k) {
		struct LinkFrame* const f = &n->queue[k];
		int64_t const id = f->start;
		f->start -= link_.offset;
		f->end -= link_.offset;
		f->late = 0;
		if (f->start < when) {
			f->late = when - f->start;
			f->end += f->late;
			f->start = when;
		}
		int64_t const window = wifiAnswerWindow(f);
		if (window > 0 && f->from < LINK_PEERS) {
			// An older one still owed goes now.
			if (n->owed[f->from]) {
				n->owedDue[f->from] = INT64_MIN;
				netOwed(INT64_MIN);
			}
			n->owed[f->from] = true;
			n->owedId[f->from] = id;
			n->owedDue[f->from] = f->end + cycles(window);
		}
		wifiHear(nds, f);
	}
	n->queued = 0;
}

static void netStep(struct NDS* nds, int64_t when) {
	struct Net* const n = &link_.net;
	int64_t const t = when + link_.offset;
	n->time[link_.me] = t > n->time[link_.me] ? t : n->time[link_.me];
	// The time goes out every eighth of the slack, and whenever this copy waits.
	if (t - n->sent >= cycles(LINK_NET_SLACK / 8)) {
		netTime(t);
	}
	netBeacon();
	// What it owes goes out before it waits: the one it waits for may be waiting for that.
	netOwed(when);
	netWait(nds, t, false);
	netDeliver(nds, when);
	netOwed(when);
	link_.next = when + step();
}

void linkBarrier(struct NDS* nds, int64_t until) {
	if (!linkJoined(nds) || !link_.net.on) {
		return;
	}
	struct Net* const n = &link_.net;
	int64_t const t = until + link_.offset;
	netTime(t);
	netWait(nds, t, true);
	// And each copy has heard the frame and run past its window, if it was ahead.
	if (n->waiting) {
		for (int i = 0; i < LINK_PEERS; ++i) {
			double started = 0;
			while (i != link_.me && n->active[i] && !n->synced[i] && !link_.lagging[i]) {
				if (started == 0) {
					started = seconds();
				}
				netOwed(nds->now);
				netPump(1);
				netBeacon();
				if (seconds() - started > 2.0) {
					link_.lagging[i] = true;
					fprintf(stderr, "link: copy %d away over two seconds; going on without it\n", i);
				}
			}
		}
		n->waiting = false;
	}
	netDeliver(nds, nds->now);
	netOwed(nds->now);
}

// ---- The file's channel

bool linkJoin(struct NDS* nds, const char* path, char* error, size_t errorSize) {
	linkLeave(nds);
	int const fd = open(path, O_RDWR | O_CREAT, 0600);
	if (fd < 0) {
		snprintf(error, errorSize, "can't open %s: %s", path, strerror(errno));
		return false;
	}
	struct stat st;
	if (fstat(fd, &st) != 0 || (st.st_size < (off_t) sizeof(struct Shared) && ftruncate(fd, sizeof(struct Shared)) != 0)) {
		snprintf(error, errorSize, "can't size %s: %s", path, strerror(errno));
		close(fd);
		return false;
	}
	struct Shared* const s = mmap(NULL, sizeof(struct Shared), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	if (s == MAP_FAILED) {
		snprintf(error, errorSize, "can't map %s: %s", path, strerror(errno));
		close(fd);
		return false;
	}
	lock(s);
	if (s->magic != MAGIC || s->version != VERSION) {
		memset((uint8_t*) s + offsetof(struct Shared, peers), 0, sizeof(struct Shared) - offsetof(struct Shared, peers));
		s->magic = MAGIC;
		s->version = VERSION;
	}
	// A place, where nobody is or a copy that's gone left one; the time the others have come to.
	int me = -1;
	int64_t front = INT64_MIN;
	for (int i = 0; i < LINK_PEERS; ++i) {
		struct Peer* const p = &s->peers[i];
		if (alive(p)) {
			int64_t const t = atomic_load_explicit(&p->time, memory_order_acquire);
			front = t > front ? t : front;
		} else {
			atomic_store_explicit(&p->active, 0, memory_order_release);
			if (me < 0) {
				me = i;
			}
		}
	}
	if (me < 0) {
		unlock(s);
		munmap(s, sizeof(struct Shared));
		close(fd);
		snprintf(error, errorSize, "the channel has %d copies already", LINK_PEERS);
		return false;
	}
	int64_t const now = nds->now;
	link_.offset = front == INT64_MIN ? -now : front - now;
	struct Peer* const p = &s->peers[me];
	p->pid = (int32_t) getpid();
	atomic_store_explicit(&p->time, now + link_.offset, memory_order_release);
	atomic_store_explicit(&p->active, 1, memory_order_release);
	link_.read = atomic_load_explicit(&s->next, memory_order_acquire);
	unlock(s);
	link_.nds = nds;
	link_.shared = s;
	link_.fd = fd;
	link_.me = me;
	memset(link_.lagging, 0, sizeof(link_.lagging));
	link_.next = now + step();
	// Copies started from the same firmware would share its MAC address: each but the first gets
	// another, for as long as it is on the channel (the firmware in memory only).
	link_.mac = nds->firmware[0x3B];
	firmwareSetMacLow(nds->firmware, (uint8_t) (link_.mac ^ me));
	wifiLinkChanged(nds);
	return true;
}

void linkLeave(struct NDS* nds) {
	if (!linkJoined(nds)) {
		return;
	}
	if (link_.net.on) {
		netLeave();
	} else {
		atomic_store_explicit(&link_.shared->peers[link_.me].active, 0, memory_order_release);
		munmap(link_.shared, sizeof(struct Shared));
		close(link_.fd);
	}
	firmwareSetMacLow(nds->firmware, link_.mac);
	link_.shared = NULL;
	link_.nds = NULL;
	wifiLinkChanged(nds);
}

bool linkJoined(const struct NDS* nds) {
	return (link_.shared || link_.net.on) && link_.nds == nds;
}

int64_t linkChannelTime(const struct NDS* nds) {
	return linkJoined(nds) ? nds->now + link_.offset : nds->now;
}

int linkPeers(const struct NDS* nds) {
	if (!linkJoined(nds)) {
		return 0;
	}
	int n = 0;
	if (link_.net.on) {
		netPump(0);
		netBeacon();
		for (int i = 0; i < LINK_PEERS; ++i) {
			n += link_.net.active[i];
		}
		return n;
	}
	for (int i = 0; i < LINK_PEERS; ++i) {
		n += atomic_load_explicit(&link_.shared->peers[i].active, memory_order_acquire) != 0;
	}
	return n;
}

void linkSend(struct NDS* nds, const struct LinkFrame* frame) {
	if (!linkJoined(nds)) {
		return;
	}
	if (link_.net.on) {
		static struct LinkFrame f;
		size_t const bytes = offsetof(struct LinkFrame, data) + (frame->length < LINK_FRAME_MAX ? frame->length : LINK_FRAME_MAX);
		memcpy(&f, frame, bytes);
		f.from = (uint8_t) link_.me;
		f.start += link_.offset;
		f.end += link_.offset;
		// Sent no later than it goes on the air: the copy's time goes first, so others know it.
		netTime(nds->now + link_.offset);
		if (wifiAnswerWindow(&f) > 0) {
			link_.net.waiting = true;
			link_.net.waitId = f.start;
			memset(link_.net.synced, 0, sizeof(link_.net.synced));
		}
		netSendAll(MSG_FRAME, (uint8_t) link_.me, &f, bytes, -1);
		return;
	}
	struct Shared* const s = link_.shared;
	lock(s);
	uint64_t const n = atomic_load_explicit(&s->next, memory_order_relaxed);
	struct Slot* const slot = &s->slots[n % SLOTS];
	atomic_store_explicit(&slot->seq, 0, memory_order_release);
	slot->from = link_.me;
	size_t const bytes = offsetof(struct LinkFrame, data) + (frame->length < LINK_FRAME_MAX ? frame->length : LINK_FRAME_MAX);
	memcpy(&slot->frame, frame, bytes);
	slot->frame.from = (uint8_t) link_.me;
	slot->frame.start += link_.offset;
	slot->frame.end += link_.offset;
	atomic_store_explicit(&slot->seq, n + 1, memory_order_release);
	atomic_store_explicit(&s->next, n + 1, memory_order_release);
	unlock(s);
}

// Waits until every other copy has come to channel time t, or has been away too long.
static void waitFor(int64_t t) {
	struct Shared* const s = link_.shared;
	for (int i = 0; i < LINK_PEERS; ++i) {
		if (i == link_.me) {
			continue;
		}
		struct Peer* const p = &s->peers[i];
		double started = 0, checked = 0;
		unsigned spins = 0;
		while (atomic_load_explicit(&p->active, memory_order_acquire) && atomic_load_explicit(&p->time, memory_order_acquire) < t) {
			if (link_.lagging[i]) {
				break;
			}
			if (++spins < 256) {
				relax();
				continue;
			}
			sched_yield();
			double const now = seconds();
			if (started == 0) {
				started = checked = now;
			} else if (now - checked > 0.1) {
				checked = now;
				if (!alive(p)) {
					atomic_store_explicit(&p->active, 0, memory_order_release);
				} else if (now - started > 2.0) {
					link_.lagging[i] = true;
					fprintf(stderr, "link: copy %d away over two seconds; going on without it\n", i);
				}
			}
		}
		if (link_.lagging[i] && atomic_load_explicit(&p->time, memory_order_acquire) >= t) {
			link_.lagging[i] = false;
		}
	}
}

int64_t linkNext(const struct NDS* nds) {
	return linkJoined(nds) ? link_.next : INT64_MAX;
}

void linkRebase(struct NDS* nds) {
	if (!linkJoined(nds)) {
		return;
	}
	int64_t const t = link_.net.on ? link_.net.time[link_.me]
		: atomic_load_explicit(&link_.shared->peers[link_.me].time, memory_order_acquire);
	link_.offset = t - nds->now;
	link_.next = nds->now + step();
}

void linkStep(struct NDS* nds, int64_t when) {
	if (!linkJoined(nds) || when < link_.next) {
		return;
	}
	if (link_.net.on) {
		netStep(nds, when);
		return;
	}
	struct Shared* const s = link_.shared;
	int64_t const t = when + link_.offset;
	atomic_store_explicit(&s->peers[link_.me].time, t, memory_order_release);
	waitFor(t - cycles(LINK_SLACK));
	// The frames sent since, the others': each copied, then checked it wasn't written over meanwhile.
	uint64_t const next = atomic_load_explicit(&s->next, memory_order_acquire);
	if (next - link_.read > SLOTS) {
		link_.read = next - SLOTS;
	}
	static struct LinkFrame frame;
	for (; link_.read < next; ++link_.read) {
		struct Slot* const slot = &s->slots[link_.read % SLOTS];
		if (atomic_load_explicit(&slot->seq, memory_order_acquire) != link_.read + 1 || slot->from == link_.me) {
			continue;
		}
		size_t const length = slot->frame.length < LINK_FRAME_MAX ? slot->frame.length : LINK_FRAME_MAX;
		memcpy(&frame, &slot->frame, offsetof(struct LinkFrame, data) + length);
		if (atomic_load_explicit(&slot->seq, memory_order_acquire) != link_.read + 1) {
			continue;
		}
		frame.start -= link_.offset;
		frame.end -= link_.offset;
		// Late only from a copy that was away: heard from now.
		frame.late = 0;
		if (frame.start < when) {
			frame.late = when - frame.start;
			frame.end += frame.late;
			frame.start = when;
		}
		wifiHear(nds, &frame);
	}
	link_.next = when + step();
}

#endif
