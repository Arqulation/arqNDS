/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 * Licensed under the GNU General Public License, version 2 or (at your option) any later version: see LICENSE. */
#include "nds.h"

#include "gpu3d.h"
#include "video.h"

#include <pthread.h>
#include <stdalign.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#ifdef __ARM_NEON
#include <arm_neon.h>
#endif

#if __BYTE_ORDER__ != __ORDER_LITTLE_ENDIAN__
#error "the drawing code copies little-endian VRAM halfwords as they are"
#endif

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
	// A direct color bitmap BG's pixel from a VRAM texel that holds what a capture wrote (the
	// GPU renderer has it at its own resolution, video2dSourceInfo)
	PX_CAPTURED = 1u << 27,
	// A rotated or scaled BG's pixel that the GPU renderer samples again at its own resolution
	// (video2dAffine)
	PX_AFFINE = 1u << 26,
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
	// For BG2 and BG3's PX_CAPTURED pixels, and the OBJs': the bank and texel (video2dSourceInfo's
	// words, bits 0-18).
	uint32_t bgSource[2][256];
	uint32_t objSource[256];
	// Where a turned or scaled OBJ's box is (video2dAffine): its number plus 1, its priority in bits
	// 8-9, bit 10 for a semi-transparent OBJ and bit 11 for a bitmap one with its alpha in bits 12-15;
	// the first OBJ at the best priority keeps the pixel.
	uint32_t objEdge[256];
	uint8_t objEdgePriority[256];
	bool bgOn[4];
	// Bit n: an opaque OBJ pixel of priority n was drawn on the line (maybe covered later).
	uint8_t objPriorities;
	// The window states of the line being drawn, and (engine A) its 3D buffer: kept here, not in
	// thread-locals of their own, as a 32-bit ARM host reaches each thread-local through a call.
	bool winVertical[2];
	int buffer3d;
};

// Each drawing thread has its own.
static _Thread_local struct Line lines[2];

// video2dKeep3dInfo's words: each engine's 193 rows, and video2dSourceInfo's, 192 rows each.
static uint32_t info3d[2][193][256];
static uint32_t infoSource[2][192][256];
static bool keepInfo3d;

// What the captures wrote to each of banks A-D, a halfword a texel, and which texels they wrote: a
// texel whose VRAM still holds it is shown from the GPU renderer's copy at its own resolution.
static uint16_t captured[4][0x10000];
static uint8_t capturedSet[4][0x10000 / 8];

// The bank and texel a BG's VRAM byte is (bits 16-17 and 0-15, with bit 18 set) where it's a texel a
// capture wrote that still holds it, else 0.
static uint32_t capturedSource(const struct NDS* nds, const uint8_t* p) {
	if (!p || p < nds->vram || p >= nds->vram + 4 * 0x20000) {
		return 0;
	}
	size_t const at = (size_t) (p - nds->vram);
	unsigned const bank = (unsigned) (at >> 17), texel = (unsigned) ((at & 0x1FFFF) >> 1);
	if (!(capturedSet[bank][texel >> 3] & (1u << (texel & 7))) || read16(nds->vram + (at & ~(size_t) 1)) != captured[bank][texel]) {
		return 0;
	}
	return 1u << 18 | bank << 16 | texel;
}

// A line as the renderer needs it: the registers when its HBlank began. The memories lines read
// (VRAM, palette, OAM) are written in turn with them (video2dWrite), and so is the VRAM mapping they
// read changed (mapLater), or else the lines are waited for first (video2dSync).
struct LineJob {
	int line;
	// Which of the two pictures it is drawn into (late).
	int picture;
	// Frame skipping: the line isn't drawn, but the writes before it are made as for any other.
	bool skip;
	// The 3D engine's frame count and buffer, and where each engine's log of writes was, when it was
	// queued.
	uint32_t frame3d;
	int buffer3d;
	unsigned writes[2];
	bool capturing;
	// Whether the capture's bank is in the LCDC area, where a capture can write it.
	bool captureMapped;
	// The last change of the 2D engines' areas before it (mapLater).
	unsigned map;
	bool winVertical[2][2];
	uint16_t powcnt1;
	uint32_t dispcapcnt;
	struct Engine2D a, b;
};

// What each engine's lines were last drawn from: the registers, the screen it went to and the
// engine's memory generation (video2dGen).
struct LineKey {
	bool valid;
	bool winVertical[2];
	uint16_t power;
	uint32_t gen;
	uint32_t frame3d;
	struct Engine2D e;
};

// By picture, engine and line.
static struct LineKey lineKeys[2][2][192];

// The screens are kept twice, one picture after the other in screenTop and screenBottom. Lines go into
// `draw`; the frontend is given `shown`. The two are the same but with One Frame Late (wanted), where a
// frame ends without waiting for its own lines: the last frame's picture is shown, and this one's lines
// are drawn on while the next frame runs. `last` is the last picture drawn (-1: none that may still be
// shown, after a reset or a state), whose lines are the first lastQueued queued.
static struct {
	bool wanted;
	int draw, shown;
	int last;
	unsigned lastQueued;
	bool lastShown;
	// Whether the last frame run gave the frontend a picture it hadn't had.
	bool fresh;
} late = { .last = -1 };

// Lines are drawn on a thread of their own, in the order they were queued.
enum { QUEUE = 256, SPINS = 4000 };
// Each engine has threads of its own, which share its lines (line number modulo their count):
// NDS_2D_THREADS "A+B" for A and B threads, or 4 for two each (the default from twelve logical CPUs
// up; one each below).
enum { MAX_DRAWERS = 6 };
static struct {
	bool enabled;
	bool started;
	int drawers;
	// The first drawersA draw engine A's lines, the rest engine B's, each a share of the lines
	// (line number modulo the engine's drawers).
	int drawersA;
	struct NDS* nds;
	struct LineJob jobs[QUEUE];
	// The counters each on a cache line of its own: the CPUs' thread writes queued, each drawer its
	// drawn. The CPUs' thread looks at the drawers' again only when the queue may be full (room: the
	// fewest drawn when it last looked).
	alignas(64) atomic_uint queued;
	unsigned room;
	struct {
		alignas(64) atomic_uint n;
	} drawn[MAX_DRAWERS];
	alignas(64) atomic_int sleeping;
	atomic_bool quit;
	pthread_t thread[MAX_DRAWERS];
	pthread_mutex_t mutex;
	pthread_cond_t cond;
	// The GPU renderer's frame is taken only when something needs engine A's lines drawn: the lines
	// from job `heldFrom` on wait for it on engine A's threads, not on the CPUs' (holdLines).
	alignas(64) atomic_bool held;
	atomic_uint heldFrom;
} queue;

static const uint8_t* bgVram(struct NDS* nds, bool b, uint32_t offset) {
	offset &= b ? 0x1FFFF : 0x7FFFF;
	const uint8_t* page = (b ? nds->vramPageBgB : nds->vramPageBgA)[offset >> 14];
	return page ? page + (offset & 0x3FFF) : NULL;
}

// size bytes of BG VRAM from offset on, where they lie in one run of host memory (pages mapped one
// after another, short of where the offsets wrap): its start, else NULL.
static const uint8_t* bgVramRun(struct NDS* nds, bool b, uint32_t offset, uint32_t size) {
	uint32_t const limit = b ? 0x20000 : 0x80000;
	offset &= limit - 1;
	if (size > limit - offset) {
		return NULL;
	}
	const uint8_t* const* pages = b ? nds->vramPageBgB : nds->vramPageBgA;
	const uint8_t* const first = pages[offset >> 14];
	if (!first) {
		return NULL;
	}
	for (uint32_t page = (offset >> 14) + 1; page <= (offset + size - 1) >> 14; ++page) {
		if (pages[page] != first + ((page - (offset >> 14)) << 14)) {
			return NULL;
		}
	}
	return first + (offset & 0x3FFF);
}

static uint16_t bgVram16(struct NDS* nds, bool b, uint32_t offset) {
	const uint8_t* p = bgVram(nds, b, offset & ~1u);
	return p ? read16(p) : 0;
}

static uint8_t bgVram8(struct NDS* nds, bool b, uint32_t offset) {
	const uint8_t* p = bgVram(nds, b, offset);
	return p ? *p : 0;
}

void video2dPaletteWritten(struct NDS* nds, uint32_t offset, int size) {
	for (uint32_t at = offset & ~1u; at < offset + (uint32_t) size; at += 2) {
		nds->palette6[at / 2] = rgb6(read16(nds->palette + at));
	}
}

// A standard palette color in 18-bit RGB.
static inline uint32_t paletteRgb(const struct NDS* nds, bool b, bool obj, unsigned index) {
	return nds->palette6[(b ? 0x200 : 0) + (obj ? 0x100 : 0) + (index & 0xFF)];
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
	return PX_OPAQUE | paletteRgb(nds, b, false, index);
}

typedef uint32_t u32x4 __attribute__((vector_size(16)));

// On 32-bit ARM the helpers are NEON's own instructions: there GCC builds each comparison's mask
// with a select between two constants, and copies four lanes to or from memory through the stack.
#if defined(__arm__) && defined(__ARM_NEON)
#define NEON32 1
#endif

static inline u32x4 pick(u32x4 mask, u32x4 a, u32x4 b) {
#ifdef NEON32
	return (u32x4) vbslq_u32((uint32x4_t) mask, (uint32x4_t) a, (uint32x4_t) b);
#else
	return (a & mask) | (b & ~mask);
#endif
}

// Comparisons give all-ones lanes where they hold.
static inline u32x4 nonzero(u32x4 v) {
#ifdef NEON32
	return (u32x4) vtstq_u32((uint32x4_t) v, (uint32x4_t) v);
#else
	return (u32x4) (v != 0);
#endif
}

// The lanes with any of the bits of m.
static inline u32x4 anySet(u32x4 v, uint32_t m) {
#ifdef NEON32
	return (u32x4) vtstq_u32((uint32x4_t) v, vdupq_n_u32(m));
#else
	return nonzero(v & m);
#endif
}

static inline u32x4 equal(u32x4 v, uint32_t n) {
#ifdef NEON32
	return (u32x4) vceqq_u32((uint32x4_t) v, vdupq_n_u32(n));
#else
	return (u32x4) (v == n);
#endif
}

static inline u32x4 load4(const uint32_t* p) {
#ifdef NEON32
	return (u32x4) vld1q_u32(p);
#else
	u32x4 v;
	memcpy(&v, p, sizeof(v));
	return v;
#endif
}

#ifdef NEON32
static inline void store4(uint32_t* p, u32x4 v) {
	vst1q_u32(p, (uint32x4_t) v);
}
#else
// A macro, so the copy is from the caller's own vector as before.
#define store4(p, v) memcpy((p), &(v), sizeof(v))
#endif

static inline u32x4 widen4(const uint8_t* p) {
#ifdef __ARM_NEON
	uint32_t w;
	memcpy(&w, p, sizeof(w));
	return (u32x4) vmovl_u16(vget_low_u16(vmovl_u8(vreinterpret_u8_u32(vdup_n_u32(w)))));
#else
	return (u32x4) { p[0], p[1], p[2], p[3] };
#endif
}

// Four 15-bit colors as they are in VRAM (little-endian halfwords).
static inline u32x4 widen4x16(const uint8_t* p) {
#ifdef __ARM_NEON
	return (u32x4) vmovl_u16(vreinterpret_u16_u8(vld1_u8(p)));
#else
	return (u32x4) { read16(p), read16(p + 2), read16(p + 4), read16(p + 6) };
#endif
}

// rgb6 of four at once.
static inline u32x4 rgb6x4(u32x4 v) {
	return (v & 31) << 1 | ((v >> 5) & 31) << 7 | ((v >> 10) & 31) << 13;
}

