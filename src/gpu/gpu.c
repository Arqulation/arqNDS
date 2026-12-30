/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 * Licensed under the GNU General Public License, version 2 or (at your option) any later version: see LICENSE. */
#include "gpu.h"

#include <stdint.h>
#include <stdio.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "gpu3d.h"
#include "video.h"

#include "finish.frag.h"
#include "again.vert.h"
#include "picture.frag.h"
#include "plain.frag.h"
#include "plainopaque.frag.h"
#include "plainpicture.frag.h"
#include "capture.frag.h"
#include "picture.vert.h"
#include "full.vert.h"
#include "rear.frag.h"
#include "lines.frag.h"
#include "opaque.frag.h"
#include "scene.frag.h"
#include "scene.vert.h"
#include "fast.vert.h"
#include "fast.frag.h"
#include "fastfinish.frag.h"

enum {
	WIDTH = 256,
	HEIGHT = 192,
	// The textures' atlas, and how many it holds at most (half its table's slots).
	ATLAS = 2048,
	SLOTS = 4096,
	SHELVES = ATLAS / 8,
	// The most texels a texture has (1024 by 1024).
	TEXELS = 1024 * 1024,
	// The polygons, their corners and their lines go to lines.frag as a texture of two-word texels, 1024
	// four-word words a row: room for every polygon (2048) with ten corners and all 192 lines.
	DATA_ROW = 1024 * 16,
	DATA_ROWS = 160,
	// Lines a row of what lines.frag finds.
	LINES_ROW = 1024,
	// The most rectangles of the picture drawn again: every other tile of 8 by 8 on three screens.
	RECTANGLES = 3 * 24 * 16,
};

// A polygon as lines.frag reads it: its attributes, texture parameters and texture's place in the
// atlas (x | y << 16); its count of corners, its flags (S_*) and where its corners start (in units of
// four words, from bit 8); its first and last line; and the least of its corners' depths.
struct Shape {
	uint32_t attr, texParam, origin, info;
	int32_t minY, maxY;
	uint32_t depthBase;
	// Translucent by its alpha or its texture's format (not anti-aliased)
	uint32_t translucent;
};

enum { S_TEXTURED = 1 << 4, S_SMALL = 1 << 5, S_LINE = 1 << 6, S_WBUFFER = 1 << 7 };

// A polygon's corner as lines.frag reads it: its position (x in the low 16 bits, y in the high), its
// depth above its polygon's least, its 1/W, and its color and texture coordinates times 1/W.
struct Point {
	uint32_t position;
	float depth, iw, r, g, b, s, t;
};

// Push constants, as the shaders have them.
struct SceneConstants {
	uint32_t toon[16];
	uint32_t disp3dcnt;
	uint32_t alphaRef;
	int32_t scale;
	// Where the list of lines starts, in units of four words.
	uint32_t lines;
	// How many times their size the textures are in the atlas (gpuSetTextureScale).
	int32_t texScale;
};

struct RearConstants {
	uint32_t clearColor;
	uint32_t rearDepth;
	uint32_t clearOffset;
	uint32_t disp3dcnt;
	int32_t scale;
};

struct FinishConstants {
	uint32_t edge[4];
	uint32_t disp3dcnt;
	uint32_t clearColor;
	uint32_t rearDepth;
	uint32_t fogColor;
	int32_t scale;
	int32_t span;
};

struct PictureConstants {
	int32_t size[2];
	int32_t top[2];
	int32_t bottom[2];
	int32_t scale;
	int32_t topZoom, bottomZoom;
	int32_t outScale;
	int32_t copy[2];
	int32_t copyIsTop;
	int32_t turns;
	int32_t images;
	int32_t insetAlpha;
	int32_t copyZoom;
};

struct CaptureConstants {
	uint32_t dispcapcnt;
	int32_t scale;
	int32_t bank, lines;
	uint32_t readTexel;
};

// A texture in the atlas: by its parameters but the repeat and flip bits, and its palette, with the
// stamp of what it was decoded from (gpu3dTextureStamp).
struct Slot {
	bool used;
	uint32_t key;
	uint32_t palette;
	uint64_t stamp;
	uint16_t x, y;
};

// The atlas is filled a row of shelves at a time, each as tall as its textures.
struct Shelf {
	int y, height, x;
};

struct Gpu {
	GfxDevice* device;
	int scale;
	// The polygons' programs, reading the target and not, and the same for plain polygons (polygon.glsl).
	GfxProgram* scene;
	GfxProgram* opaque;
	GfxProgram* plain;
	GfxProgram* plainOpaque;
	GfxProgram* rear;
	GfxProgram* finish;
	GfxProgram* picture;
	// The picture without captures and layers sampled again (picture.glsl), and the rectangles of it that
	// have them, drawn again over it, in the texture they go in.
	GfxProgram* plainPicture;
	GfxProgram* again;
	GfxTexture* rectangles;
	GfxProgram* capture;
	struct GfxState sceneState, opaqueState, rearState;
	// The Fast mode (gpuCreate): its programs and color target, drawn in place of scene and opaque's.
	bool fast;
	GfxProgram* fastScene;
	GfxProgram* fastFinish;
	GfxTexture* fastColor;
	// The render's pixels (ds.glsl's two words), at scale; the frame at 1x, and where it's read back.
	GfxTexture* state;
	// The render's depth, for the polygons drawn without reading the state (opaque.frag).
	GfxTexture* depth;
	GfxTexture* out;
	// The finished frames at scale, for the picture: one for each of gpu3d.c's buffers (gpu3dBuffer).
	GfxTexture* frame3d[2];
	// The picture's layout at the console's resolution, and video2d3dInfo's words.
	GfxTexture* layout;
	int layoutW, layoutH;
	GfxTexture* under;
	GfxTexture* info;
	// The background and overlay images (gpuSetImage), or NULL.
	GfxTexture* images[2];
	// video2dSourceInfo's words; the captured banks at the render's resolution (gpuCapture's, made at the
	// first capture) and a copy of one bank's quarter of them; and a capture's info, graphics and
	// source B (video.h's Video2dCapture).
	GfxTexture* sources;
	GfxTexture* captures;
	GfxTexture* captureBefore;
	GfxTexture* captureInfo;
	GfxTexture* captureGraphics;
	GfxTexture* captureSourceB;
	// video2dAffine's memory and lines, made at the first frame with a BG to sample again
	GfxTexture* affineMemory;
	GfxTexture* affineRows;
	GfxReadback* readback;
	GfxTexture* atlas;
	GfxTexture* fog;
	GfxTexture* bitmap;
	struct Slot slots[SLOTS];
	int slotCount;
	struct Shelf shelves[SHELVES];
	int shelfCount, shelfTop;
	uint8_t* texels;
	// Texture upscaling (gpuSetTextureScale): the factor (1, 2 or 4), the atlas's side, and the
	// upscaled texels.
	int texScale;
	// Smoothed with xBR rather than Scale2x
	bool texSmooth;
	int atlasSize;
	uint8_t* upTexels;
	size_t upCapacity;
	uint8_t fogSent[0x8000];
	bool fogValid;
	uint32_t* bitmapWords;
	uint16_t* bitmapColors;
	uint16_t* bitmapDepths;
	// The frame's polygons, their corners and the lines they cover (struct Shape, then struct Point,
	// then a word for each line: the polygon from bit 8 and the line), and the texture they go in.
	GfxTexture* data;
	void* shapes;
	size_t shapeCapacity;
	// The polygons' lines in runs, each drawn with opaque.frag or with scene.frag (fetch).
	struct Run* runs;
	int runCount, runCapacity;
	// Two triangles of four corners for each of quads lines (quadIndices), so a corner two share is worked
	// out once.
	GfxBuffer* indices;
	int quads;
	// lines.frag and what it finds of each line for scene.vert, in rows of 1024 lines.
	GfxProgram* lines;
	GfxTexture* lineWords[3];
	int lineRows;
	// Whether a frame drawn has yet to be read back (finish).
	bool drawn;
	// NDS_GPU_PROFILE: time in draw and waiting in finish, in nanoseconds, frames, and the polygons and
	// lines drawn.
	bool profile;
	uint64_t drawTime, waitTime, frames, lineCount, polygonCount, firstDraw, lastDraw;
	// NDS_GPU_PROFILE with GPU timers: the 3D's, the picture's and the capture's GPU time, and how many
	// times each took.
	GfxTimer* timers[3];
	uint64_t gpuTime[3], gpuTimes[3];
	// NDS_GPU_DUMP: the frame whose pixels go into gpu-state.bin, or -1.
	int64_t dumpFrame;
};

static uint64_t nanoseconds(void) {
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return (uint64_t) t.tv_sec * 1000000000u + (uint64_t) t.tv_nsec;
}

// A run of polygons' lines (from first, count of them) drawn alike: opaque, or reading the target; and
// plain ones (polygon.glsl) or any.
struct Run {
	int first, count;
	bool fetch, plain;
	// The Fast mode's: FAST_ bits.
	int kind;
};

// The Fast mode's kinds of triangle runs: translucent (blended), writing the depth, and the depth test
// for equal (taken as less or equal).
enum { FAST_TRANSLUCENT = 1, FAST_DEPTH_WRITE = 2, FAST_EQUAL = 4 };

// ---- Textures

static void atlasClear(struct Gpu* G) {
	memset(G->slots, 0, sizeof(G->slots));
	G->slotCount = 0;
	G->shelfCount = 0;
	G->shelfTop = 0;
}

