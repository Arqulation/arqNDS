/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 * Licensed under the GNU General Public License, version 2 or (at your option) any later version: see LICENSE. */
#include "nds.h"

#include "gpu3d.h"
#include "video.h"

#include <stdlib.h>
#include <string.h>

// The two 2D engines, a line at a time ("DS Video" and the GBA's LCD chapters it builds on): BGs in
// text, affine, extended and bitmap modes, 3D as engine A's BG0, OBJs, windows, mosaic, color
// special effects, master brightness, VRAM display mode and display capture.
//
// Pixels are kept as 18-bit RGB (6 bits per channel: R 0-5, G 6-11, B 12-17) with flags above:
// opaque, from 3D (with its 5-bit alpha), and the OBJ attributes the compositor needs.

enum {
	PX_OPAQUE = 1u << 31,
	PX_3D = 1u << 30,
	PX_SEMI = 1u << 29,
	PX_BITMAP = 1u << 28,
	PX_ALPHA_SHIFT = 18,
	PX_RGB = 0x3FFFF,
};

static uint32_t rgb6(uint16_t c) {
	uint32_t r = c & 0x1F, g = (c >> 5) & 0x1F, b = (c >> 10) & 0x1F;
	return r << 1 | g << 7 | b << 13;
}

static uint16_t read16(const uint8_t* p) {
	return (uint16_t) (p[0] | p[1] << 8);
}

// Per engine, per line state.
struct Line {
	uint32_t bg[4][256];
	uint32_t obj[256];
	uint8_t objPriority[256];
	uint8_t objWindow[256];
	bool bgOn[4];
};

static struct Line lines[2];
// Window vertical states, latched per line as the hardware compares VCOUNT's low 8 bits.
static bool winVertical[2][2];
static bool capturing;

static const uint8_t* bgVram(struct NDS* nds, bool b, uint32_t offset) {
	return vramAt(nds, b ? nds->vramBgB : nds->vramBgA, offset & (b ? 0x1FFFF : 0x7FFFF));
}

static uint16_t bgVram16(struct NDS* nds, bool b, uint32_t offset) {
	const uint8_t* p = bgVram(nds, b, offset & ~1u);
	return p ? read16(p) : 0;
}

static uint8_t bgVram8(struct NDS* nds, bool b, uint32_t offset) {
	const uint8_t* p = bgVram(nds, b, offset);
	return p ? *p : 0;
}

static uint16_t standardColor(struct NDS* nds, bool b, bool obj, unsigned index) {
	const uint8_t* pal = nds->palette + (b ? 0x400 : 0) + (obj ? 0x200 : 0);
	return read16(pal + (index & 0xFF) * 2);
}

// A BG's extended palette slot: BG0 and BG1 can take slots 2 and 3 (BGxCNT bit 13).
static const uint8_t* bgExtSlot(struct NDS* nds, bool b, int bg, uint16_t control) {
	int slot = bg;
	if (bg < 2 && (control & 0x2000)) {
		slot += 2;
	}
	const uint16_t* table = b ? nds->vramBgExtB : nds->vramBgExtA;
	return vramSlot(nds, table[slot], slot);
}

static uint32_t paletteColor(struct NDS* nds, bool b, unsigned index, unsigned palette, bool extended, const uint8_t* slot) {
	if (extended) {
		if (!slot) {
			return 0;
		}
		return PX_OPAQUE | rgb6(read16(slot + (palette * 256 + index) * 2));
	}
	return PX_OPAQUE | rgb6(standardColor(nds, b, false, index));
}