typedef uint16_t u16x8 __attribute__((vector_size(16)));
typedef int32_t i32x4 __attribute__((vector_size(16)));

// Lanes below 64 times factors up to 16 fit in 16 bits, so the multiply can be the 16-bit one
// (SSE2 and NEON have it; SSE2 has no 32-bit one): the lanes' upper halves are 0 times 0.
static inline u32x4 mul16(u32x4 a, u32x4 b) {
	return (u32x4) ((u16x8) a * (u16x8) b);
}

static inline u32x4 blend4(u32x4 a, u32x4 b, u32x4 fa, u32x4 fb) {
	u32x4 out = { 0, 0, 0, 0 };
	for (int s = 0; s < 18; s += 6) {
		u32x4 c = (mul16((a >> s) & 63, fa) + mul16((b >> s) & 63, fb)) >> 4;
#ifdef NEON32
		// c is below 2^31, so as unsigned the least of it and 63.
		out |= (u32x4) vminq_u32((uint32x4_t) c, vdupq_n_u32(63)) << s;
#else
		out |= pick((u32x4) ((i32x4) c > 63), (u32x4) { 63, 63, 63, 63 }, c) << s;
#endif
	}
	return out;
}

static inline u32x4 brighten4(u32x4 a, uint32_t evy, bool up) {
	u32x4 out = { 0, 0, 0, 0 };
	u32x4 const y = { evy, evy, evy, evy };
	for (int s = 0; s < 18; s += 6) {
		u32x4 c = (a >> s) & 63;
		c = up ? c + (mul16(63 - c, y) >> 4) : c - (mul16(c, y) >> 4);
		out |= c << s;
	}
	return out;
}

static inline void fill4(uint32_t* line, uint32_t value) {
	u32x4 const v = { value, value, value, value };
	for (int x = 0; x < 256; x += 4) {
		store4(line + x, v);
	}
}

// Whether every lane is set.
static inline bool all4(u32x4 v) {
#ifdef NEON32
	uint32x2_t m = vpmin_u32(vget_low_u32((uint32x4_t) v), vget_high_u32((uint32x4_t) v));
	m = vpmin_u32(m, m);
	return vget_lane_u32(m, 0) == ~0u;
#elif defined(__aarch64__)
	return vminvq_u32((uint32x4_t) v) == ~0u;
#else
	return (v[0] & v[1] & v[2] & v[3]) == ~0u;
#endif
}

// Whether any lane is set.
static inline bool any4(u32x4 v) {
	return !all4(~v);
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
	if (mh == 1) {
		// A tile at a time: its map entry and its row of pixels are read once.
		for (int px = 0; px < 256;) {
			unsigned const x = (unsigned) (e->bghofs[bg] + px) & (width - 1);
			unsigned const block = (x >> 8) + (y >> 8) * (width >> 8);
			uint16_t const entry = bgVram16(nds, b, screenBase + block * 0x800 + ((y & 255) >> 3) * 64 + ((x & 255) >> 3) * 2);
			unsigned const ty = (entry & 0x800) ? 7 - (y & 7) : y & 7;
			unsigned const tile = entry & 0x3FF;
			const uint8_t* row = bgVram(nds, b, color256 ? charBase + tile * 64 + ty * 8 : charBase + tile * 32 + ty * 4);
			unsigned const flip = (entry & 0x400) ? 7 : 0;
			uint32_t const paletteBase = (entry >> 12) * 16;
			int const n = 8 - (int) (x & 7) < 256 - px ? 8 - (int) (x & 7) : 256 - px;
			// A whole tile row: its indices at once.
			if (n == 8 && row) {
				const uint32_t* pal = &nds->palette6[b ? 0x200 : 0];
				uint64_t any = 0;
				memcpy(&any, row, color256 ? 8 : 4);
				if (!any || (extended && !slot)) {
					memset(out + px, 0, 8 * sizeof(*out));
				} else if (extended) {
					const uint8_t* const colors = slot + (entry >> 12) * 512;
					for (int i = 0; i < 8; ++i) {
						unsigned const index = row[(unsigned) i ^ flip];
						out[px + i] = index ? PX_OPAQUE | rgb6(read16(colors + index * 2)) : 0;
					}
				} else if (color256) {
					for (int i = 0; i < 8; ++i) {
						unsigned const index = row[(unsigned) i ^ flip];
						out[px + i] = index ? PX_OPAQUE | pal[index] : 0;
					}
				} else {
					uint32_t const w = row[0] | (uint32_t) row[1] << 8 | (uint32_t) row[2] << 16 | (uint32_t) row[3] << 24;
					pal += paletteBase;
					for (int i = 0; i < 8; ++i) {
						unsigned const index = (w >> (4 * ((unsigned) i ^ flip))) & 15;
						out[px + i] = index ? PX_OPAQUE | pal[index] : 0;
					}
				}
				px += 8;
				continue;
			}
			for (int i = 0; i < n; ++i) {
				unsigned const tx = ((x & 7) + (unsigned) i) ^ flip;
				unsigned index = 0;
				if (row) {
					index = color256 ? row[tx] : (row[tx / 2] >> ((tx & 1) * 4)) & 0xF;
				}
				if (!index) {
					out[px + i] = 0;
				} else if (color256) {
					out[px + i] = paletteColor(nds, b, index, entry >> 12, extended, slot);
				} else {
					out[px + i] = PX_OPAQUE | paletteRgb(nds, b, false, paletteBase + index);
				}
			}
			px += n;
		}
		return;
	}
	for (int px = 0; px < 256; ++px) {
		int sx = mh == 1 ? px : px - px % mh;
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
			out[px] = PX_OPAQUE | paletteRgb(nds, b, false, (entry >> 12) * 16 + index);
		}
	}
}

enum { AFFINE, AFFINE_EXT, BITMAP256, BITMAP_DIRECT, BITMAP_LARGE };

// What the GPU renderer needs to sample the rotated and scaled BGs again (video.h's video2dAffine): each
// line's registers and BG palette, and the BG VRAM and extended palettes when the frame's last line
// is drawn. A BG VRAM write or a new VRAM mapping after a line leaves it at the console's resolution.
static struct Video2dAffine affine;
static uint32_t bgWrites[2], objWrites[2];

static void affineRecord(struct NDS* nds, bool b, const struct Engine2D* e, int bg, int kind, int line, uint32_t charBase,
                         uint32_t screenBase, uint32_t bitmapBase, uint32_t* out) {
	int const i = bg - 2;
	uint32_t* const w = affine.rows[b][line] + 256 + i * 16;
	w[0] = (uint32_t) e->bgxNow[i];
	w[1] = (uint32_t) e->bgyNow[i];
	w[2] = (uint32_t) (int32_t) e->bgpa[i];
	w[3] = (uint32_t) (int32_t) e->bgpb[i];
	w[4] = (uint32_t) (int32_t) e->bgpc[i];
	w[5] = (uint32_t) (int32_t) e->bgpd[i];
	w[6] = e->bgcnt[bg] | (uint32_t) kind << 16 | ((e->dispcnt >> 30) & 1) << 20 | 1u << 31;
	w[7] = charBase;
	w[8] = screenBase;
	w[9] = bitmapBase;
	w[10] = bgWrites[b];
	w[11] = nds->vramMaps;
	const uint8_t* const palette = nds->palette + (b ? 0x400 : 0);
	for (int c = 0; c < 256; ++c) {
		affine.rows[b][line][c] = read16(palette + c * 2);
	}
	for (int px = 0; px < 256; ++px) {
		if ((out[px] & (PX_OPAQUE | PX_CAPTURED)) == PX_OPAQUE) {
			out[px] |= PX_AFFINE;
		}
	}
}

// Which VRAM page each 16K page of video2dAffine's memory has, as which generation (vramGen); a page
// copied again is marked dirty for the GPU renderer.
static int32_t snapPhys[VIDEO2D_AFFINE_MEMORY >> 14];
static uint32_t snapGen[VIDEO2D_AFFINE_MEMORY >> 14];
static bool snapValid[VIDEO2D_AFFINE_MEMORY >> 14];

static void snapPage(struct NDS* nds, uint32_t at, const uint8_t* from) {
	int const page = (int) (at >> 14);
	int32_t const phys = from ? (int32_t) ((from - nds->vram) >> 14) : -1;
	uint32_t const gen = from ? nds->vramGen[phys] : 0;
	if (snapValid[page] && snapPhys[page] == phys && snapGen[page] == gen) {
		return;
	}
	if (from) {
		memcpy(affine.memory + at, from, 0x4000);
	} else {
		memset(affine.memory + at, 0, 0x4000);
	}
	snapPhys[page] = phys;
	snapGen[page] = gen;
	snapValid[page] = true;
	affine.dirty[page >> 5] |= 1u << (page & 31);
}

// An extended palette slot (8K), where it differs.
static void snapSlot(uint32_t at, const uint8_t* from) {
	static const uint8_t none[0x2000];
	from = from ? from : none;
	if (memcmp(affine.memory + at, from, 0x2000)) {
		memcpy(affine.memory + at, from, 0x2000);
		affine.dirty[at >> 19] |= 1u << ((at >> 14) & 31);
	}
}

// At the frame's last line: the memory the lines read, and which lines still have it.
static void affineSnapshot(struct NDS* nds, bool b) {
	bool any = false;
	for (int line = 0; line < 192; ++line) {
		for (int i = 0; i < 2; ++i) {
			uint32_t* const w = affine.rows[b][line] + 256 + i * 16;
			if (w[6] >> 31) {
				if (w[10] != bgWrites[b] || w[11] != nds->vramMaps) {
					w[6] = 0;
				} else {
					any = true;
				}
			}
		}
	}
	affine.any[b] = any;
	bool objAny = false;
	for (int line = 0; line < 192; ++line) {
		uint32_t* const w = affine.rows[b][line] + VIDEO2D_AFFINE_OBJ_LINE;
		if (w[1] >> 31) {
			if (w[2] != objWrites[b] || w[3] != nds->vramMaps) {
				w[1] = 0;
			} else {
				objAny = true;
			}
		}
	}
	affine.objAny[b] = objAny;
	if (objAny) {
		uint32_t const to = b ? VIDEO2D_AFFINE_OBJ_B : VIDEO2D_AFFINE_OBJ_A;
		int const pages = b ? 8 : 16;
		for (int page = 0; page < pages; ++page) {
			snapPage(nds, to + (uint32_t) page * 0x4000, (b ? nds->vramPageObjB : nds->vramPageObjA)[page]);
		}
		snapSlot(VIDEO2D_AFFINE_OBJ_EXT + (b ? 0x2000 : 0), vramSlot(nds, b ? nds->vramObjExtB : nds->vramObjExtA, 0));
	}
	if (!any) {
		return;
	}
	uint32_t const to = b ? VIDEO2D_AFFINE_VRAM_B : 0;
	int const pages = b ? 8 : 32;
	for (int page = 0; page < pages; ++page) {
		snapPage(nds, to + (uint32_t) page * 0x4000, (b ? nds->vramPageBgB : nds->vramPageBgA)[page]);
	}
	for (int slot = 2; slot < 4; ++slot) {
		snapSlot(VIDEO2D_AFFINE_EXT + (uint32_t) (b * 2 + slot - 2) * 0x2000, vramSlot(nds, (b ? nds->vramBgExtB : nds->vramBgExtA)[slot], slot));
	}
}