// Room for a texture in the atlas, or false when it's full.
static bool place(struct Gpu* G, int width, int height, int* x, int* y) {
	for (int i = 0; i < G->shelfCount; ++i) {
		struct Shelf* s = &G->shelves[i];
		if (s->height == height && s->x + width <= G->atlasSize) {
			*x = s->x;
			*y = s->y;
			s->x += width;
			return true;
		}
	}
	if (G->shelfTop + height > G->atlasSize || G->shelfCount == SHELVES) {
		return false;
	}
	G->shelves[G->shelfCount++] = (struct Shelf) { G->shelfTop, height, width };
	*x = 0;
	*y = G->shelfTop;
	G->shelfTop += height;
	return true;
}

// Scale2x (Andrea Mazzoleni's AdvMAME2x rule): each texel becomes four, each taking the colour of the
// two neighbours beside its corner where they agree and the others don't, so diagonal edges stay sharp
// and nothing is blended. Neighbours past the edge wrap where the texture repeats without flipping,
// and are the edge's own otherwise.
static void scale2x(const uint32_t* in, int width, int height, bool wrapS, bool wrapT, uint32_t* out) {
	for (int y = 0; y < height; ++y) {
		int const up = y > 0 ? y - 1 : wrapT ? height - 1 : 0;
		int const down = y + 1 < height ? y + 1 : wrapT ? 0 : y;
		for (int x = 0; x < width; ++x) {
			int const left = x > 0 ? x - 1 : wrapS ? width - 1 : 0;
			int const right = x + 1 < width ? x + 1 : wrapS ? 0 : x;
			uint32_t const p = in[y * width + x];
			uint32_t const a = in[up * width + x], d = in[down * width + x];
			uint32_t const c = in[y * width + left], b = in[y * width + right];
			uint32_t* o = out + (size_t) (2 * y) * (size_t) (2 * width) + (size_t) (2 * x);
			bool const differ = c != b && a != d;
			o[0] = differ && c == a ? a : p;
			o[1] = differ && a == b ? b : p;
			o[2 * width] = differ && d == c ? c : p;
			o[2 * width + 1] = differ && b == d ? d : p;
		}
	}
}

// xBR-style smoothing, 2x: each texel becomes four, and a corner where an edge runs across it (the
// colours differ less along the edge than across it, weighed over the texels around) takes half the
// colour of the neighbour beyond the edge, so diagonal and curved edges come out smooth. Alpha goes with
// the colours, and the neighbours past the edge wrap or stop as for scale2x.
static int texelDistance(uint32_t a, uint32_t b) {
	int const r = (int) (a & 255) - (int) (b & 255), g = (int) (a >> 8 & 255) - (int) (b >> 8 & 255);
	int const bl = (int) (a >> 16 & 255) - (int) (b >> 16 & 255), al = (int) (a >> 24) - (int) (b >> 24);
	// Luma weighs most; alpha (0-31 to the colours' 0-63) counts double.
	int const y = (r * 299 + g * 587 + bl * 114) / 250;
	int const u = r - y / 4, v = bl - y / 4;
	return abs(y) * 2 + abs(u) + abs(v) + abs(al) * 4;
}

static uint32_t texelHalf(uint32_t a, uint32_t b) {
	return ((a & 0xFEFEFEFEu) >> 1) + ((b & 0xFEFEFEFEu) >> 1) + (a & b & 0x01010101u);
}

static void xbr2x(const uint32_t* in, int width, int height, bool wrapS, bool wrapT, uint32_t* out) {
	for (int y = 0; y < height; ++y) {
		int rows[5];
		for (int i = 0; i < 5; ++i) {
			int const r = y + i - 2;
			rows[i] = r >= 0 && r < height ? r : wrapT ? (r + height) % height : r < 0 ? 0 : height - 1;
		}
		for (int x = 0; x < width; ++x) {
			uint32_t n[5][5];
			for (int j = 0; j < 5; ++j) {
				int const c = x + j - 2;
				int const col = c >= 0 && c < width ? c : wrapS ? (c + width) % width : c < 0 ? 0 : width - 1;
				for (int i = 0; i < 5; ++i) {
					n[i][j] = in[rows[i] * width + col];
				}
			}
			uint32_t const e = n[2][2];
			uint32_t* o = out + (size_t) (2 * y) * (size_t) (2 * width) + (size_t) (2 * x);
			uint32_t* const corners[4] = { &o[2 * width + 1], &o[2 * width], &o[0], &o[1] };
			// Each corner in turn as the lower right one: (dy, dx) steps turned a quarter each time.
			for (int k = 0; k < 4; ++k) {
				*corners[k] = e;
				// Rotations of the 5x5 window: (row, column) of the window for (row, column) as seen.
#define AT(r, c) (k == 0 ? n[r][c] : k == 1 ? n[c][4 - (r)] : k == 2 ? n[4 - (r)][4 - (c)] : n[4 - (c)][r])
				uint32_t const B = AT(1, 2), C = AT(1, 3), D = AT(2, 1), F = AT(2, 3), G = AT(3, 1), H = AT(3, 2), I = AT(3, 3);
				uint32_t const F4 = AT(2, 4), H5 = AT(4, 2), I4 = AT(3, 4), I5 = AT(4, 3);
#undef AT
				if (e == F || e == H) {
					continue;
				}
				int const along = texelDistance(e, C) + texelDistance(e, G) + texelDistance(I, F4) + texelDistance(I, H5) + 4 * texelDistance(H, F);
				int const across = texelDistance(H, D) + texelDistance(H, I5) + texelDistance(F, I4) + texelDistance(F, B) + 4 * texelDistance(e, I);
				if (along < across) {
					uint32_t const beyond = texelDistance(e, F) <= texelDistance(e, H) ? F : H;
					*corners[k] = texelHalf(e, beyond);
				}
			}
		}
	}
}

static void upload(struct Gpu* G, struct NDS* nds, const struct Slot* s, uint32_t param) {
	int width = 8 << ((param >> 20) & 7), height = 8 << ((param >> 23) & 7);
	gpu3dTexels(nds, param, s->palette, G->texels);
	const uint8_t* sent = G->texels;
	if (G->texScale > 1) {
		// Repeat without flip (bits 16-19) wraps the neighbours.
		bool const wrapS = (param & (1u << 16)) && !(param & (1u << 18));
		bool const wrapT = (param & (1u << 17)) && !(param & (1u << 19));
		size_t const need = (size_t) width * (size_t) height * 4 * (size_t) G->texScale * (size_t) G->texScale * 2;
		if (need > G->upCapacity) {
			uint8_t* more = realloc(G->upTexels, need);
			if (!more) {
				return;
			}
			G->upTexels = more;
			G->upCapacity = need;
		}
		// 2x into the first half; 4x is 2x again, into the second.
		uint32_t* const first = (uint32_t*) G->upTexels;
		void (*const twice)(const uint32_t*, int, int, bool, bool, uint32_t*) = G->texSmooth ? xbr2x : scale2x;
		twice((const uint32_t*) G->texels, width, height, wrapS, wrapT, first);
		width *= 2;
		height *= 2;
		sent = G->upTexels;
		if (G->texScale == 4) {
			uint32_t* const second = first + (size_t) width * (size_t) height;
			twice(first, width, height, wrapS, wrapT, second);
			width *= 2;
			height *= 2;
			sent = (const uint8_t*) second;
		}
	}
	gfxUploadTexture(G->device, G->atlas, s->x, s->y, width, height, sent, 0);
}

// Where a polygon's texture is in the atlas (x | y << 16), decoded and sent if it isn't there as it is
// now. False when the atlas has no room.
static bool textureAt(struct Gpu* G, struct NDS* nds, uint32_t param, uint32_t palette, uint32_t* origin) {
	uint32_t const key = param & 0x3FF0FFFFu;
	uint64_t const stamp = gpu3dTextureStamp(nds, param, palette);
	uint32_t const hash = (key * 0x9E3779B1u) ^ (palette * 0x85EBCA6Bu);
	for (uint32_t i = 0; i < SLOTS; ++i) {
		struct Slot* s = &G->slots[(hash + i) & (SLOTS - 1)];
		if (s->used && (s->key != key || s->palette != palette)) {
			continue;
		}
		if (!s->used) {
			int x, y;
			int const width = (8 << ((param >> 20) & 7)) * G->texScale, height = (8 << ((param >> 23) & 7)) * G->texScale;
			if (G->slotCount >= SLOTS / 2 || !place(G, width, height, &x, &y)) {
				return false;
			}
			*s = (struct Slot) { true, key, palette, stamp, (uint16_t) x, (uint16_t) y };
			G->slotCount++;
			upload(G, nds, s, param);
		} else if (s->stamp != stamp) {
			s->stamp = stamp;
			upload(G, nds, s, param);
		}
		*origin = (uint32_t) s->x | (uint32_t) s->y << 16;
		return true;
	}
	return false;
}

// ---- Polygons

// Room for size bytes at *buffer.
static bool room(void** buffer, size_t* capacity, size_t size) {
	if (size <= *capacity) {
		return true;
	}
	size_t const more = size + size / 2;
	void* b = realloc(*buffer, more);
	if (!b) {
		return false;
	}
	*buffer = b;
	*capacity = more;
	return true;
}