static void textBg(struct NDS* nds, bool b, struct Engine2D* e, int bg, int line, uint32_t* out) {
	uint16_t const control = e->bgcnt[bg];
	unsigned const width = (control & 0x4000) ? 512 : 256;
	unsigned const height = (control & 0x8000) ? 512 : 256;
	uint32_t const charBase = ((control >> 2) & 0xF) * 0x4000 + (b ? 0 : ((e->dispcnt >> 24) & 7) * 0x10000);
	uint32_t const screenBase = ((control >> 8) & 0x1F) * 0x800 + (b ? 0 : ((e->dispcnt >> 27) & 7) * 0x10000);
	bool const color256 = control & 0x80;
	bool const extended = color256 && (e->dispcnt & (1u << 30));
	const uint8_t* slot = extended ? bgExtSlot(nds, b, bg, control) : NULL;
	bool const mosaic = control & 0x40;
	int const mh = mosaic ? (e->mosaic & 0xF) + 1 : 1;
	int const mv = mosaic ? ((e->mosaic >> 4) & 0xF) + 1 : 1;
	int const ly = line - line % mv;
	unsigned const y = (unsigned) (e->bgvofs[bg] + ly) & (height - 1);
	for (int px = 0; px < 256; ++px) {
		int sx = px - px % mh;
		unsigned x = (unsigned) (e->bghofs[bg] + sx) & (width - 1);
		unsigned block = (x >> 8) + (y >> 8) * (width >> 8);
		uint32_t at = screenBase + block * 0x800 + ((y & 255) >> 3) * 64 + ((x & 255) >> 3) * 2;
		uint16_t entry = bgVram16(nds, b, at);
		unsigned tx = x & 7, ty = y & 7;
		if (entry & 0x400) {
			tx = 7 - tx;
		}
		if (entry & 0x800) {
			ty = 7 - ty;
		}
		unsigned tile = entry & 0x3FF;
		unsigned index;
		if (color256) {
			index = bgVram8(nds, b, charBase + tile * 64 + ty * 8 + tx);
		} else {
			uint8_t pair = bgVram8(nds, b, charBase + tile * 32 + ty * 4 + tx / 2);
			index = (tx & 1) ? pair >> 4 : pair & 0xF;
		}
		if (!index) {
			out[px] = 0;
			continue;
		}
		if (color256) {
			out[px] = paletteColor(nds, b, index, entry >> 12, extended, slot);
		} else {
			out[px] = PX_OPAQUE | rgb6(standardColor(nds, b, false, (entry >> 12) * 16 + index));
		}
	}
}

enum { AFFINE, AFFINE_EXT, BITMAP256, BITMAP_DIRECT, BITMAP_LARGE };

