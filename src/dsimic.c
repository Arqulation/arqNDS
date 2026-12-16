/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 * Licensed under the GNU General Public License, version 2 or (at your option) any later version: see LICENSE. */
#include "dsi.h"

#include <stdlib.h>
#include <string.h>

// The DSi's own microphone port, MIC_CNT and MIC_DATA at 4004600h ("DSi Microphone and SoundExt").
// While SNDEXCNT bit 15 and MIC_CNT bit 15 are set and its format isn't 3, a sample arrives at the
// I2S rate (SNDEXCNT bit 13: 32.73 or 47.61 kHz) divided by MIC_CNT bits 2-3 plus 1: the frontend's
// microphone sound at that moment. Halfwords fill a FIFO of 16 words, each sample twice in the
// "make stereo" format (0); a sample arriving at a full FIFO sets the overrun flag, which stops it
// until the FIFO is cleared (bit 12, with bit 15 clear). The FIFO half full or full raises IF2 bit
// 14 as bits 13-14 ask, and with 8 words in it NDMA's microphone mode (0Ch) takes a block.

// The port lives beside the machine, as the DSP does (dsidsp.c), so the machine's structs and every
// state's layout are as they were; states hold it in a section of their own.
struct DsiMic {
	uint32_t fifo[16];
	uint8_t head;
	uint8_t count;
	uint8_t overrun;
	// A halfword waiting for its word's second half.
	uint8_t halfDone;
	uint16_t half;
};

static struct {
	const struct NDS* nds;
	struct DsiMic* mic;
} owners[8];

enum { IRQ2_MIC = 1 << 14 };

static struct DsiMic* find(const struct NDS* nds) {
	for (size_t i = 0; i < sizeof(owners) / sizeof(owners[0]); ++i) {
		if (owners[i].nds == nds) {
			return owners[i].mic;
		}
	}
	return NULL;
}

static struct DsiMic* make(const struct NDS* nds) {
	struct DsiMic* m = find(nds);
	for (size_t i = 0; !m && i < sizeof(owners) / sizeof(owners[0]); ++i) {
		if (!owners[i].nds) {
			m = calloc(1, sizeof(*m));
			if (m) {
				owners[i].nds = nds;
				owners[i].mic = m;
			}
			return m;
		}
	}
	return m;
}

void dsiMicDestroy(struct NDS* nds) {
	for (size_t i = 0; i < sizeof(owners) / sizeof(owners[0]); ++i) {
		if (owners[i].nds == nds) {
			free(owners[i].mic);
			owners[i].nds = NULL;
			owners[i].mic = NULL;
		}
	}
}

static bool running(const struct NDS* nds, const struct DsiMic* m) {
	uint32_t const c = nds->dsi->micControl;
	return (nds->dsi->soundExt & 0x8000) && (c & 0x8000) && (c & 3) != 3 && !(m && m->overrun);
}

// A sample's spacing in the machine's clock (2 x 33.51 MHz): 2048 at 32.73 kHz, 1408 at 47.61.
static int64_t period(const struct NDS* nds) {
	int64_t const base = (nds->dsi->soundExt & 0x2000) ? 1408 : 2048;
	return base * (int64_t) (((nds->dsi->micControl >> 2) & 3) + 1);
}

// After a change to MIC_CNT or SNDEXCNT: the next sample, or none.
void dsiMicUpdate(struct NDS* nds) {
	if (!nds->dsiMode) {
		return;
	}
	struct DsiMic* m = find(nds);
	if (running(nds, m)) {
		if (nds->events[EV_MIC] == INT64_MAX) {
			ndsSchedule(nds, EV_MIC, nds->now + period(nds));
		}
	} else {
		ndsUnschedule(nds, EV_MIC);
	}
}

static void push(struct NDS* nds, struct DsiMic* m, uint16_t half) {
	if (!m->halfDone) {
		m->half = half;
		m->halfDone = 1;
		return;
	}
	m->halfDone = 0;
	if (m->count == 16) {
		m->overrun = 1;
		return;
	}
	m->fifo[(m->head + m->count) & 15] = m->half | (uint32_t) half << 16;
	m->count++;
	unsigned const irq = (nds->dsi->micControl >> 13) & 3;
	if ((m->count == 8 && (irq == 1 || irq == 3)) || (m->count == 16 && irq == 2)) {
		ndsRequestIrq7Ext(nds, IRQ2_MIC);
	}
	if (m->count >= 8) {
		ndmaTrigger(nds, false, 0x0C);
	}
}

void dsiMicEvent(struct NDS* nds, int64_t when) {
	if (!nds->dsiMode) {
		return;
	}
	struct DsiMic* m = make(nds);
	if (!m || !running(nds, m)) {
		return;
	}
	int64_t const t = when - nds->micStart;
	int64_t const at = t < 0 ? 0 : t * NDS_MIC_RATE / (2 * (int64_t) NDS_BUS_HZ);
	uint16_t const sample = (uint16_t) (at < nds->micCount ? nds->mic[at] : 0);
	push(nds, m, sample);
	if ((nds->dsi->micControl & 3) == 0) {
		push(nds, m, sample);
	}
	if (running(nds, m)) {
		ndsSchedule(nds, EV_MIC, when + period(nds));
	}
}

uint16_t dsiMicControl(const struct NDS* nds) {
	const struct DsiMic* m = find(nds);
	unsigned const count = m ? m->count : 0;
	return (uint16_t) ((nds->dsi->micControl & 0xE00F) | (count == 0 ? 0x100 : 0) | (count >= 8 ? 0x200 : 0) | (count == 16 ? 0x400 : 0)
	                   | (m && m->overrun ? 0x800 : 0));
}

void dsiMicWriteControl(struct NDS* nds, uint16_t value) {
	bool const wasOn = nds->dsi->micControl & 0x8000;
	nds->dsi->micControl = (nds->dsi->micControl & ~0xE00Fu) | (value & 0xE00F);
	if ((value & 0x1000) && !wasOn) {
		struct DsiMic* m = find(nds);
		if (m) {
			memset(m, 0, sizeof(*m));
		}
	}
	dsiMicUpdate(nds);
}

uint32_t dsiMicReadData(struct NDS* nds) {
	struct DsiMic* m = find(nds);
	if (!m || !m->count) {
		return 0;
	}
	uint32_t const word = m->fifo[m->head];
	m->head = (uint8_t) ((m->head + 1) & 15);
	m->count--;
	return word;
}

bool dsiMicDataRequest(const struct NDS* nds) {
	const struct DsiMic* m = find(nds);
	return m && m->count >= 8;
}

size_t dsiMicStateSize(void) {
	return sizeof(struct DsiMic);
}

void dsiMicStateSave(const struct NDS* nds, uint8_t* at) {
	const struct DsiMic* m = find(nds);
	if (m) {
		memcpy(at, m, sizeof(*m));
	} else {
		memset(at, 0, sizeof(struct DsiMic));
	}
}

void dsiMicStateLoad(struct NDS* nds, const uint8_t* at) {
	if (!at) {
		dsiMicDestroy(nds);
		return;
	}
	struct DsiMic* m = make(nds);
	if (m) {
		memcpy(m, at, sizeof(*m));
	}
}