// The polygon's 1x lines on the screen, from the first to the last that gpu3d.c's drawPolygon draws
// (the bottom one left out for "small" polygons), or none.
static int linesOf(const struct Polygon* p, bool small, int* top) {
	int const bottom = small && p->maxY <= HEIGHT - 1 && p->maxY > p->minY ? p->maxY - 1 : p->maxY < HEIGHT - 1 ? p->maxY : HEIGHT - 1;
	*top = p->minY < 0 ? 0 : p->minY;
	return bottom >= *top ? bottom - *top + 1 : 0;
}

// gpu3d.c's drawPolygon's "line" (no area) and "small" (leaves out its right pixels and bottom line).
static void kind(const struct Polygon* p, uint16_t d3, bool* line, bool* small) {
	int64_t area = 0;
	for (int k = 0; k < p->count; ++k) {
		const struct Vertex* a = &p->v[k];
		const struct Vertex* b = &p->v[k + 1 < p->count ? k + 1 : 0];
		area += (int64_t) a->sx * b->sy - (int64_t) b->sx * a->sy;
	}
	bool const wire = ((p->attr >> 16) & 0x1F) == 0;
	*line = area == 0;
	*small = !*line && ((!p->translucent && !wire && !(d3 & 0x30)) || (p->translucent && !(d3 & 8)));
}

// The Fast mode's part of "small": a polygon that keeps its lower edge draws its last line too, but the GPU's
// rasterizer leaves it out. Between polygons the next one covers it; on the screen's last line nothing does,
// and the rear plane showed there. So the corners on that line go one further down their sides, with all
// that's taken across the polygon (each is linear on the screen) carried on as it was.
static void lowerEdge(const struct Polygon* p, struct Point* points) {
	int const n = p->count;
	struct Point moved[10];
	for (int k = 0; k < n; ++k) {
		const struct Vertex* v = &p->v[k];
		moved[k] = points[k];
		if (v->sy != HEIGHT - 1) {
			continue;
		}
		int const before = k ? k - 1 : n - 1, after = k + 1 < n ? k + 1 : 0;
		bool const beforeAbove = p->v[before].sy < v->sy, afterAbove = p->v[after].sy < v->sy;
		if (beforeAbove && afterAbove) {
			continue;  // a point, with no edge along the line
		}
		int32_t x = v->sx;
		if (beforeAbove || afterAbove) {
			int const from = beforeAbove ? before : after;
			float const step = 1.0f / (float) (v->sy - p->v[from].sy);
			const struct Point* a = &points[from];
			struct Point* to = &moved[k];
			float const iw = to->iw + (to->iw - a->iw) * step;
			if (iw > 0) {
				to->depth += (to->depth - a->depth) * step;
				to->iw = iw;
				to->r += (to->r - a->r) * step;
				to->g += (to->g - a->g) * step;
				to->b += (to->b - a->b) * step;
				to->s += (to->s - a->s) * step;
				to->t += (to->t - a->t) * step;
				x += (int32_t) lrintf((float) (v->sx - p->v[from].sx) * step);
			}
		}
		moved[k].position = ((uint32_t) x & 0xFFFF) | (uint32_t) HEIGHT << 16;
	}
	memcpy(points, moved, (size_t) n * sizeof(*points));
}

// The scene's polygons for lines.frag (fast.vert in the Fast mode), with their textures in the atlas, and the list
// of lines they cover. Returns the number of lines, -1 when the atlas has no room for the frame's
// textures, or -2 when the data texture has none; *bytes is the size of it all in whole rows of the
// data texture, and *linesAt where the lines start (in units of 16 bytes).
static int polygons(struct Gpu* G, struct NDS* nds, const struct Gpu3dScene* scene, size_t* bytes, uint32_t* linesAt) {
	uint16_t const d3 = scene->regs->disp3dcnt;
	size_t points = 0, lines = 0;
	for (int i = 0; i < scene->count; ++i) {
		const struct Polygon* p = scene->order[i];
		bool line, small;
		int top;
		kind(p, d3, &line, &small);
		points += (size_t) p->count;
		int const count = linesOf(p, small, &top);
		lines += G->fast ? (size_t) (p->count >= 3 ? p->count - 2 : 0) : (size_t) count;
	}
	size_t const head = (size_t) scene->count * sizeof(struct Shape) + points * sizeof(struct Point);
	*linesAt = (uint32_t) (head / 16);
	*bytes = (head + lines * 4 + DATA_ROW - 1) / DATA_ROW * DATA_ROW;
	if (*bytes > (size_t) DATA_ROW * DATA_ROWS) {
		return -2;
	}
	void* runs = G->runs;
	size_t runBytes = (size_t) G->runCapacity * sizeof(struct Run);
	if (!room(&G->shapes, &G->shapeCapacity, *bytes ? *bytes : 1) ||
	    !room(&runs, &runBytes, (size_t) (scene->count ? scene->count : 1) * sizeof(struct Run))) {
		return -1;
	}
	G->runs = runs;
	G->runCapacity = (int) (runBytes / sizeof(struct Run));
	G->runCount = 0;
	struct Shape* shapes = G->shapes;
	struct Point* point = (struct Point*) (shapes + scene->count);
	uint32_t* const first = (uint32_t*) ((uint8_t*) G->shapes + head);
	uint32_t* out = first;
	uint32_t at = (uint32_t) scene->count * 2;
	uint32_t lastParam = 0, lastPalette = 0, lastOrigin = 0;
	bool have = false;
	for (int i = 0; i < scene->count; ++i) {
		const struct Polygon* p = scene->order[i];
		int const n = p->count;
		uint32_t info = (uint32_t) n | at << 8, origin = 0;
		if ((d3 & 1) && ((p->texParam >> 26) & 7)) {
			if (!have || p->texParam != lastParam || p->palette != lastPalette) {
				if (!textureAt(G, nds, p->texParam, p->palette, &lastOrigin)) {
					return -1;
				}
				lastParam = p->texParam;
				lastPalette = p->palette;
				have = true;
			}
			origin = lastOrigin;
			info |= S_TEXTURED;
		}
		bool line, small;
		kind(p, d3, &line, &small);
		info |= (line ? S_LINE : 0) | (small ? S_SMALL : 0) | (p->wBuffer ? S_WBUFFER : 0);
		uint32_t base = UINT32_MAX;
		int minX = INT32_MAX, maxX = INT32_MIN;
		for (int k = 0; k < n; ++k) {
			const struct Vertex* v = &p->v[k];
			base = v->depth < base ? v->depth : base;
			minX = v->sx < minX ? v->sx : minX;
			maxX = v->sx > maxX ? v->sx : maxX;
		}
		for (int k = 0; k < n; ++k) {
			const struct Vertex* v = &p->v[k];
			double const iw = 1.0 / (v->w ? (double) v->w : 1.0);
			*point++ = (struct Point) { ((uint32_t) v->sx & 0xFFFF) | (uint32_t) v->sy << 16, (float) (v->depth - base), (float) iw,
				                        (float) (v->r * iw), (float) (v->g * iw), (float) (v->b * iw), (float) (v->s * iw), (float) (v->t * iw) };
		}
		shapes[i] = (struct Shape) { p->attr, p->texParam, origin, info, p->minY, p->maxY, base, p->translucent };
		at += (uint32_t) n * 2;
		if (G->fast) {
			// The Fast mode: the polygon as a fan of triangles, in runs by how they're drawn. Shadow,
			// wire-frame and line polygons are left out.
			bool const wire = ((p->attr >> 16) & 31) == 0;
			if (n < 3 || line || wire || ((p->attr >> 4) & 3) == 3 || maxX < 0 || minX >= WIDTH) {
				continue;
			}
			if (!small && p->maxY == HEIGHT - 1) {
				lowerEdge(p, point - n);
			}
			bool const blended = p->translucent && (d3 & 8);
			int const fk = (blended ? FAST_TRANSLUCENT : 0) | (!p->translucent || (p->attr & (1u << 11)) ? FAST_DEPTH_WRITE : 0) |
			               (p->attr & (1u << 14) ? FAST_EQUAL : 0);
			struct Run* run = G->runCount ? &G->runs[G->runCount - 1] : NULL;
			if (!run || run->kind != fk) {
				run = &G->runs[G->runCount++];
				*run = (struct Run) { (int) (out - first), 0, false, false, fk };
			}
			for (int k = 1; k + 1 < n; ++k) {
				*out++ = (uint32_t) i << 8 | (uint32_t) k;
				run->count++;
			}
			continue;
		}
		// Its lines, but none where it's off the screen's sides.
		int top;
		int const count = linesOf(p, small, &top);
		if (n && maxX >= 0 && minX < WIDTH && count) {
			// Translucent and shadow polygons, and opaque ones with the depth test for equal, read the target;
			// with anti-aliasing every polygon does, for the layer under the edges.
			bool const fetch = p->translucent || ((p->attr >> 4) & 3) == 3 || (p->attr & (1u << 14)) || (d3 & 0x10);
			struct Run* run = G->runCount ? &G->runs[G->runCount - 1] : NULL;
			bool const plain = !((p->attr >> 4) & 3) && ((p->attr >> 16) & 31);
			if (!run || run->fetch != fetch || run->plain != plain) {
				run = &G->runs[G->runCount++];
				*run = (struct Run) { (int) (out - first), 0, fetch, plain, 0 };
			}
			run->count += count;
			for (int y = top; y < top + count; ++y) {
				*out++ = (uint32_t) i << 8 | (uint32_t) y;
			}
		}
	}
	return (int) (out - first);
}