static void affineBg(struct NDS* nds, bool b, struct Engine2D* e, int bg, int kind, uint32_t* out) {
	uint16_t const control = e->bgcnt[bg];
	int const i = bg - 2;
	int const pa = e->bgpa[i], pc = e->bgpc[i];
	bool const wrap = control & 0x2000;
	unsigned width, height;
	unsigned const size = (control >> 14) & 3;
	switch (kind) {
	case AFFINE:
	case AFFINE_EXT:
		width = height = 128u << size;
		break;
	case BITMAP_LARGE:
		width = size ? 1024 : 512;
		height = size ? 512 : 1024;
		break;
	default: {
		static const unsigned w[4] = { 128, 256, 512, 512 };
		static const unsigned h[4] = { 128, 256, 256, 512 };
		width = w[size];
		height = h[size];
		break;
	}
	}
	uint32_t const charBase = ((control >> 2) & 0xF) * 0x4000 + (b ? 0 : ((e->dispcnt >> 24) & 7) * 0x10000);
	uint32_t const screenBase = ((control >> 8) & 0x1F) * 0x800 + (b ? 0 : ((e->dispcnt >> 27) & 7) * 0x10000);
	uint32_t const bitmapBase = ((control >> 8) & 0x1F) * 0x4000;
	bool const extended = (e->dispcnt & (1u << 30)) != 0;
	const uint8_t* slot = (kind == AFFINE_EXT && extended) ? bgExtSlot(nds, b, bg, control) : NULL;
	bool const mosaic = control & 0x40;
	int const mh = mosaic ? (e->mosaic & 0xF) + 1 : 1;
	for (int px = 0; px < 256; ++px) {
		int sx = px - px % mh;
		int32_t cx = e->bgxNow[i] + pa * sx;
		int32_t cy = e->bgyNow[i] + pc * sx;
		int32_t ix = cx >> 8, iy = cy >> 8;
		if (wrap) {
			ix &= (int32_t) width - 1;
			iy &= (int32_t) height - 1;
		} else if (ix < 0 || iy < 0 || ix >= (int32_t) width || iy >= (int32_t) height) {
			out[px] = 0;
			continue;
		}
		unsigned ux = (unsigned) ix, uy = (unsigned) iy;
		switch (kind) {
		case AFFINE: {
			uint8_t tile = bgVram8(nds, b, screenBase + (uy >> 3) * (width >> 3) + (ux >> 3));
			uint8_t index = bgVram8(nds, b, charBase + tile * 64u + (uy & 7) * 8 + (ux & 7));
			out[px] = index ? PX_OPAQUE | rgb6(standardColor(nds, b, false, index)) : 0;
			break;
		}
		case AFFINE_EXT: {
			uint16_t entry = bgVram16(nds, b, screenBase + ((uy >> 3) * (width >> 3) + (ux >> 3)) * 2);
			unsigned tx = ux & 7, ty = uy & 7;
			if (entry & 0x400) {
				tx = 7 - tx;
			}
			if (entry & 0x800) {
				ty = 7 - ty;
			}
			uint8_t index = bgVram8(nds, b, charBase + (entry & 0x3FFu) * 64 + ty * 8 + tx);
			out[px] = index ? paletteColor(nds, b, index, entry >> 12, extended, slot) : 0;
			break;
		}
		case BITMAP256: {
			uint8_t index = bgVram8(nds, b, bitmapBase + uy * width + ux);
			out[px] = index ? PX_OPAQUE | rgb6(standardColor(nds, b, false, index)) : 0;
			break;
		}
		case BITMAP_DIRECT: {
			uint16_t c = bgVram16(nds, b, bitmapBase + (uy * width + ux) * 2);
			out[px] = (c & 0x8000) ? PX_OPAQUE | rgb6(c) : 0;
			break;
		}
		case BITMAP_LARGE: {
			uint8_t index = bgVram8(nds, b, uy * width + ux);
			out[px] = index ? PX_OPAQUE | rgb6(standardColor(nds, b, false, index)) : 0;
			break;
		}
		}
	}
}

// 3D as engine A's BG0: 256 pixels then 256 transparent, scrolled by BG0HOFS ("DS 3D Final 2D
// Output").
static void bg3d(struct NDS* nds, struct Engine2D* e, int line, uint32_t* out) {
	const uint32_t* src = gpu3dLine(nds, line);
	for (int px = 0; px < 256; ++px) {
		unsigned x = (unsigned) (px + e->bghofs[0]) & 511;
		if (x >= 256) {
			out[px] = 0;
			continue;
		}
		uint32_t p = src[x];
		unsigned alpha = (p >> 24) & 0x1F;
		out[px] = alpha ? PX_OPAQUE | PX_3D | (uint32_t) alpha << PX_ALPHA_SHIFT | (p & PX_RGB) : 0;
	}
}

// OBJs.

static const uint8_t objWidths[4][4] = { { 8, 16, 32, 64 }, { 16, 32, 32, 64 }, { 8, 8, 16, 32 }, { 8, 8, 8, 8 } };
static const uint8_t objHeights[4][4] = { { 8, 16, 32, 64 }, { 8, 8, 16, 32 }, { 16, 32, 32, 64 }, { 8, 8, 8, 8 } };

static const uint8_t* objVram(struct NDS* nds, bool b, uint32_t offset) {
	return vramAt(nds, b ? nds->vramObjB : nds->vramObjA, offset & (b ? 0x1FFFF : 0x3FFFF));
}

