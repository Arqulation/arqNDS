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

#else

#include <errno.h>
#include <fcntl.h>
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
enum { MAGIC = 0x4B4E4C41, VERSION = 2, SLOTS = 128 };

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

static struct {
	struct NDS* nds;
	struct Shared* shared;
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
	if (!link_.shared || link_.nds != nds) {
		return;
	}
	atomic_store_explicit(&link_.shared->peers[link_.me].active, 0, memory_order_release);
	firmwareSetMacLow(nds->firmware, link_.mac);
	munmap(link_.shared, sizeof(struct Shared));
	close(link_.fd);
	link_.shared = NULL;
	link_.nds = NULL;
	wifiLinkChanged(nds);
}

bool linkJoined(const struct NDS* nds) {
	return link_.shared && link_.nds == nds;
}

int linkPeers(const struct NDS* nds) {
	if (!linkJoined(nds)) {
		return 0;
	}
	int n = 0;
	for (int i = 0; i < LINK_PEERS; ++i) {
		n += atomic_load_explicit(&link_.shared->peers[i].active, memory_order_acquire) != 0;
	}
	return n;
}

void linkSend(struct NDS* nds, const struct LinkFrame* frame) {
	if (!linkJoined(nds)) {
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
	int64_t const t = atomic_load_explicit(&link_.shared->peers[link_.me].time, memory_order_acquire);
	link_.offset = t - nds->now;
	link_.next = nds->now + step();
}

void linkStep(struct NDS* nds, int64_t when) {
	if (!linkJoined(nds) || when < link_.next) {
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
		if (frame.start < when) {
			frame.end += when - frame.start;
			frame.start = when;
		}
		wifiHear(nds, &frame);
	}
	link_.next = when + step();
}

#endif