// ---- Drawing

static bool drawScene(struct Gpu* G, struct NDS* nds, const struct Gpu3dScene* scene);

static void timerStart(struct Gpu* G, int i) {
	if (G->timers[i]) {
		gfxTimerStart(G->device, G->timers[i]);
	}
}

static void timerStop(struct Gpu* G, int i) {
	if (G->timers[i]) {
		gfxTimerStop(G->device, G->timers[i]);
		uint64_t t;
		while (gfxTimerTake(G->device, G->timers[i], &t)) {
			G->gpuTime[i] += t;
			G->gpuTimes[i]++;
		}
	}
}

static bool draw(void* user, struct NDS* nds, const struct Gpu3dScene* scene) {
	struct Gpu* G = user;
	uint64_t const start = G->profile ? nanoseconds() : 0;
	timerStart(G, 0);
	bool const drew = drawScene(G, nds, scene);
	if (G->profile) {
		uint64_t const now = nanoseconds();
		G->drawTime += now - start;
		G->frames++;
		G->firstDraw = G->firstDraw ? G->firstDraw : start;
		G->lastDraw = now;
	}
	return drew;
}

// The Fast mode's scene: the rear plane's color and depth cleared, then each run of triangles with the
// GPU's depth test and blending, into fastColor (which fastfinish.frag reads in place of the state).
static void fastScene(struct Gpu* G, const struct Gpu3dScene* scene, int count, uint32_t linesAt, uint32_t rearDepth) {
	GfxDevice* D = G->device;
	const struct RenderRegs* r = scene->regs;
	uint16_t const d3 = r->disp3dcnt;
	uint32_t const cc = r->clearColor;
	float const clear[4] = { (float) ((cc & 31) * 2 + ((cc & 31) + 31) / 32) / 63.0f, (float) (((cc >> 5) & 31) * 2 + (((cc >> 5) & 31) + 31) / 32) / 63.0f,
		                     (float) (((cc >> 10) & 31) * 2 + (((cc >> 10) & 31) + 31) / 32) / 63.0f, (float) ((cc >> 16) & 31) / 31.0f };
	struct GfxPass pass = { .colors = { { G->fastColor, GFX_CLEAR, false, { clear[0], clear[1], clear[2], clear[3] } } },
		                    .depth = { G->depth, GFX_CLEAR, true, { (float) rearDepth / 16777216.0f, 0, 0, 0 } } };
	gfxBeginPass(D, &pass);
	struct SceneConstants sk = { .disp3dcnt = d3, .alphaRef = r->alphaRef, .scale = G->scale, .lines = linesAt, .texScale = G->texScale };
	memcpy(sk.toon, r->toonTable, sizeof(sk.toon));
	G->lineCount += (uint64_t) count;
	G->polygonCount += (uint64_t) scene->count;
	for (int i = 0; i < (count ? G->runCount : 0); ++i) {
		const struct Run* run = &G->runs[i];
		struct GfxState st = { .topology = GFX_TRIANGLES, .depthTest = true, .depthWrite = (run->kind & FAST_DEPTH_WRITE) != 0,
			                   .depthCompare = run->kind & FAST_EQUAL ? GFX_LESS_EQUAL : GFX_LESS };
		if (run->kind & FAST_TRANSLUCENT) {
			st.blend = true;
			st.colorSrc = GFX_SRC_ALPHA;
			st.colorDst = GFX_ONE_MINUS_SRC_ALPHA;
			st.colorOp = GFX_ADD;
			st.alphaSrc = GFX_ONE;
			st.alphaDst = GFX_ONE;
			st.alphaOp = GFX_MAX;
		}
		gfxUse(D, G->fastScene, &st);
		gfxConstants(D, &sk, sizeof(sk));
		gfxBindTexture(D, 1, G->atlas, (struct GfxSampler) { 0 });
		gfxBindTexture(D, 2, G->data, (struct GfxSampler) { 0 });
		gfxDraw(D, run->count * 3, run->first * 3);
	}
	gfxEndPass(D);
}

static GfxTexture* texture(struct Gpu* G, int width, int height, enum GfxFormat format, unsigned usage);

// Makes G->lineWords enough for count lines.
static bool lineRoom(struct Gpu* G, int count) {
	int const rows = (count + LINES_ROW - 1) / LINES_ROW;
	if (rows <= G->lineRows) {
		return true;
	}
	G->lineRows = 0;
	for (int i = 0; i < 3; ++i) {
		if (G->lineWords[i]) {
			gfxDestroyTexture(G->device, G->lineWords[i]);
		}
		G->lineWords[i] = texture(G, LINES_ROW * 2, rows + rows / 2, GFX_FORMAT_RGBA32UI, GFX_TEXTURE_TARGET | GFX_TEXTURE_SAMPLED);
	}
	if (!G->lineWords[0] || !G->lineWords[1] || !G->lineWords[2]) {
		return false;
	}
	G->lineRows = rows + rows / 2;
	return true;
}

// Makes G->indices enough for count lines.
static bool quadIndices(struct Gpu* G, int count) {
	if (count <= G->quads) {
		return true;
	}
	int const quads = count + count / 2;
	uint32_t* const list = malloc((size_t) quads * 6 * sizeof(uint32_t));
	if (!list) {
		return false;
	}
	for (int i = 0; i < quads; ++i) {
		static uint32_t const corners[6] = { 0, 1, 2, 0, 2, 3 };
		for (int k = 0; k < 6; ++k) {
			list[i * 6 + k] = (uint32_t) i * 4 + corners[k];
		}
	}
	GfxBuffer* const buffer = gfxCreateBuffer(G->device, &(struct GfxBufferInfo) { .size = (size_t) quads * 6 * sizeof(uint32_t), .usage = GFX_BUFFER_INDEX, .memory = GFX_MEMORY_GPU });
	if (buffer) {
		gfxUpdateBuffer(G->device, buffer, 0, list, (size_t) quads * 6 * sizeof(uint32_t));
	}
	free(list);
	if (!buffer) {
		return false;
	}
	if (G->indices) {
		gfxDestroyBuffer(G->device, G->indices);
	}
	G->indices = buffer;
	G->quads = quads;
	return true;
}