static void objects(struct NDS* nds, bool b, struct Engine2D* e, int line, struct Line* l) {
	memset(l->obj, 0, sizeof(l->obj));
	memset(l->objPriority, 4, sizeof(l->objPriority));
	memset(l->objWindow, 0, sizeof(l->objWindow));
	if (!(e->dispcnt & 0x1000) || getenv("NDS_NO_OBJ")) {
		return;
	}
	const uint8_t* oam = nds->oam + (b ? 0x400 : 0);
	uint32_t const dispcnt = e->dispcnt;
	bool const ext = dispcnt & (1u << 31);
	const uint8_t* extSlot = ext ? vramSlot(nds, b ? nds->vramObjExtB : nds->vramObjExtA, 0) : NULL;
	int const omh = (e->mosaic >> 8) & 0xF;
	int const omv = (e->mosaic >> 12) & 0xF;
	for (int n = 0; n < 128; ++n) {
		const uint8_t* o = oam + n * 8;
		uint16_t a0 = read16(o), a1 = read16(o + 2), a2 = read16(o + 4);
		bool affine = a0 & 0x100;
		if (!affine && (a0 & 0x200)) {
			continue;
		}
		int mode = (a0 >> 10) & 3;
		int shape = (a0 >> 14) & 3, size = (a1 >> 14) & 3;
		int w = objWidths[shape][size], h = objHeights[shape][size];
		int bw = w, bh = h;
		if (affine && (a0 & 0x200)) {
			bw *= 2;
			bh *= 2;
		}
		int y = a0 & 0xFF;
		// OBJs that run off the bottom also show at the top ("OBJ Vertical Wrap").
		int dy = (line - y) & 0xFF;
		if (dy >= bh) {
			continue;
		}
		bool mosaic = a0 & 0x1000;
		if (mosaic) {
			int mline = line - line % (omv + 1);
			int mdy = (mline - y) & 0xFF;
			dy = mdy < bh ? mdy : 0;
		}
		int x = a1 & 0x1FF;
		if (x & 0x100) {
			x -= 512;
		}
		int priority = (a2 >> 10) & 3;
		bool color256 = a0 & 0x2000;
		int16_t pa = 0x100, pb = 0, pc = 0, pd = 0x100;
		if (affine) {
			int param = (a1 >> 9) & 0x1F;
			pa = (int16_t) read16(oam + param * 32 + 6);
			pb = (int16_t) read16(oam + param * 32 + 14);
			pc = (int16_t) read16(oam + param * 32 + 22);
			pd = (int16_t) read16(oam + param * 32 + 30);
		}
		unsigned tile = a2 & 0x3FF;
		for (int bx = 0; bx < bw; ++bx) {
			int sx = x + bx;
			if (sx < 0 || sx >= 256) {
				continue;
			}
			int fx = bx;
			if (mosaic && omh) {
				fx = bx - sx % (omh + 1);
				if (fx < 0) {
					fx = 0;
				}
			}
			int tx, ty;
			if (affine) {
				int cx = fx - bw / 2, cy = dy - bh / 2;
				tx = ((pa * cx + pb * cy) >> 8) + w / 2;
				ty = ((pc * cx + pd * cy) >> 8) + h / 2;
				if (tx < 0 || ty < 0 || tx >= w || ty >= h) {
					continue;
				}
			} else {
				tx = (a1 & 0x1000) ? w - 1 - fx : fx;
				ty = (a1 & 0x2000) ? h - 1 - dy : dy;
			}
			uint32_t color;
			if (mode == 3) {
				// A bitmap OBJ: 15-bit color with an alpha bit, its alpha in attribute 2 bits 12-15.
				uint32_t base;
				if (dispcnt & 0x40) {
					uint32_t boundary = (dispcnt & (1u << 22)) ? 256 : 128;
					base = tile * boundary + (uint32_t) (ty * w + tx) * 2;
				} else {
					uint32_t maskX = (dispcnt & 0x20) ? 0x1F : 0x0F;
					uint32_t stride = (dispcnt & 0x20) ? 512 : 256;
					base = (tile & maskX) * 0x10 + (tile & ~maskX) * 0x80 + (uint32_t) ty * stride + (uint32_t) tx * 2;
				}
				const uint8_t* p = objVram(nds, b, base);
				uint16_t c = p ? read16(p) : 0;
				unsigned alpha = a2 >> 12;
				if (!(c & 0x8000) || !alpha) {
					continue;
				}
				color = PX_OPAQUE | PX_BITMAP | (uint32_t) alpha << PX_ALPHA_SHIFT | rgb6(c);
			} else {
				uint32_t offset;
				unsigned index;
				int const bytesPerTile = color256 ? 64 : 32;
				if (dispcnt & 0x10) {
					uint32_t boundary = 32u << ((dispcnt >> 20) & 3);
					offset = tile * boundary + (uint32_t) ((ty / 8) * (w / 8) + tx / 8) * (uint32_t) bytesPerTile;
				} else {
					unsigned t = tile + (unsigned) (ty / 8) * 32 + (unsigned) (tx / 8) * (color256 ? 2 : 1);
					offset = (t & 0x3FF) * 32;
				}
				if (color256) {
					const uint8_t* p = objVram(nds, b, offset + (uint32_t) (ty & 7) * 8 + (uint32_t) (tx & 7));
					index = p ? *p : 0;
				} else {
					const uint8_t* p = objVram(nds, b, offset + (uint32_t) (ty & 7) * 4 + (uint32_t) (tx & 7) / 2);
					uint8_t pair = p ? *p : 0;
					index = (tx & 1) ? pair >> 4 : pair & 0xF;
				}
				if (!index) {
					continue;
				}
				if (mode == 2) {
					l->objWindow[sx] = 1;
					continue;
				}
				uint16_t c;
				if (color256) {
					if (ext) {
						c = extSlot ? read16(extSlot + ((a2 >> 12) * 256 + index) * 2) : 0;
					} else {
						c = standardColor(nds, b, true, index);
					}
				} else {
					c = standardColor(nds, b, true, (a2 >> 12) * 16 + index);
				}
				color = PX_OPAQUE | rgb6(c) | (mode == 1 ? PX_SEMI : 0);
			}
			// Priority, then OAM order: the first OBJ at a priority keeps the pixel.
			if (priority < l->objPriority[sx]) {
				l->obj[sx] = color;
				l->objPriority[sx] = (uint8_t) priority;
			}
		}
	}
}

