/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 * Licensed under the GNU General Public License, version 2 or (at your option) any later version: see LICENSE. */
#include "video.h"

#include "gpu3d.h"
#include "nds.h"

// The display registers of the two 2D engines ("DS Video", and the GBA's LCD I/O chapters for the
// registers the DS kept).

static void merge(uint16_t* reg, uint16_t value, uint16_t mask) {
	*reg = (uint16_t) ((*reg & ~mask) | (value & mask));
}

static void merge32(uint32_t* reg, uint32_t value, uint32_t mask) {
	*reg = (*reg & ~mask) | (value & mask);
}

// A 28-bit signed reference point, as written a halfword at a time.
static void mergePoint(int32_t* reg, int32_t* now, uint32_t offset, uint16_t value, uint16_t mask) {
	uint32_t v = (uint32_t) *reg;
	merge32(&v, (uint32_t) value << ((offset & 2) * 8), (uint32_t) mask << ((offset & 2) * 8));
	v = (uint32_t) ((int32_t) (v << 4) >> 4);
	*reg = (int32_t) v;
	*now = (int32_t) v;
}

uint16_t videoReadRegister(struct NDS* nds, uint32_t a) {
	struct Engine2D* e = a >= 0x1000 ? &nds->engineB : &nds->engineA;
	uint32_t r = a & 0xFFF;
	switch (r) {
	case 0x000:
		return (uint16_t) e->dispcnt;
	case 0x002:
		return (uint16_t) (e->dispcnt >> 16);
	case 0x004:
		return a < 0x1000 ? nds->dispstat9 : 0;
	case 0x006:
		return a < 0x1000 ? nds->vcount : 0;
	case 0x008:
	case 0x00A:
	case 0x00C:
	case 0x00E:
		return e->bgcnt[(r - 8) / 2];
	case 0x048:
		return e->winin;
	case 0x04A:
		return e->winout;
	case 0x050:
		return e->bldcnt;
	case 0x052:
		return e->bldalpha;
	case 0x060:
		if (a >= 0x1000) {
			return 0;
		}
		gpu3dSyncOverflow(nds);
		return nds->disp3dcnt;
	case 0x064:
		return a < 0x1000 ? (uint16_t) nds->dispcapcnt : 0;
	case 0x066:
		return a < 0x1000 ? (uint16_t) (nds->dispcapcnt >> 16) : 0;
	case 0x06C:
		return e->masterBright;
	}
	return 0;
}

void videoWriteRegister(struct NDS* nds, uint32_t a, uint16_t v, uint16_t mask) {
	bool const b = a >= 0x1000;
	struct Engine2D* e = b ? &nds->engineB : &nds->engineA;
	uint32_t r = a & 0xFFF;
	switch (r) {
	case 0x000:
	case 0x002: {
		uint32_t m = (uint32_t) mask << ((r & 2) * 8);
		// Engine B has no 3D, no display modes 2-3, no large screen tile base or capture.
		if (b) {
			m &= 0xC0B1FFF7;
		}
		merge32(&e->dispcnt, (uint32_t) v << ((r & 2) * 8), m);
		return;
	}
	case 0x004:
		if (!b) {
			merge(&nds->dispstat9, v, mask & 0xFFB8);
		}
		return;
	case 0x006:
		return;
	case 0x008:
	case 0x00A:
	case 0x00C:
	case 0x00E:
		merge(&e->bgcnt[(r - 8) / 2], v, mask);
		return;
	case 0x010:
	case 0x014:
	case 0x018:
	case 0x01C:
		merge(&e->bghofs[(r - 0x10) / 4], v, mask & 0x1FF);
		return;
	case 0x012:
	case 0x016:
	case 0x01A:
	case 0x01E:
		merge(&e->bgvofs[(r - 0x12) / 4], v, mask & 0x1FF);
		return;
	case 0x020:
	case 0x030: {
		uint16_t x = (uint16_t) e->bgpa[(r - 0x20) / 0x10];
		merge(&x, v, mask);
		e->bgpa[(r - 0x20) / 0x10] = (int16_t) x;
		return;
	}
	case 0x022:
	case 0x032: {
		uint16_t x = (uint16_t) e->bgpb[(r - 0x22) / 0x10];
		merge(&x, v, mask);
		e->bgpb[(r - 0x22) / 0x10] = (int16_t) x;
		return;
	}
	case 0x024:
	case 0x034: {
		uint16_t x = (uint16_t) e->bgpc[(r - 0x24) / 0x10];
		merge(&x, v, mask);
		e->bgpc[(r - 0x24) / 0x10] = (int16_t) x;
		return;
	}
	case 0x026:
	case 0x036: {
		uint16_t x = (uint16_t) e->bgpd[(r - 0x26) / 0x10];
		merge(&x, v, mask);
		e->bgpd[(r - 0x26) / 0x10] = (int16_t) x;
		return;
	}
	case 0x028:
	case 0x02A:
	case 0x038:
	case 0x03A: {
		int i = r >= 0x30;
		mergePoint(&e->bgx[i], &e->bgxNow[i], r, v, mask);
		return;
	}
	case 0x02C:
	case 0x02E:
	case 0x03C:
	case 0x03E: {
		int i = r >= 0x30;
		mergePoint(&e->bgy[i], &e->bgyNow[i], r, v, mask);
		return;
	}
	case 0x040:
	case 0x042:
		merge(&e->winh[(r - 0x40) / 2], v, mask);
		return;
	case 0x044:
	case 0x046:
		merge(&e->winv[(r - 0x44) / 2], v, mask);
		return;
	case 0x048:
		merge(&e->winin, v, mask & 0x3F3F);
		return;
	case 0x04A:
		merge(&e->winout, v, mask & 0x3F3F);
		return;
	case 0x04C:
		merge(&e->mosaic, v, mask);
		return;
	case 0x050:
		merge(&e->bldcnt, v, mask & 0x3FFF);
		return;
	case 0x052:
		merge(&e->bldalpha, v, mask & 0x1F1F);
		return;
	case 0x054:
		merge(&e->bldy, v, mask & 0x1F);
		return;
	case 0x060:
		if (!b) {
			gpu3dSyncOverflow(nds);
			merge(&nds->disp3dcnt, v, mask & 0x7FFF);
			// Bits 12 and 13 acknowledge by writing 1.
			nds->disp3dcnt &= ~(v & mask & 0x3000);
		}
		return;
	case 0x064:
	case 0x066:
		if (!b) {
			merge32(&nds->dispcapcnt, (uint32_t) v << ((r & 2) * 8), (uint32_t) (mask & (r == 0x64 ? 0x1F1F : 0xEF3F)) << ((r & 2) * 8));
			// A capture draws its frame, the next: a 3D frame left waiting for that frame, as it was
			// to be skipped, starts now. That's the one waiting from line 214 on (gpu3dRender); before
			// it, the one waiting is this frame's.
			if ((nds->dispcapcnt & 0x80000000u) && nds->vcount >= 214) {
				gpu3dNeed(nds);
			}
		}
		return;
	case 0x068:
	case 0x06A:
		if (!b) {
			merge32(&nds->dispMmemFifo, (uint32_t) v << ((r & 2) * 8), (uint32_t) mask << ((r & 2) * 8));
		}
		return;
	case 0x06C:
		merge(&e->masterBright, v, mask & 0xC01F);
		return;
	}
}