static bool drawScene(struct Gpu* G, struct NDS* nds, const struct Gpu3dScene* scene) {
	GfxDevice* D = G->device;
	const struct RenderRegs* r = scene->regs;
	uint16_t const d3 = r->disp3dcnt;
	size_t shapeBytes = 0;
	uint32_t linesAt = 0;
	int count = polygons(G, nds, scene, &shapeBytes, &linesAt);
	if (count == -1) {
		// Room for this frame's textures alone.
		atlasClear(G);
		count = polygons(G, nds, scene, &shapeBytes, &linesAt);
	}
	if (count < 0 || (!G->fast && (!quadIndices(G, count * G->scale) || !lineRoom(G, count * G->scale)))) {
		return false;
	}
	if (count) {
		gfxUploadTexture(D, G->data, 0, 0, 2048, (int) (shapeBytes / DATA_ROW), G->shapes, 0);
	}
	if ((d3 & 0x80) && scene->fogDensity && (!G->fogValid || memcmp(G->fogSent, scene->fogDensity, sizeof(G->fogSent)))) {
		memcpy(G->fogSent, scene->fogDensity, sizeof(G->fogSent));
		G->fogValid = true;
		gfxUploadTexture(D, G->fog, 0, 0, 256, 128, G->fogSent, 0);
	}
	if (d3 & 0x4000) {
		gpu3dRearBitmap(nds, G->bitmapColors, G->bitmapDepths);
		for (int i = 0; i < 256 * 256; ++i) {
			G->bitmapWords[i] = G->bitmapColors[i] | (uint32_t) G->bitmapDepths[i] << 16;
		}
		gfxUploadTexture(D, G->bitmap, 0, 0, 256, 256, G->bitmapWords, 0);
	}
	uint32_t const cd = r->clearDepth & 0x7FFF;
	uint32_t const rearDepth = cd * 0x200 + ((cd + 1) / 0x8000) * 0x1FF;
	if (G->fast) {
		fastScene(G, scene, count, linesAt, rearDepth);
	} else {
	struct SceneConstants sk = { .disp3dcnt = d3, .alphaRef = r->alphaRef, .scale = G->scale, .lines = linesAt, .texScale = G->texScale };
	memcpy(sk.toon, r->toonTable, sizeof(sk.toon));
	// Each line once, for its four corners (and a tiler works those out twice).
	if (count) {
		struct GfxPass pass = { .colors = { { G->lineWords[0], GFX_DISCARD, false, { 0, 0, 0, 0 } }, { G->lineWords[1], GFX_DISCARD, false, { 0, 0, 0, 0 } }, { G->lineWords[2], GFX_DISCARD, false, { 0, 0, 0, 0 } } } };
		gfxBeginPass(D, &pass);
		gfxScissor(D, 0, 0, LINES_ROW * 2, (count * G->scale + LINES_ROW - 1) / LINES_ROW);
		gfxUse(D, G->lines, &(struct GfxState) { 0 });
		gfxConstants(D, &sk, sizeof(sk));
		gfxBindTexture(D, 2, G->data, (struct GfxSampler) { 0 });
		gfxDraw(D, 3, 0);
		gfxEndPass(D);
	}
	// The rear plane and the opaque runs in passes that don't read the target, as a tiler draws them in
	// its tiles; the other runs in passes that do, which on some GPUs wait on each primitive's overlaps.
	gfxBeginPass(D, &(struct GfxPass) { .colors = { { G->state, GFX_DISCARD, false, { 0, 0, 0, 0 } } },
	                                    .depth = { G->depth, GFX_DISCARD, false, { 0, 0, 0, 0 } } });
	gfxUse(D, G->rear, &G->rearState);
	struct RearConstants const rk = { r->clearColor, rearDepth, r->clearOffset, d3, G->scale };
	gfxConstants(D, &rk, sizeof(rk));
	gfxBindTexture(D, 1, G->bitmap, (struct GfxSampler) { 0 });
	gfxDraw(D, 3, 0);
	bool fetching = false;
	G->lineCount += (uint64_t) count;
	G->polygonCount += (uint64_t) scene->count;
	for (int i = 0; i < (count ? G->runCount : 0); ++i) {
		const struct Run* run = &G->runs[i];
		if (run->fetch != fetching) {
			gfxEndPass(D);
			gfxBeginPass(D, &(struct GfxPass) { .colors = { { G->state, GFX_LOAD, false, { 0, 0, 0, 0 } } },
			                                    .depth = { G->depth, GFX_LOAD, false, { 0, 0, 0, 0 } }, .fetch = run->fetch });
			fetching = run->fetch;
		}
		gfxUse(D, run->fetch ? run->plain ? G->plain : G->scene : run->plain ? G->plainOpaque : G->opaque, run->fetch ? &G->sceneState : &G->opaqueState);
		gfxConstants(D, &sk, sizeof(sk));
		gfxBindTexture(D, 1, G->atlas, (struct GfxSampler) { 0 });
		for (int j = 0; j < 3; ++j) {
			gfxBindTexture(D, 2 + j, G->lineWords[j], (struct GfxSampler) { 0 });
		}
		gfxBindIndices(D, (GfxRef) { G->indices, 0 }, true);
		// Two triangles a line, for each of the scale's lines in a 1x line.
		gfxDrawIndexed(D, run->count * 6 * G->scale, run->first * 6 * G->scale, 0);
	}
	gfxEndPass(D);
	}
	gfxBeginPass(D, &(struct GfxPass) { .colors = { { G->out, GFX_DISCARD, false, { 0, 0, 0, 0 } } } });
	GfxProgram* const finishing = G->fast ? G->fastFinish : G->finish;
	GfxTexture* const finished = G->fast ? G->fastColor : G->state;
	gfxUse(D, finishing, &(struct GfxState) { 0 });
	struct FinishConstants fk = { .disp3dcnt = d3, .clearColor = r->clearColor, .rearDepth = rearDepth, .fogColor = r->fogColor, .scale = G->scale, .span = 1 };
	memcpy(fk.edge, r->edgeColor, sizeof(fk.edge));
	gfxConstants(D, &fk, sizeof(fk));
	gfxBindTexture(D, 0, finished, (struct GfxSampler) { 0 });
	if (!G->fast) {
		gfxBindTexture(D, 1, G->fog, (struct GfxSampler) { 0 });
	}
	gfxDraw(D, 3, 0);
	gfxEndPass(D);
	// The same at the render's resolution, for the picture, into the frame's buffer.
	gfxBeginPass(D, &(struct GfxPass) { .colors = { { G->frame3d[gpu3dBuffer(nds) & 1], GFX_DISCARD, false, { 0, 0, 0, 0 } } } });
	gfxUse(D, finishing, &(struct GfxState) { 0 });
	fk.scale = 1;
	fk.span = G->scale;
	gfxConstants(D, &fk, sizeof(fk));
	gfxBindTexture(D, 0, finished, (struct GfxSampler) { 0 });
	if (!G->fast) {
		gfxBindTexture(D, 1, G->fog, (struct GfxSampler) { 0 });
	}
	gfxDraw(D, 3, 0);
	gfxEndPass(D);
	// NDS_GPU_DUMP=frame: that frame's pixels (ds.glsl's first two words each, at scale) into
	// gpu-state.bin.
	if (G->dumpFrame == (int64_t) r->frame) {
		size_t const pixels = (size_t) WIDTH * HEIGHT * G->scale * G->scale;
		GfxReadback* rb = gfxCreateReadback(D, pixels * 16);
		gfxReadTexture(D, rb, G->state, 0, 0, WIDTH * G->scale, HEIGHT * G->scale);
		const uint32_t* words = gfxReadbackWait(D, rb);
		FILE* f = fopen("gpu-state.bin", "wb");
		for (size_t i = 0; f && words && i < pixels; ++i) {
			fwrite(words + i * 4, 4, 2, f);
		}
		if (f) {
			fclose(f);
		}
		gfxDestroyReadback(D, rb);
	}
	timerStop(G, 0);
	gfxReadTexture(D, G->readback, G->out, 0, 0, WIDTH, HEIGHT);
	gfxFlush(D);
	G->drawn = true;
	return true;
}

static void finish(void* user, struct NDS* nds, uint32_t (*out)[256]) {
	struct Gpu* G = user;
	(void) nds;
	if (!G->drawn) {
		return;
	}
	G->drawn = false;
	uint64_t const start = G->profile ? nanoseconds() : 0;
	const void* pixels = gfxReadbackWait(G->device, G->readback);
	if (G->profile) {
		G->waitTime += nanoseconds() - start;
	}
	if (pixels) {
		memcpy(out, pixels, WIDTH * HEIGHT * sizeof(uint32_t));
	} else {
		memset(out, 0, WIDTH * HEIGHT * sizeof(uint32_t));
	}
}

struct Gpu3dRenderer gpuRenderer(struct Gpu* gpu) {
	return (struct Gpu3dRenderer) { draw, finish, gpu };
}

// ---- The picture

static GfxTexture* texture(struct Gpu* G, int width, int height, enum GfxFormat format, unsigned usage);

// The rectangles of the layout, before it turns, that hold every pixel picture.frag needs its captures or
// layers sampled again for (bit 18 or 31 of its sources), in tiles of 8 by 8 of the console's pixels:
// their left and top, then right and bottom, 16 bits each. top, bottom and copy are gpuPicture's. Returns
// how many, and their area in *area.
static int again(const uint32_t (*info)[256], const uint32_t (*sources)[256], const int top[3], const int bottom[3], const int copy[4],
                 uint32_t (*out)[2], int64_t* area) {
	int const shown[3][4] = { { top[0], top[1], top[2], 1 }, { bottom[0], bottom[1], bottom[2], 0 }, { copy[0], copy[1], copy[3], copy[2] != 0 } };
	int n = 0;
	*area = 0;
	for (int i = 0; i < 3; ++i) {
		int const x0 = shown[i][0], y0 = shown[i][1], zoom = shown[i][2];
		if (x0 < 0) {
			continue;
		}
		for (int row = 0; row < 24; ++row) {
			uint32_t any[32] = { 0 };
			for (int y = row * 8; y < row * 8 + 8; ++y) {
				// The engine on this screen, as picture.glsl's shade() has it
				int const engine = ((info[192][y] >> 22) & 1) == (uint32_t) shown[i][3] ? 0 : 1;
				const uint32_t* s = sources[engine * 192 + y];
				for (int t = 0; t < 32; ++t, s += 8) {
					any[t] |= s[0] | s[1] | s[2] | s[3] | s[4] | s[5] | s[6] | s[7];
				}
			}
			for (int t = 0; t < 32;) {
				if (!(any[t] & (1u << 18 | 1u << 31))) {
					++t;
					continue;
				}
				int const from = t;
				while (t < 32 && (any[t] & (1u << 18 | 1u << 31))) {
					++t;
				}
				out[n][0] = (uint32_t) (x0 + from * 8 * zoom) | (uint32_t) (y0 + row * 8 * zoom) << 16;
				out[n++][1] = (uint32_t) (x0 + t * 8 * zoom) | (uint32_t) (y0 + (row + 1) * 8 * zoom) << 16;
				*area += (int64_t) (t - from) * 64 * zoom * zoom;
			}
		}
	}
	return n;
}