// Windows: the vertical state follows VCOUNT's low 8 bits every line, including VBlank ("DS Window
// Glitches").
void video2dWindowLine(struct NDS* nds, int line) {
	for (int b = 0; b < 2; ++b) {
		struct Engine2D* e = b ? &nds->engineB : &nds->engineA;
		for (int w = 0; w < 2; ++w) {
			int y1 = e->winv[w] >> 8, y2 = e->winv[w] & 0xFF;
			int ly = line & 0xFF;
			if (ly == y1) {
				winVertical[b][w] = true;
			}
			if (ly == y2) {
				winVertical[b][w] = false;
			}
		}
	}
}

static uint8_t windowMask(const struct Engine2D* e, bool b, int x, const struct Line* l) {
	uint32_t const dispcnt = e->dispcnt;
	if (!(dispcnt & 0xE000)) {
		return 0x3F;
	}
	for (int w = 0; w < 2; ++w) {
		if (!(dispcnt & (0x2000u << w)) || !winVertical[b][w]) {
			continue;
		}
		int x1 = e->winh[w] >> 8, x2 = e->winh[w] & 0xFF;
		// X2=0 means 256; X1=X2=0 shows no window.
		if (x1 == 0 && x2 == 0) {
			continue;
		}
		if (x2 == 0) {
			x2 = 256;
		}
		bool inside = x1 <= x2 ? (x >= x1 && x < x2) : (x >= x1 || x < x2);
		if (inside) {
			return (uint8_t) ((e->winin >> (8 * w)) & 0x3F);
		}
	}
	if ((dispcnt & 0x8000) && l->objWindow[x]) {
		return (uint8_t) ((e->winout >> 8) & 0x3F);
	}
	return (uint8_t) (e->winout & 0x3F);
}

static uint32_t blend(uint32_t a, uint32_t b, int eva, int evb) {
	uint32_t out = 0;
	for (int s = 0; s < 18; s += 6) {
		int ca = (int) ((a >> s) & 63), cb = (int) ((b >> s) & 63);
		int c = (ca * eva + cb * evb) / 16;
		out |= (uint32_t) (c > 63 ? 63 : c) << s;
	}
	return out;
}