static void affineDraw(struct NDS* nds, bool b, struct Engine2D* e, int bg, int kind, uint32_t* out) {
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
	// A direct color bitmap at 1:1 without rotation: a row of VRAM, its colors four at a time.
	if (kind == BITMAP_DIRECT && pa == 256 && pc == 0 && mh == 1) {
		int32_t const iy0 = e->bgyNow[i] >> 8;
		int32_t const ix0 = e->bgxNow[i] >> 8;
		uint32_t c[256];
		uint32_t* const source = keepInfo3d ? lines[b].bgSource[i] : NULL;
		if (!source) {
			// A run at a time: up to the bitmap's edge or the end of the VRAM page.
			int32_t const iy = wrap ? iy0 & ((int32_t) height - 1) : iy0;
			for (int px = 0; px < 256;) {
				int32_t const ix = wrap ? (ix0 + px) & ((int32_t) width - 1) : ix0 + px;
				int n = 256 - px;
				if (iy < 0 || iy >= (int32_t) height || ix >= (int32_t) width) {
					memset(out + px, 0, (size_t) n * sizeof(*out));
					break;
				}
				if (ix < 0) {
					n = -ix < n ? -ix : n;
					memset(out + px, 0, (size_t) n * sizeof(*out));
					px += n;
					continue;
				}
				uint32_t const at = bitmapBase + ((unsigned) iy * width + (unsigned) ix) * 2;
				int const inPage = (int) (0x4000 - (at & 0x3FFF)) / 2;
				n = (int32_t) width - ix < n ? (int32_t) width - ix : n;
				n = inPage < n ? inPage : n;
				const uint8_t* const p = bgVram(nds, b, at);
				if (!p) {
					memset(out + px, 0, (size_t) n * sizeof(*out));
					px += n;
					continue;
				}
				int k = 0;
				for (; k + 4 <= n; k += 4) {
					u32x4 const v = widen4x16(p + k * 2);
					u32x4 const result = (rgb6x4(v) | (uint32_t) PX_OPAQUE) & anySet(v, 0x8000);
					store4(out + px + k, result);
				}
				for (; k < n; ++k) {
					uint16_t const v = read16(p + k * 2);
					out[px + k] = v & 0x8000 ? PX_OPAQUE | rgb6(v) : 0;
				}
				px += n;
			}
			return;
		}
		for (int px = 0; px < 256; ++px) {
			int32_t ix = ix0 + px, iy = iy0;
			if (wrap) {
				ix &= (int32_t) width - 1;
				iy &= (int32_t) height - 1;
			} else if (ix < 0 || iy < 0 || ix >= (int32_t) width || iy >= (int32_t) height) {
				c[px] = 0;
				continue;
			}
			const uint8_t* const p = bgVram(nds, b, (bitmapBase + ((unsigned) iy * width + (unsigned) ix) * 2) & ~1u);
			c[px] = p ? read16(p) : 0;
			source[px] = capturedSource(nds, p);
			c[px] |= source[px] && (c[px] & 0x8000) ? 0x10000u : 0;
		}
		for (int px = 0; px < 256; px += 4) {
			u32x4 const v = load4(c + px);
			u32x4 const rgb = rgb6x4(v);
			u32x4 const shown = anySet(v, 0x8000);
			u32x4 const result = (rgb | (uint32_t) PX_OPAQUE | ((v >> 16) & 1) << 27) & shown;
			store4(out + px, result);
		}
		return;
	}
	// Tiles whose map and characters each lie in one run of host memory: read straight from it,
	// without looking each page up.
	if (kind == AFFINE || kind == AFFINE_EXT) {
		unsigned const tiles = width >> 3;
		bool const ext = kind == AFFINE_EXT;
		const uint8_t* const map = bgVramRun(nds, b, screenBase, tiles * tiles * (ext ? 2 : 1));
		const uint8_t* const chars = bgVramRun(nds, b, charBase, ext ? 0x10000 : 0x4000);
		if (map && chars) {
			// The tile of the pixel before is kept: its texels, its flips and its palette.
			unsigned last = ~0u, flip = 0;
			const uint8_t* texels = NULL;
			uint32_t palette = 0;
			int32_t cx = e->bgxNow[i], cy = e->bgyNow[i];
			for (int px = 0; px < 256; ++px, cx += pa, cy += pc) {
				if (mh != 1 && px % mh) {
					out[px] = out[px - 1];
					continue;
				}
				int32_t ix = cx >> 8, iy = cy >> 8;
				if (wrap) {
					ix &= (int32_t) width - 1;
					iy &= (int32_t) height - 1;
				} else if (ix < 0 || iy < 0 || ix >= (int32_t) width || iy >= (int32_t) height) {
					out[px] = 0;
					continue;
				}
				unsigned const ux = (unsigned) ix, uy = (unsigned) iy;
				unsigned const at = (uy >> 3) * tiles + (ux >> 3);
				if (at != last) {
					last = at;
					if (ext) {
						uint16_t const entry = read16(map + at * 2);
						texels = chars + (entry & 0x3FFu) * 64;
						flip = (entry & 0x400 ? 7u : 0) | (entry & 0x800 ? 0x38u : 0);
						palette = entry >> 12;
					} else {
						texels = chars + map[at] * 64u;
					}
				}
				uint8_t const index = texels[((uy & 7) * 8 + (ux & 7)) ^ flip];
				out[px] = !index ? 0 : ext ? paletteColor(nds, b, index, palette, extended, slot) : PX_OPAQUE | paletteRgb(nds, b, false, index);
			}
			return;
		}
	}
	for (int px = 0; px < 256; ++px) {
		int sx = mh == 1 ? px : px - px % mh;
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
			out[px] = index ? PX_OPAQUE | paletteRgb(nds, b, false, index) : 0;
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
			out[px] = index ? PX_OPAQUE | paletteRgb(nds, b, false, index) : 0;
			break;
		}
		case BITMAP_DIRECT: {
			const uint8_t* const p = bgVram(nds, b, (bitmapBase + (uy * width + ux) * 2) & ~1u);
			uint16_t const c = p ? read16(p) : 0;
			uint32_t const source = keepInfo3d && (c & 0x8000) ? capturedSource(nds, p) : 0;
			if (keepInfo3d) {
				lines[b].bgSource[i][px] = source;
			}
			out[px] = (c & 0x8000) ? PX_OPAQUE | rgb6(c) | (source ? PX_CAPTURED : 0) : 0;
			break;
		}
		case BITMAP_LARGE: {
			uint8_t index = bgVram8(nds, b, uy * width + ux);
			out[px] = index ? PX_OPAQUE | paletteRgb(nds, b, false, index) : 0;
			break;
		}
		}
	}
}

static void affineBg(struct NDS* nds, bool b, struct Engine2D* e, int bg, int kind, int line, uint32_t* out) {
	affineDraw(nds, b, e, bg, kind, out);
	if (!keepInfo3d) {
		return;
	}
	int const i = bg - 2;
	uint16_t const control = e->bgcnt[bg];
	// Sampled again by the GPU renderer: a BG turned, scaled or between pixels, without mosaic.
	if (!(control & 0x40) && (e->bgpa[i] != 256 || e->bgpc[i] != 0 || e->bgpb[i] != 0 || e->bgpd[i] != 256 || ((e->bgxNow[i] | e->bgyNow[i]) & 0xFF))) {
		uint32_t const charBase = ((control >> 2) & 0xF) * 0x4000 + (b ? 0 : ((e->dispcnt >> 24) & 7) * 0x10000);
		uint32_t const screenBase = ((control >> 8) & 0x1F) * 0x800 + (b ? 0 : ((e->dispcnt >> 27) & 7) * 0x10000);
		uint32_t const bitmapBase = ((control >> 8) & 0x1F) * 0x4000;
		affineRecord(nds, b, e, bg, kind, line, charBase, screenBase, bitmapBase, out);
	}
}

// 3D as engine A's BG0: 256 pixels then 256 transparent, scrolled by BG0HOFS ("DS 3D Final 2D
// Output").
static void bg3d(struct NDS* nds, struct Engine2D* e, int line, uint32_t* out, int buffer) {
	const uint32_t* src = gpu3dFrameLine(nds, line, buffer);
	// Unscrolled, as it nearly always is: four pixels at a time.
	if (!(e->bghofs[0] & 511)) {
		for (int px = 0; px < 256; px += 4) {
			u32x4 const p = load4(src + px);
			u32x4 const alpha = (p >> 24) & 0x1F;
			u32x4 const v = ((uint32_t) (PX_OPAQUE | PX_3D) | alpha << (uint32_t) PX_ALPHA_SHIFT | (p & (uint32_t) PX_RGB)) & nonzero(alpha);
			store4(out + px, v);
		}
		return;
	}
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
	offset &= b ? 0x1FFFF : 0x3FFFF;
	const uint8_t* page = (b ? nds->vramPageObjB : nds->vramPageObjA)[offset >> 14];
	return page ? page + (offset & 0x3FFF) : NULL;
}

// A bitmap OBJ's row that lies in one run of VRAM, without rotation or mosaic: 15-bit colors with an
// alpha bit, from texel first (stepping back for a flipped one) to the pixels from sx on.
static void bitmapObjRow(struct Line* l, const uint8_t* row, int first, bool flip, int sx, int n, int priority, unsigned alpha) {
	uint32_t const flags = PX_OPAQUE | PX_BITMAP | (uint32_t) alpha << PX_ALPHA_SHIFT;
	bool drawn = false;
	int k = 0;
	if (!flip) {
		for (; k + 4 <= n; k += 4) {
			u32x4 const v = widen4x16(row + (first + k) * 2);
			u32x4 const under = widen4(l->objPriority + sx + k);
			u32x4 const shown = anySet(v, 0x8000) & (u32x4) (under > (uint32_t) priority);
			if (!any4(shown)) {
				continue;
			}
			u32x4 const color = pick(shown, rgb6x4(v) | flags, load4(l->obj + sx + k));
			store4(l->obj + sx + k, color);
			if (all4(shown)) {
				memset(l->objPriority + sx + k, priority, 4);
			} else {
				for (int i = 0; i < 4; ++i) {
					if (shown[i]) {
						l->objPriority[sx + k + i] = (uint8_t) priority;
					}
				}
			}
			drawn = true;
		}
	}
	for (; k < n; ++k) {
		uint16_t const c = read16(row + (flip ? first - k : first + k) * 2);
		if ((c & 0x8000) && priority < l->objPriority[sx + k]) {
			l->obj[sx + k] = flags | rgb6(c);
			l->objPriority[sx + k] = (uint8_t) priority;
			drawn = true;
		}
	}
	if (drawn) {
		l->objPriorities |= (uint8_t) (1u << priority);
	}
}

// Whether any of four OBJs may reach the line: shown, and no further above it than the tallest OBJ
// of its kind, 64 lines or 128 doubled.
static bool objectsNear(const uint8_t* oam, int line) {
	uint32_t words[4];
	for (int i = 0; i < 4; ++i) {
		memcpy(&words[i], oam + i * 8, 4);
	}
	u32x4 const a = load4(words);
	u32x4 const kind = a & 0x300;
	u32x4 const below = ((uint32_t) line - a) & 0xFF;
	u32x4 const near = (u32x4) (below < 64) | ((u32x4) (kind == 0x300) & (u32x4) (below < 128));
	return any4(near & (u32x4) (kind != 0x200));
}