static void picture(struct Gpu* G, GfxTexture* target, int outScale, const uint32_t* layout, int width, int height, const uint32_t (*info)[256],
                const uint32_t (*sources)[256], struct Video2dAffine* affine, const int top[3], const int bottom[3], const int copy[4],
                int turns, const uint32_t* under, int insetAlpha) {
	GfxDevice* D = G->device;
	width = width > GPU_LAYOUT_MAX_W ? GPU_LAYOUT_MAX_W : width;
	height = height > GPU_LAYOUT_MAX_H ? GPU_LAYOUT_MAX_H : height;
	if (width > G->layoutW || height > G->layoutH) {
		// Larger than any before: most layouts fit what it starts with.
		int const w = width > G->layoutW ? width : G->layoutW, h = height > G->layoutH ? height : G->layoutH;
		GfxTexture* const larger = texture(G, w, h, GFX_FORMAT_BGRA8, GFX_TEXTURE_SAMPLED);
		if (!larger) {
			return;
		}
		gfxDestroyTexture(D, G->layout);
		G->layout = larger;
		G->layoutW = w;
		G->layoutH = h;
	}
	gfxUploadTexture(D, G->layout, 0, 0, width, height, layout, (size_t) width * sizeof(uint32_t));
	gfxUploadTexture(D, G->info, 0, 0, 256, 386, info, 0);
	bool const resampled = affine && (affine->any[0] || affine->any[1] || affine->objAny[0] || affine->objAny[1]);
	if (resampled && !G->affineMemory) {
		G->affineMemory = texture(G, 256, VIDEO2D_AFFINE_MEMORY / 1024, GFX_FORMAT_R32UI, GFX_TEXTURE_SAMPLED);
		G->affineRows = texture(G, VIDEO2D_AFFINE_ROW, 384, GFX_FORMAT_R32UI, GFX_TEXTURE_SAMPLED);
		if (!G->affineMemory || !G->affineRows) {
			if (G->affineMemory) {
				gfxDestroyTexture(D, G->affineMemory);
			}
			if (G->affineRows) {
				gfxDestroyTexture(D, G->affineRows);
			}
			G->affineMemory = G->affineRows = NULL;
		} else {
			// All of the memory, the first time.
			memset(affine->dirty, 0xFF, sizeof(affine->dirty));
		}
	}
	int images = (G->images[0] ? 1 : 0) | (G->images[1] ? 2 : 0) | (G->captures ? 4 : 0);
	if (resampled && G->affineMemory) {
		images |= (affine->any[0] ? 8 : 0) | (affine->any[1] ? 16 : 0) | (affine->objAny[0] ? 64 : 0) | (affine->objAny[1] ? 128 : 0);
		// The memory's pages copied again since, in runs (16 rows a page).
		int const pages = VIDEO2D_AFFINE_MEMORY >> 14;
		for (int page = 0; page < pages;) {
			if (!(affine->dirty[page >> 5] & (1u << (page & 31)))) {
				++page;
				continue;
			}
			int end = page + 1;
			while (end < pages && (affine->dirty[end >> 5] & (1u << (end & 31)))) {
				++end;
			}
			gfxUploadTexture(D, G->affineMemory, 0, page * 16, 256, (end - page) * 16, affine->memory + (size_t) page * 0x4000, 0);
			page = end;
		}
		memset(affine->dirty, 0, sizeof(affine->dirty));
		// The lines of the engines that have them: the BGs' words, the OBJs', or both.
		for (int e = 0; e < 2; ++e) {
			int const from = affine->any[e] ? 0 : VIDEO2D_AFFINE_OAM;
			int const to = affine->objAny[e] ? VIDEO2D_AFFINE_ROW : VIDEO2D_AFFINE_OAM;
			if (to > from) {
				gfxUploadTexture(D, G->affineRows, from, e * 192, to - from, 192, &affine->rows[e][0][from], VIDEO2D_AFFINE_ROW * sizeof(uint32_t));
			}
		}
	}
	if (images & (4 | 8 | 16 | 64 | 128)) {
		images |= 32;
	}
	// All of it with picture.frag, or plainly and then again just where it has to be: not where that's most
	// of it, or with an overlay image, whose filtering could round otherwise.
	uint32_t rectangles[RECTANGLES][2];
	int64_t area = 0;
	int const count = images & 32 ? again(info, sources, top, bottom, copy, rectangles, &area) : 0;
	bool const whole = count && (area * 2 > (int64_t) width * height || G->images[1]);
	if (count) {
		gfxUploadTexture(D, G->sources, 0, 0, 256, 384, sources, 0);
		if (!whole) {
			gfxUploadTexture(D, G->rectangles, 0, 0, count, 1, rectangles, 0);
		}
	}
	gfxBeginPass(D, &(struct GfxPass) { .colors = { { target, GFX_DISCARD, false, { 0, 0, 0, 1 } } } });
	// A see-through inset: the large screen's pixels under it, the inset's size at the layout's resolution.
	if (insetAlpha < 256 && under) {
		bool const topSmall = top[2] < bottom[2];
		int const zoom = topSmall ? top[2] : bottom[2];
		if (!G->under) {
			G->under = texture(G, GPU_UNDER_W, GPU_UNDER_H, GFX_FORMAT_BGRA8, GFX_TEXTURE_SAMPLED);
		}
		if (G->under && 256 * zoom <= GPU_UNDER_W && 192 * zoom <= GPU_UNDER_H) {
			gfxUploadTexture(D, G->under, 0, 0, 256 * zoom, 192 * zoom, under, (size_t) 256 * zoom * sizeof(uint32_t));
		} else {
			insetAlpha = 256;
		}
	} else {
		insetAlpha = 256;
	}
	struct PictureConstants const pk = { { width, height }, { top[0], top[1] }, { bottom[0], bottom[1] }, G->scale, top[2], bottom[2], outScale, { copy[0], copy[1] }, copy[2], turns, images, insetAlpha, copy[3] };
	for (int pass = 0; pass < (count && !whole ? 2 : 1); ++pass) {
	gfxUse(D, pass ? G->again : whole ? G->picture : G->plainPicture, &(struct GfxState) { .topology = GFX_TRIANGLES });
	gfxConstants(D, &pk, sizeof(pk));
	gfxBindTexture(D, 0, G->layout, (struct GfxSampler) { 0 });
	gfxBindTexture(D, 1, G->info, (struct GfxSampler) { 0 });
	gfxBindTexture(D, 2, G->frame3d[0], (struct GfxSampler) { 0 });
	gfxBindTexture(D, 3, G->frame3d[1], (struct GfxSampler) { 0 });
	// Without an image, the layout stands in, unread.
	for (int i = 0; i < 2; ++i) {
		gfxBindTexture(D, 4 + i, G->images[i] ? G->images[i] : G->layout, (struct GfxSampler) { GFX_LINEAR, GFX_CLAMP, GFX_CLAMP });
	}
	// Before the first capture, the info stands in, unread.
	gfxBindTexture(D, 6, G->sources, (struct GfxSampler) { 0 });
	gfxBindTexture(D, 7, G->captures ? G->captures : G->info, (struct GfxSampler) { 0 });
	gfxBindTexture(D, 8, G->affineMemory ? G->affineMemory : G->info, (struct GfxSampler) { 0 });
	gfxBindTexture(D, 9, G->affineRows ? G->affineRows : G->info, (struct GfxSampler) { 0 });
	gfxBindTexture(D, 10, insetAlpha < 256 ? G->under : G->layout, (struct GfxSampler) { 0 });
	if (pass) {
		gfxBindTexture(D, 11, G->rectangles, (struct GfxSampler) { 0 });
	}
	gfxDraw(D, pass ? count * 6 : 3, 0);
	}
	gfxEndPass(D);
}

static void capture(struct Gpu* G, struct Video2dCapture* c) {
	GfxDevice* D = G->device;
	int const lines = c->lines;
	c->lines = 0;
	if (!lines) {
		return;
	}
	int const N = G->scale;
	if (!G->captures) {
		G->captures = texture(G, 512 * N, 512 * N, GFX_FORMAT_R32UI, GFX_TEXTURE_TARGET | GFX_TEXTURE_SAMPLED);
		G->captureBefore = texture(G, 256 * N, 256 * N, GFX_FORMAT_R32UI, GFX_TEXTURE_SAMPLED);
		G->captureInfo = texture(G, 256, 193, GFX_FORMAT_R32UI, GFX_TEXTURE_SAMPLED);
		G->captureGraphics = texture(G, 256, 192, GFX_FORMAT_R32UI, GFX_TEXTURE_SAMPLED);
		G->captureSourceB = texture(G, 256, 192, GFX_FORMAT_R32UI, GFX_TEXTURE_SAMPLED);
		if (!G->captures || !G->captureBefore || !G->captureInfo || !G->captureGraphics || !G->captureSourceB) {
			GfxTexture** made[] = { &G->captures, &G->captureBefore, &G->captureInfo, &G->captureGraphics, &G->captureSourceB };
			for (unsigned i = 0; i < sizeof(made) / sizeof(made[0]); ++i) {
				if (*made[i]) {
					gfxDestroyTexture(D, *made[i]);
					*made[i] = NULL;
				}
			}
			return;
		}
		// Texels a capture wrote before there was a copy show black rather than whatever was there.
		gfxBeginPass(D, &(struct GfxPass) { .colors = { { G->captures, GFX_CLEAR, false, { 0, 0, 0, 0 } } } });
		gfxEndPass(D);
	}
	gfxUploadTexture(D, G->captureInfo, 0, 0, 256, lines, c->info, 0);
	gfxUploadTexture(D, G->captureInfo, 0, 192, lines, 1, c->lineWords, 0);
	gfxUploadTexture(D, G->captureGraphics, 0, 0, 256, lines, c->graphics, 0);
	gfxUploadTexture(D, G->captureSourceB, 0, 0, 256, lines, c->sourceB, 0);
	int const bank = (int) ((c->dispcapcnt >> 16) & 3);
	// Source B from the copy: the read bank's quarter as it was, which the capture may write over.
	bool before = false;
	for (int y = 0; y < lines && !before && ((c->dispcapcnt >> 29) & 3); ++y) {
		for (int x = 0; x < 256 && !before; ++x) {
			before = c->sourceB[y][x] & 0x10000u;
		}
	}
	if (before) {
		gfxCopyTexture(D, G->captureBefore, 0, 0, G->captures, (c->readBank & 1) * 256 * N, (c->readBank >> 1) * 256 * N, 256 * N, 256 * N);
	}
	gfxBeginPass(D, &(struct GfxPass) { .colors = { { G->captures, GFX_LOAD, false, { 0, 0, 0, 0 } } },
	                                    .area = { (bank & 1) * 256 * N, (bank >> 1) * 256 * N, 256 * N, 256 * N } });
	gfxUse(D, G->capture, &(struct GfxState) { 0 });
	struct CaptureConstants const ck = { c->dispcapcnt, N, bank, lines, c->readTexel };
	gfxConstants(D, &ck, sizeof(ck));
	gfxBindTexture(D, 0, G->captureInfo, (struct GfxSampler) { 0 });
	gfxBindTexture(D, 1, G->captureGraphics, (struct GfxSampler) { 0 });
	gfxBindTexture(D, 2, G->frame3d[0], (struct GfxSampler) { 0 });
	gfxBindTexture(D, 3, G->frame3d[1], (struct GfxSampler) { 0 });
	gfxBindTexture(D, 4, G->captureSourceB, (struct GfxSampler) { 0 });
	gfxBindTexture(D, 5, G->captureBefore, (struct GfxSampler) { 0 });
	gfxDraw(D, 3, 0);
	gfxEndPass(D);
}