static uint32_t brighten(uint32_t a, int evy, bool up) {
	uint32_t out = 0;
	for (int s = 0; s < 18; s += 6) {
		int c = (int) ((a >> s) & 63);
		c = up ? c + (63 - c) * evy / 16 : c - c * evy / 16;
		out |= (uint32_t) c << s;
	}
	return out;
}

static void layers(struct NDS* nds, bool b, struct Engine2D* e, int line, struct Line* l) {
	uint32_t const dispcnt = e->dispcnt;
	int const mode = dispcnt & 7;
	for (int bg = 0; bg < 4; ++bg) {
		l->bgOn[bg] = false;
		if (!(dispcnt & (0x100u << bg))) {
			continue;
		}
		uint32_t* buf = l->bg[bg];
		if (bg == 0 && !b && (dispcnt & 8)) {
			bg3d(nds, e, line, buf);
			l->bgOn[0] = true;
			continue;
		}
		if (bg < 2) {
			if (mode == 6) {
				continue;
			}
			textBg(nds, b, e, bg, line, buf);
			l->bgOn[bg] = true;
			continue;
		}
		// BG2 and BG3 by mode ("Engine A BG Mode").
		static const int8_t bg2Kinds[8] = { -1, -1, AFFINE, -1, AFFINE, -2, BITMAP_LARGE, -3 };
		static const int8_t bg3Kinds[8] = { -1, AFFINE, AFFINE, -2, -2, -2, -3, -3 };
		int kind = bg == 2 ? bg2Kinds[mode] : bg3Kinds[mode];
		if (kind == -3 || (kind == BITMAP_LARGE && b)) {
			continue;
		}
		if (kind == -1) {
			textBg(nds, b, e, bg, line, buf);
			l->bgOn[bg] = true;
			continue;
		}
		if (kind == -2) {
			uint16_t c = e->bgcnt[bg];
			kind = !(c & 0x80) ? AFFINE_EXT : (c & 4) ? BITMAP_DIRECT : BITMAP256;
		}
		affineBg(nds, b, e, bg, kind, buf);
		l->bgOn[bg] = true;
	}
	objects(nds, b, e, line, l);
}

// One engine's graphics line, before master brightness.
static void compose(struct NDS* nds, bool b, struct Engine2D* e, int line, uint32_t* out) {
	struct Line* l = &lines[b];
	layers(nds, b, e, line, l);
	uint32_t const dispcnt = e->dispcnt;
	uint32_t const backdrop = PX_OPAQUE | rgb6(standardColor(nds, b, false, 0));
	uint16_t const bldcnt = e->bldcnt;
	int const effect = (bldcnt >> 6) & 3;
	int eva = e->bldalpha & 0x1F, evb = (e->bldalpha >> 8) & 0x1F, evy = e->bldy & 0x1F;
	eva = eva > 16 ? 16 : eva;
	evb = evb > 16 ? 16 : evb;
	evy = evy > 16 ? 16 : evy;
	for (int x = 0; x < 256; ++x) {
		uint8_t win = windowMask(e, b, x, l);
		// The top two layers: by priority, OBJ before BGs and lower BGs first at equal priority.
		uint32_t top = backdrop, second = backdrop;
		int topLayer = 5, secondLayer = 5;
		int found = 0;
		for (int p = 0; p < 4 && found < 2; ++p) {
			if ((dispcnt & 0x1000) && (win & 0x10) && l->objPriority[x] == p && (l->obj[x] & PX_OPAQUE)) {
				if (found == 0) {
					top = l->obj[x];
					topLayer = 4;
				} else {
					second = l->obj[x];
					secondLayer = 4;
				}
				++found;
			}
			for (int bg = 0; bg < 4 && found < 2; ++bg) {
				if (!l->bgOn[bg] || !(win & (1u << bg)) || (e->bgcnt[bg] & 3) != p || !(l->bg[bg][x] & PX_OPAQUE)) {
					continue;
				}
				if (found == 0) {
					top = l->bg[bg][x];
					topLayer = bg;
				} else {
					second = l->bg[bg][x];
					secondLayer = bg;
				}
				++found;
			}
		}
		uint32_t color = top & PX_RGB;
		bool const effects = win & 0x20;
		bool const secondTarget = bldcnt & (0x100u << secondLayer);
		if (effects && topLayer == 4 && (top & (PX_SEMI | PX_BITMAP)) && secondTarget) {
			// Semi-transparent and bitmap OBJs blend whatever the effect selected.
			if (top & PX_BITMAP) {
				int alpha = (int) ((top >> PX_ALPHA_SHIFT) & 0xF) + 1;
				color = blend(top, second, alpha, 16 - alpha);
			} else {
				color = blend(top, second, eva, evb);
			}
		} else if (effects && (top & PX_3D) && secondTarget) {
			// 3D over a 2nd target blends by its own alpha, EVA=A/2 and EVB=16-A/2 (GBATEK "DS 3D
			// Final 2D Output", which gives this as probable).
			int a = (int) ((top >> PX_ALPHA_SHIFT) & 0x1F);
			color = blend(top, second, a / 2, 16 - a / 2);
		} else if (effects && (bldcnt & (1u << topLayer))) {
			switch (effect) {
			case 1:
				if (secondTarget) {
					color = blend(top, second, eva, evb);
				}
				break;
			case 2:
				color = brighten(top, evy, true);
				break;
			case 3:
				color = brighten(top, evy, false);
				break;
			}
		}
		out[x] = color;
	}
}