static void objects(struct NDS* nds, bool b, struct Engine2D* e, int line, struct Line* l) {
	memset(l->obj, 0, sizeof(l->obj));
	memset(l->objPriority, 4, sizeof(l->objPriority));
	memset(l->objWindow, 0, sizeof(l->objWindow));
	l->objPriorities = 0;
	if (keepInfo3d) {
		affine.rows[b][line][VIDEO2D_AFFINE_OBJ_LINE + 1] = 0;
		memset(l->objEdge, 0, sizeof(l->objEdge));
		memset(l->objEdgePriority, 4, sizeof(l->objEdgePriority));
	}
	if (!(e->dispcnt & 0x1000) || ndsDebug.noObj) {
		return;
	}
	const uint8_t* oam = nds->oam + (b ? 0x400 : 0);
	uint32_t const dispcnt = e->dispcnt;
	bool const ext = dispcnt & (1u << 31);
	// The line's turned and scaled OBJs, for the GPU renderer to sample again (video2dAffine).
	bool resampled = false;
	const uint8_t* extSlot = ext ? vramSlot(nds, b ? nds->vramObjExtB : nds->vramObjExtA, 0) : NULL;
	int const omh = (e->mosaic >> 8) & 0xF;
	int const omv = (e->mosaic >> 12) & 0xF;
	for (int n = 0; n < 128; ++n) {
		if (!(n & 3) && !objectsNear(oam + n * 8, line)) {
			n += 3;
			continue;
		}
		const uint8_t* o = oam + n * 8;
		uint16_t a0 = read16(o);
		bool affine = a0 & 0x100;
		if (!affine && (a0 & 0x200)) {
			continue;
		}
		// Most OBJs are nowhere near the line: no OBJ is taller than 64 lines, 128 doubled.
		if (((line - (a0 & 0xFF)) & 0xFF) >= ((a0 & 0x300) == 0x300 ? 128 : 64)) {
			continue;
		}
		uint16_t a1 = read16(o + 2), a2 = read16(o + 4);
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
		// Plain OBJs a tile at a time: its address and its row of texels once.
		if (!affine && mode != 3 && !(mosaic && omh)) {
			int const ty = (a1 & 0x2000) ? h - 1 - dy : dy;
			bool const hflip = a1 & 0x1000;
			int const bytesPerTile = color256 ? 64 : 32;
			uint32_t const objPalette = (b ? 0x200 : 0) + 0x100 + (color256 ? 0 : (a2 >> 12) * 16);
			for (int col = 0; col < w / 8; ++col) {
				uint32_t offset;
				if (dispcnt & 0x10) {
					uint32_t boundary = 32u << ((dispcnt >> 20) & 3);
					offset = tile * boundary + (uint32_t) ((ty / 8) * (w / 8) + col) * (uint32_t) bytesPerTile;
				} else {
					unsigned t = tile + (unsigned) (ty / 8) * 32 + (unsigned) col * (color256 ? 2 : 1);
					offset = (t & 0x3FF) * 32;
				}
				const uint8_t* row = objVram(nds, b, offset + (uint32_t) (ty & 7) * (color256 ? 8 : 4));
				uint32_t texels[2] = { 0, 0 };
				if (row) {
					memcpy(texels, row, color256 ? 8 : 4);
				}
				if (!(texels[0] | texels[1])) {
					continue;
				}
				for (int k = 0; k < 8; ++k) {
					int const tx = col * 8 + k;
					int const sx = x + (hflip ? w - 1 - tx : tx);
					if (sx < 0 || sx >= 256) {
						continue;
					}
					unsigned const index = color256 ? row[k] : (unsigned) (row[k / 2] >> ((k & 1) * 4)) & 0xF;
					if (!index) {
						continue;
					}
					if (mode == 2) {
						l->objWindow[sx] = 1;
						continue;
					}
					uint32_t rgb;
					if (color256 && ext) {
						rgb = rgb6(extSlot ? read16(extSlot + ((a2 >> 12) * 256 + index) * 2) : 0);
					} else {
						rgb = nds->palette6[objPalette + index];
					}
					uint32_t const color = PX_OPAQUE | rgb | (mode == 1 ? PX_SEMI : 0);
					if (priority < l->objPriority[sx]) {
						l->obj[sx] = color;
						l->objPriority[sx] = (uint8_t) priority;
						l->objPriorities |= (uint8_t) (1u << priority);
					}
				}
			}
			continue;
		}
		if (mode == 3 && !affine && !(mosaic && omh) && !keepInfo3d) {
			int const ty = (a1 & 0x2000) ? h - 1 - dy : dy;
			bool const flip = a1 & 0x1000;
			uint32_t base;
			if (dispcnt & 0x40) {
				base = tile * ((dispcnt & (1u << 22)) ? 256 : 128) + (uint32_t) (ty * w) * 2;
			} else {
				uint32_t const maskX = (dispcnt & 0x20) ? 0x1F : 0x0F;
				base = (tile & maskX) * 0x10 + (tile & ~maskX) * 0x80 + (uint32_t) ty * ((dispcnt & 0x20) ? 512 : 256);
			}
			if ((base & 0x3FFF) + (uint32_t) w * 2 <= 0x4000) {
				const uint8_t* const row = objVram(nds, b, base);
				int const from = x < 0 ? -x : 0, to = x + w > 256 ? 256 - x : w;
				if (row && (a2 >> 12) && from < to) {
					bitmapObjRow(l, row, flip ? w - 1 - from : from, flip, x + from, to - from, priority, a2 >> 12);
				}
				continue;
			}
		}
		for (int bx = 0; bx < bw; ++bx) {
			int sx = x + bx;
			if (sx < 0 || sx >= 256) {
				continue;
			}
			if (keepInfo3d && affine && !mosaic && mode != 2 && priority < l->objEdgePriority[sx]) {
				l->objEdge[sx] = (uint32_t) (n + 1) | (uint32_t) priority << 8 | (mode == 1 ? 1u << 10 : 0) | (mode == 3 ? 1u << 11 : 0) |
				                 (a2 >> 12) << 12;
				l->objEdgePriority[sx] = (uint8_t) priority;
				resampled = true;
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
				uint32_t const source = keepInfo3d ? capturedSource(nds, p) : 0;
				if (source && priority < l->objPriority[sx]) {
					color |= PX_CAPTURED;
					l->objSource[sx] = source;
				}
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
				if (keepInfo3d && affine && !mosaic && !(color & PX_CAPTURED)) {
					color |= PX_AFFINE;
					l->objSource[sx] = 1u << 17 | (uint32_t) n;
					resampled = true;
				}
				l->obj[sx] = color;
				l->objPriority[sx] = (uint8_t) priority;
				l->objPriorities |= (uint8_t) ((color & PX_OPAQUE) ? 1u << priority : 0);
			}
		}
	}
	if (resampled) {
		uint32_t* const w = affine.rows[b][line] + VIDEO2D_AFFINE_OBJ_LINE;
		w[0] = dispcnt;
		w[1] = 1u << 31;
		w[2] = objWrites[b];
		w[3] = nds->vramMaps;
		uint32_t* const oamWords = affine.rows[b][line] + VIDEO2D_AFFINE_OAM;
		uint32_t* const palette = affine.rows[b][line] + VIDEO2D_AFFINE_OBJ_PALETTE;
		const uint8_t* const objPalette = nds->palette + (b ? 0x600 : 0x200);
		for (int k = 0; k < 256; ++k) {
			oamWords[k] = read16(oam + k * 4) | (uint32_t) read16(oam + k * 4 + 2) << 16;
			palette[k] = read16(objPalette + k * 2);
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
				nds->winVertical[b][w] = true;
			}
			if (ly == y2) {
				nds->winVertical[b][w] = false;
			}
		}
	}
}