bool gpuSetImage(struct Gpu* G, int which, const uint32_t* pixels, int width, int height) {
	if (G->images[which]) {
		gfxDestroyTexture(G->device, G->images[which]);
		G->images[which] = NULL;
	}
	if (!pixels) {
		return true;
	}
	G->images[which] = gfxCreateTexture(G->device, &(struct GfxTextureInfo) { width, height, GFX_FORMAT_BGRA8, GFX_TEXTURE_SAMPLED, 1 });
	if (!G->images[which]) {
		return false;
	}
	gfxUploadTexture(G->device, G->images[which], 0, 0, width, height, pixels, 0);
	return true;
}

int gpuScale(const struct Gpu* G) {
	return G->scale;
}


// ---- Setup

static GfxTexture* texture(struct Gpu* G, int width, int height, enum GfxFormat format, unsigned usage) {
	return gfxCreateTexture(G->device, &(struct GfxTextureInfo) { width, height, format, usage, 1 });
}

bool gpuSetTextureScale(struct Gpu* G, int factor, bool smooth) {
	factor = factor >= 4 ? 4 : factor >= 2 ? 2 : 1;
	G->texSmooth = smooth;
	if (factor == G->texScale) {
		return true;
	}
	// A bigger atlas for bigger textures: twice the side (four times the texels) when upscaling.
	int const size = factor > 1 ? ATLAS * 2 : ATLAS;
	GfxTexture* atlas = size == G->atlasSize ? G->atlas : texture(G, size, size, GFX_FORMAT_RGBA8, GFX_TEXTURE_SAMPLED);
	if (!atlas) {
		return false;
	}
	if (atlas != G->atlas) {
		gfxDestroyTexture(G->device, G->atlas);
		G->atlas = atlas;
		G->atlasSize = size;
	}
	G->texScale = factor;
	atlasClear(G);
	return true;
}

void gpuPicture(struct Gpu* G, GfxTexture* target, int outScale, const uint32_t* layout, int width, int height, const uint32_t (*info)[256],
                const uint32_t (*sources)[256], struct Video2dAffine* affine, const int top[3], const int bottom[3], const int copy[4],
                int turns, const uint32_t* under, int insetAlpha) {
	timerStart(G, 1);
	picture(G, target, outScale, layout, width, height, info, sources, affine, top, bottom, copy, turns, under, insetAlpha);
	timerStop(G, 1);
}

void gpuCapture(struct Gpu* G, struct Video2dCapture* c) {
	timerStart(G, 2);
	capture(G, c);
	timerStop(G, 2);
}