static uint32_t toRgb888(uint32_t c) {
	uint32_t r = c & 63, g = (c >> 6) & 63, b = (c >> 12) & 63;
	r = r << 2 | r >> 4;
	g = g << 2 | g >> 4;
	b = b << 2 | b >> 4;
	return 0xFF000000u | r << 16 | g << 8 | b;
}

static void masterBright(const struct Engine2D* e, uint32_t* line) {
	int mode = e->masterBright >> 14;
	int factor = e->masterBright & 0x1F;
	if (factor > 16) {
		factor = 16;
	}
	if ((mode != 1 && mode != 2) || !factor) {
		return;
	}
	for (int x = 0; x < 256; ++x) {
		line[x] = brighten(line[x], factor, mode == 1);
	}
}

// Display capture into a VRAM bank ("DS Video Capture and Main Memory Display Mode").
static void capture(struct NDS* nds, int line, const uint32_t* graphics, const uint16_t* vramLine) {
	uint32_t const c = nds->dispcapcnt;
	static const int heights[4] = { 128, 64, 128, 192 };
	static const int widths[4] = { 128, 256, 256, 256 };
	int const size = (c >> 20) & 3;
	if (line >= heights[size]) {
		return;
	}
	int const bank = (c >> 16) & 3;
	if ((nds->vramControl[bank] & 0x87) != 0x80) {
		return;
	}
	uint32_t const writeOffset = ((c >> 18) & 3) * 0x8000;
	bool const a3d = c & (1u << 24);
	const uint32_t* a3dLine = a3d ? gpu3dLine(nds, line) : NULL;
	int const source = (c >> 29) & 3;
	int eva = c & 0x1F, evb = (c >> 8) & 0x1F;
	eva = eva > 16 ? 16 : eva;
	evb = evb > 16 ? 16 : evb;
	uint8_t* dest = nds->vram + bank * 0x20000;
	for (int x = 0; x < widths[size]; ++x) {
		uint32_t rgbA = a3d ? a3dLine[x] & PX_RGB : graphics[x];
		bool alphaA = a3d ? ((a3dLine[x] >> 24) & 0x1F) != 0 : true;
		uint16_t const fromA = (uint16_t) (((rgbA & 63) >> 1) | (((rgbA >> 6) & 63) >> 1) << 5 | (((rgbA >> 12) & 63) >> 1) << 10 | (alphaA ? 0x8000 : 0));
		uint16_t const vb = vramLine[x];
		bool const alphaB = vb & 0x8000;
		uint16_t out;
		if (source == 0) {
			out = fromA;
		} else if (source == 1) {
			out = vb;
		} else {
			int fa = alphaA ? eva : 0, fb = alphaB ? evb : 0;
			uint16_t r = 0;
			for (int s = 0; s < 15; s += 5) {
				int ca = (fromA >> s) & 31, cb = (vb >> s) & 31;
				int v = (ca * fa + cb * fb) / 16;
				r |= (uint16_t) ((v > 31 ? 31 : v) << s);
			}
			bool alpha = (alphaA && eva > 0) || (alphaB && evb > 0);
			out = (uint16_t) (r | (alpha ? 0x8000 : 0));
		}
		uint32_t at = (writeOffset + (uint32_t) (line * widths[size] + x) * 2) & 0x1FFFF;
		dest[at] = (uint8_t) out;
		dest[at + 1] = (uint8_t) (out >> 8);
	}
}