static void layers(struct NDS* nds, bool b, struct Engine2D* e, int line, struct Line* l) {
	uint32_t const dispcnt = e->dispcnt;
	int const mode = dispcnt & 7;
	if (keepInfo3d) {
		affine.rows[b][line][256 + 6] = affine.rows[b][line][272 + 6] = 0;
	}
	for (int bg = 0; bg < 4; ++bg) {
		l->bgOn[bg] = false;
		if (!(dispcnt & (0x100u << bg))) {
			continue;
		}
		uint32_t* buf = l->bg[bg];
		if (bg == 0 && !b && (dispcnt & 8)) {
			bg3d(nds, e, line, buf, l->buffer3d);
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
		affineBg(nds, b, e, bg, kind, line, buf);
		l->bgOn[bg] = true;
	}
	objects(nds, b, e, line, l);
}

// Four pixels at a time: GCC's vector types, which become NEON on ARM and SSE2 on x86-64. All of it
// is integer arithmetic, so every host gets the same pixels.
// Which layers each pixel shows (WININ/WINOUT bits): window 0 over window 1 over the OBJ window
// over the outside.
static void windowLine(const struct Engine2D* e, bool b, const struct Line* l, uint8_t* win) {
	uint32_t const dispcnt = e->dispcnt;
	if (!(dispcnt & 0xE000)) {
		memset(win, 0x3F, 256);
		return;
	}
	memset(win, e->winout & 0x3F, 256);
	if (dispcnt & 0x8000) {
		uint8_t const inObj = (uint8_t) ((e->winout >> 8) & 0x3F);
		for (int x = 0; x < 256; ++x) {
			if (l->objWindow[x]) {
				win[x] = inObj;
			}
		}
	}
	for (int w = 1; w >= 0; --w) {
		if (!(dispcnt & (0x2000u << w)) || !l->winVertical[w]) {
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
		uint8_t const inside = (uint8_t) ((e->winin >> (8 * w)) & 0x3F);
		if (x1 <= x2) {
			memset(win + x1, inside, (size_t) (x2 - x1));
		} else {
			memset(win, inside, (size_t) x2);
			memset(win + x1, inside, (size_t) (256 - x1));
		}
	}
}

// One engine's graphics line, before master brightness.
// l is the drawing thread's lines[b], given by the caller: worked out here, the compiler would
// work out the thread-local's address again at each use, a call each time on 32-bit ARM.
void video2dKeep3dInfo(struct NDS* nds, bool on) {
	video2dSync(nds);
	if (on && !keepInfo3d) {
		memset(info3d, 0, sizeof(info3d));
		memset(infoSource, 0, sizeof(infoSource));
		memset(capturedSet, 0, sizeof(capturedSet));
	memset(snapValid, 0, sizeof(snapValid));
		// Every line of both engines is drawn again, to fill them in.
		nds->video2dGen[0]++;
		nds->video2dGen[1]++;
	}
	keepInfo3d = on;
}

const uint32_t (*video2d3dInfo(void))[256] {
	return (const uint32_t (*)[256]) info3d;
}

const uint32_t (*video2dSourceInfo(void))[256] {
	return (const uint32_t (*)[256]) infoSource;
}

static struct Video2dCapture captureFrame;

struct Video2dCapture* video2dCapture(void) {
	return &captureFrame;
}

struct Video2dAffine* video2dAffine(void) {
	return &affine;
}

// A pixel next to a turned or scaled BG or OBJ: where the layer is transparent at the console's
// resolution but would be on top if it showed, the GPU renderer samples it again (video2dAffine), over
// what's there (top, of topLayer) as it would go over it; where it's still transparent, the pixel stays
// as it is, or for an OBJ over a turned or scaled BG shown as it is (overAffine), that BG sampled again.
// Source bit 16 marks it.
static void affineEdge(bool b, int line, const struct Line* l, int x, uint8_t win, int order[4][4], const int count[4], bool objOn,
                       uint32_t topLayer, uint32_t top, int effect, uint32_t eva, uint32_t evb, const uint32_t* target1,
                       const uint32_t* target2, bool overAffine, uint32_t* info, uint32_t* source) {
	int layer = -1;
	uint32_t edge = 0;
	for (int p = 0; p < 4 && layer < 0; ++p) {
		if (objOn && (win & 0x10) && l->objEdge[x] && ((l->objEdge[x] >> 8) & 3) == (uint32_t) p) {
			layer = 4;
			edge = l->objEdge[x];
			break;
		}
		for (int i = 0; i < count[p]; ++i) {
			int const bg = order[p][i];
			if ((uint32_t) bg == topLayer) {
				return;
			}
			if (bg >= 2 && (win & (1u << bg)) && (affine.rows[b][line][256 + (bg - 2) * 16 + 6] >> 31) && !(l->bg[bg][x] & PX_OPAQUE)) {
				layer = bg;
				break;
			}
		}
	}
	if (layer < 0) {
		return;
	}
	bool const effects = win & 0x20;
	uint32_t op = 1, fa = eva, fb = evb;
	if (layer == 4 && (edge & (3u << 10)) && effects && target2[topLayer]) {
		op = 5;
		if (edge & (1u << 11)) {
			fa = ((edge >> 12) & 15) + 1;
			fb = 16 - fa;
		}
	} else if (effects && effect == 1 && target1[layer] && target2[topLayer]) {
		op = 5;
	} else if (effects && effect >= 2 && target1[layer]) {
		op = effect == 2 ? 3 : 4;
	}
	// Over a turned or scaled BG as it is: bit 24, and which in bit 25, for the GPU to sample it too.
	*info = op << 18 | (top & PX_RGB) | (overAffine && layer == 4 ? 1u << 24 | (topLayer - 2) << 25 : 0);
	*source = 1u << 31 | 1u << 16 | (layer == 4 ? 1u << 17 | ((edge & 0xFF) - 1) : (uint32_t) (layer - 2) << 30) | fa << 19 | fb << 24;
}

// What compose has worked out for a line.
struct Mix {
	bool b;
	int line;
	const struct Line* l;
	const uint8_t* win;
	uint32_t backdrop;
	const int8_t* layerOf;
	const uint8_t* priorityOf;
	int candidates;
	const uint32_t* target1;
	const uint32_t* target2;
	int (*order)[4];
	const int* count;
	bool objOn;
	int effect;
	uint32_t eva, evb, evy;
};

// The line's layers over each other, with their effects. Built once for each kind of line, so that
// one without windows or OBJs spends nothing on them.
static inline __attribute__((always_inline)) void mix(const struct Mix* m, uint32_t* out, uint32_t* info, uint32_t* source, bool windows, bool objs) {
	bool const b = m->b, objOn = m->objOn;
	int const line = m->line, candidates = m->candidates, effect = m->effect;
	const struct Line* const l = m->l;
	const uint8_t* const win = m->win;
	const int8_t* const layerOf = m->layerOf;
	const uint8_t* const priorityOf = m->priorityOf;
	const uint32_t* const target1 = m->target1;
	const uint32_t* const target2 = m->target2;
	int (*const order)[4] = m->order;
	const int* const count = m->count;
	uint32_t const backdrop = m->backdrop, eva = m->eva, evb = m->evb, evy = m->evy;
	u32x4 const zero = { 0, 0, 0, 0 };
	for (int x = 0; x < 256; x += 4) {
		u32x4 const w = windows ? widen4(win + x) : zero + 0x3F;
		// The top two layers: by priority, OBJ before BGs and lower BGs first at equal priority.
		u32x4 top = zero + backdrop, second = top;
		u32x4 topLayer = zero + 5;
		// Whether the top layer is a 1st target and the second a 2nd target (BLDCNT), starting with
		// the backdrop.
		u32x4 topTarget = zero + target1[5], secondTarget = zero + target2[5];
		u32x4 found0 = zero, found1 = zero;
		u32x4 const obj = objs ? load4(l->obj + x) : zero;
		u32x4 const objPriority = objs ? widen4(l->objPriority + x) : zero;
		u32x4 const objShown = objs && objOn ? anySet(w, 0x10) & anySet(obj, (uint32_t) PX_OPAQUE) : zero;
		// The layers below the second don't show: once all four pixels have both, the rest are
		// left out.
		for (int k = 0; k < candidates; ++k) {
			uint32_t const layer = (uint32_t) layerOf[k];
			u32x4 candidate, there;
			if (objs && layer == 4) {
				candidate = obj;
				there = objShown & equal(objPriority, priorityOf[k]);
			} else {
				candidate = load4(l->bg[layer] + x);
				there = (windows ? anySet(w, 1u << layer) : ~zero) & anySet(candidate, (uint32_t) PX_OPAQUE);
			}
			u32x4 const asTop = there & ~found0;
			u32x4 const asSecond = there & found0 & ~found1;
			second = pick(asSecond, candidate, second);
			secondTarget = pick(asSecond, zero + target2[layer], secondTarget);
			top = pick(asTop, candidate, top);
			topLayer = pick(asTop, zero + layer, topLayer);
			topTarget = pick(asTop, zero + target1[layer], topTarget);
			found1 |= asSecond;
			found0 |= asTop;
			if (k && all4(found1)) {
				break;
			}
		}
		u32x4 const effects = windows ? anySet(w, 0x20) : ~zero;
		// Semi-transparent and bitmap OBJs blend whatever the effect selected.
		u32x4 const objBlend = !objs ? zero : effects & equal(topLayer, 4) & anySet(top, (uint32_t) (PX_SEMI | PX_BITMAP)) & secondTarget;
		// 3D over a 2nd target blends by its own alpha, EVA=A/2 and EVB=16-A/2 (GBATEK "DS 3D Final
		// 2D Output", which gives this as probable).
		u32x4 const blend3d = effects & ~objBlend & anySet(top, (uint32_t) PX_3D) & secondTarget;
		u32x4 const special = effects & ~objBlend & ~blend3d & topTarget;
		u32x4 const bitmap = objBlend & anySet(top, (uint32_t) PX_BITMAP);
		u32x4 fa = zero + eva, fb = zero + evb;
		fa = pick(bitmap, ((top >> (uint32_t) PX_ALPHA_SHIFT) & 0xF) + 1, fa);
		fa = pick(blend3d, ((top >> (uint32_t) PX_ALPHA_SHIFT) & 0x1F) >> 1, fa);
		fb = pick(bitmap | blend3d, 16 - fa, fb);
		u32x4 color = top & (uint32_t) PX_RGB;
		u32x4 const blended = objBlend | blend3d | (effect == 1 ? special & secondTarget : zero);
		if (any4(blended)) {
			color = pick(blended, blend4(top, second, fa, fb), color);
		}
		if (effect >= 2) {
			color = pick(special, brighten4(top, evy, effect == 2), color);
		}
		store4(out + x, color);
		if (info) {
			// The 3D on top, or a captured texel: how it goes, and what is below it.
			u32x4 const on3d = anySet(top, (uint32_t) PX_3D);
			u32x4 const onCaptured = anySet(top, (uint32_t) PX_CAPTURED) & (equal(topLayer, 2) | equal(topLayer, 3) | equal(topLayer, 4));
			u32x4 const onAffine = anySet(top, (uint32_t) PX_AFFINE) & (equal(topLayer, 2) | equal(topLayer, 3) | equal(topLayer, 4)) & ~onCaptured;
			u32x4 op = zero + 1;
			if (effect >= 2) {
				op = pick(special, zero + (effect == 2 ? 3u : 4u), op);
			}
			op = pick(blend3d, zero + 2, op);
			// A captured texel blended over the layer below (a bitmap OBJ by its alpha) by fa and fb.
			op = pick((onCaptured | onAffine) & blended, zero + 5, op);
			u32x4 const word = (op << 18 | (second & (uint32_t) PX_RGB)) & (on3d | onCaptured | onAffine);
			store4(info + x, word);
			for (int i = 0; i < 4; ++i) {
				uint32_t const from = !onCaptured[i] ? 0 : topLayer[i] == 4 ? l->objSource[x + i] : l->bgSource[topLayer[i] - 2][x + i];
				source[x + i] = onCaptured[i] ? from | fa[i] << 19 | fb[i] << 24
				              : onAffine[i]  ? 1u << 31 | (topLayer[i] == 4 ? l->objSource[x + i] : (topLayer[i] - 2) << 30) | fa[i] << 19 | fb[i] << 24
				                             : 0;
				// Next to a turned or scaled layer, over anything but the 3D, a capture or an OBJ.
				bool const overAffine = onAffine[i] && topLayer[i] != 4;
				if ((!word[i] || overAffine) && topLayer[i] != 4) {
					affineEdge(b, line, l, x + i, win[x + i], order, count, objOn, topLayer[i], top[i], effect, eva, evb, target1, target2,
					           overAffine && op[i] == 1, info + x + i, source + x + i);
				}
			}
		}
	}
}

static void compose(struct NDS* nds, bool b, struct Engine2D* e, int line, uint32_t* out, struct Line* l, uint32_t* info, uint32_t* source) {
	layers(nds, b, e, line, l);
	uint32_t const dispcnt = e->dispcnt;
	uint32_t const backdrop = PX_OPAQUE | paletteRgb(nds, b, false, 0);
	uint16_t const bldcnt = e->bldcnt;
	int const effect = (bldcnt >> 6) & 3;
	uint32_t eva = e->bldalpha & 0x1F, evb = (e->bldalpha >> 8) & 0x1F, evy = e->bldy & 0x1F;
	eva = eva > 16 ? 16 : eva;
	evb = evb > 16 ? 16 : evb;
	evy = evy > 16 ? 16 : evy;
	uint8_t win[256];
	windowLine(e, b, l, win);
	// Per priority, the BGs that show at it, lower BGs first.
	int order[4][4], count[4] = { 0, 0, 0, 0 };
	for (int bg = 0; bg < 4; ++bg) {
		if (l->bgOn[bg]) {
			int const p = e->bgcnt[bg] & 3;
			order[p][count[p]++] = bg;
		}
	}
	bool const objOn = dispcnt & 0x1000;
	// The layers in the order they cover each other: per priority, OBJs (where the line has OBJ
	// pixels of that priority) then the BGs there, lower numbers first.
	int8_t layerOf[20];
	uint8_t priorityOf[20];
	int candidates = 0;
	for (int p = 0; p < 4; ++p) {
		if (objOn && (l->objPriorities & (1u << p))) {
			layerOf[candidates] = 4;
			priorityOf[candidates++] = (uint8_t) p;
		}
		for (int i = 0; i < count[p]; ++i) {
			layerOf[candidates] = (int8_t) order[p][i];
			priorityOf[candidates++] = (uint8_t) p;
		}
	}
	u32x4 const zero = { 0, 0, 0, 0 };
	uint32_t target1[6], target2[6];
	for (int layer = 0; layer < 6; ++layer) {
		target1[layer] = (bldcnt >> layer) & 1 ? ~0u : 0;
		target2[layer] = (bldcnt >> (layer + 8)) & 1 ? ~0u : 0;
	}
	// Without a 2nd target nothing blends, and without a brightness effect either, the top layer is all
	// that shows.
	if (!info && !(bldcnt & 0x3F00) && effect < 2) {
		for (int x = 0; x < 256; x += 4) {
			u32x4 const w = widen4(win + x);
			u32x4 top = zero + backdrop, found = zero;
			for (int k = 0; k < candidates; ++k) {
				uint32_t const layer = (uint32_t) layerOf[k];
				u32x4 const candidate = load4((layer == 4 ? l->obj : l->bg[layer]) + x);
				u32x4 there = anySet(w, 1u << layer) & anySet(candidate, (uint32_t) PX_OPAQUE) & ~found;
				if (layer == 4) {
					there &= equal(widen4(l->objPriority + x), priorityOf[k]);
				}
				top = pick(there, candidate, top);
				found |= there;
				if (all4(found)) {
					break;
				}
			}
			u32x4 const color = top & (uint32_t) PX_RGB;
			store4(out + x, color);
		}
		return;
	}
	struct Mix const m = { b, line, l, win, backdrop, layerOf, priorityOf, candidates, target1, target2, order, count, objOn, effect, eva, evb, evy };
	bool const windows = dispcnt & 0xE000, objs = objOn && l->objPriorities;
	if (info) {
		mix(&m, out, info, source, true, true);
	} else if (windows) {
		objs ? mix(&m, out, NULL, NULL, true, true) : mix(&m, out, NULL, NULL, true, false);
	} else {
		objs ? mix(&m, out, NULL, NULL, false, true) : mix(&m, out, NULL, NULL, false, false);
	}
}

// The 18-bit line as 0xFFRRGGBB, each 6-bit channel widened to 8 bits.
static void toRgb888(const uint32_t* line, uint32_t* out) {
	for (int x = 0; x < 256; x += 4) {
		u32x4 const c = load4(line + x);
		u32x4 const r = c & 63, g = (c >> 6) & 63, b = (c >> 12) & 63;
		u32x4 const v = 0xFF000000u | (r << 2 | r >> 4) << 16 | (g << 2 | g >> 4) << 8 | (b << 2 | b >> 4);
		store4(out + x, v);
	}
}

static void masterBright(const struct Engine2D* e, uint32_t* line) {
	int mode = e->masterBright >> 14;
	uint32_t factor = e->masterBright & 0x1F;
	if (factor > 16) {
		factor = 16;
	}
	if ((mode != 1 && mode != 2) || !factor) {
		return;
	}
	for (int x = 0; x < 256; x += 4) {
		u32x4 const v = brighten4(load4(line + x), factor, mode == 1);
		store4(line + x, v);
	}
}

// Display capture into a VRAM bank ("DS Video Capture and Main Memory Display Mode").
static void capture(struct NDS* nds, const struct LineJob* job, const uint32_t* graphics, const uint16_t* vramLine) {
	uint32_t const c = job->dispcapcnt;
	int const line = job->line, buffer3d = job->buffer3d;
	static const int heights[4] = { 128, 64, 128, 192 };
	static const int widths[4] = { 128, 256, 256, 256 };
	int const size = (c >> 20) & 3;
	if (line >= heights[size]) {
		return;
	}
	int const bank = (c >> 16) & 3;
	if (!job->captureMapped) {
		return;
	}
	uint32_t const writeOffset = ((c >> 18) & 3) * 0x8000;
	bool const a3d = c & (1u << 24);
	const uint32_t* a3dLine = a3d ? gpu3dFrameLine(nds, line, buffer3d) : NULL;
	int const source = (c >> 29) & 3;
	bool const rendered = keepInfo3d && gpu3dRendered(nds, buffer3d);
	int eva = c & 0x1F, evb = (c >> 8) & 0x1F;
	eva = eva > 16 ? 16 : eva;
	evb = evb > 16 ? 16 : evb;
	uint8_t* dest = nds->vram + bank * 0x20000;
	for (int page = 0; page < 8; ++page) {
		nds->vramGen[bank * 8 + page]++;
	}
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
		if (keepInfo3d) {
			uint8_t const bit = (uint8_t) (1u << ((at >> 1) & 7));
			captured[bank][at >> 1] = out;
			// Without the renderer's picture of the 3D, the texel shows as it is.
			capturedSet[bank][at >> 4] = (uint8_t) (rendered ? capturedSet[bank][at >> 4] | bit : capturedSet[bank][at >> 4] & ~bit);
		}
	}
}

static void relax(void) {
#if defined(__x86_64__) || defined(__i386__)
	__builtin_ia32_pause();
#elif defined(__aarch64__) || defined(__arm__)
	__asm__ volatile("yield");
#endif
}

// Waiting for the drawing threads: spinning first, then giving the core away.
static void drawWait(int* spins) {
	if (++*spins < SPINS) {
		relax();
	} else {
		sched_yield();
	}
}

static uint32_t* screenLine(const struct NDS* nds, bool top, int picture, int line) {
	return (top ? nds->screenTop : nds->screenBottom) + (picture * NDS_HEIGHT + line) * NDS_WIDTH;
}

static void drawEngineA(struct NDS* nds, const struct LineJob* job) {
	int const line = job->line;
	memcpy(lines[0].winVertical, job->winVertical[0], sizeof(lines[0].winVertical));
	lines[0].buffer3d = job->buffer3d;
	bool const swap = job->powcnt1 & 0x8000;
	uint32_t* outA = screenLine(nds, swap, job->picture, line);
	uint32_t graphics[256];
	uint16_t vramLine[256];
	struct Engine2D e = job->a;
	int const displayMode = (e.dispcnt >> 16) & 3;
	int const readBank = (e.dispcnt >> 18) & 3;
	uint32_t const readOffset = displayMode == 2 ? 0 : ((job->dispcapcnt >> 26) & 3) * 0x8000;
	// The VRAM line, for VRAM display and capture source B: 512 bytes, wrapping in the bank.
	if (displayMode == 2 || job->capturing) {
		uint32_t const at = (readOffset + (uint32_t) line * 512) & 0x1FFFF;
		uint32_t const first = at + 512 <= 0x20000 ? 512 : 0x20000 - at;
		const uint8_t* bank = nds->vram + readBank * 0x20000;
		memcpy(vramLine, bank + at, first);
		memcpy((uint8_t*) vramLine + first, bank, 512 - first);
	}
	bool const shown3d = keepInfo3d && displayMode == 1 && (job->powcnt1 & 2);
	// A capture's line, for the GPU renderer to make again at its resolution.
	bool const record = keepInfo3d && job->capturing;
	struct Video2dCapture* const cf = &captureFrame;
	if ((displayMode == 1 || job->capturing) && (job->powcnt1 & 2)) {
		uint32_t source[256];
		compose(nds, false, &e, line, graphics, &lines[0], shown3d ? info3d[0][line] : record ? cf->info[line] : NULL,
		        shown3d ? infoSource[0][line] : source);
		if (record) {
			// The capture's own: the 3D's words alone, as captured texels in the graphics are taken as
			// they are.
			for (int x = 0; x < 256; ++x) {
				uint32_t const word = shown3d ? info3d[0][line][x] : cf->info[line][x];
				cf->info[line][x] = (shown3d ? infoSource[0][line][x] : source[x]) ? 0 : word;
			}
		}
	} else {
		fill4(graphics, 0x3FFFF);
		if (record) {
			memset(cf->info[line], 0, sizeof(cf->info[line]));
		}
	}
	if (shown3d && !gpu3dRendered(nds, job->buffer3d)) {
		// The renderer has no picture of this 3D: it shows as it is.
		for (int x = 0; x < 256; ++x) {
			info3d[0][line][x] = infoSource[0][line][x] ? info3d[0][line][x] : 0;
		}
	}
	if (keepInfo3d) {
		if (!shown3d) {
			memset(info3d[0][line], 0, sizeof(info3d[0][line]));
			memset(infoSource[0][line], 0, sizeof(infoSource[0][line]));
		}
		if (displayMode == 2) {
			// VRAM display: each texel a capture wrote that still holds it shows at the GPU's resolution.
			const uint8_t* bank = nds->vram + readBank * 0x20000;
			for (int x = 0; x < 256; ++x) {
				uint32_t const source = capturedSource(nds, bank + ((readOffset + (uint32_t) line * 512 + (uint32_t) x * 2) & 0x1FFFF));
				infoSource[0][line][x] = source;
				info3d[0][line][x] = source ? 1u << 18 : 0;
			}
		}
		uint32_t const evy = (e.bldy & 0x1F) > 16 ? 16 : e.bldy & 0x1F;
		uint32_t const bright = (e.masterBright & 0x1F) > 16 ? 16 : e.masterBright & 0x1F;
		info3d[0][192][line] = evy | bright << 5 | (uint32_t) ((e.masterBright >> 14) & 3) << 10 | (uint32_t) (e.bghofs[0] & 511) << 12
		                       | (uint32_t) (job->buffer3d & 1) << 21 | (swap ? 1u << 22 : 0) | (shown3d && gpu3dRendered(nds, job->buffer3d) ? 1u << 23 : 0);
	}
	if (record) {
		memcpy(cf->graphics[line], graphics, sizeof(cf->graphics[line]));
		uint32_t const evy = (e.bldy & 0x1F) > 16 ? 16 : e.bldy & 0x1F;
		cf->lineWords[line] = evy | (uint32_t) (e.bghofs[0] & 511) << 12 | (uint32_t) (job->buffer3d & 1) << 21;
		const uint8_t* bank = nds->vram + readBank * 0x20000;
		uint32_t const readTexel = readOffset / 2;
		for (int x = 0; x < 256; ++x) {
			uint32_t const texel = (readTexel + (uint32_t) line * 256 + (uint32_t) x) & 0xFFFF;
			cf->sourceB[line][x] = vramLine[x] | (capturedSource(nds, bank + texel * 2) ? 0x10000u : 0);
		}
		cf->dispcapcnt = job->dispcapcnt;
		cf->buffer3d = job->buffer3d;
		cf->readBank = readBank;
		cf->readTexel = readTexel;
		// Engine A's lines may be drawn by two threads.
		int seen = __atomic_load_n(&cf->lines, __ATOMIC_RELAXED);
		while (line + 1 > seen && !__atomic_compare_exchange_n(&cf->lines, &seen, line + 1, false, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
		}
	}
	uint32_t a[256];
	switch (displayMode) {
	case 0:
		fill4(a, 0x3FFFF);
		break;
	case 1:
		memcpy(a, graphics, sizeof(a));
		break;
	case 2:
		for (int x = 0; x < 256; x += 4) {
			u32x4 const c = { vramLine[x], vramLine[x + 1], vramLine[x + 2], vramLine[x + 3] };
			u32x4 const v = (c & 31) << 1 | ((c >> 5) & 31) << 7 | ((c >> 10) & 31) << 13;
			store4(a + x, v);
		}
		break;
	default:
		fill4(a, 0);
		break;
	}
	if (job->capturing) {
		capture(nds, job, graphics, vramLine);
	}
	if (keepInfo3d && line == 191) {
		affineSnapshot(nds, false);
	}
	masterBright(&e, a);
	toRgb888(a, outA);
}

static void drawEngineB(struct NDS* nds, const struct LineJob* job) {
	int const line = job->line;
	memcpy(lines[1].winVertical, job->winVertical[1], sizeof(lines[1].winVertical));
	bool const swap = job->powcnt1 & 0x8000;
	uint32_t* outB = screenLine(nds, !swap, job->picture, line);
	struct Engine2D e = job->b;
	uint32_t bl[256];
	bool const shown = ((e.dispcnt >> 16) & 1) && (job->powcnt1 & 0x200);
	if (shown) {
		compose(nds, true, &e, line, bl, &lines[1], keepInfo3d ? info3d[1][line] : NULL, keepInfo3d ? infoSource[1][line] : NULL);
	} else {
		fill4(bl, 0x3FFFF);
	}
	if (keepInfo3d) {
		if (!shown) {
			memset(info3d[1][line], 0, sizeof(info3d[1][line]));
			memset(infoSource[1][line], 0, sizeof(infoSource[1][line]));
		}
		uint32_t const evy = (e.bldy & 0x1F) > 16 ? 16 : e.bldy & 0x1F;
		uint32_t const bright = (e.masterBright & 0x1F) > 16 ? 16 : e.masterBright & 0x1F;
		info3d[1][192][line] = evy | bright << 5 | (uint32_t) ((e.masterBright >> 14) & 3) << 10;
		if (line == 191) {
			affineSnapshot(nds, true);
		}
	}
	masterBright(&e, bl);
	toRgb888(bl, outB);
}


// Whether an engine's line has the same inputs as when it was last drawn; if not, they're kept.
static bool unchanged(const struct NDS* nds, int engine, const struct LineJob* job) {
	struct LineKey key;
	memset(&key, 0, sizeof(key));
	key.valid = true;
	memcpy(key.winVertical, job->winVertical[engine], sizeof(key.winVertical));
	key.power = job->powcnt1 & 0x8202;
	key.gen = nds->video2dGen[engine];
	key.e = engine ? job->b : job->a;
	// Engine A's BG0 as 3D shows the 3D engine's frame.
	if (!engine && (key.e.dispcnt & 0x108) == 0x108) {
		key.frame3d = job->frame3d;
	}
	struct LineKey* last = &lineKeys[job->picture][engine][job->line];
	if (!memcmp(last, &key, sizeof(key))) {
		return true;
	}
	*last = key;
	// The other picture's line may be the one wanted: this thread drew it, so it is finished. (The GPU
	// renderer wants more of a line than its colors.)
	if (!keepInfo3d && !memcmp(&lineKeys[!job->picture][engine][job->line], &key, sizeof(key))) {
		bool const top = !(job->powcnt1 & 0x8000) == !!engine;
		memcpy(screenLine(nds, top, job->picture, job->line), screenLine(nds, top, !job->picture, job->line), NDS_WIDTH * sizeof(uint32_t));
		return true;
	}
	return false;
}

// An engine's line that would come out as it already is on the screen isn't drawn; engine A's lines
// with a capture or VRAM display always are. Decided where the line is drawn, after the writes before
// it.
static bool skipLine(const struct NDS* nds, int engine, const struct LineJob* job) {
	if (!engine && (((job->a.dispcnt >> 16) & 3) != 1 || job->capturing)) {
		lineKeys[job->picture][0][job->line].valid = false;
		return false;
	}
	return unchanged(nds, engine, job);
}

static void drawLine(struct NDS* nds, const struct LineJob* job) {
	if (!skipLine(nds, 0, job)) {
		drawEngineA(nds, job);
	}
	if (!skipLine(nds, 1, job)) {
		drawEngineB(nds, job);
	}
}

// Writes to an engine's palette, OAM or VRAM made while its thread still has lines to draw from
// before them, where the engine has one thread: they wait in order in the engine's log, which the
// thread works through to each line's place in it before drawing the line, and the CPUs' thread goes
// on. Its own reads of them, and anything that waits for the lines (video2dSync), make the writes
// left first.
enum { WRITES = 8192 };
struct Write {
	uint32_t offset;
	uint32_t value;
	uint8_t kind;
	uint8_t size;
};
static struct WriteLog {
	struct Write w[WRITES];
	// Written by the CPUs' thread.
	unsigned put;
	// The writes made: by the engine's thread, or by the CPUs' thread when it has no lines left.
	alignas(64) atomic_uint made;
} writeLog[2];

// How many lines were queued with the last one that reads or writes VRAM banks as such (VRAM display,
// display capture).
static unsigned banksUntil;

static void writeNow(struct NDS* nds, int engine, int kind, uint32_t offset, uint32_t value, int size) {
	if (kind == VIDEO2D_BG || kind == VIDEO2D_OBJ) {
		bgWrites[engine] += kind == VIDEO2D_BG;
		objWrites[engine] += kind == VIDEO2D_OBJ;
		const uint16_t* const pages = kind == VIDEO2D_BG ? (engine ? nds->vramBgB : nds->vramBgA) : (engine ? nds->vramObjB : nds->vramObjA);
		vramStore(nds, pages, offset, value, size, engine);
		return;
	}
	uint8_t* const p = (kind == VIDEO2D_PALETTE ? nds->palette : nds->oam) + offset;
	uint32_t const old = size == 4 ? read16(p) | (uint32_t) read16(p + 2) << 16 : read16(p);
	if (old != (size == 4 ? value : value & 0xFFFF)) {
		nds->video2dGen[engine]++;
	}
	p[0] = (uint8_t) value;
	p[1] = (uint8_t) (value >> 8);
	if (size == 4) {
		p[2] = (uint8_t) (value >> 16);
		p[3] = (uint8_t) (value >> 24);
	}
	if (kind == VIDEO2D_PALETTE) {
		video2dPaletteWritten(nds, offset, size);
	}
}

// Makes an engine's logged writes up to upTo.
static void applyWrites(struct NDS* nds, int engine, unsigned upTo) {
	struct WriteLog* const log = &writeLog[engine];
	unsigned at = atomic_load_explicit(&log->made, memory_order_relaxed);
	if (at == upTo) {
		return;
	}
	for (; at != upTo; ++at) {
		const struct Write* const w = &log->w[at % WRITES];
		writeNow(nds, engine, w->kind, w->offset, w->value, w->size);
	}
	atomic_store_explicit(&log->made, at, memory_order_release);
}

// A change of the 2D engines' areas (VRAMCNT) while lines wait to be drawn: it is made between the
// lines queued before it and those after. Each drawing thread stops at the first line after it, and
// the last to get there makes it; or the CPUs' thread does, when it waits for the lines. One at a time.
static struct {
	// Changes asked for so far, and (the CPUs' thread's) how many lines were queued before the last and
	// each engine's log of writes then.
	unsigned asked;
	unsigned queued;
	unsigned writes[2];
	// Changes made, and how many drawing threads are at the one being made.
	atomic_uint made;
	atomic_int arrived;
} mapLater;

static bool mapWaiting(void) {
	return atomic_load_explicit(&mapLater.made, memory_order_acquire) != mapLater.asked;
}

// Everything left to make before the CPUs' thread goes on, with every line drawn.
static void applyAll(struct NDS* nds) {
	if (mapWaiting()) {
		applyWrites(nds, 0, mapLater.writes[0]);
		applyWrites(nds, 1, mapLater.writes[1]);
		vramMap2d(nds);
		atomic_store_explicit(&mapLater.made, mapLater.asked, memory_order_release);
	}
	applyWrites(nds, 0, writeLog[0].put);
	applyWrites(nds, 1, writeLog[1].put);
}

// A drawing thread at the first line after change `map`.
static void reachMap(struct NDS* nds, int engine, bool writes, unsigned map) {
	if (atomic_load_explicit(&mapLater.made, memory_order_acquire) == map) {
		return;
	}
	if (writes) {
		applyWrites(nds, engine, mapLater.writes[engine]);
	}
	if (atomic_fetch_add(&mapLater.arrived, 1) + 1 == queue.drawers) {
		vramMap2d(nds);
		atomic_store(&mapLater.arrived, 0);
		pthread_mutex_lock(&queue.mutex);
		atomic_store(&mapLater.made, map);
		pthread_cond_broadcast(&queue.cond);
		pthread_mutex_unlock(&queue.mutex);
		return;
	}
	for (int spins = 0; spins < SPINS; ++spins) {
		if (atomic_load_explicit(&mapLater.made, memory_order_acquire) == map) {
			return;
		}
		relax();
	}
	pthread_mutex_lock(&queue.mutex);
	while (atomic_load(&mapLater.made) != map) {
		pthread_cond_wait(&queue.cond, &queue.mutex);
	}
	pthread_mutex_unlock(&queue.mutex);
}

// Engine A's lines from job `next` on wait while held for the GPU renderer's frame.
static void waitHeld(unsigned next) {
	int spins = 0;
	while (atomic_load_explicit(&queue.held, memory_order_acquire) &&
	       (int) (next - atomic_load_explicit(&queue.heldFrom, memory_order_relaxed)) >= 0) {
		if (++spins < SPINS) {
			relax();
		} else if (spins < 2 * SPINS) {
			sched_yield();
		} else {
			pthread_mutex_lock(&queue.mutex);
			while (atomic_load(&queue.held)) {
				pthread_cond_wait(&queue.cond, &queue.mutex);
			}
			pthread_mutex_unlock(&queue.mutex);
		}
	}
}

void video2dRelease3d(void) {
	if (!atomic_load_explicit(&queue.held, memory_order_relaxed)) {
		return;
	}
	pthread_mutex_lock(&queue.mutex);
	atomic_store_explicit(&queue.held, false, memory_order_release);
	pthread_cond_broadcast(&queue.cond);
	pthread_mutex_unlock(&queue.mutex);
}

// Before waiting for engine A's threads: the frame their held lines wait for (on the CPUs' thread, which
// has the GPU's context).
static void takeHeld(struct NDS* nds) {
	if (atomic_load_explicit(&queue.held, memory_order_relaxed)) {
		gpu3dNeed(nds);
	}
}

static void* drawThread(void* argument) {
	int const drawer = (int) (intptr_t) argument;
	int const engine = drawer >= queue.drawersA;
	int const shares = engine ? queue.drawers - queue.drawersA : queue.drawersA;
	int const share = engine ? drawer - queue.drawersA : drawer;
	unsigned next = 0, map = 0;
	int const spinFor = ndsIdleSpins(), yields = ndsIdleYields();
	for (;;) {
		int spins = 0;
		while (atomic_load_explicit(&queue.queued, memory_order_acquire) == next) {
			if (atomic_load(&queue.quit)) {
				return NULL;
			}
			if (++spins < spinFor) {
				relax();
			} else if (spins < spinFor + yields) {
				sched_yield();
			} else {
				pthread_mutex_lock(&queue.mutex);
				atomic_fetch_add(&queue.sleeping, 1);
				while (atomic_load(&queue.queued) == next && !atomic_load(&queue.quit)) {
					pthread_cond_wait(&queue.cond, &queue.mutex);
				}
				atomic_fetch_sub(&queue.sleeping, 1);
				pthread_mutex_unlock(&queue.mutex);
				spins = 0;
			}
		}
		const struct LineJob* job = &queue.jobs[next % QUEUE];
		if (!engine) {
			waitHeld(next);
		}
		if (job->map != map) {
			map = job->map;
			reachMap(queue.nds, engine, shares == 1, map);
		}
		if (shares == 1) {
			applyWrites(queue.nds, engine, job->writes[engine]);
		}
		if (!job->skip && job->line % shares == share && !skipLine(queue.nds, engine, job)) {
			if (engine) {
				drawEngineB(queue.nds, job);
			} else {
				drawEngineA(queue.nds, job);
			}
		}
		++next;
		atomic_store_explicit(&queue.drawn[drawer].n, next, memory_order_release);
	}
}

void video2dSync(struct NDS* nds) {
	takeHeld(nds);
	unsigned const queued = atomic_load_explicit(&queue.queued, memory_order_relaxed);
	int spins = 0;
	for (int i = 0; i < queue.drawers; ++i) {
		while (atomic_load_explicit(&queue.drawn[i].n, memory_order_acquire) != queued) {
			drawWait(&spins);
		}
	}
	applyAll(nds);
}

// Whether an engine's threads have drawn every line queued.
static bool drawnAll(int engine) {
	unsigned const queued = atomic_load_explicit(&queue.queued, memory_order_relaxed);
	int const from = engine ? queue.drawersA : 0, to = engine ? queue.drawers : queue.drawersA;
	for (int i = from; i < to; ++i) {
		if (atomic_load_explicit(&queue.drawn[i].n, memory_order_acquire) != queued) {
			return false;
		}
	}
	return true;
}

void video2dSyncEngine(struct NDS* nds, int engine) {
	// A bank may go from one engine to the other.
	if (mapWaiting()) {
		video2dSync(nds);
		return;
	}
	if (!engine) {
		takeHeld(nds);
	}
	unsigned const queued = atomic_load_explicit(&queue.queued, memory_order_relaxed);
	int spins = 0;
	int const from = engine ? queue.drawersA : 0, to = engine ? queue.drawers : queue.drawersA;
	for (int i = from; i < to; ++i) {
		while (atomic_load_explicit(&queue.drawn[i].n, memory_order_acquire) != queued) {
			drawWait(&spins);
		}
	}
	applyWrites(nds, engine, writeLog[engine].put);
}

unsigned video2dQueued(void) {
	return atomic_load_explicit(&queue.queued, memory_order_relaxed);
}

void video2dDrawnA(struct NDS* nds, unsigned n) {
	(void) nds;
	takeHeld(nds);
	unsigned const queued = atomic_load_explicit(&queue.queued, memory_order_relaxed);
	// A count from before the threads were last stopped (and the count started again) waits for nothing.
	if ((int) (queued - n) < 0) {
		return;
	}
	int spins = 0;
	for (int i = 0; i < queue.drawersA; ++i) {
		while ((int) (n - atomic_load_explicit(&queue.drawn[i].n, memory_order_acquire)) > 0) {
			drawWait(&spins);
		}
	}
}

void video2dSyncBanks(struct NDS* nds) {
	// The GPU renderer follows captured texels, wherever they are; and lines before a change of the 2D
	// engines' areas may read a bank that has left them.
	if (keepInfo3d || mapWaiting()) {
		video2dSync(nds);
		return;
	}
	video2dDrawnA(nds, banksUntil);
}

bool video2dMapLater(struct NDS* nds) {
	(void) nds;
	if (!queue.started || keepInfo3d) {
		return false;
	}
	unsigned const queued = atomic_load_explicit(&queue.queued, memory_order_relaxed);
	if (mapWaiting()) {
		// With no line or write since the last change, the two are made as one.
		return mapLater.queued == queued && mapLater.writes[0] == writeLog[0].put && mapLater.writes[1] == writeLog[1].put;
	}
	if (drawnAll(0) && drawnAll(1)) {
		return false;
	}
	mapLater.queued = queued;
	mapLater.writes[0] = writeLog[0].put;
	mapLater.writes[1] = writeLog[1].put;
	++mapLater.asked;
	return true;
}

void video2dWrite(struct NDS* nds, int engine, int kind, uint32_t offset, uint32_t value, int size) {
	struct WriteLog* const log = &writeLog[engine];
	int const drawers = engine ? queue.drawers - queue.drawersA : queue.drawersA;
	if (queue.started && drawers == 1) {
		unsigned const made = atomic_load_explicit(&log->made, memory_order_acquire);
		if ((log->put != made || !drawnAll(engine) || mapWaiting()) && log->put - made < WRITES) {
			log->w[log->put % WRITES] = (struct Write) { offset, value, (uint8_t) kind, (uint8_t) size };
			++log->put;
			return;
		}
	}
	video2dSyncEngine(nds, engine);
	writeNow(nds, engine, kind, offset, value, size);
}

void video2dRead(struct NDS* nds, int engine) {
	if (writeLog[engine].put != atomic_load_explicit(&writeLog[engine].made, memory_order_acquire)) {
		video2dSyncEngine(nds, engine);
	}
}

void video2dReset(struct NDS* nds) {
	video2dSync(nds);
	memset(lineKeys, 0, sizeof(lineKeys));
	late.last = -1;
	memset(lines, 0, sizeof(lines));
	memset(capturedSet, 0, sizeof(capturedSet));
	memset(snapValid, 0, sizeof(snapValid));
	memset(nds->winVertical, 0, sizeof(nds->winVertical));
	nds->capturing = false;
	if (!queue.nds) {
		const char* env = getenv("NDS_2D_THREAD");
		queue.enabled = !env || atoi(env) != 0;
		const char* drawers = getenv("NDS_2D_THREADS");
		int a = 1, b = 1;
		if (drawers) {
			// "4" (two each), or "A+B".
			if (sscanf(drawers, "%d+%d", &a, &b) != 2) {
				a = b = atoi(drawers) == 4 ? 2 : 1;
			}
		} else if (ndsCpus() >= 12) {
			a = b = 2;
		}
		a = a < 1 ? 1 : a > MAX_DRAWERS - 1 ? MAX_DRAWERS - 1 : a;
		b = b < 1 ? 1 : b > MAX_DRAWERS - a ? MAX_DRAWERS - a : b;
		queue.drawersA = a;
		queue.drawers = a + b;
	}
	queue.nds = nds;
}

void video2dForget(struct NDS* nds) {
	video2dSync(nds);
	memset(lineKeys, 0, sizeof(lineKeys));
	late.last = -1;
	// The renderer's copies of captured texels are of what VRAM held before. Run-ahead goes back to a
	// state each frame, with most of it the same: a line of 256 texels that is all as a capture wrote it
	// keeps its copy.
	for (int bank = 0; keepInfo3d && bank < 4; ++bank) {
		for (int row = 0; row < 256; ++row) {
			uint8_t* const set = &capturedSet[bank][row * 32];
			bool same = true;
			for (int x = 0; x < 256 && same; ++x) {
				if (x % 8 == 0 && !set[x >> 3]) {
					x += 7;
				} else if (set[x >> 3] & (1u << (x & 7))) {
					same = read16(nds->vram + (size_t) bank * 0x20000 + (size_t) (row * 256 + x) * 2) == captured[bank][row * 256 + x];
				}
			}
			if (!same) {
				memset(set, 0, 32);
			}
		}
	}
	memset(snapValid, 0, sizeof(snapValid));
}

void video2dStop(void) {
	if (!queue.started) {
		return;
	}
	if (atomic_load(&queue.held)) {
		takeHeld(queue.nds);
	}
	pthread_mutex_lock(&queue.mutex);
	atomic_store(&queue.quit, true);
	pthread_cond_broadcast(&queue.cond);
	pthread_mutex_unlock(&queue.mutex);
	for (int i = 0; i < queue.drawers; ++i) {
		pthread_join(queue.thread[i], NULL);
	}
	queue.started = false;
	atomic_store(&queue.quit, false);
	applyAll(queue.nds);
	// Threads started again begin at the first job.
	atomic_store(&queue.queued, 0);
	queue.room = 0;
	banksUntil = 0;
	for (int i = 0; i < queue.drawers; ++i) {
		atomic_store(&queue.drawn[i].n, 0);
	}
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
	nds->capturing = nds->dispcapcnt & 0x80000000u;
}

// Frame skipping: this frame's lines are left undrawn, but for a capture's (LineJob.skip).
static bool skipping;

void video2dSkip(bool skip) {
	skipping = skip;
}

void ndsLatePicture(bool on) {
	late.wanted = on;
}

const uint32_t* ndsPicture(const struct NDS* nds, bool bottom) {
	return screenLine(nds, !bottom, late.shown, 0);
}

bool ndsPictureFresh(void) {
	return late.fresh;
}

// Waits for every thread to have drawn the last picture's lines.
static void waitLast(void) {
	unsigned const queued = atomic_load_explicit(&queue.queued, memory_order_relaxed);
	// A count from before the threads were last stopped: they had drawn it all.
	if ((int) (queued - late.lastQueued) < 0) {
		return;
	}
	int spins = 0;
	for (int i = 0; i < queue.drawers; ++i) {
		while ((int) (late.lastQueued - atomic_load_explicit(&queue.drawn[i].n, memory_order_acquire)) > 0) {
			drawWait(&spins);
		}
	}
}

void video2dFrameEnd(struct NDS* nds) {
	bool const delay = late.wanted && !keepInfo3d && queue.started;
	if (!delay) {
		video2dSync(nds);
	}
	late.fresh = false;
	if (skipping) {
		// With no picture of this frame's own, the last one needn't wait for the next.
		if (late.last >= 0 && !late.lastShown) {
			waitLast();
			late.shown = late.last;
			late.fresh = late.lastShown = true;
		}
		return;
	}
	int const drawn = late.draw;
	bool const direct = !delay || late.last < 0;
	if (direct) {
		video2dSync(nds);
		late.shown = drawn;
		late.fresh = true;
	} else {
		waitLast();
		late.shown = late.last;
		late.fresh = !late.lastShown;
	}
	late.last = drawn;
	late.lastShown = direct;
	late.lastQueued = atomic_load_explicit(&queue.queued, memory_order_relaxed);
	if (delay) {
		late.draw = !drawn;
	}
}

void video2dRenderLine(struct NDS* nds, int line) {
	struct LineJob job;
	job.line = line;
	job.picture = late.draw;
	job.capturing = nds->capturing;
	memcpy(job.winVertical, nds->winVertical, sizeof(job.winVertical));
	job.powcnt1 = nds->powcnt1;
	job.dispcapcnt = nds->dispcapcnt;
	job.captureMapped = (nds->vramControl[(nds->dispcapcnt >> 16) & 3] & 0x87) == 0x80;
	job.map = mapLater.asked;
	job.a = nds->engineA;
	job.b = nds->engineB;
	job.frame3d = nds->video3dFrames;
	job.buffer3d = gpu3dBuffer(nds);
	job.writes[0] = writeLog[0].put;
	job.writes[1] = writeLog[1].put;
	if (nds->capturing && line == 191) {
		nds->capturing = false;
		nds->dispcapcnt &= ~0x80000000u;
	}
	// The affine reference points move on by PB and PD each line.
	for (int b = 0; b < 2; ++b) {
		struct Engine2D* en = b ? &nds->engineB : &nds->engineA;
		for (int i = 0; i < 2; ++i) {
			en->bgxNow[i] += en->bgpb[i];
			en->bgyNow[i] += en->bgpd[i];
		}
	}
	// A line left undrawn leaves its screen line, and the key it was drawn with, as they were. It is
	// still queued, so that the engine's thread makes the writes logged before it as it would.
	job.skip = skipping && !job.capturing;
	if (!job.skip) {
		if (queue.started && gpu3dRendererDrawing(nds)) {
			// The GPU renderer's frame is taken when engine A's lines must be drawn, not now: the CPUs run
			// on while the GPU draws, and the lines wait on engine A's threads.
			if (!atomic_load_explicit(&queue.held, memory_order_relaxed)) {
				atomic_store_explicit(&queue.heldFrom, atomic_load_explicit(&queue.queued, memory_order_relaxed), memory_order_relaxed);
				atomic_store_explicit(&queue.held, true, memory_order_release);
			}
		} else {
			gpu3dNeed(nds);
		}
	}
	if (!queue.enabled) {
		video2dSync(nds);
		if (!job.skip) {
			drawLine(nds, &job);
		}
		return;
	}
	if (!queue.started) {
		pthread_mutex_init(&queue.mutex, NULL);
		pthread_cond_init(&queue.cond, NULL);
		int made = 0;
		while (made < queue.drawers && pthread_create(&queue.thread[made], NULL, drawThread, (void*) (intptr_t) made) == 0) {
			++made;
		}
		if (made < queue.drawers) {
			atomic_store(&queue.quit, true);
			for (int i = 0; i < made; ++i) {
				pthread_join(queue.thread[i], NULL);
			}
			atomic_store(&queue.quit, false);
			queue.enabled = false;
			if (!job.skip) {
				drawLine(nds, &job);
			}
			return;
		}
		queue.started = true;
	}
	unsigned const queued = atomic_load_explicit(&queue.queued, memory_order_relaxed);
	if (queued - queue.room >= QUEUE) {
		takeHeld(nds);
		int spins = 0;
		unsigned room = queued;
		for (int i = 0; i < queue.drawers; ++i) {
			unsigned drawn;
			while (queued - (drawn = atomic_load_explicit(&queue.drawn[i].n, memory_order_acquire)) >= QUEUE) {
				drawWait(&spins);
			}
			room = queued - drawn > queued - room ? drawn : room;
		}
		queue.room = room;
	}
	queue.jobs[queued % QUEUE] = job;
	if (job.capturing || ((job.a.dispcnt >> 16) & 3) == 2) {
		banksUntil = queued + 1;
	}
	atomic_store(&queue.queued, queued + 1);
	if (atomic_load(&queue.sleeping)) {
		pthread_mutex_lock(&queue.mutex);
		pthread_cond_broadcast(&queue.cond);
		pthread_mutex_unlock(&queue.mutex);
	}
}