struct Gpu* gpuCreate(GfxDevice* device, int scale, bool fast, char* error, size_t errorSize) {
	if (!device) {
		snprintf(error, errorSize, "no device");
		return NULL;
	}
	if (!fast && !gfxCaps(device)->framebufferFetch) {
		snprintf(error, errorSize, "%s can't read the pixels it draws over (framebuffer fetch)", gfxCaps(device)->renderer);
		return NULL;
	}
	struct Gpu* G = calloc(1, sizeof(*G));
	if (!G) {
		snprintf(error, errorSize, "out of memory");
		return NULL;
	}
	G->device = device;
	G->scale = scale < 1 ? 1 : scale > 8 ? 8 : scale;
	G->profile = getenv("NDS_GPU_PROFILE") != NULL;
	G->dumpFrame = getenv("NDS_GPU_DUMP") ? atoll(getenv("NDS_GPU_DUMP")) : -1;
	G->fast = fast;
	// NDS_GPU_TIMERS: GPU times too. Polling them changes how some drivers submit and clock the GPU, so
	// times with them on aren't the speed without.
	for (int i = 0; i < 3 && G->profile && getenv("NDS_GPU_TIMERS") && gfxCaps(device)->timers; ++i) {
		G->timers[i] = gfxCreateTimer(device);
	}
	if (fast) {
		G->fastScene = gfxCreateProgram(device, &(struct GfxProgramInfo) { .vertex = GFX_CODE(fast_vert), .fragment = GFX_CODE(fast_frag),
		                                                                .bindings = { GFX_BIND_NONE, GFX_BIND_TEXTURE, GFX_BIND_TEXTURE },
		                                                                .constantBytes = sizeof(struct SceneConstants), .name = "arqNDS fast polygons" });
		G->fastFinish = gfxCreateProgram(device, &(struct GfxProgramInfo) { .vertex = GFX_CODE(full_vert), .fragment = GFX_CODE(fastfinish_frag),
		                                                                 .bindings = { GFX_BIND_TEXTURE }, .constantBytes = sizeof(struct FinishConstants),
		                                                                 .name = "arqNDS fast finish" });
		G->fastColor = texture(G, WIDTH * G->scale, HEIGHT * G->scale, GFX_FORMAT_RGBA8, GFX_TEXTURE_TARGET | GFX_TEXTURE_SAMPLED);
	} else {
	G->scene = gfxCreateProgram(device, &(struct GfxProgramInfo) { .vertex = GFX_CODE(scene_vert), .fragment = GFX_CODE(scene_frag),
	                                                            .bindings = { GFX_BIND_TARGET, GFX_BIND_TEXTURE, GFX_BIND_TEXTURE, GFX_BIND_TEXTURE, GFX_BIND_TEXTURE },
	                                                            .constantBytes = sizeof(struct SceneConstants), .name = "arqNDS polygons" });
	G->opaque = gfxCreateProgram(device, &(struct GfxProgramInfo) { .vertex = GFX_CODE(scene_vert), .fragment = GFX_CODE(opaque_frag),
	                                                             .bindings = { GFX_BIND_NONE, GFX_BIND_TEXTURE, GFX_BIND_TEXTURE, GFX_BIND_TEXTURE, GFX_BIND_TEXTURE },
	                                                             .constantBytes = sizeof(struct SceneConstants), .name = "arqNDS opaque polygons" });
	G->plain = gfxCreateProgram(device, &(struct GfxProgramInfo) { .vertex = GFX_CODE(scene_vert), .fragment = GFX_CODE(plain_frag),
	                                                            .bindings = { GFX_BIND_TARGET, GFX_BIND_TEXTURE, GFX_BIND_TEXTURE, GFX_BIND_TEXTURE, GFX_BIND_TEXTURE },
	                                                            .constantBytes = sizeof(struct SceneConstants), .name = "arqNDS plain polygons" });
	G->plainOpaque = gfxCreateProgram(device, &(struct GfxProgramInfo) { .vertex = GFX_CODE(scene_vert), .fragment = GFX_CODE(plainopaque_frag),
	                                                                  .bindings = { GFX_BIND_NONE, GFX_BIND_TEXTURE, GFX_BIND_TEXTURE, GFX_BIND_TEXTURE, GFX_BIND_TEXTURE },
	                                                                  .constantBytes = sizeof(struct SceneConstants), .name = "arqNDS plain opaque polygons" });
	}
	G->lines = gfxCreateProgram(device, &(struct GfxProgramInfo) { .vertex = GFX_CODE(full_vert), .fragment = GFX_CODE(lines_frag),
	                                                            .bindings = { GFX_BIND_NONE, GFX_BIND_NONE, GFX_BIND_TEXTURE },
	                                                            .constantBytes = sizeof(struct SceneConstants), .name = "arqNDS lines" });
	G->rear = gfxCreateProgram(device, &(struct GfxProgramInfo) { .vertex = GFX_CODE(full_vert), .fragment = GFX_CODE(rear_frag),
	                                                           .bindings = { GFX_BIND_NONE, GFX_BIND_TEXTURE },
	                                                           .constantBytes = sizeof(struct RearConstants), .name = "arqNDS rear plane" });
	G->finish = gfxCreateProgram(device, &(struct GfxProgramInfo) { .vertex = GFX_CODE(full_vert), .fragment = GFX_CODE(finish_frag),
	                                                             .bindings = { GFX_BIND_TEXTURE, GFX_BIND_TEXTURE },
	                                                             .constantBytes = sizeof(struct FinishConstants), .name = "arqNDS edges and fog" });
	G->picture = gfxCreateProgram(device, &(struct GfxProgramInfo) { .vertex = GFX_CODE(picture_vert), .fragment = GFX_CODE(picture_frag),
	                                                              .bindings = { GFX_BIND_TEXTURE, GFX_BIND_TEXTURE, GFX_BIND_TEXTURE, GFX_BIND_TEXTURE, GFX_BIND_TEXTURE, GFX_BIND_TEXTURE, GFX_BIND_TEXTURE, GFX_BIND_TEXTURE,
	                                                                            GFX_BIND_TEXTURE, GFX_BIND_TEXTURE, GFX_BIND_TEXTURE },
	                                                              .constantBytes = sizeof(struct PictureConstants), .name = "arqNDS picture" });
	G->plainPicture = gfxCreateProgram(device, &(struct GfxProgramInfo) { .vertex = GFX_CODE(picture_vert), .fragment = GFX_CODE(plainpicture_frag),
	                                                              .bindings = { GFX_BIND_TEXTURE, GFX_BIND_TEXTURE, GFX_BIND_TEXTURE, GFX_BIND_TEXTURE, GFX_BIND_TEXTURE, GFX_BIND_TEXTURE, GFX_BIND_TEXTURE, GFX_BIND_TEXTURE,
	                                                                            GFX_BIND_TEXTURE, GFX_BIND_TEXTURE, GFX_BIND_TEXTURE },
	                                                              .constantBytes = sizeof(struct PictureConstants), .name = "arqNDS plain picture" });
	G->again = gfxCreateProgram(device, &(struct GfxProgramInfo) { .vertex = GFX_CODE(again_vert), .fragment = GFX_CODE(picture_frag),
	                                                              .bindings = { GFX_BIND_TEXTURE, GFX_BIND_TEXTURE, GFX_BIND_TEXTURE, GFX_BIND_TEXTURE, GFX_BIND_TEXTURE, GFX_BIND_TEXTURE, GFX_BIND_TEXTURE, GFX_BIND_TEXTURE,
	                                                                            GFX_BIND_TEXTURE, GFX_BIND_TEXTURE, GFX_BIND_TEXTURE, GFX_BIND_TEXTURE },
	                                                              .constantBytes = sizeof(struct PictureConstants), .name = "arqNDS picture again" });
	G->capture = gfxCreateProgram(device, &(struct GfxProgramInfo) { .vertex = GFX_CODE(full_vert), .fragment = GFX_CODE(capture_frag),
	                                                              .bindings = { GFX_BIND_TEXTURE, GFX_BIND_TEXTURE, GFX_BIND_TEXTURE, GFX_BIND_TEXTURE, GFX_BIND_TEXTURE, GFX_BIND_TEXTURE },
	                                                              .constantBytes = sizeof(struct CaptureConstants), .name = "arqNDS capture" });
	G->state = texture(G, WIDTH * G->scale, HEIGHT * G->scale, GFX_FORMAT_RGBA32UI, GFX_TEXTURE_TARGET | GFX_TEXTURE_SAMPLED | (fast ? 0 : GFX_TEXTURE_FETCHED));
	G->depth = texture(G, WIDTH * G->scale, HEIGHT * G->scale, GFX_FORMAT_DEPTH, GFX_TEXTURE_TARGET);
	G->data = texture(G, 2048, DATA_ROWS, GFX_FORMAT_RG32UI, GFX_TEXTURE_SAMPLED);
	G->out = texture(G, WIDTH, HEIGHT, GFX_FORMAT_R32UI, GFX_TEXTURE_TARGET);
	for (int i = 0; i < 2; ++i) {
		G->frame3d[i] = texture(G, WIDTH * G->scale, HEIGHT * G->scale, GFX_FORMAT_R32UI, GFX_TEXTURE_TARGET | GFX_TEXTURE_SAMPLED);
	}
	G->layoutW = G->layoutH = 1368;
	G->layout = texture(G, G->layoutW, G->layoutH, GFX_FORMAT_BGRA8, GFX_TEXTURE_SAMPLED);
	G->rectangles = texture(G, RECTANGLES, 1, GFX_FORMAT_RG32UI, GFX_TEXTURE_SAMPLED);
	G->info = texture(G, 256, 386, GFX_FORMAT_R32UI, GFX_TEXTURE_SAMPLED);
	G->sources = texture(G, 256, 384, GFX_FORMAT_R32UI, GFX_TEXTURE_SAMPLED);
	G->atlas = texture(G, ATLAS, ATLAS, GFX_FORMAT_RGBA8, GFX_TEXTURE_SAMPLED);
	G->atlasSize = ATLAS;
	G->texScale = 1;
	G->fog = texture(G, 256, 128, GFX_FORMAT_R8, GFX_TEXTURE_SAMPLED);
	G->bitmap = texture(G, 256, 256, GFX_FORMAT_R32UI, GFX_TEXTURE_SAMPLED);
	G->readback = gfxCreateReadback(device, WIDTH * HEIGHT * sizeof(uint32_t));
	G->texels = malloc(TEXELS * 4);
	G->bitmapWords = malloc(256 * 256 * sizeof(uint32_t));
	G->bitmapColors = malloc(256 * 256 * sizeof(uint16_t));
	G->bitmapDepths = malloc(256 * 256 * sizeof(uint16_t));
	if ((fast ? !G->fastScene || !G->fastFinish || !G->fastColor : !G->scene || !G->opaque || !G->plain || !G->plainOpaque || !G->lines) || !G->rear || !G->finish || !G->picture || !G->plainPicture || !G->again || !G->rectangles || !G->capture || !G->frame3d[0] || !G->frame3d[1] || !G->layout || !G->info || !G->sources || !G->state || !G->depth || !G->data || !G->out || !G->atlas || !G->fog || !G->bitmap || !G->readback || !G->texels ||
	    !G->bitmapWords || !G->bitmapColors || !G->bitmapDepths) {
		snprintf(error, errorSize, "%s", gfxError(device) ? gfxError(device) : "out of memory");
		gpuDestroy(G);
		return NULL;
	}
	for (int i = 0; i < 2; ++i) {
		gfxClearTexture(device, G->frame3d[i], (const float[4]) { 0, 0, 0, 0 });
	}
	// The rear plane and the polygons that read the target write the depth target as it is; the opaque
	// polygons test against it.
	G->rearState = (struct GfxState) { .depthTest = true, .depthWrite = true, .depthCompare = GFX_ALWAYS };
	G->sceneState = G->rearState;
	G->sceneState.topology = GFX_TRIANGLES;
	G->opaqueState = (struct GfxState) { .topology = GFX_TRIANGLES, .depthTest = true, .depthWrite = true, .depthCompare = GFX_LESS };
	return G;
}

void gpuDestroy(struct Gpu* G) {
	if (!G) {
		return;
	}
	GfxDevice* D = G->device;
	if (G->drawn) {
		gfxReadbackWait(D, G->readback);
	}
	if (G->profile && G->frames) {
		fprintf(stderr, "gpu: %llu frames, drawing %.3f ms and waiting %.3f ms a frame, %.0f polygons and %.0f lines\n", (unsigned long long) G->frames,
		        (double) G->drawTime / 1e6 / (double) G->frames, (double) G->waitTime / 1e6 / (double) G->frames,
		        (double) G->polygonCount / (double) G->frames, (double) G->lineCount / (double) G->frames);
		if (G->frames > 1) {
			fprintf(stderr, "gpu: %.1f frames a second drawn\n", (double) (G->frames - 1) * 1e9 / (double) (G->lastDraw - G->firstDraw));
		}
		static const char* const names[3] = { "3D", "picture", "capture" };
		for (int i = 0; i < 3; ++i) {
			if (G->gpuTimes[i]) {
				fprintf(stderr, "gpu: %s %.3f ms on the GPU (%llu times)\n", names[i], (double) G->gpuTime[i] / 1e6 / (double) G->gpuTimes[i], (unsigned long long) G->gpuTimes[i]);
			}
		}
	}
	for (int i = 0; i < 3; ++i) {
		if (G->timers[i]) {
			gfxDestroyTimer(D, G->timers[i]);
		}
	}
	GfxTexture* textures[] = { G->state, G->depth, G->data, G->out, G->atlas, G->fog, G->bitmap, G->frame3d[0], G->frame3d[1], G->layout, G->under, G->rectangles, G->lineWords[0], G->lineWords[1], G->lineWords[2], G->info, G->images[0], G->images[1], G->sources,
		                       G->captures, G->captureBefore, G->captureInfo, G->captureGraphics, G->captureSourceB,
		                       G->affineMemory, G->affineRows, G->fastColor };
	for (unsigned i = 0; i < sizeof(textures) / sizeof(textures[0]); ++i) {
		if (textures[i]) {
			gfxDestroyTexture(D, textures[i]);
		}
	}
	GfxProgram* programs[] = { G->scene, G->opaque, G->plain, G->plainOpaque, G->lines, G->rear, G->finish, G->picture, G->plainPicture, G->again, G->capture, G->fastScene, G->fastFinish };
	for (unsigned i = 0; i < sizeof(programs) / sizeof(programs[0]); ++i) {
		if (programs[i]) {
			gfxDestroyProgram(D, programs[i]);
		}
	}
	if (G->indices) {
		gfxDestroyBuffer(D, G->indices);
	}
	if (G->readback) {
		gfxDestroyReadback(D, G->readback);
	}
	free(G->texels);
	free(G->upTexels);
	free(G->bitmapWords);
	free(G->bitmapColors);
	free(G->bitmapDepths);
	free(G->shapes);
	free(G->runs);
	free(G);
}