void video2dReset(struct NDS* nds) {
	memset(lines, 0, sizeof(lines));
	memset(winVertical, 0, sizeof(winVertical));
	capturing = false;
	(void) nds;
}

void video2dFrameStart(struct NDS* nds) {
	for (int b = 0; b < 2; ++b) {
		struct Engine2D* e = b ? &nds->engineB : &nds->engineA;
		for (int i = 0; i < 2; ++i) {
			e->bgxNow[i] = e->bgx[i];
			e->bgyNow[i] = e->bgy[i];
		}
	}
	// A capture asked for during the frame starts at line 0.
	capturing = nds->dispcapcnt & 0x80000000u;
}

void video2dRenderLine(struct NDS* nds, int line) {
	bool const swap = nds->powcnt1 & 0x8000;
	uint32_t* outA = (swap ? nds->screenTop : nds->screenBottom) + line * NDS_WIDTH;
	uint32_t* outB = (swap ? nds->screenBottom : nds->screenTop) + line * NDS_WIDTH;
	uint32_t graphics[256];
	uint16_t vramLine[256];
	// Engine A.
	struct Engine2D* e = &nds->engineA;
	int const displayMode = (e->dispcnt >> 16) & 3;
	int const readBank = (e->dispcnt >> 18) & 3;
	uint32_t const readOffset = displayMode == 2 ? 0 : ((nds->dispcapcnt >> 26) & 3) * 0x8000;
	for (int x = 0; x < 256; ++x) {
		vramLine[x] = read16(nds->vram + readBank * 0x20000 + ((readOffset + (uint32_t) (line * 256 + x) * 2) & 0x1FFFF));
	}
	if ((displayMode == 1 || capturing) && (nds->powcnt1 & 2)) {
		compose(nds, false, e, line, graphics);
	} else {
		for (int x = 0; x < 256; ++x) {
			graphics[x] = 0x3FFFF;
		}
	}
	uint32_t a[256];
	for (int x = 0; x < 256; ++x) {
		switch (displayMode) {
		case 0:
			a[x] = 0x3FFFF;
			break;
		case 1:
			a[x] = graphics[x];
			break;
		case 2:
			a[x] = rgb6(vramLine[x]);
			break;
		default:
			a[x] = 0;
			break;
		}
	}
	if (capturing) {
		capture(nds, line, graphics, vramLine);
		if (line == 191) {
			capturing = false;
			nds->dispcapcnt &= ~0x80000000u;
		}
	}
	masterBright(e, a);
	for (int x = 0; x < 256; ++x) {
		outA[x] = toRgb888(a[x]);
	}
	// Engine B.
	e = &nds->engineB;
	uint32_t bl[256];
	if (((e->dispcnt >> 16) & 1) && (nds->powcnt1 & 0x200)) {
		compose(nds, true, e, line, bl);
	} else {
		for (int x = 0; x < 256; ++x) {
			bl[x] = 0x3FFFF;
		}
	}
	masterBright(e, bl);
	for (int x = 0; x < 256; ++x) {
		outB[x] = toRgb888(bl[x]);
	}
	// The affine reference points move on by PB and PD each line.
	for (int b = 0; b < 2; ++b) {
		struct Engine2D* en = b ? &nds->engineB : &nds->engineA;
		for (int i = 0; i < 2; ++i) {
			en->bgxNow[i] += en->bgpb[i];
			en->bgyNow[i] += en->bgpd[i];
		}
	}
}
