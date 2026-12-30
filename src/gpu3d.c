/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 * Licensed under the GNU General Public License, version 2 or (at your option) any later version: see LICENSE. */
#include "gpu3d.h"
#include "gpu3d-scene.h"

#include "dsi.h"

#include "nds.h"

#if defined(__aarch64__) || (defined(__arm__) && defined(__ARM_NEON))
#include <arm_neon.h>
#endif
// 32-bit ARM with hardware floating point: the rasterizer also has a copy for VFPv4, with fused
// multiply-adds (FUSED_COPY), taken where the CPU has them.
#if defined(__arm__) && defined(__ARM_FP) && __ARM_ARCH >= 7
#define FUSED_COPY 1
#include <sys/auxv.h>
#endif
#include <pthread.h>
#include <sched.h>
#include <stdalign.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// The 3D engine ("DS 3D Video"): the geometry engine takes commands through its FIFO and builds
// polygons in vertex and polygon RAM; SWAP_BUFFERS hands them to the rendering engine at the next
// VBlank, which draws them a frame at a time (from line 214) for engine A's BG0.
//
// Commands run as they arrive; only SWAP_BUFFERS waits, for VBlank, holding the commands behind it
// in the FIFO. Command timing is not counted yet.

enum {
	FIFO_SIZE = 260,
	MAX_POLYGONS = 2048,
	MAX_VERTICES = 6144,
};

enum { MAX_BANDS = 8, SPINS = 4000 };
// The render threads' count is measured (chooseBands): TRY_WINDOWS runs of TRY_WINDOW frames, at
// base and bands in turn, after TRY_FIRST frames and then TRY_EVERY, twice as long after each try
// that keeps the count up to TRY_MOST; bands is kept when its frames took less time by more than
// 1/TRY_MARGIN, and a try whose first window at bands took more by as much ends there.
enum { TRY_WINDOW = 16, TRY_WINDOWS = 4, TRY_FIRST = 120, TRY_EVERY = 600, TRY_MOST = 2400, TRY_MARGIN = 16 };
// A frame is drawn in chunks of lines, in order: each chunk's polygons (phase 0), then, once the
// chunks beside it have theirs, its edge marking and fog (phase 1), which read the lines next to
// it. So the first lines are done first, and the 2D engines' thread shows each chunk as soon as it
// is (gpu3dFrameLine). Each line comes out the same however the lines are split.
enum { CHUNK = 16, CHUNKS = 192 / CHUNK, TASKS = 2 * CHUNKS };

// Decoded textures (renderFrame): each by its parameters but the repeat and flip bits, and its
// palette, with what it was decoded from: for each 16K page of texture and palette space texel()
// reads for it, the page's memory and when the part it reads last changed (chunkGen). A texture is
// decoded when it is met unchanged in a later frame than the first; the cache empties when full. It
// holds more textures than a frame has polygons, or a frame with too many would empty it every time.
enum { TEX_SLOTS = 4096, TEX_MAX = 3072, TEX_POOL = 1 << 22, TEX_PAGES = 32 + 8 + 8, TEX_CHUNK = 512 };

_Static_assert((int) TEX_MAX > (int) MAX_POLYGONS, "a frame's textures must fit the cache");

struct TexPage {
	// The page of VRAM plus 1, or 0 where nothing is mapped.
	uint32_t memory;
	uint32_t gen;
};

struct TexEntry {
	bool used;
	bool decoded;
	uint32_t key;
	uint32_t palette;
	// The frame it was met in first, unchanged since.
	uint32_t frame;
	uint32_t offset;
	// Where in palette space its colors are.
	uint32_t paletteStart;
	uint32_t paletteLength;
	int pageCount;
	struct TexPage pages[TEX_PAGES];
};

struct TexCache {
	struct TexEntry slots[TEX_SLOTS];
	uint32_t* pool;
	uint32_t used;
	uint32_t count;
	// VRAM as the frame set up last reads it: a copy of each 16K page mapped as texture or palette
	// space, laid out as VRAM is, and the page's count of changes (vramGen) it was copied at. The CPUs
	// can then remap and write the banks while the frame is drawn, or waits to be.
	uint8_t* vram;
	uint32_t vramGen[SIZE_VRAM >> 14];
	bool vramHeld[SIZE_VRAM >> 14];
	// For each TEX_CHUNK bytes of the copy, the count of copies made (texVramCopy) when its bytes last
	// changed.
	uint32_t chunkGen[SIZE_VRAM / TEX_CHUNK];
	uint32_t copies;
};

struct RenderThread {
	struct NDS* nds;
	bool enabled;
	bool started;
	bool pending;
	bool quit;
	// Frame skipping (gpu3dSkipNext): the next frame is left undrawn, and a frame gpu3dRender set up
	// for it waits, deferred, until a line is drawn or anything else needs it. Only the CPUs' thread
	// uses these.
	bool deferNext;
	bool deferred;
	// A renderer drawing in place of the software one (gpu3dSetRenderer), and whether it has a frame
	// drawing that it hasn't finished (written out). Only the CPUs' thread uses these.
	struct Gpu3dRenderer renderer;
	bool rendererDrawing;
	// Whether the renderer's own picture of each buffer, at its resolution, is of the frame the buffer
	// holds (gpu3dRendered).
	atomic_bool rendered[2];
	// Set while a frame renders, for the 2D engines' thread, which waits for it (gpu3dFrameLine).
	atomic_bool busy;
	// The buffer it draws into.
	atomic_int drawing;
	pthread_t thread;
	pthread_mutex_t mutex;
	pthread_cond_t cond;
	// Threads drawing a frame: the rendering thread and helpers, each taking the next of the frame's
	// tasks (renderChunks) in turn. NDS_3D_BANDS fixes their number; by default it's half the host's
	// cores, two to four, as more on a small host only take turns from the emulator's other threads
	// (base), and up to four (bands) where they're measured to be faster (chooseBands).
	int bands;
	int base;
	int helpers;
	pthread_t helper[MAX_BANDS];
	// How many draw the next frame (base or bands), set by the CPU's thread.
	atomic_int drawers;
	// For chooseBands, on the CPU's thread: the emulator's time at the last frame, frames left before
	// the next try and between the last two, the frame of the try (from 1; 0 between tries), the time
	// of each count's frames in the try, and whether the last kept bands.
	int64_t lastBusy;
	int untilTry;
	int tryEvery;
	int tryFrame;
	int64_t tryTime[2];
	bool more;
	// The helpers' cue: a count of frames in steps of 16, plus how many threads draw this one. Helpers
	// past that count wait for a frame they draw; one asleep has its bit in sleeping and waits on its
	// own bandCond, so a frame wakes only the ones that draw it.
	atomic_uint generation;
	atomic_uint finished;
	atomic_uint sleeping;
	atomic_bool stop;
	pthread_mutex_t bandMutex;
	pthread_cond_t bandCond[MAX_BANDS];
	// The tasks taken so far this frame, and the chunks done in each phase. The 2D engines' thread
	// waits on lineCond (with mutex) for a chunk to be done.
	atomic_int nextTask;
	atomic_bool done[2][CHUNKS];
	atomic_int lineWaiters;
	pthread_cond_t lineCond;
};

// The geometry engine's thread: the CPU's side unpacks the FIFO, holds commands behind a
// SWAP_BUFFERS and keeps the FIFO's level; whole commands (and the buffer swaps at VBlank) go to this
// thread in order through a ring of words: a header (command, parameter count; or GEO_SWAP with
// SWAP_BUFFERS' bits) and the parameters.
enum { GEO_RING = 1 << 16, GEO_SWAP = 1 << 30, GEO_BATCH = 32 };
// Not a command (games' FFh bytes are skipped as invalid): a write of GXSTAT's bit 15, which clears
// the stack error and the projection stack pointer, sent to the geometry engine in turn with the
// commands before it.
enum { ACK_STACK_ERROR = 0xFF };

struct GeometryThread {
	bool enabled;
	bool started;
	struct NDS* nds;
	uint32_t ring[GEO_RING];
	// The CPU's side writes at put and lets the thread see up to produced every GEO_BATCH words and
	// at each sync; it looks at consumed again only when the ring may be full. Each side's counters
	// are on their own cache line.
	alignas(64) unsigned put;
	unsigned room;
	// Vertex commands sent since the last sync, and how many could be sent from then without
	// filling polygon or vertex RAM (gpu3dSyncOverflow).
	unsigned vertices, safeVertices;
	atomic_uint produced;
	alignas(64) atomic_uint consumed;
	alignas(64) atomic_int sleeping;
	atomic_bool quit;
	pthread_t thread;
	pthread_mutex_t mutex;
	pthread_cond_t cond;
};

// Matrices (4x4, 20.12, row-major), their stacks and the results of the tests that use them.
struct Matrices {
	int mode;
	int32_t projection[16], position[16], vector[16], texture[16], clip[16];
	bool clipDirty;
	int32_t projStack[16], posStack[32][16], vecStack[32][16], texStack[16];
	int projSp, posSp, texSp;
	bool stackError;
	bool boxInside;
	int32_t posResult[4];
	int16_t vecResult[3];
};

struct Gpu3D {
	// The CPU's side, first.
	// A frame renders on its own thread from line 214 until the next frame needs it.
	struct RenderThread* thread;
	// Commands run on a thread of their own (gpu3dSyncGeometry).
	struct GeometryThread* geo;
	bool inFlight;
	// FIFO of (command, parameter).
	uint8_t fifoCmd[FIFO_SIZE];
	uint32_t fifoParam[FIFO_SIZE];
	int fifoHead, fifoCount;
	// Unpacking GXFIFO writes.
	uint8_t packed[4];
	int packedCount, packedIndex, paramsLeft;
	// Collecting a command's parameters.
	uint8_t cmd;
	uint32_t params[32];
	int paramCount;
	bool swapPending;
	uint32_t swapParam;
	// GXSTAT: the CPU's IRQ mode bits; the geometry's matrix stack error and box test result.
	uint32_t gxstat;
	// GXSTAT's stack levels and error as the CPU side works them out from the commands it sends,
	// so a read waits for the geometry thread only after a box test.
	int shadowMode, shadowProjSp, shadowPosSp;
	bool shadowError;
	bool boxPending;
	// While the CPU reads matrices or test results, it keeps a copy of the geometry engine's, worked
	// out from the same commands, so the reads need not wait for the geometry thread; a frame without
	// such reads drops it.
	bool cpuMatrices, cpuMatricesRead;
	struct Matrices cpu;

	// The geometry engine's side, on cache lines of its own (its thread writes it all the time).
	alignas(64) struct Matrices m;
	// Polygon or vertex RAM overflowed (DISP3DCNT bit 13, set when the geometry is next synced).
	bool ramOverflow;

	// Vertex state.
	int32_t vx, vy, vz;
	int32_t colorR, colorG, colorB;
	int32_t texS, texT, rawS, rawT;
	int32_t normal[3];
	uint32_t polyAttr, polyAttrPending;
	uint32_t texParam, palette;
	uint32_t difAmb, speEmi;
	int32_t lightVec[4][3], halfVec[4][3];
	uint16_t lightColor[4];
	uint8_t shininess[128];
	int primitive;
	struct Vertex strip[4];
	int stripCount;
	bool stripOdd;
	uint32_t viewport;

	// Geometry and render buffers.
	struct Polygon* polys[2];
	int polyCount[2];
	int vertexCount[2];
	int geometry;
	bool wBuffer[2];
	bool manualSort[2];

	// Rendering registers, and the rendering's side.
	alignas(64) uint16_t edgeColor[8];
	uint8_t alphaRef;
	uint32_t clearColor;
	uint16_t clearDepth;
	uint16_t clearOffset;
	uint32_t fogColor;
	uint16_t fogOffset;
	uint8_t fogTable[32];
	uint16_t toonTable[32];
	uint16_t oneDotDepth;

	// The registers and texture mapping as they were when the frame's rendering began.
	struct RenderRegs r;
	// Fog density per depth (Z >> 9), and the registers it was worked out from.
	uint8_t fogDensity[0x8000];
	uint16_t fogKey[3];
	uint8_t fogKeyTable[32];
	bool fogValid;
	// Textures decoded to texels as texel() gives them, for each polygon of the frame being drawn
	// (NULL where texel() is called for each pixel instead).
	struct TexCache* texCache;
	const uint32_t* polyTex[MAX_POLYGONS];
	// What the last frame was drawn from: when a frame has the same, it comes out the same. The frame
	// is drawn from this copy of its polygons, so the lists can swap while it's drawn.
	struct RenderRegs lastR;
	struct Polygon* lastPolys;
	int lastCount;
	bool lastSort;
	bool lastValid;
	uint32_t lastMaps;

	// The polygons in the order they're drawn: opaque ones as sent, then translucent ones.
	const struct Polygon* order[MAX_POLYGONS];
	int orderCount;

	// The rendered frame: RGB666 with alpha in bits 24-28.
	uint32_t frame[192][256];
	// Per pixel buffers while rendering.
	uint32_t depthBuf[192][256];
	uint8_t attrId[192][256];
	uint8_t transId[192][256];
	uint8_t flags[192][256];
	uint8_t stencil[192][256];
	// Anti-aliasing: each pixel's coverage by the opaque polygon drawn there (31 all of it), and the
	// layer under it, which its edge blends with: what the pixel showed before that polygon, or a
	// later polygon drawn behind it but in front of that (a neighbor in the same mesh), and its depth.
	uint8_t coverage[192][256];
	uint32_t below[192][256];
	uint32_t belowDepth[192][256];
	// Frames go into frame and frame2 in turn (target: the one drawn last), so one is drawn while the
	// 2D engines' lines show the other; out is the one being drawn. Before a frame goes into one, the
	// lines that show it, those queued before the last frame started (queuedAtFlip), are drawn.
	uint32_t frame2[192][256];
	uint32_t (*out)[256];
	int target;
	unsigned queuedAtFlip;
	// The first and last lines of order's polygons, and whether their colors and coordinates take products (sameSimpleW),
	// apart from the polygons: each band of the frame goes through all of them.
	struct { int16_t minY, maxY; bool byW; } orderLines[MAX_POLYGONS];
};

enum { F_FOG = 1, F_EDGE = 2, F_TRANS = 4 };

// Memory aligned as a struct with alignas needs: posix_memalign, which Android has at API 24, where
// aligned_alloc only comes at 28. Freed with free.
static void* allocAligned(size_t align, size_t size) {
	void* p = NULL;
	return posix_memalign(&p, align < sizeof(void*) ? sizeof(void*) : align, size) ? NULL : p;
}

struct Gpu3D* gpu3dCreate(void) {
	struct Gpu3D* g = allocAligned(alignof(struct Gpu3D), sizeof(struct Gpu3D));
	if (!g) {
		return NULL;
	}
	memset(g, 0, sizeof(struct Gpu3D));
	g->polys[0] = calloc(MAX_POLYGONS, sizeof(struct Polygon));
	g->polys[1] = calloc(MAX_POLYGONS, sizeof(struct Polygon));
	g->thread = calloc(1, sizeof(struct RenderThread));
	g->geo = allocAligned(alignof(struct GeometryThread), sizeof(struct GeometryThread));
	if (g->geo) {
		memset(g->geo, 0, sizeof(struct GeometryThread));
	}
	g->lastPolys = calloc(MAX_POLYGONS, sizeof(struct Polygon));
	g->texCache = calloc(1, sizeof(struct TexCache));
	if (g->texCache) {
		g->texCache->pool = malloc(TEX_POOL * sizeof(uint32_t));
		g->texCache->vram = malloc(SIZE_VRAM);
	}
	if (!g->polys[0] || !g->polys[1] || !g->thread || !g->geo || !g->lastPolys || !g->texCache || !g->texCache->pool || !g->texCache->vram) {
		gpu3dDestroy(g);
		return NULL;
	}
	const char* env = getenv("NDS_3D_THREAD");
	g->thread->enabled = !env || atoi(env) != 0;
	const char* geo = getenv("NDS_GEOMETRY_THREAD");
	g->geo->enabled = !geo || atoi(geo) != 0;
	const char* bands = getenv("NDS_3D_BANDS");
	int const cpus = ndsCpus();
	struct RenderThread* t = g->thread;
	t->base = bands ? atoi(bands) : cpus >= 8 ? 4 : cpus >= 6 ? 3 : 2;
	t->base = t->base < 1 ? 1 : t->base > MAX_BANDS ? MAX_BANDS : t->base;
	t->bands = bands || cpus < 4 || t->base >= 4 ? t->base : 4;
	// The first try, made early on, waits no longer after it for keeping base.
	t->untilTry = TRY_FIRST;
	t->tryEvery = TRY_EVERY / 2;
	atomic_init(&t->drawers, t->base);
	return g;
}

void gpu3dDestroy(struct Gpu3D* g) {
	if (!g) {
		return;
	}
	struct RenderThread* t = g->thread;
	// A frame may still be rendering, with the helpers' bands.
	if (t && t->started) {
		pthread_mutex_lock(&t->mutex);
		while (t->pending) {
			pthread_cond_wait(&t->cond, &t->mutex);
		}
		pthread_mutex_unlock(&t->mutex);
	}
	if (t && t->helpers) {
		pthread_mutex_lock(&t->bandMutex);
		atomic_store(&t->stop, true);
		atomic_fetch_add(&t->generation, 16);
		for (int i = 1; i <= t->helpers; ++i) {
			pthread_cond_signal(&t->bandCond[i]);
		}
		pthread_mutex_unlock(&t->bandMutex);
		for (int i = 0; i < t->helpers; ++i) {
			pthread_join(t->helper[i], NULL);
		}
		pthread_mutex_destroy(&t->bandMutex);
		for (int i = 1; i <= t->helpers; ++i) {
			pthread_cond_destroy(&t->bandCond[i]);
		}
	}
	if (t && t->started) {
		pthread_mutex_lock(&t->mutex);
		t->quit = true;
		pthread_cond_broadcast(&t->cond);
		pthread_mutex_unlock(&t->mutex);
		pthread_join(t->thread, NULL);
		pthread_mutex_destroy(&t->mutex);
		pthread_cond_destroy(&t->cond);
		pthread_cond_destroy(&t->lineCond);
	}
	free(t);
	struct GeometryThread* geo = g->geo;
	if (geo && geo->started) {
		pthread_mutex_lock(&geo->mutex);
		atomic_store(&geo->quit, true);
		pthread_cond_broadcast(&geo->cond);
		pthread_mutex_unlock(&geo->mutex);
		pthread_join(geo->thread, NULL);
	}
	free(geo);
	if (g->texCache) {
		free(g->texCache->pool);
		free(g->texCache->vram);
	}
	free(g->texCache);
	free(g->lastPolys);
	free(g->polys[0]);
	free(g->polys[1]);
	free(g);
}

static void identity(int32_t* m) {
	memset(m, 0, 16 * sizeof(int32_t));
	m[0] = m[5] = m[10] = m[15] = 1 << 12;
}

// out = a * b, 20.12 fixed point.
static void multiply(int32_t* out, const int32_t* a, const int32_t* b) {
	int32_t r[16];
#if defined(__aarch64__) || (defined(__arm__) && defined(__ARM_NEON))
	// A row at a time: b's rows, two lanes each half, times a's entries, into 64-bit sums.
	int32x2_t const b0 = vld1_s32(b), b1 = vld1_s32(b + 2), b2 = vld1_s32(b + 4), b3 = vld1_s32(b + 6);
	int32x2_t const b4 = vld1_s32(b + 8), b5 = vld1_s32(b + 10), b6 = vld1_s32(b + 12), b7 = vld1_s32(b + 14);
	for (int i = 0; i < 4; ++i) {
		int32x4_t const row = vld1q_s32(a + i * 4);
		int32x2_t const a01 = vget_low_s32(row), a23 = vget_high_s32(row);
		int64x2_t lo = vmull_lane_s32(b0, a01, 0), hi = vmull_lane_s32(b1, a01, 0);
		lo = vmlal_lane_s32(lo, b2, a01, 1);
		hi = vmlal_lane_s32(hi, b3, a01, 1);
		lo = vmlal_lane_s32(lo, b4, a23, 0);
		hi = vmlal_lane_s32(hi, b5, a23, 0);
		lo = vmlal_lane_s32(lo, b6, a23, 1);
		hi = vmlal_lane_s32(hi, b7, a23, 1);
		vst1q_s32(r + i * 4, vcombine_s32(vshrn_n_s64(lo, 12), vshrn_n_s64(hi, 12)));
	}
#else
	for (int i = 0; i < 4; ++i) {
		for (int j = 0; j < 4; ++j) {
			int64_t sum = 0;
			for (int k = 0; k < 4; ++k) {
				sum += (int64_t) a[i * 4 + k] * b[k * 4 + j];
			}
			r[i * 4 + j] = (int32_t) (sum >> 12);
		}
	}
#endif
	memcpy(out, r, sizeof(r));
}

// ClipMatrix = PositionMatrix * ProjectionMatrix ("CLIPMTX_RESULT").
// The clip matrix is worked out when next used after a change of either matrix.
static const int32_t* clipMatrix(struct Matrices* mx) {
	if (mx->clipDirty) {
		multiply(mx->clip, mx->position, mx->projection);
		mx->clipDirty = false;
	}
	return mx->clip;
}

void gpu3dReset(struct NDS* nds) {
	struct Gpu3D* g = nds->gpu3d;
	gpu3dSync(nds);
	gpu3dSyncGeometry(nds);
	struct Polygon* p0 = g->polys[0];
	struct Polygon* p1 = g->polys[1];
	struct RenderThread* thread = g->thread;
	struct GeometryThread* geo = g->geo;
	struct Polygon* last = g->lastPolys;
	struct TexCache* texCache = g->texCache;
	texCache->count = 0;
	texCache->used = 0;
	memset(texCache->slots, 0, sizeof(texCache->slots));
	memset(texCache->vramHeld, 0, sizeof(texCache->vramHeld));
	memset(g, 0, sizeof(*g));
	g->texCache = texCache;
	g->polys[0] = p0;
	g->polys[1] = p1;
	g->thread = thread;
	g->geo = geo;
	g->lastPolys = last;
	geo->safeVertices = 0;
	identity(g->m.projection);
	identity(g->m.position);
	identity(g->m.vector);
	identity(g->m.texture);
	g->m.clipDirty = true;
	g->clearDepth = 0x7FFF;
	g->viewport = 0xBFFF0000;
}

// Parameters per command ("DS 3D I/O Map").
// Per command, one more than its parameter count; 0 for a byte that is no command.
static const uint8_t commandWords[256] = {
	[0x10] = 2, [0x11] = 1, [0x12] = 2, [0x13] = 2, [0x14] = 2, [0x15] = 1, [0x16] = 17, [0x17] = 13,
	[0x18] = 17, [0x19] = 13, [0x1A] = 10, [0x1B] = 4, [0x1C] = 4,
	[0x20] = 2, [0x21] = 2, [0x22] = 2, [0x23] = 3, [0x24] = 2, [0x25] = 2, [0x26] = 2, [0x27] = 2,
	[0x28] = 2, [0x29] = 2, [0x2A] = 2, [0x2B] = 2,
	[0x30] = 2, [0x31] = 2, [0x32] = 2, [0x33] = 2, [0x34] = 33,
	[0x40] = 2, [0x41] = 1, [0x50] = 2, [0x60] = 2, [0x70] = 4, [0x71] = 3, [0x72] = 2,
};

static int paramCount(uint8_t cmd) {
	return commandWords[cmd] ? commandWords[cmd] - 1 : 0;
}

// The commands the hardware knows; others are ignored and take no parameters ("Invalid GX
// commands").
static bool validCommand(uint8_t cmd) {
	return commandWords[cmd] != 0;
}

static int32_t sign10(uint32_t v) {
	return (int32_t) (v << 22) >> 22;
}

static int32_t sign16(uint32_t v) {
	return (int16_t) v;
}

// The 5-bit to 6-bit expansion: X=X*2+(X+31)/32 ("DS 3D Polygon Attributes", COLOR).
static int32_t expand(uint32_t c) {
	return (int32_t) (c * 2 + (c + 31) / 32);
}

static void setColor(struct Gpu3D* g, uint32_t c) {
	g->colorR = expand(c & 0x1F);
	g->colorG = expand((c >> 5) & 0x1F);
	g->colorB = expand((c >> 10) & 0x1F);
}

static void addPolygon(struct NDS* nds, struct Vertex* in, int count);

// Texture coordinate modes 2 and 3: ( x y z 1.0 ) times the texture matrix's two left columns, with
// S and T in the bottom row ("DS 3D Texture Coordinates"). x, y, z have 12 fraction bits; the
// result keeps 4.
static void texCoordTransform(struct Gpu3D* g, int32_t x, int32_t y, int32_t z) {
	const int32_t* m = g->m.texture;
	int64_t s = ((int64_t) x * m[0] + (int64_t) y * m[4] + (int64_t) z * m[8]) >> 24;
	int64_t t = ((int64_t) x * m[1] + (int64_t) y * m[5] + (int64_t) z * m[9]) >> 24;
	g->texS = (int16_t) (s + g->rawS);
	g->texT = (int16_t) (t + g->rawT);
}

static void vertex(struct NDS* nds, int32_t x, int32_t y, int32_t z) {
	struct Gpu3D* g = nds->gpu3d;
	g->vx = x;
	g->vy = y;
	g->vz = z;
	if ((g->texParam >> 30) == 3) {
		texCoordTransform(g, x, y, z);
	}
	// ( x y z 1.0 ) times the clip matrix.
	const int32_t* m = clipMatrix(&g->m);
	struct Vertex v;
#if defined(__aarch64__) || (defined(__arm__) && defined(__ARM_NEON))
	int64x2_t xy = vshll_n_s32(vld1_s32(m + 12), 12), zw = vshll_n_s32(vld1_s32(m + 14), 12);
	xy = vmlal_n_s32(xy, vld1_s32(m), x);
	zw = vmlal_n_s32(zw, vld1_s32(m + 2), x);
	xy = vmlal_n_s32(xy, vld1_s32(m + 4), y);
	zw = vmlal_n_s32(zw, vld1_s32(m + 6), y);
	xy = vmlal_n_s32(xy, vld1_s32(m + 8), z);
	zw = vmlal_n_s32(zw, vld1_s32(m + 10), z);
	int32x4_t const clip = vcombine_s32(vshrn_n_s64(xy, 12), vshrn_n_s64(zw, 12));
	v.x = vgetq_lane_s32(clip, 0);
	v.y = vgetq_lane_s32(clip, 1);
	v.z = vgetq_lane_s32(clip, 2);
	v.w = vgetq_lane_s32(clip, 3);
#else
	v.x = (int32_t) (((int64_t) x * m[0] + (int64_t) y * m[4] + (int64_t) z * m[8] + ((int64_t) m[12] << 12)) >> 12);
	v.y = (int32_t) (((int64_t) x * m[1] + (int64_t) y * m[5] + (int64_t) z * m[9] + ((int64_t) m[13] << 12)) >> 12);
	v.z = (int32_t) (((int64_t) x * m[2] + (int64_t) y * m[6] + (int64_t) z * m[10] + ((int64_t) m[14] << 12)) >> 12);
	v.w = (int32_t) (((int64_t) x * m[3] + (int64_t) y * m[7] + (int64_t) z * m[11] + ((int64_t) m[15] << 12)) >> 12);
#endif
	v.r = g->colorR;
	v.g = g->colorG;
	v.b = g->colorB;
	v.s = g->texS;
	v.t = g->texT;
	v.sx = v.sy = 0;
	v.depth = 0;
	// Separate triangles and quads, triangle strips (every second one turned round) and quad strips.
	g->strip[g->stripCount++] = v;
	switch (g->primitive) {
	case 0:
		if (g->stripCount == 3) {
			addPolygon(nds, g->strip, 3);
			g->stripCount = 0;
		}
		break;
	case 1:
		if (g->stripCount == 4) {
			addPolygon(nds, g->strip, 4);
			g->stripCount = 0;
		}
		break;
	case 2:
		if (g->stripCount == 3) {
			if (g->stripOdd) {
				struct Vertex t[3] = { g->strip[1], g->strip[0], g->strip[2] };
				addPolygon(nds, t, 3);
			} else {
				addPolygon(nds, g->strip, 3);
			}
			g->stripOdd = !g->stripOdd;
			g->strip[0] = g->strip[1];
			g->strip[1] = g->strip[2];
			g->stripCount = 2;
		}
		break;
	case 3:
		if (g->stripCount == 4) {
			struct Vertex q[4] = { g->strip[0], g->strip[1], g->strip[3], g->strip[2] };
			addPolygon(nds, q, 4);
			g->strip[0] = g->strip[2];
			g->strip[1] = g->strip[3];
			g->stripCount = 2;
		}
		break;
	}
}

// n / d and n / 31, truncated as C's integer division. A 32-bit host has no 64-bit divide and calls
// a slow one, so there the quotient comes another way where that gives the same integer: by 31 in 32
// bits when n fits, and otherwise from doubles while |n| < 2^53, where the double quotient's rounding
// error (under |n/d| / 2^53) is below 1/|d|, the least gap between n/d and an integer it isn't.
#if UINTPTR_MAX <= 0xFFFFFFFFu
static inline double exactDouble(int64_t v) {
	return (double) (int32_t) (v >> 32) * 4294967296.0 + (double) (uint32_t) v;
}

static inline bool under53(int64_t v) {
	return v > -(INT64_C(1) << 53) && v < (INT64_C(1) << 53);
}
#endif

static inline int64_t quotient64(int64_t n, int64_t d) {
#if UINTPTR_MAX <= 0xFFFFFFFFu
	if (under53(n) && under53(d)) {
		double const q = exactDouble(n) / exactDouble(d);
		if (q > -2147483648.0 && q < 2147483648.0) {
			return (int32_t) q;
		}
	}
#endif
	return n / d;
}

static inline int64_t by31(int64_t n) {
#if UINTPTR_MAX <= 0xFFFFFFFFu
	if (n == (int32_t) n) {
		return (int32_t) n / 31;
	}
#endif
	return n / 31;
}

static int32_t component(const struct Vertex* v, int c) {
	return c == 0 ? v->x : c == 1 ? v->y : v->z;
}

static struct Vertex lerpVertex(const struct Vertex* a, const struct Vertex* b, int64_t num, int64_t den) {
	struct Vertex o;
#define L(f) o.f = (int32_t) (a->f + (den ? quotient64(((int64_t) b->f - a->f) * num, den) : 0))
	L(x);
	L(y);
	L(z);
	L(w);
	L(r);
	L(g);
	L(b);
	L(s);
	L(t);
#undef L
	o.sx = o.sy = 0;
	o.depth = 0;
	return o;
}

// Clips a polygon to one side of the view volume: component c against +w or -w.
static int clipPlane(const struct Vertex* in, int n, struct Vertex* out, int c, int sign) {
	int count = 0;
	for (int i = 0; i < n && count < 10; ++i) {
		const struct Vertex* a = &in[i];
		const struct Vertex* b = &in[(i + 1) % n];
		int64_t da = (int64_t) a->w - sign * (int64_t) component(a, c);
		int64_t db = (int64_t) b->w - sign * (int64_t) component(b, c);
		bool insideA = da >= 0, insideB = db >= 0;
		if (insideA) {
			out[count++] = *a;
		}
		if (insideA != insideB && count < 10) {
			out[count++] = lerpVertex(a, b, da, da - db);
		}
	}
	return count;
}

static unsigned debugCommands, debugVertices, debugCulled, debugFar, debugClipped, debugSwaps;

// Signed 128-bit sums and products for the facing test: __int128 where the compiler has it, else two
// 64-bit halves (32-bit hosts), which give the same low 128 bits.
#if defined(__SIZEOF_INT128__)
typedef __int128 Wide;

static inline Wide wideOf(int64_t v) {
	return v;
}

static inline Wide wideAdd(Wide a, Wide b) {
	return a + b;
}

static inline Wide wideSub(Wide a, Wide b) {
	return a - b;
}

static inline Wide wideMul(Wide a, Wide b) {
	return a * b;
}

static inline int wideSign(Wide a) {
	return (a > 0) - (a < 0);
}
#else
typedef struct {
	uint64_t lo, hi;
} Wide;

static inline Wide wideOf(int64_t v) {
	return (Wide) { (uint64_t) v, v < 0 ? ~(uint64_t) 0 : 0 };
}

static inline Wide wideAdd(Wide a, Wide b) {
	Wide r = { a.lo + b.lo, a.hi + b.hi };
	r.hi += r.lo < a.lo;
	return r;
}

static inline Wide wideSub(Wide a, Wide b) {
	Wide r = { a.lo - b.lo, a.hi - b.hi };
	r.hi -= a.lo < b.lo;
	return r;
}

// The low halves' whole product from 32-bit pieces, then the cross terms' low 64 bits on top.
static inline Wide wideMul(Wide a, Wide b) {
	uint64_t const a0 = (uint32_t) a.lo, a1 = a.lo >> 32, b0 = (uint32_t) b.lo, b1 = b.lo >> 32;
	uint64_t const p00 = a0 * b0, p01 = a0 * b1, p10 = a1 * b0, p11 = a1 * b1;
	uint64_t const mid = (p00 >> 32) + (uint32_t) p01 + (uint32_t) p10;
	Wide r = { mid << 32 | (uint32_t) p00, p11 + (p01 >> 32) + (p10 >> 32) + (mid >> 32) };
	r.hi += a.lo * b.hi + a.hi * b.lo;
	return r;
}

static inline int wideSign(Wide a) {
	return (int64_t) a.hi < 0 ? -1 : (a.hi | a.lo) != 0;
}

// The nearest double, from the halves (a 32-bit host converts 64-bit integers in a library call).
static inline double roundedDouble(int64_t v) {
	return (double) (int32_t) (v >> 32) * 4294967296.0 + (double) (uint32_t) v;
}
#endif

// The sign of the determinant of the first three vertices' clip coordinates (x, y, w): that of the
// screen area for w > 0, without dividing.
static int facing(const struct Vertex* in) {
#if !defined(__SIZEOF_INT128__)
	// Without 128-bit integers, doubles settle it unless it is near 0. The cofactors of the first
	// row are exact in 64 bits; each rounds once to a double, and each product and sum once more,
	// which puts the sum under 5 * 2^-53 of the sum of the terms' sizes from the exact one.
	int64_t const m0 = (int64_t) in[1].y * in[2].w - (int64_t) in[1].w * in[2].y;
	int64_t const m1 = (int64_t) in[1].w * in[2].x - (int64_t) in[1].x * in[2].w;
	int64_t const m2 = (int64_t) in[1].x * in[2].y - (int64_t) in[1].y * in[2].x;
	double const q0 = in[0].x * roundedDouble(m0), q1 = in[0].y * roundedDouble(m1), q2 = in[0].w * roundedDouble(m2);
	double const sum = q0 + q1 + q2, size = (q0 < 0 ? -q0 : q0) + (q1 < 0 ? -q1 : q1) + (q2 < 0 ? -q2 : q2);
	if (sum > size * 0x1p-50) {
		return 1;
	}
	if (sum < -size * 0x1p-50) {
		return -1;
	}
#endif
	Wide const ax = wideOf((int64_t) in[1].x - in[0].x), ay = wideOf((int64_t) in[1].y - in[0].y), aw = wideOf((int64_t) in[1].w - in[0].w);
	Wide const bx = wideOf((int64_t) in[2].x - in[0].x), by = wideOf((int64_t) in[2].y - in[0].y), bw = wideOf((int64_t) in[2].w - in[0].w);
	Wide const cx = wideSub(wideMul(ay, bw), wideMul(aw, by)), cy = wideSub(wideMul(aw, bx), wideMul(ax, bw)), cw = wideSub(wideMul(ax, by), wideMul(ay, bx));
	return wideSign(wideAdd(wideAdd(wideMul(cx, wideOf(in[0].x)), wideMul(cy, wideOf(in[0].y))), wideMul(cw, wideOf(in[0].w))));
}

static void addPolygon(struct NDS* nds, struct Vertex* in, int count) {
	struct Gpu3D* g = nds->gpu3d;
	int const buf = g->geometry;
	uint32_t const attr = g->polyAttr;
	// Facing: anticlockwise on screen (Y up) is the front ("DS 3D Polygon Definitions by
	// Vertices").
	int const sign = facing(in);
	bool front = sign > 0;
	// Line segments (a vertex twice) have no sides and always render.
	if (sign != 0 && !(front ? (attr & 0x80) : (attr & 0x40))) {
		debugCulled++;
		return;
	}
	// Far-plane intersecting polygons are hidden unless asked for.
	if (!(attr & 0x1000)) {
		for (int i = 0; i < count; ++i) {
			if (in[i].z > in[i].w) {
				debugFar++;
				return;
			}
		}
	}
	struct Vertex a[10], b[10];
	memcpy(a, in, (size_t) count * sizeof(struct Vertex));
	int n = count;
	// Clipping leaves a polygon inside the view volume as it is: most are.
	bool inside = true;
	for (int i = 0; i < count; ++i) {
		int64_t const w = in[i].w;
		inside &= -w <= in[i].x && in[i].x <= w && -w <= in[i].y && in[i].y <= w && -w <= in[i].z && in[i].z <= w;
	}
	for (int c = 0; c < 3 && n && !inside; ++c) {
		n = clipPlane(a, n, b, c, 1);
		n = clipPlane(b, n, a, c, -1);
	}
	if (n < 3) {
		debugClipped++;
		return;
	}
	if (g->polyCount[buf] >= MAX_POLYGONS || g->vertexCount[buf] + n > MAX_VERTICES) {
		g->ramOverflow = true;
		return;
	}
	struct Polygon* p = &g->polys[buf][g->polyCount[buf]++];
	g->vertexCount[buf] += n;
	p->count = n;
	p->attr = attr;
	p->texParam = g->texParam;
	p->palette = g->palette;
	p->front = front;
	p->wBuffer = g->wBuffer[buf];
	unsigned const alpha = (attr >> 16) & 0x1F;
	unsigned const format = (g->texParam >> 26) & 7;
	p->translucent = (alpha > 0 && alpha < 31) || format == 1 || format == 6;
	// The viewport ("Notes on VTX commands"); its Y counts up from the bottom.
	int const x1 = g->viewport & 0xFF, y1 = (g->viewport >> 8) & 0xFF;
	int const x2 = (g->viewport >> 16) & 0xFF, y2 = (g->viewport >> 24) & 0xFF;
	int const width = x2 - x1 + 1, height = y2 - y1 + 1;
	p->minY = 192;
	p->maxY = -1;
	for (int i = 0; i < n; ++i) {
		struct Vertex* v = &a[i];
		int64_t w = v->w ? v->w : 1;
		v->sx = (int32_t) (quotient64((int64_t) (v->x + w) * width, 2 * w) + x1);
		v->sy = 191 - (int32_t) (quotient64((int64_t) (v->y + w) * height, 2 * w) + y1);
		int64_t depth;
		if (p->wBuffer) {
			depth = w;
		} else {
			// z/w from -1..1 to 0..FFFFFFh, the range CLEAR_DEPTH expands to.
			depth = (quotient64((int64_t) v->z << 14, w) + 0x3FFF) << 9;
		}
		v->depth = (uint32_t) (depth < 0 ? 0 : depth > 0xFFFFFF ? 0xFFFFFF : depth);
		if (v->sy < p->minY) {
			p->minY = v->sy;
		}
		if (v->sy > p->maxY) {
			p->maxY = v->sy;
		}
		p->v[i] = *v;
	}
}

// The NORMAL command's lighting ("Internal Operation on Normal Command").
static void lighting(struct Gpu3D* g) {
	uint32_t const da = g->difAmb, se = g->speEmi;
	int32_t const dif[3] = { (int32_t) (da & 0x1F), (int32_t) ((da >> 5) & 0x1F), (int32_t) ((da >> 10) & 0x1F) };
	int32_t const amb[3] = { (int32_t) ((da >> 16) & 0x1F), (int32_t) ((da >> 21) & 0x1F), (int32_t) ((da >> 26) & 0x1F) };
	int32_t const spe[3] = { (int32_t) (se & 0x1F), (int32_t) ((se >> 5) & 0x1F), (int32_t) ((se >> 10) & 0x1F) };
	int32_t const emi[3] = { (int32_t) ((se >> 16) & 0x1F), (int32_t) ((se >> 21) & 0x1F), (int32_t) ((se >> 26) & 0x1F) };
	// Colors with 12 fraction bits, after products with the 5-bit light colors scaled back by 31.
	int64_t out[3] = { (int64_t) emi[0] << 12, (int64_t) emi[1] << 12, (int64_t) emi[2] << 12 };
	for (int i = 0; i < 4; ++i) {
		if (!(g->polyAttr & (1u << i))) {
			continue;
		}
		int32_t const lc[3] = { g->lightColor[i] & 0x1F, (g->lightColor[i] >> 5) & 0x1F, (g->lightColor[i] >> 10) & 0x1F };
		int64_t d = -((int64_t) g->lightVec[i][0] * g->normal[0] + (int64_t) g->lightVec[i][1] * g->normal[1] + (int64_t) g->lightVec[i][2] * g->normal[2]) >> 12;
		int64_t diffuse = d < 0 ? 0 : d > 0x1000 ? 0x1000 : d;
		int64_t h = -((int64_t) g->halfVec[i][0] * g->normal[0] + (int64_t) g->halfVec[i][1] * g->normal[1] + (int64_t) g->halfVec[i][2] * g->normal[2]) >> 12;
		if (h < 0) {
			h = 0;
		}
		int64_t shine = (h * h) >> 12;
		if (shine > 0x1000) {
			shine = 0x1000;
		}
		if (se & 0x8000) {
			// The table: entries 0..127 for 0..1.0, 8-bit fractions.
			shine = (int64_t) g->shininess[(shine >> 5) > 127 ? 127 : (shine >> 5)] << 4;
		}
		for (int c = 0; c < 3; ++c) {
			out[c] += by31(spe[c] * lc[c] * shine);
			out[c] += by31(dif[c] * lc[c] * diffuse);
			out[c] += by31((int64_t) amb[c] * lc[c] << 12);
		}
	}
	int32_t* dst[3] = { &g->colorR, &g->colorG, &g->colorB };
	for (int c = 0; c < 3; ++c) {
		int64_t v = out[c] >> 12;
		*dst[c] = expand((uint32_t) (v > 31 ? 31 : v));
	}
}

static void matrixCommand(struct Matrices* mx, uint8_t cmd, const uint32_t* p) {
	int32_t m[16];
	identity(m);
	switch (cmd) {
	case 0x16:
	case 0x18:
		for (int i = 0; i < 16; ++i) {
			m[i] = (int32_t) p[i];
		}
		break;
	case 0x17:
	case 0x19:
		for (int r = 0; r < 4; ++r) {
			for (int c = 0; c < 3; ++c) {
				m[r * 4 + c] = (int32_t) p[r * 3 + c];
			}
		}
		break;
	case 0x1A:
		for (int r = 0; r < 3; ++r) {
			for (int c = 0; c < 3; ++c) {
				m[r * 4 + c] = (int32_t) p[r * 3 + c];
			}
		}
		break;
	case 0x1B:
		m[0] = (int32_t) p[0];
		m[5] = (int32_t) p[1];
		m[10] = (int32_t) p[2];
		break;
	case 0x1C:
		m[12] = (int32_t) p[0];
		m[13] = (int32_t) p[1];
		m[14] = (int32_t) p[2];
		break;
	}
	bool const load = cmd == 0x16 || cmd == 0x17;
	// Mode 2 sets position and vector matrices together, except MTX_SCALE ("MTX_MODE").
	int32_t* targets[2] = { NULL, NULL };
	switch (mx->mode) {
	case 0:
		targets[0] = mx->projection;
		break;
	case 1:
		targets[0] = mx->position;
		break;
	case 2:
		targets[0] = mx->position;
		if (cmd != 0x1B) {
			targets[1] = mx->vector;
		}
		break;
	case 3:
		targets[0] = mx->texture;
		break;
	}
	for (int i = 0; i < 2; ++i) {
		if (!targets[i]) {
			continue;
		}
		if (load) {
			memcpy(targets[i], m, sizeof(m));
		} else {
			multiply(targets[i], m, targets[i]);
		}
	}
	if (mx->mode < 3) {
		mx->clipDirty = true;
	}
}

// The stack commands: in mode 1 they act on both position and vector stacks, as in mode 2.
static void stackCommand(struct Matrices* mx, uint8_t cmd, uint32_t param) {
	int const mode = mx->mode;
	if (mode == 0 || mode == 3) {
		int32_t* current = mode == 0 ? mx->projection : mx->texture;
		int32_t* stack = mode == 0 ? mx->projStack : mx->texStack;
		int* sp = mode == 0 ? &mx->projSp : &mx->texSp;
		switch (cmd) {
		case 0x11:
			if (mode == 0 && *sp > 0) {
				mx->stackError = true;
			}
			memcpy(stack, current, 16 * sizeof(int32_t));
			*sp = (*sp + 1) & 1;
			break;
		case 0x12:
			*sp = (*sp - 1) & 1;
			memcpy(current, stack, 16 * sizeof(int32_t));
			break;
		case 0x13:
			memcpy(stack, current, 16 * sizeof(int32_t));
			break;
		case 0x14:
			memcpy(current, stack, 16 * sizeof(int32_t));
			break;
		}
		if (mode == 0) {
			mx->clipDirty = true;
		}
		return;
	}
	switch (cmd) {
	case 0x11:
		if (mx->posSp >= 31) {
			mx->stackError = true;
		}
		memcpy(mx->posStack[mx->posSp & 31], mx->position, sizeof(mx->position));
		memcpy(mx->vecStack[mx->posSp & 31], mx->vector, sizeof(mx->vector));
		mx->posSp = (mx->posSp + 1) & 63;
		break;
	case 0x12: {
		int offset = (int32_t) (param << 26) >> 26;
		mx->posSp = (mx->posSp - offset) & 63;
		if (mx->posSp >= 31) {
			mx->stackError = true;
		}
		memcpy(mx->position, mx->posStack[mx->posSp & 31], sizeof(mx->position));
		memcpy(mx->vector, mx->vecStack[mx->posSp & 31], sizeof(mx->vector));
		break;
	}
	case 0x13:
	case 0x14: {
		int at = (int) (param & 31);
		if (at == 31) {
			mx->stackError = true;
		}
		if (cmd == 0x13) {
			memcpy(mx->posStack[at], mx->position, sizeof(mx->position));
			memcpy(mx->vecStack[at], mx->vector, sizeof(mx->vector));
		} else {
			memcpy(mx->position, mx->posStack[at], sizeof(mx->position));
			memcpy(mx->vector, mx->vecStack[at], sizeof(mx->vector));
		}
		break;
	}
	}
	mx->clipDirty = true;
}

static int32_t clipComponent(const int32_t* m, int i, int32_t x, int32_t y, int32_t z) {
	return (int32_t) (((int64_t) x * m[i] + (int64_t) y * m[4 + i] + (int64_t) z * m[8 + i] + ((int64_t) m[12 + i] << 12)) >> 12);
}

static void boxTest(struct Matrices* mx, const uint32_t* p) {
	int32_t const x = sign16(p[0]), y = sign16(p[0] >> 16), z = sign16(p[1]);
	int32_t const w = sign16(p[1] >> 16), h = sign16(p[2]), d = sign16(p[2] >> 16);
	int32_t corners[8][3];
	for (int i = 0; i < 8; ++i) {
		corners[i][0] = x + ((i & 1) ? w : 0);
		corners[i][1] = y + ((i & 2) ? h : 0);
		corners[i][2] = z + ((i & 4) ? d : 0);
	}
	static const int faces[6][4] = { { 0, 1, 3, 2 }, { 4, 5, 7, 6 }, { 0, 1, 5, 4 }, { 2, 3, 7, 6 }, { 0, 2, 6, 4 }, { 1, 3, 7, 5 } };
	bool inside = false;
	for (int f = 0; f < 6 && !inside; ++f) {
		struct Vertex a[10], b[10];
		memset(a, 0, sizeof(a));
		for (int k = 0; k < 4; ++k) {
			const int32_t* c = corners[faces[f][k]];
			a[k].x = clipComponent(clipMatrix(mx), 0, c[0], c[1], c[2]);
			a[k].y = clipComponent(clipMatrix(mx), 1, c[0], c[1], c[2]);
			a[k].z = clipComponent(clipMatrix(mx), 2, c[0], c[1], c[2]);
			a[k].w = clipComponent(clipMatrix(mx), 3, c[0], c[1], c[2]);
		}
		int n = 4;
		for (int c = 0; c < 3 && n; ++c) {
			n = clipPlane(a, n, b, c, 1);
			n = clipPlane(b, n, a, c, -1);
		}
		inside = n > 0;
	}
	mx->boxInside = inside;
}

// The matrix engine's part of a command: the matrix and stack commands, the tests, and GXSTAT's
// acknowledgement of the stack error.
static void matrixRun(struct Matrices* mx, uint8_t cmd, const uint32_t* p) {
	switch (cmd) {
	case 0x10:
		mx->mode = p[0] & 3;
		break;
	case 0x11:
	case 0x12:
	case 0x13:
	case 0x14:
		stackCommand(mx, cmd, p[0]);
		break;
	case 0x15:
		switch (mx->mode) {
		case 0:
			identity(mx->projection);
			break;
		case 1:
			identity(mx->position);
			break;
		case 2:
			identity(mx->position);
			identity(mx->vector);
			break;
		case 3:
			identity(mx->texture);
			break;
		}
		if (mx->mode < 3) {
			mx->clipDirty = true;
		}
		break;
	case 0x16:
	case 0x17:
	case 0x18:
	case 0x19:
	case 0x1A:
	case 0x1B:
	case 0x1C:
		matrixCommand(mx, cmd, p);
		break;
	case 0x70:
		boxTest(mx, p);
		break;
	case 0x71: {
		int32_t const x = sign16(p[0]), y = sign16(p[0] >> 16), z = sign16(p[1]);
		for (int i = 0; i < 4; ++i) {
			mx->posResult[i] = clipComponent(clipMatrix(mx), i, x, y, z);
		}
		break;
	}
	case 0x72: {
		int32_t const v[3] = { sign10(p[0]) << 3, sign10(p[0] >> 10) << 3, sign10(p[0] >> 20) << 3 };
		const int32_t* m = mx->vector;
		for (int i = 0; i < 3; ++i) {
			int32_t r = (int32_t) (((int64_t) v[0] * m[i] + (int64_t) v[1] * m[4 + i] + (int64_t) v[2] * m[8 + i]) >> 12);
			// A 4-bit sign and 12-bit fraction.
			mx->vecResult[i] = (int16_t) ((int16_t) (r << 4) >> 4);
		}
		break;
	}
	case ACK_STACK_ERROR:
		mx->stackError = false;
		mx->projSp = 0;
		mx->texSp = 0;
		break;
	}
}

// Runs one command with its parameters.
static void execute(struct NDS* nds, uint8_t cmd, const uint32_t* p) {
	struct Gpu3D* g = nds->gpu3d;
	debugCommands++;
	if (cmd >= 0x23 && cmd <= 0x28) {
		debugVertices++;
	}
	if (cmd == 0x50) {
		debugSwaps++;
	}
	switch (cmd) {
	case 0x10:
	case 0x11:
	case 0x12:
	case 0x13:
	case 0x14:
	case 0x15:
	case 0x16:
	case 0x17:
	case 0x18:
	case 0x19:
	case 0x1A:
	case 0x1B:
	case 0x1C:
	case 0x70:
	case 0x72:
	case ACK_STACK_ERROR:
		matrixRun(&g->m, cmd, p);
		break;
	case 0x20:
		setColor(g, p[0]);
		break;
	case 0x21: {
		// 9 fraction bits, kept with 12.
		int32_t const n[3] = { sign10(p[0]) << 3, sign10(p[0] >> 10) << 3, sign10(p[0] >> 20) << 3 };
		if ((g->texParam >> 30) == 2) {
			texCoordTransform(g, n[0], n[1], n[2]);
		}
		const int32_t* m = g->m.vector;
		for (int i = 0; i < 3; ++i) {
			g->normal[i] = (int32_t) (((int64_t) n[0] * m[i] + (int64_t) n[1] * m[4 + i] + (int64_t) n[2] * m[8 + i]) >> 12);
		}
		lighting(g);
		break;
	}
	case 0x22:
		g->rawS = sign16(p[0]);
		g->rawT = sign16(p[0] >> 16);
		if ((g->texParam >> 30) == 1) {
			// ( S T 1/16 1/16 ) times the texture matrix.
			const int32_t* m = g->m.texture;
			int64_t s = ((int64_t) g->rawS * m[0] + (int64_t) g->rawT * m[4] + (int64_t) m[8] + (int64_t) m[12]) >> 12;
			int64_t t = ((int64_t) g->rawS * m[1] + (int64_t) g->rawT * m[5] + (int64_t) m[9] + (int64_t) m[13]) >> 12;
			g->texS = (int16_t) s;
			g->texT = (int16_t) t;
		} else {
			g->texS = g->rawS;
			g->texT = g->rawT;
		}
		break;
	case 0x23:
		vertex(nds, sign16(p[0]), sign16(p[0] >> 16), sign16(p[1]));
		break;
	case 0x24:
		vertex(nds, sign10(p[0]) << 6, sign10(p[0] >> 10) << 6, sign10(p[0] >> 20) << 6);
		break;
	case 0x25:
		vertex(nds, sign16(p[0]), sign16(p[0] >> 16), g->vz);
		break;
	case 0x26:
		vertex(nds, sign16(p[0]), g->vy, sign16(p[0] >> 16));
		break;
	case 0x27:
		vertex(nds, g->vx, sign16(p[0]), sign16(p[0] >> 16));
		break;
	case 0x28:
		// VTX_DIFF's 10-bit differences are 12-bit fractions already (+/-0.125).
		vertex(nds, (int16_t) (g->vx + sign10(p[0])), (int16_t) (g->vy + sign10(p[0] >> 10)), (int16_t) (g->vz + sign10(p[0] >> 20)));
		break;
	case 0x29:
		g->polyAttrPending = p[0];
		break;
	case 0x2A:
		g->texParam = p[0];
		break;
	case 0x2B:
		g->palette = p[0] & 0x1FFF;
		break;
	case 0x30:
		g->difAmb = p[0];
		if (p[0] & 0x8000) {
			setColor(g, p[0]);
		}
		break;
	case 0x31:
		g->speEmi = p[0];
		break;
	case 0x32: {
		int const light = (int) (p[0] >> 30);
		int32_t const l[3] = { sign10(p[0]) << 3, sign10(p[0] >> 10) << 3, sign10(p[0] >> 20) << 3 };
		const int32_t* m = g->m.vector;
		for (int i = 0; i < 3; ++i) {
			g->lightVec[light][i] = (int32_t) (((int64_t) l[0] * m[i] + (int64_t) l[1] * m[4 + i] + (int64_t) l[2] * m[8 + i]) >> 12);
		}
		// HalfVector = (LightVector + LineOfSight) / 2, the line of sight being (0,0,-1.0).
		g->halfVec[light][0] = g->lightVec[light][0] / 2;
		g->halfVec[light][1] = g->lightVec[light][1] / 2;
		g->halfVec[light][2] = (g->lightVec[light][2] - 0x1000) / 2;
		break;
	}
	case 0x33:
		g->lightColor[p[0] >> 30] = (uint16_t) (p[0] & 0x7FFF);
		break;
	case 0x34:
		for (int i = 0; i < 32; ++i) {
			for (int b = 0; b < 4; ++b) {
				g->shininess[i * 4 + b] = (uint8_t) (p[i] >> (8 * b));
			}
		}
		break;
	case 0x40:
		g->primitive = p[0] & 3;
		g->stripCount = 0;
		g->stripOdd = false;
		g->polyAttr = g->polyAttrPending;
		break;
	case 0x50:
		g->swapPending = true;
		g->swapParam = p[0] & 3;
		break;
	case 0x60:
		g->viewport = p[0];
		break;
	case 0x71:
		// POS_TEST also sets the vertex position.
		g->vx = sign16(p[0]);
		g->vy = sign16(p[0] >> 16);
		g->vz = sign16(p[1]);
		matrixRun(&g->m, cmd, p);
		break;
	}
}

// Runs the FIFO until it is empty or a SWAP_BUFFERS waits for VBlank.
// The polygon buffers change places at VBlank after a SWAP_BUFFERS; its bits apply to the polygons
// sent after it.
static void swapBuffers(struct Gpu3D* g, uint32_t param) {
	g->geometry ^= 1;
	g->polyCount[g->geometry] = 0;
	g->vertexCount[g->geometry] = 0;
	g->manualSort[g->geometry] = param & 1;
	g->wBuffer[g->geometry] = param & 2;
}

static void geoRelax(void) {
#if defined(__x86_64__) || defined(__i386__)
	__builtin_ia32_pause();
#elif defined(__aarch64__) || defined(__arm__)
	__asm__ volatile("yield");
#endif
}

static void* geometryThread(void* argument) {
	struct GeometryThread* t = argument;
	unsigned next = 0;
	uint32_t params[32];
	int const spinFor = ndsIdleSpins(), yields = ndsIdleYields();
	for (;;) {
		int spins = 0;
		while (atomic_load_explicit(&t->produced, memory_order_acquire) == next) {
			if (atomic_load(&t->quit)) {
				return NULL;
			}
			if (++spins < spinFor) {
				geoRelax();
			} else if (spins < spinFor + yields) {
				sched_yield();
			} else {
				pthread_mutex_lock(&t->mutex);
				atomic_fetch_add(&t->sleeping, 1);
				while (atomic_load(&t->produced) == next && !atomic_load(&t->quit)) {
					pthread_cond_wait(&t->cond, &t->mutex);
				}
				atomic_fetch_sub(&t->sleeping, 1);
				pthread_mutex_unlock(&t->mutex);
				spins = 0;
			}
		}
		uint32_t const header = t->ring[next % GEO_RING];
		int const count = (int) ((header >> 8) & 0xFF);
		for (int i = 0; i < count; ++i) {
			params[i] = t->ring[(next + 1 + (unsigned) i) % GEO_RING];
		}
		if (header & GEO_SWAP) {
			swapBuffers(t->nds->gpu3d, (header >> 16) & 3);
		} else {
			execute(t->nds, (uint8_t) header, params);
		}
		next += 1 + (unsigned) count;
		atomic_store_explicit(&t->consumed, next, memory_order_release);
	}
}

// Lets the thread see the commands written so far, and wakes it if it's asleep.
static void geoPublish(struct GeometryThread* t) {
	if (atomic_load_explicit(&t->produced, memory_order_relaxed) == t->put) {
		return;
	}
	atomic_store(&t->produced, t->put);
	if (atomic_load(&t->sleeping)) {
		pthread_mutex_lock(&t->mutex);
		pthread_cond_broadcast(&t->cond);
		pthread_mutex_unlock(&t->mutex);
	}
}

// A command (or a swap) into the ring of a thread that has started.
static inline void geoAppend(struct GeometryThread* t, uint32_t header, const uint32_t* params, int count) {
	unsigned const at = t->put;
	if (at + 1 + (unsigned) count - t->room > GEO_RING) {
		geoPublish(t);
		while (at + 1 + (unsigned) count - (t->room = atomic_load_explicit(&t->consumed, memory_order_acquire)) > GEO_RING) {
			geoRelax();
		}
	}
	t->ring[at % GEO_RING] = header | (uint32_t) count << 8;
	t->vertices += (uint8_t) (header - 0x23) < 6;
	for (int i = 0; i < count; ++i) {
		t->ring[(at + 1 + (unsigned) i) % GEO_RING] = params[i];
	}
	t->put = at + 1 + (unsigned) count;
	if (t->put - atomic_load_explicit(&t->produced, memory_order_relaxed) >= GEO_BATCH || (header & GEO_SWAP)) {
		geoPublish(t);
	}
}

static void geoPut(struct NDS* nds, uint32_t header, const uint32_t* params, int count) {
	struct GeometryThread* t = nds->gpu3d->geo;
	if (!t->started) {
		t->nds = nds;
		pthread_mutex_init(&t->mutex, NULL);
		pthread_cond_init(&t->cond, NULL);
		if (pthread_create(&t->thread, NULL, geometryThread, t) != 0) {
			t->enabled = false;
			if (header & GEO_SWAP) {
				swapBuffers(nds->gpu3d, (header >> 16) & 3);
			} else {
				execute(nds, (uint8_t) header, params);
			}
			return;
		}
		t->started = true;
	}
	geoAppend(t, header, params, count);
}

void gpu3dSyncGeometry(struct NDS* nds) {
	struct Gpu3D* g = nds->gpu3d;
	struct GeometryThread* t = g->geo;
	if (t->started) {
		geoPublish(t);
		unsigned const at = t->put;
		int spins = 0;
		while (atomic_load_explicit(&t->consumed, memory_order_acquire) != at) {
			if (++spins < 4000) {
				geoRelax();
			} else {
				sched_yield();
			}
		}
	}
	if (g->ramOverflow) {
		nds->disp3dcnt |= 0x2000;
		g->ramOverflow = false;
	}
	// Each vertex adds at most one polygon of at most 10 vertices (a quad clipped by six planes).
	int const buf = g->geometry, polys = MAX_POLYGONS - g->polyCount[buf], vertices = (MAX_VERTICES - g->vertexCount[buf]) / 10;
	t->vertices = 0;
	t->safeVertices = (unsigned) (polys < vertices ? polys : vertices);
}

// The vertex commands and the swaps in the ring from one place to another (the CPU's side wrote
// them and the thread only reads them).
static void ringCount(const struct GeometryThread* t, unsigned from, unsigned to, unsigned* vertices, unsigned* swaps) {
	while (from != to) {
		uint32_t const header = t->ring[from % GEO_RING];
		*vertices += (uint8_t) (header - 0x23) < 6;
		*swaps += (header & GEO_SWAP) != 0;
		from += 1 + ((header >> 8) & 0xFF);
	}
}

void gpu3dSyncOverflow(struct NDS* nds) {
	struct Gpu3D* g = nds->gpu3d;
	struct GeometryThread* t = g->geo;
	if (t->started && t->vertices < t->safeVertices) {
		return;
	}
	if (!t->started) {
		gpu3dSyncGeometry(nds);
		return;
	}
	// The thread need only get far enough that the commands left can't fill polygon or vertex RAM:
	// then the overflow bit is what it will be. Its counts only grow until a swap, so the ones read
	// after the place it has reached are at least those there; each vertex command left adds at most
	// one polygon of ten vertices.
	geoPublish(t);
	unsigned const put = t->put;
	unsigned at = atomic_load_explicit(&t->consumed, memory_order_acquire);
	unsigned vertices = 0, swaps = 0;
	ringCount(t, at, put, &vertices, &swaps);
	int spins = 0;
	while (at != put) {
		if (!swaps) {
			if (__atomic_load_n(&g->ramOverflow, __ATOMIC_RELAXED)) {
				break;
			}
			int const buf = g->geometry;
			int const polys = MAX_POLYGONS - __atomic_load_n(&g->polyCount[buf], __ATOMIC_RELAXED) - (int) vertices;
			int const room = (MAX_VERTICES - __atomic_load_n(&g->vertexCount[buf], __ATOMIC_RELAXED)) / 10 - (int) vertices;
			if (polys >= 0 && room >= 0) {
				t->vertices = 0;
				t->safeVertices = (unsigned) (polys < room ? polys : room);
				return;
			}
		}
		if (++spins < 4000) {
			geoRelax();
		} else {
			sched_yield();
		}
		unsigned const now = atomic_load_explicit(&t->consumed, memory_order_acquire);
		unsigned doneVertices = 0, doneSwaps = 0;
		ringCount(t, at, now, &doneVertices, &doneSwaps);
		vertices -= doneVertices;
		swaps -= doneSwaps;
		at = now;
	}
	gpu3dSyncGeometry(nds);
}

static bool matrixCommandOrTest(uint8_t cmd) {
	return (cmd >= 0x10 && cmd <= 0x1C) || (cmd >= 0x70 && cmd <= 0x72);
}

// A whole command from the FIFO: SWAP_BUFFERS is the CPU side's (it holds the FIFO), the others
// run on the geometry thread.
static void issue(struct NDS* nds, uint8_t cmd, const uint32_t* params) {
	struct Gpu3D* g = nds->gpu3d;
	if (cmd == 0x50) {
		g->swapPending = true;
		g->swapParam = params[0] & 3;
		return;
	}
	// The stack levels and error as stackCommand leaves them.
	switch (cmd) {
	case 0x10:
		g->shadowMode = (int) (params[0] & 3);
		break;
	case 0x11:
		if (g->shadowMode == 0) {
			g->shadowError |= g->shadowProjSp > 0;
			g->shadowProjSp = (g->shadowProjSp + 1) & 1;
		} else if (g->shadowMode != 3) {
			g->shadowError |= g->shadowPosSp >= 31;
			g->shadowPosSp = (g->shadowPosSp + 1) & 63;
		}
		break;
	case 0x12:
		if (g->shadowMode == 0) {
			g->shadowProjSp = (g->shadowProjSp - 1) & 1;
		} else if (g->shadowMode != 3) {
			g->shadowPosSp = (g->shadowPosSp - ((int32_t) (params[0] << 26) >> 26)) & 63;
			g->shadowError |= g->shadowPosSp >= 31;
		}
		break;
	case 0x13:
	case 0x14:
		if (g->shadowMode == 1 || g->shadowMode == 2) {
			g->shadowError |= (params[0] & 31) == 31;
		}
		break;
	case 0x70:
		g->boxPending = true;
		break;
	}
	if (g->cpuMatrices && matrixCommandOrTest(cmd)) {
		matrixRun(&g->cpu, cmd, params);
	}
	if (g->geo->enabled) {
		geoPut(nds, cmd, params, paramCount(cmd));
	} else {
		execute(nds, cmd, params);
	}
}

static void runFifo(struct NDS* nds) {
	struct Gpu3D* g = nds->gpu3d;
	while (g->fifoCount && !g->swapPending) {
		uint8_t cmd = g->fifoCmd[g->fifoHead];
		uint32_t param = g->fifoParam[g->fifoHead];
		g->fifoHead = (g->fifoHead + 1) % FIFO_SIZE;
		g->fifoCount--;
		int need = paramCount(cmd);
		if (need == 0) {
			issue(nds, cmd, g->params);
			continue;
		}
		if (g->paramCount == 0) {
			g->cmd = cmd;
		}
		g->params[g->paramCount++] = param;
		if (g->paramCount >= need) {
			issue(nds, g->cmd, g->params);
			g->paramCount = 0;
		}
	}
}

// The FIFO proper: the first four entries sit in the PIPE ("FIFO / PIPE Number of Entries").
static unsigned fifoLevel(const struct Gpu3D* g) {
	return g->fifoCount > 4 ? (unsigned) g->fifoCount - 4 : 0;
}

// The GXFIFO IRQ holds while its condition does ("DS 3D Status", GXSTAT bits 30-31).
void gpu3dCheckIrq(struct NDS* nds) {
	struct Gpu3D* g = nds->gpu3d;
	unsigned const mode = g->gxstat >> 30;
	unsigned const level = fifoLevel(g);
	if ((mode == 1 && level < 128) || (mode == 2 && level == 0)) {
		ndsRequestIrq9(nds, IRQ_GXFIFO);
	}
}

// Geometry FIFO DMA runs while the FIFO is less than half full.
void gpu3dCheckDma(struct NDS* nds) {
	for (int guard = 0; guard < 1000000 && fifoLevel(nds->gpu3d) < 128; ++guard) {
		bool any = false;
		for (int i = 0; i < 4; ++i) {
			uint32_t c = nds->io9.dma[i].control;
			if ((c & 0x80000000u) && ((c >> 27) & 7) == 7) {
				any = true;
			}
			if (nds->dsiMode) {
				uint32_t const n = nds->dsi->ndma[0][i].control;
				if ((n & 0x80000000u) && ((n >> 24) & 0x1F) == 0x0A) {
					any = true;
				}
			}
		}
		if (!any) {
			break;
		}
		dmaTrigger(nds, true, 7);
	}
}

static void push(struct NDS* nds, uint8_t cmd, uint32_t param) {
	struct Gpu3D* g = nds->gpu3d;
	if (!validCommand(cmd)) {
		return;
	}
	if (g->fifoCount >= FIFO_SIZE) {
		// A full FIFO stalls the CPU until a SWAP_BUFFERS lets it drain at VBlank; the entry is held
		// back instead.
		return;
	}
	// With nothing waiting in the FIFO, the entry goes straight to the command it belongs to, as
	// runFifo would take it.
	if (!g->fifoCount && !g->swapPending) {
		int const need = paramCount(cmd);
		if (need == 0) {
			issue(nds, cmd, g->params);
			return;
		}
		if (g->paramCount == 0) {
			g->cmd = cmd;
		}
		g->params[g->paramCount++] = param;
		if (g->paramCount >= need) {
			issue(nds, g->cmd, g->params);
			g->paramCount = 0;
		}
		return;
	}
	int const at = (g->fifoHead + g->fifoCount) % FIFO_SIZE;
	g->fifoCmd[at] = cmd;
	g->fifoParam[at] = param;
	g->fifoCount++;
	runFifo(nds);
}

// Unpacks words written to GXFIFO: a packed command word, then each command's parameters in turn
// ("GXFIFO / Packed Commands").
// The packed command word's commands without parameters go in until one needs some.
static void fifoUnpacked(struct NDS* nds) {
	struct Gpu3D* g = nds->gpu3d;
	while (g->packedIndex < g->packedCount) {
		uint8_t cmd = g->packed[g->packedIndex];
		int n = validCommand(cmd) ? paramCount(cmd) : 0;
		if (n) {
			g->paramsLeft = n;
			return;
		}
		push(nds, cmd, 0);
		g->packedIndex++;
	}
}

static void fifoWrite(struct NDS* nds, uint32_t value) {
	struct Gpu3D* g = nds->gpu3d;
	if (g->paramsLeft > 0) {
		push(nds, g->packed[g->packedIndex], value);
		if (--g->paramsLeft > 0) {
			return;
		}
		g->packedIndex++;
	} else {
		g->packedCount = 0;
		g->packedIndex = 0;
		for (int i = 0; i < 4; ++i) {
			g->packed[g->packedCount++] = (uint8_t) (value >> (8 * i));
		}
		// Trailing zero bytes mean no command.
		while (g->packedCount > 1 && g->packed[g->packedCount - 1] == 0) {
			g->packedCount--;
		}
	}
	fifoUnpacked(nds);
}

void gpu3dWrite(struct NDS* nds, uint32_t address, uint32_t value, int size) {
	struct Gpu3D* g = nds->gpu3d;
	uint32_t const a = address & 0xFFF;
	if (a >= 0x400 && a < 0x440) {
		fifoWrite(nds, value);
		gpu3dCheckIrq(nds);
		return;
	}
	if (a >= 0x440 && a < 0x600) {
		push(nds, (uint8_t) ((a - 0x400) >> 2), value);
		gpu3dCheckIrq(nds);
		return;
	}
	if (a >= 0x600 && a < 0x604) {
		// Bits 30-31 are writable; writing bit 15 clears the error and the projection stack.
		int const shift = (int) (a & 3) * 8;
		uint32_t const word = value << shift;
		uint32_t const mask = (size == 4 ? 0xFFFFFFFF : size == 2 ? 0xFFFFu : 0xFFu) << shift;
		if (mask & 0xC0000000u) {
			g->gxstat = (g->gxstat & 0x3FFFFFFF) | (word & 0xC0000000u);
		}
		if ((mask & 0x8000) && (word & 0x8000)) {
			if (g->geo->enabled) {
				geoPut(nds, ACK_STACK_ERROR, NULL, 0);
			} else {
				execute(nds, ACK_STACK_ERROR, NULL);
			}
			if (g->cpuMatrices) {
				matrixRun(&g->cpu, ACK_STACK_ERROR, NULL);
			}
			g->shadowError = false;
			g->shadowProjSp = 0;
		}
		gpu3dCheckIrq(nds);
		return;
	}
	for (int i = 0; i < size; ++i) {
		uint32_t const o = a + (uint32_t) i;
		uint8_t const b = (uint8_t) (value >> (8 * i));
		if (o >= 0x330 && o < 0x340) {
			uint16_t* e = &g->edgeColor[(o - 0x330) / 2];
			*e = (uint16_t) ((o & 1) ? (*e & 0xFF) | b << 8 : (*e & 0xFF00) | b);
		} else if (o == 0x340) {
			g->alphaRef = b & 0x1F;
		} else if (o >= 0x350 && o < 0x354) {
			int s = (int) (o - 0x350) * 8;
			g->clearColor = (g->clearColor & ~(0xFFu << s)) | (uint32_t) b << s;
		} else if (o == 0x354 || o == 0x355) {
			int s = (int) (o - 0x354) * 8;
			g->clearDepth = (uint16_t) ((g->clearDepth & ~(0xFF << s)) | b << s);
		} else if (o == 0x356 || o == 0x357) {
			int s = (int) (o - 0x356) * 8;
			g->clearOffset = (uint16_t) ((g->clearOffset & ~(0xFF << s)) | b << s);
		} else if (o >= 0x358 && o < 0x35C) {
			int s = (int) (o - 0x358) * 8;
			g->fogColor = (g->fogColor & ~(0xFFu << s)) | (uint32_t) b << s;
		} else if (o == 0x35C || o == 0x35D) {
			int s = (int) (o - 0x35C) * 8;
			g->fogOffset = (uint16_t) ((g->fogOffset & ~(0xFF << s)) | b << s);
		} else if (o >= 0x360 && o < 0x380) {
			g->fogTable[o - 0x360] = b & 0x7F;
		} else if (o >= 0x380 && o < 0x3C0) {
			uint16_t* t = &g->toonTable[(o - 0x380) / 2];
			*t = (uint16_t) ((o & 1) ? (*t & 0xFF) | b << 8 : (*t & 0xFF00) | b);
		} else if (o == 0x610 || o == 0x611) {
			int s = (int) (o - 0x610) * 8;
			g->oneDotDepth = (uint16_t) ((g->oneDotDepth & ~(0xFF << s)) | b << s);
		}
	}
}

// Commands that issue does more with than send them to the geometry engine: the shadow stacks',
// the box test's and SWAP_BUFFERS; while the CPU side keeps matrices of its own, all matrix
// commands and tests.
static bool issueWatches(const struct Gpu3D* g, uint8_t cmd) {
	return (cmd >= 0x10 && cmd <= 0x14) || cmd == 0x50 || cmd == 0x70 || (g->cpuMatrices && matrixCommandOrTest(cmd));
}

// For gpu3dFifoDma, with no command's parameters being collected: a packed word at offset at of main
// RAM (size bytes, of which left words are the DMA's) and its commands' parameters after it, straight
// into the geometry thread's ring, as the word-by-word way puts them there. Returns the words taken,
// or 0 where they aren't all in the DMA (or run past the end of RAM) or a command is one the CPU's
// side watches (issueWatches), which go word by word. The last command with parameters goes in
// lastCmd; the packed word's commands in g->packed.
static uint32_t fifoPacked(struct Gpu3D* g, struct GeometryThread* t, const uint8_t* main, uint32_t at, uint32_t size, uint32_t left, uint8_t* lastCmd) {
	uint32_t header;
	memcpy(&header, main + at, 4);
	uint8_t cmds[4];
	for (int b = 0; b < 4; ++b) {
		cmds[b] = (uint8_t) (header >> (8 * b));
	}
	int count = 4;
	while (count > 1 && cmds[count - 1] == 0) {
		count--;
	}
	uint32_t params = 0;
	for (int k = 0; k < count; ++k) {
		if (issueWatches(g, cmds[k])) {
			return 0;
		}
		params += (uint32_t) paramCount(cmds[k]);
	}
	if (1 + params > left || at + 4 * (1 + params) > size) {
		return 0;
	}
	unsigned put = t->put;
	unsigned const words = (unsigned) count + params;
	if (put + words - t->room > GEO_RING) {
		geoPublish(t);
		while (put + words - (t->room = atomic_load_explicit(&t->consumed, memory_order_acquire)) > GEO_RING) {
			geoRelax();
		}
	}
	const uint8_t* from = main + at + 4;
	for (int k = 0; k < count; ++k) {
		uint8_t const cmd = cmds[k];
		int const n = paramCount(cmd);
		if (!n) {
			if (!validCommand(cmd)) {
				continue;
			}
		} else {
			*lastCmd = cmd;
		}
		t->ring[put % GEO_RING] = cmd | (uint32_t) n << 8;
		t->vertices += (uint8_t) (cmd - 0x23) < 6;
		for (int i = 0; i < n; ++i) {
			memcpy(&t->ring[(put + 1 + (unsigned) i) % GEO_RING], from + 4 * i, 4);
		}
		put += 1 + (unsigned) n;
		from += 4 * n;
	}
	t->put = put;
	memcpy(g->packed, cmds, sizeof(cmds));
	if (put - atomic_load_explicit(&t->produced, memory_order_relaxed) >= GEO_BATCH) {
		geoPublish(t);
	}
	return 1 + params;
}

// What gpu3dWrite does with each word written to GXFIFO, for a DMA's words from main RAM. While the
// FIFO is empty, nothing waits behind a SWAP_BUFFERS and commands go to the geometry thread,
// fifoWrite, push and issue come down to collecting each command's parameters and putting it in the
// ring, done here with their state held locally; anything else goes through fifoWrite. The GXFIFO
// IRQ is asked for once at the end if it held after any word, as nothing runs in between that could
// see it sooner.
void gpu3dFifoDma(struct NDS* nds, uint32_t source, int32_t step, uint32_t count) {
	struct Gpu3D* g = nds->gpu3d;
	struct GeometryThread* t = g->geo;
	const uint8_t* const main = nds->main;
	uint32_t const mask = nds->mainMask & ~3u;
	unsigned const mode = g->gxstat >> 30;
	bool irq = false;
	uint32_t i = 0;
	while (i < count) {
		if (g->fifoCount || g->swapPending || !t->enabled || !t->started) {
			const uint8_t* p = &main[source & mask];
			fifoWrite(nds, p[0] | (uint32_t) p[1] << 8 | (uint32_t) p[2] << 16 | (uint32_t) p[3] << 24);
			unsigned const level = fifoLevel(g);
			irq |= (mode == 1 && level < 128) || (mode == 2 && level == 0);
			++i;
			source += (uint32_t) step;
			continue;
		}
		// Until a SWAP_BUFFERS, the FIFO stays empty, so the IRQ's condition holds after each word
		// (and after the word with the SWAP_BUFFERS, which puts at most three commands in the FIFO).
		irq |= mode == 1 || mode == 2;
		int paramsLeft = g->paramsLeft, packedIndex = g->packedIndex, packedCount = g->packedCount, collected = g->paramCount;
		uint8_t cmd = g->cmd;
		// While parameters are left, the packed command they're for and its parameter count.
		uint8_t next = paramsLeft > 0 ? g->packed[packedIndex] : 0;
		int need = paramCount(next);
		while (i < count && !g->swapPending) {
			if (paramsLeft <= 0 && collected == 0 && step == 4) {
				uint32_t const took = fifoPacked(g, t, main, source & mask, mask + 4, count - i, &cmd);
				if (took) {
					packedCount = packedIndex = g->packed[3] ? 4 : g->packed[2] ? 3 : g->packed[1] ? 2 : 1;
					i += took;
					source += 4 * took;
					continue;
				}
			}
			const uint8_t* p = &main[source & mask];
			uint32_t const value = p[0] | (uint32_t) p[1] << 8 | (uint32_t) p[2] << 16 | (uint32_t) p[3] << 24;
			++i;
			source += (uint32_t) step;
			if (paramsLeft > 0) {
				// push: a parameter for the command being collected.
				if (collected == 0) {
					cmd = next;
				}
				g->params[collected++] = value;
				if (collected >= need) {
					if (issueWatches(g, cmd)) {
						issue(nds, cmd, g->params);
					} else {
						geoAppend(t, cmd, g->params, paramCount(cmd));
					}
					collected = 0;
				}
				if (--paramsLeft > 0) {
					continue;
				}
				packedIndex++;
			} else {
				packedCount = 0;
				packedIndex = 0;
				for (int b = 0; b < 4; ++b) {
					g->packed[packedCount++] = (uint8_t) (value >> (8 * b));
				}
				while (packedCount > 1 && g->packed[packedCount - 1] == 0) {
					packedCount--;
				}
			}
			// fifoUnpacked, until a SWAP_BUFFERS holds the commands after it back.
			while (packedIndex < packedCount && !g->swapPending) {
				next = g->packed[packedIndex];
				int const n = paramCount(next);
				if (n) {
					paramsLeft = n;
					need = n;
					break;
				}
				if (validCommand(next)) {
					if (issueWatches(g, next)) {
						issue(nds, next, g->params);
					} else {
						geoAppend(t, next, g->params, 0);
					}
				}
				packedIndex++;
			}
		}
		g->paramsLeft = paramsLeft;
		g->packedIndex = packedIndex;
		g->packedCount = packedCount;
		g->paramCount = collected;
		g->cmd = cmd;
		// The rest of the word's commands go into the FIFO behind the SWAP_BUFFERS.
		if (g->swapPending && !paramsLeft) {
			fifoUnpacked(nds);
		}
	}
	if (irq) {
		ndsRequestIrq9(nds, IRQ_GXFIFO);
	}
}

uint32_t gpu3dRead(struct NDS* nds, uint32_t address, int size) {
	struct Gpu3D* g = nds->gpu3d;
	uint32_t const a = address & 0xFFE;
	bool const status = a == 0x600 || a == 0x602;
	// The command ports read as nothing. The counts need the geometry engine done with what it has;
	// the test results and matrices come from the CPU side's copy, made from the geometry engine's
	// when there is none.
	bool const matrices = (status && g->boxPending) || (a >= 0x620 && a < 0x6A4);
	if (matrices || a == 0x604 || a == 0x606) {
		if (!matrices || !g->cpuMatrices) {
			gpu3dSyncGeometry(nds);
			g->boxPending = false;
		}
		if (matrices && !g->cpuMatrices) {
			g->cpu = g->m;
			g->cpuMatrices = true;
		}
	}
	g->cpuMatricesRead |= matrices;
	struct Matrices* const mx = g->cpuMatrices ? &g->cpu : &g->m;
	uint32_t v = 0;
	if (status) {
		unsigned const level = fifoLevel(g);
		v = (g->gxstat & 0xC0000001u) | (g->shadowError ? 0x8000u : 0) | (mx->boxInside ? 2u : 0) | (uint32_t) (g->shadowPosSp & 31) << 8 | (uint32_t) (g->shadowProjSp & 1) << 13 | (level > 256 ? 256u : level) << 16;
		if (level < 128) {
			v |= 1u << 25;
		}
		if (level == 0) {
			v |= 1u << 26;
		}
		if (g->fifoCount || g->swapPending) {
			v |= 1u << 27;
		}
	} else if (a == 0x604 || a == 0x606) {
		int const buf = g->geometry;
		v = (uint32_t) g->polyCount[buf] | (uint32_t) g->vertexCount[buf] << 16;
	} else if (a >= 0x620 && a < 0x630) {
		v = (uint32_t) mx->posResult[(a - 0x620) / 4];
	} else if (a >= 0x630 && a < 0x636) {
		return (uint16_t) mx->vecResult[(a - 0x630) / 2];
	} else if (a >= 0x640 && a < 0x680) {
		v = (uint32_t) clipMatrix(mx)[(a - 0x640) / 4];
	} else if (a >= 0x680 && a < 0x6A4) {
		int const i = (int) (a - 0x680) / 4;
		v = (uint32_t) mx->vector[(i / 3) * 4 + i % 3];
	} else if (a == 0x320) {
		return 46;
	}
	if (size == 4) {
		return v;
	}
	return (a & 2) ? v >> 16 : v & 0xFFFF;
}

void gpu3dVBlank(struct NDS* nds) {
	struct Gpu3D* g = nds->gpu3d;
	// The frame in flight is drawn from its own copy of the polygons, so it goes on being drawn.
	if (!g->swapPending) {
		return;
	}
	if (g->geo->enabled) {
		geoPut(nds, GEO_SWAP | g->swapParam << 16, NULL, 0);
	} else {
		swapBuffers(g, g->swapParam);
	}
	g->swapPending = false;
	runFifo(nds);
	gpu3dCheckIrq(nds);
	gpu3dCheckDma(nds);
}

void gpu3dEvent(struct NDS* nds) {
	(void) nds;
}

// The rendering engine.

static uint32_t pack(int r, int gr, int b, int a) {
	return (uint32_t) r | (uint32_t) gr << 6 | (uint32_t) b << 12 | (uint32_t) a << 24;
}

static const uint8_t* texByte(struct NDS* nds, uint32_t address) {
	const uint8_t* page = nds->gpu3d->r.texture[(address >> 14) & 31];
	return page ? page + (address & 0x3FFF) : NULL;
}

static uint16_t texWord16(struct NDS* nds, uint32_t address) {
	const uint8_t* p = texByte(nds, address);
	return p ? (uint16_t) (p[0] | p[1] << 8) : 0;
}

static uint16_t palColor(struct NDS* nds, uint32_t address) {
	const uint8_t* page = nds->gpu3d->r.texPalette[(address >> 14) & 7];
	const uint8_t* p = page ? page + (address & 0x3FFF) : NULL;
	return p ? (uint16_t) (p[0] | p[1] << 8) : 0;
}

// Texture coordinates repeated (with flip) or clamped into the texture, in each direction.
static void texWrap(uint32_t param, int* ps, int* pt) {
	int const width = 8 << ((param >> 20) & 7);
	int const height = 8 << ((param >> 23) & 7);
	int s = *ps, t = *pt;
	if (param & (1u << 16)) {
		if ((param & (1u << 18)) && (s & width)) {
			s = width - 1 - (s & (width - 1));
		} else {
			s &= width - 1;
		}
	} else {
		s = s < 0 ? 0 : s >= width ? width - 1 : s;
	}
	if (param & (1u << 17)) {
		if ((param & (1u << 19)) && (t & height)) {
			t = height - 1 - (t & (height - 1));
		} else {
			t &= height - 1;
		}
	} else {
		t = t < 0 ? 0 : t >= height ? height - 1 : t;
	}
	*ps = s;
	*pt = t;
}

// A texel as 6-bit RGB and 5-bit alpha ("DS 3D Texture Formats").
static void texel(struct NDS* nds, uint32_t param, uint32_t paletteBase, int s, int t, int* r, int* gr, int* b, int* a) {
	int const format = (param >> 26) & 7;
	int const width = 8 << ((param >> 20) & 7);
	texWrap(param, &s, &t);
	uint32_t const base = (param & 0xFFFF) * 8;
	bool const zeroTransparent = param & (1u << 29);
	uint32_t const pal = paletteBase * 16;
	uint32_t const index = (uint32_t) (t * width + s);
	uint16_t c = 0;
	int alpha = 31;
	switch (format) {
	case 1: {
		const uint8_t* p = texByte(nds, base + index);
		uint8_t v = p ? *p : 0;
		c = palColor(nds, pal + (v & 0x1Fu) * 2);
		int a3 = v >> 5;
		alpha = a3 * 4 + a3 / 2;
		break;
	}
	case 2: {
		const uint8_t* p = texByte(nds, base + index / 4);
		int v = p ? (*p >> ((index & 3) * 2)) & 3 : 0;
		if (!v && zeroTransparent) {
			alpha = 0;
		}
		// The 4-color format's palette base is in 8-byte steps.
		c = palColor(nds, paletteBase * 8 + (uint32_t) v * 2);
		break;
	}
	case 3: {
		const uint8_t* p = texByte(nds, base + index / 2);
		int v = p ? (*p >> ((index & 1) * 4)) & 15 : 0;
		if (!v && zeroTransparent) {
			alpha = 0;
		}
		c = palColor(nds, pal + (uint32_t) v * 2);
		break;
	}
	case 4: {
		const uint8_t* p = texByte(nds, base + index);
		int v = p ? *p : 0;
		if (!v && zeroTransparent) {
			alpha = 0;
		}
		c = palColor(nds, pal + (uint32_t) v * 2);
		break;
	}
	case 5: {
		// 4x4 blocks in slot 0 or 2; their palette data in slot 1, at half the offset (plus 64K for
		// slot 2).
		uint32_t const block = (uint32_t) ((t / 4) * (width / 4) + s / 4);
		uint32_t const blockAddress = base + block * 4;
		const uint8_t* p = texByte(nds, blockAddress + (uint32_t) (t & 3));
		int const v = p ? (*p >> ((s & 3) * 2)) & 3 : 0;
		uint32_t const slot1 = 0x20000 + ((blockAddress & 0x1FFFF) >> 1) + (blockAddress >= 0x40000 ? 0x10000 : 0);
		uint16_t const info = texWord16(nds, slot1);
		uint32_t const palAddress = pal + (info & 0x3FFFu) * 4;
		int const mode = info >> 14;
		uint16_t const c0 = palColor(nds, palAddress), c1 = palColor(nds, palAddress + 2);
		if (v == 0) {
			c = c0;
		} else if (v == 1) {
			c = c1;
		} else if (v == 2 && (mode == 0 || mode == 2)) {
			c = palColor(nds, palAddress + 4);
		} else if (v == 3 && mode == 2) {
			c = palColor(nds, palAddress + 6);
		} else if (v == 3 && mode < 2) {
			alpha = 0;
		} else {
			uint16_t m = 0;
			for (int sh = 0; sh < 15; sh += 5) {
				int x0 = (c0 >> sh) & 31, x1 = (c1 >> sh) & 31;
				int x;
				if (mode == 1) {
					x = (x0 + x1) / 2;
				} else if (v == 2) {
					x = (x0 * 5 + x1 * 3) / 8;
				} else {
					x = (x0 * 3 + x1 * 5) / 8;
				}
				m |= (uint16_t) (x << sh);
			}
			c = m;
		}
		break;
	}
	case 6: {
		const uint8_t* p = texByte(nds, base + index);
		uint8_t v = p ? *p : 0;
		c = palColor(nds, pal + (v & 7u) * 2);
		alpha = v >> 3;
		break;
	}
	case 7:
		c = texWord16(nds, base + index * 2);
		alpha = (c & 0x8000) ? 31 : 0;
		break;
	}
	*r = expand(c & 0x1F);
	*gr = expand((c >> 5) & 0x1F);
	*b = expand((c >> 10) & 0x1F);
	*a = alpha;
}

// Adds the pages a range of texture or palette space is in, in the frame being drawn, each with when
// its part of the range last changed.
static int texRange(const struct TexCache* cache, const uint8_t* const* map, uint32_t mask, uint32_t start, uint32_t length, struct TexPage* out, int n, int limit) {
	uint32_t const end = start + length;
	for (uint32_t at = start; at < end && n < limit;) {
		uint32_t const next = (at | 0x3FFF) + 1;
		uint32_t const stop = next < end ? next : end;
		const uint8_t* p = map[(at >> 14) & mask];
		struct TexPage page = { 0 };
		if (p) {
			size_t const offset = (size_t) (p - cache->vram);
			page.memory = (uint32_t) (offset >> 14) + 1;
			size_t const last = (offset + ((stop - 1) & 0x3FFF)) / TEX_CHUNK;
			for (size_t i = (offset + (at & 0x3FFF)) / TEX_CHUNK; i <= last; ++i) {
				page.gen = cache->chunkGen[i] > page.gen ? cache->chunkGen[i] : page.gen;
			}
		}
		out[n++] = page;
		at = stop;
	}
	return n;
}

// The pages a texture's texels come from (its own, and the 4x4 format's block data), and then those
// its colors do.
static int texPages(struct NDS* nds, uint32_t param, struct TexPage* out) {
	struct Gpu3D* g = nds->gpu3d;
	static const uint8_t bits[8] = { 0, 8, 2, 4, 8, 2, 8, 16 };
	int const format = (param >> 26) & 7;
	uint32_t const texels = (8u << ((param >> 20) & 7)) * (8u << ((param >> 23) & 7));
	uint32_t const base = (param & 0xFFFF) * 8;
	int n = texRange(g->texCache, g->r.texture, 31, base, texels * bits[format] / 8, out, 0, 32);
	if (format == 5) {
		uint32_t const blocks = 0x20000 + ((base & 0x1FFFF) >> 1) + (base >= 0x40000 ? 0x10000 : 0);
		n = texRange(g->texCache, g->r.texture, 31, blocks, texels / 8, out, n, TEX_PAGES - 8);
	}
	return n;
}

static int texPalettePages(struct NDS* nds, uint32_t start, uint32_t length, struct TexPage* out, int n) {
	struct Gpu3D* g = nds->gpu3d;
	return texRange(g->texCache, g->r.texPalette, 7, start, length, out, n, TEX_PAGES);
}

// Where in palette space texel() reads a texture's colors.
static void texPaletteRange(struct NDS* nds, uint32_t param, uint32_t palette, uint32_t* start, uint32_t* length) {
	static const uint16_t lengths[8] = { 0, 32 * 2, 4 * 2, 16 * 2, 256 * 2, 0, 8 * 2, 0 };
	int const format = (param >> 26) & 7;
	*start = palette * (format == 2 ? 8 : 16);
	*length = lengths[format];
	if (format != 5) {
		return;
	}
	// Each 4x4 block has its own place for its (up to four) colors.
	uint32_t const base = (param & 0xFFFF) * 8;
	uint32_t const blocks = ((8u << ((param >> 20) & 7)) * (8u << ((param >> 23) & 7))) / 16;
	uint32_t low = 0x3FFF, high = 0;
	for (uint32_t i = 0; i < blocks; ++i) {
		uint32_t const at = base + i * 4;
		uint32_t const offset = texWord16(nds, 0x20000 + ((at & 0x1FFFF) >> 1) + (at >= 0x40000 ? 0x10000 : 0)) & 0x3FFFu;
		low = offset < low ? offset : low;
		high = offset > high ? offset : high;
	}
	*start += low * 4;
	*length = (high - low) * 4 + 8;
}

// Points a frame's pages at their copies, made again where the page changed since. No frame is being
// drawn, and none waits, as this is called.
static void texVramCopy(struct NDS* nds, const uint8_t** pages, int count) {
	struct TexCache* cache = nds->gpu3d->texCache;
	cache->copies++;
	for (int i = 0; i < count; ++i) {
		if (!pages[i]) {
			continue;
		}
		size_t const page = (size_t) (pages[i] - nds->vram) >> 14;
		uint8_t* const copy = cache->vram + (page << 14);
		if (!cache->vramHeld[page] || cache->vramGen[page] != nds->vramGen[page]) {
			for (size_t at = 0; at < 1u << 14; at += TEX_CHUNK) {
				if (!cache->vramHeld[page] || memcmp(copy + at, pages[i] + at, TEX_CHUNK)) {
					memcpy(copy + at, pages[i] + at, TEX_CHUNK);
					cache->chunkGen[((page << 14) + at) / TEX_CHUNK] = cache->copies;
				}
			}
			cache->vramGen[page] = nds->vramGen[page];
			cache->vramHeld[page] = true;
		}
		pages[i] = copy;
	}
}

static void texCacheClear(struct TexCache* cache) {
	memset(cache->slots, 0, sizeof(cache->slots));
	cache->used = 0;
	cache->count = 0;
}

// A polygon's texture decoded, or NULL while it is drawn texel by texel.
static const uint32_t* texDecoded(struct NDS* nds, uint32_t param, uint32_t palette) {
	struct Gpu3D* g = nds->gpu3d;
	struct TexCache* cache = g->texCache;
	uint32_t const key = param & 0x3FF0FFFF;
	struct TexPage pages[TEX_PAGES];
	int const ownPages = texPages(nds, param, pages);
	uint32_t const hash = (key * 0x9E3779B1u) ^ (palette * 0x85EBCA6Bu);
	for (uint32_t i = 0; i < TEX_SLOTS; ++i) {
		struct TexEntry* t = &cache->slots[(hash + i) & (TEX_SLOTS - 1)];
		if (t->used && (t->key != key || t->palette != palette)) {
			continue;
		}
		uint32_t paletteStart = t->paletteStart, paletteLength = t->paletteLength;
		if (!t->used || t->pageCount < ownPages || memcmp(t->pages, pages, (size_t) ownPages * sizeof(pages[0]))) {
			texPaletteRange(nds, param, palette, &paletteStart, &paletteLength);
		}
		int const pageCount = texPalettePages(nds, paletteStart, paletteLength, pages, ownPages);
		if (!t->used || t->pageCount != pageCount || memcmp(t->pages, pages, (size_t) pageCount * sizeof(pages[0]))) {
			if (!t->used) {
				if (cache->count >= TEX_MAX) {
					texCacheClear(cache);
					return NULL;
				}
				cache->count++;
			}
			*t = (struct TexEntry) { .used = true, .key = key, .palette = palette, .frame = g->r.frame, .paletteStart = paletteStart, .paletteLength = paletteLength, .pageCount = pageCount };
			memcpy(t->pages, pages, (size_t) pageCount * sizeof(pages[0]));
			return NULL;
		}
		if (t->decoded) {
			return cache->pool + t->offset;
		}
		if (t->frame == g->r.frame) {
			return NULL;
		}
		int const width = 8 << ((param >> 20) & 7);
		int const height = 8 << ((param >> 23) & 7);
		uint32_t const texels = (uint32_t) width * (uint32_t) height;
		if (cache->used + texels > TEX_POOL) {
			texCacheClear(cache);
			return NULL;
		}
		uint32_t* out = cache->pool + cache->used;
		for (int y = 0; y < height; ++y) {
			for (int x = 0; x < width; ++x) {
				int r, gr, b, a;
				texel(nds, param, palette, x, y, &r, &gr, &b, &a);
				out[y * width + x] = pack(r, gr, b, a);
			}
		}
		t->decoded = true;
		t->offset = cache->used;
		cache->used += texels;
		return out;
	}
	texCacheClear(cache);
	return NULL;
}

// A point on an edge for one line: position, and what is interpolated, divided by w for
// perspective. Z-buffered depth (Z/W) is linear in screen space; W-buffered depth is W itself, which
// isn't, so the span takes it from the interpolated 1/W.
struct Span {
	int32_t x;
	bool vertical;
	double iw, r, g, b, s, t, depth;
	// For anti-aliasing: where the edge crosses the line exactly, and for an x-major edge the pixels
	// it passes on the line.
	double ex;
	bool xMajor;
	int32_t runMin, runMax;
};

// Four 32-bit lanes (SSE2, NEON).
typedef uint32_t u32x4 __attribute__((vector_size(16)));
typedef uint16_t u16x8 __attribute__((vector_size(16)));

// A multiply of lanes whose product fits 16 bits: the 16-bit multiply, which SSE2 and NEON have.
static inline u32x4 mul16u(u32x4 a, u32x4 b) {
	return (u32x4) ((u16x8) a * (u16x8) b);
}

// Two doubles at a time (SSE2 on x86-64, NEON on AArch64): each lane rounds as the same scalar
// operation would.
typedef double f64x2 __attribute__((vector_size(16)));
typedef int64_t i64x2 __attribute__((vector_size(16)));

typedef int32_t i32x2 __attribute__((vector_size(8)));
typedef int32_t i32x4 __attribute__((vector_size(16)));

// Four lanes from memory and back. On 32-bit ARM through NEON's loads and stores, which take any
// word alignment, where a copy would go through the stack.
static inline i32x4 load4i(const int32_t* p) {
#if defined(__arm__) && defined(__ARM_NEON)
	return (i32x4) vld1q_s32(p);
#else
	i32x4 v;
	memcpy(&v, p, sizeof(v));
	return v;
#endif
}

static inline void store4i(int32_t* p, i32x4 v) {
#if defined(__arm__) && defined(__ARM_NEON)
	vst1q_s32(p, (int32x4_t) v);
#else
	memcpy(p, &v, sizeof(v));
#endif
}

// Doubles below 2^31 in size to integers, rounding towards zero: on AArch64 through 64 bits,
// which stays in the vector registers.
static inline i32x2 toInt2(f64x2 v) {
#if defined(__aarch64__)
	return __builtin_convertvector(__builtin_convertvector(v, i64x2), i32x2);
#else
	return __builtin_convertvector(v, i32x2);
#endif
}

// A color or texture coordinate about to be truncated, moved a little away from 0 first: a whole
// number that the division leaves just short of itself is that number (polygon.glsl's truncated).
static inline f64x2 nudged2(f64x2 v) {
	i64x2 const sign = { INT64_MIN, INT64_MIN };
	f64x2 const by = { 1.0 / 512, 1.0 / 512 };
	return v + (f64x2) (((i64x2) v & sign) | (i64x2) by);
}

#if defined(__arm__)
static inline double nudged(double v) {
	return v + (v < 0 ? -1.0 / 512 : 1.0 / 512);
}
#endif

static inline i32x4 pick4(i32x4 mask, i32x4 a, i32x4 b) {
	return (a & mask) | (b & ~mask);
}

// Whether a comparison held in all four lanes, or in none.
static inline bool all4(i32x4 mask) {
	i64x2 const m = (i64x2) mask;
	return (m[0] & m[1]) == -1;
}

static inline bool none4(i32x4 mask) {
	i64x2 const m = (i64x2) mask;
	return (m[0] | m[1]) == 0;
}

// Four bytes at a time.
static inline uint32_t load4b(const uint8_t* p) {
	uint32_t v;
	memcpy(&v, p, sizeof(v));
	return v;
}

static inline void store4b(uint8_t* p, uint32_t v) {
	memcpy(p, &v, sizeof(v));
}

// texWrap four at a time, for one coordinate: size is the texture's width or height, repeat and
// flip its bits.
static inline i32x4 wrap4(i32x4 s, int size, bool repeat, bool flip) {
	i32x4 const last = { size - 1, size - 1, size - 1, size - 1 };
	if (repeat) {
		i32x4 const m = s & last;
		return flip ? m ^ ((i32x4) ((s & size) != 0) & last) : m;
	}
	i32x4 const zero = { 0, 0, 0, 0 };
	i32x4 const c = pick4((i32x4) (s < zero), zero, s);
	return pick4((i32x4) (c > last), last, c);
}

// Integer division by 64 and 32, rounding towards zero as C's does.
static inline i32x4 div64(i32x4 v) {
	return (v + ((v >> 31) & 63)) >> 6;
}

static inline i32x4 div32(i32x4 v) {
	return (v + ((v >> 31) & 31)) >> 5;
}

// Lanes of a where the comparison held, else of b.
static inline f64x2 pick2(i64x2 mask, f64x2 a, f64x2 b) {
	return (f64x2) (((i64x2) a & mask) | ((i64x2) b & ~mask));
}

// Quotients a/b by a b shared with others: recip2(b), then quotient2(a, b, that) for each a. On ARM64
// it is Markstein's correction, exactly the rounded quotient without dividing: y = 1/b rounded and
// q0 = a*y within an ulp of a/b make r = a - b*q0 exact when fused, and q0 + r*y rounds to a/b.
// Elsewhere (no fused multiply-add in SSE2) the plain division.
static inline f64x2 recip2(f64x2 b) {
#if defined(__aarch64__)
	f64x2 const one = { 1, 1 };
	return one / b;
#else
	return b;
#endif
}

static inline f64x2 quotient2(f64x2 a, f64x2 b, f64x2 y) {
#if defined(__aarch64__)
	float64x2_t const q0 = vmulq_f64((float64x2_t) a, (float64x2_t) y);
	float64x2_t const r = vfmsq_f64((float64x2_t) a, q0, (float64x2_t) b);
	return (f64x2) vfmaq_f64(q0, r, (float64x2_t) y);
#else
	(void) y;
	return a / b;
#endif
}

#if defined(__arm__)
// One quotient a/b on 32-bit ARM, y being 1/b where fused: Markstein's correction in the copy for
// VFPv4, the plain division elsewhere.
static inline __attribute__((always_inline)) double quotient1(double a, double b, double y, bool fused) {
#if defined(FUSED_COPY)
	if (fused) {
		double const q0 = a * y;
		double const r = __builtin_fma(-q0, b, a);
		return __builtin_fma(r, y, q0);
	}
#endif
	(void) y;
	(void) fused;
	return a / b;
}
#endif

// A vertex's 1/W, and its color and texture coordinates times it: what the edges interpolate.
struct EdgeEnd {
	double iw, r, g, b, s, t;
};

static void edgeEnd(const struct Vertex* v, struct EdgeEnd* e) {
	e->iw = 1.0 / (v->w ? (double) v->w : 1.0);
	e->r = v->r * e->iw;
	e->g = v->g * e->iw;
	e->b = v->b * e->iw;
	e->s = v->s * e->iw;
	e->t = v->t * e->iw;
}

// A W-buffered depth from W, as the 24-bit depth buffer holds it.
static inline int32_t wDepth(double w) {
	return w > 0xFFFFFF ? 0xFFFFFF : (int32_t) w;
}

static void edgeAt(const struct Vertex* a, const struct Vertex* b, const struct EdgeEnd* ea, const struct EdgeEnd* eb, int y, struct Span* out) {
	double const dy = (double) (b->sy - a->sy);
	double const f = dy != 0 ? (double) (y - a->sy) / dy : 0.0;
	out->ex = a->sx + (b->sx - a->sx) * f;
	out->x = (int32_t) (out->ex + 0.5);
	out->xMajor = false;
	out->runMin = out->runMax = out->x;
	out->vertical = a != b && a->sx == b->sx;
	out->iw = ea->iw + (eb->iw - ea->iw) * f;
	out->r = ea->r + (eb->r - ea->r) * f;
	out->g = ea->g + (eb->g - ea->g) * f;
	out->b = ea->b + (eb->b - ea->b) * f;
	out->s = ea->s + (eb->s - ea->s) * f;
	out->t = ea->t + (eb->t - ea->t) * f;
	out->depth = a->depth + ((double) b->depth - a->depth) * f;
}

static int debugPolygon;
static int16_t debugWriter[192][256];

// The debugging switches, read once: NDS_3DPIX=x,y reports one pixel, NDS_3DDUMP=frame lists a
// frame's polygons, NDS_3DLOG logs each frame, NDS_NO_EDGE turns edge marking off.
static struct {
	bool read;
	bool pixel;
	int pixelX, pixelY;
	bool dump;
	uint32_t dumpFrame;
	bool log;
	bool noEdge;
} debug3d;

static void readDebug3d(void) {
	if (debug3d.read) {
		return;
	}
	debug3d.read = true;
	const char* pixel = getenv("NDS_3DPIX");
	if (pixel && strchr(pixel, ',')) {
		debug3d.pixel = true;
		debug3d.pixelX = atoi(pixel);
		debug3d.pixelY = atoi(strchr(pixel, ',') + 1);
	}
	const char* dump = getenv("NDS_3DDUMP");
	debug3d.dump = dump != NULL;
	debug3d.dumpFrame = dump ? (uint32_t) atoi(dump) : 0;
	debug3d.log = getenv("NDS_3DLOG") != NULL;
	debug3d.noEdge = getenv("NDS_NO_EDGE") != NULL;
}

// renderPolygon's body, compiled once for each byW: every vertex with the same W, a power of two.
// Then 1/W is exact and the same everywhere (its step along each edge and the span is 0), so each
// quotient by it is exactly the product with W. Two copies, as the multiplying loop beside the
// dividing one costs the other loops registers.
static inline __attribute__((always_inline)) void drawPolygon(struct NDS* nds, const struct Polygon* p, int bandTop, int bandBottom, bool byW, bool fused) {
	struct Gpu3D* g = nds->gpu3d;
	uint16_t const d3 = g->r.disp3dcnt;
	uint32_t const attr = p->attr;
	int const mode = (attr >> 4) & 3;
	int const polyAlpha = (int) ((attr >> 16) & 0x1F);
	int const id = (int) ((attr >> 24) & 0x3F);
	bool const wire = polyAlpha == 0;
	bool const textured = (d3 & 1) && ((p->texParam >> 26) & 7) != 0;
	const uint32_t* const decoded = textured ? g->polyTex[p - g->lastPolys] : NULL;
	int const texShift = 3 + (int) ((p->texParam >> 20) & 7);
	bool const depthEqual = attr & (1u << 14);
	bool const updateDepth = attr & (1u << 11);
	bool const fog = attr & (1u << 15);
	int const n = p->count;
	// "Polygon Size": opaque polygons (but wire-frames) without edge marking and anti-aliasing, and
	// translucent ones without alpha blending, leave out their lower and right edges; every polygon
	// leaves out vertical right edges, but line segments.
	int64_t area = 0;
	for (int i = 0; i < n; ++i) {
		const struct Vertex* a = &p->v[i];
		const struct Vertex* b = &p->v[i + 1 < n ? i + 1 : 0];
		area += (int64_t) a->sx * b->sy - (int64_t) b->sx * a->sy;
	}
	bool const line = area == 0;
	bool const small = !line && ((!p->translucent && !wire && !(d3 & 0x30)) || (p->translucent && !(d3 & 8)));
	int const top = p->minY < 0 ? 0 : p->minY;
	int bottom = p->maxY > 191 ? 191 : p->maxY;
	if (small && p->maxY <= 191 && p->maxY > p->minY) {
		bottom = p->maxY - 1;
	}
	int const first = top > bandTop ? top : bandTop;
	int const last = bottom < bandBottom ? bottom : bandBottom;
	if (first > last) {
		return;
	}
	struct EdgeEnd ends[10];
	// Green or blue the same as red at every vertex interpolates the same (the same operations on
	// the same values), so it divides once; toon and highlight shading read red alone.
	bool sameG = true, sameB = true;
	for (int i = 0; i < n; ++i) {
		sameG &= p->v[i].g == p->v[i].r || mode == 2;
		sameB &= p->v[i].b == p->v[i].r || mode == 2;
	}
	for (int i = 0; i < n; ++i) {
		edgeEnd(&p->v[i], &ends[i]);
	}
	for (int y = first; y <= last; ++y) {
		// The polygon's extent on this line, from where its edges cross it. An edge that moves more
		// than a pixel per line (x-major) covers every pixel it passes on the line, so polygons that
		// meet along such edges leave no gaps.
		struct Span spans[20];
		int found = 0;
		int coverMin = INT32_MAX, coverMax = INT32_MIN;
		for (int i = 0; i < n; ++i) {
			// The next vertex without dividing (a 32-bit ARM host calls a function to).
			int const next = i + 1 < n ? i + 1 : 0;
			const struct Vertex* a = &p->v[i];
			const struct Vertex* b = &p->v[next];
			int y0 = a->sy < b->sy ? a->sy : b->sy;
			int y1 = a->sy < b->sy ? b->sy : a->sy;
			if (y < y0 || y > y1) {
				continue;
			}
			int const dx = b->sx - a->sx, dy = b->sy - a->sy;
			int runMin = 0, runMax = -1;
			// More than a pixel a line, whichever way the polygon's vertices go round.
			if (dy != 0 && (dx < 0 ? -dx : dx) > (dy < 0 ? -dy : dy) && y < y1) {
				const struct Vertex* lo = a->sy < b->sy ? a : b;
				const struct Vertex* hi = a->sy < b->sy ? b : a;
				double const ex0 = lo->sx + (double) (hi->sx - lo->sx) * (y - lo->sy) / (hi->sy - lo->sy);
				double const ex1 = lo->sx + (double) (hi->sx - lo->sx) * (y + 1 - lo->sy) / (hi->sy - lo->sy);
				int const c0 = (int) (ex0 + 0.5), c1 = (int) (ex1 + 0.5);
				int const cmin = c0 < c1 ? c0 : c1, cmax = c0 < c1 ? c1 : c0;
				coverMin = cmin < coverMin ? cmin : coverMin;
				coverMax = cmax > coverMax ? cmax : coverMax;
				runMin = cmin;
				runMax = cmax;
			}
			const struct EdgeEnd* ea = &ends[i];
			const struct EdgeEnd* eb = &ends[next];
			if (y0 == y1) {
				edgeAt(a, a, ea, ea, y, &spans[found++]);
				edgeAt(b, b, eb, eb, y, &spans[found++]);
			} else {
				edgeAt(a, b, ea, eb, y, &spans[found++]);
				if (runMax >= runMin) {
					spans[found - 1].xMajor = true;
					spans[found - 1].runMin = runMin;
					spans[found - 1].runMax = runMax;
				}
			}
		}
		if (found == 0) {
			continue;
		}
		struct Span left = spans[0], right = spans[0];
		for (int i = 1; i < found; ++i) {
			if (spans[i].x < left.x) {
				left = spans[i];
			}
			if (spans[i].x > right.x) {
				right = spans[i];
			}
		}
		int lx = left.x, rx = right.x;
		if (coverMin < lx) {
			lx = coverMin;
		}
		if (coverMax > rx) {
			rx = coverMax;
		}
		if (!line && (small || (right.vertical && rx == right.x)) && rx > lx) {
			--rx;
		}
		// With anti-aliasing, an opaque polygon's left edge starts at the pixel it crosses, as the
		// right edge of the neighbor sharing it ends there: rounded half up, an edge crossing past a
		// pixel's middle would leave that pixel to the neighbor alone, its edge blending with what
		// is behind the mesh rather than with this polygon.
		if ((d3 & 0x10) && !p->translucent && !wire && mode != 3 && !left.xMajor && !left.vertical) {
			int crossed = (int) left.ex;
			crossed -= crossed > left.ex;
			lx = crossed < lx ? crossed : lx;
		}
		// Where a line segment's two sides are one edge that isn't x-major, anti-aliasing gives it one
		// pixel a line, covered as a left edge's: from the right as well it would hardly show. A single
		// dot does hardly show (GBATEK: not at all).
		bool const thin = line && (d3 & 0x10) && !p->translucent && !wire && mode != 3 && p->minY < p->maxY
				&& !left.xMajor && !right.xMajor && right.ex - left.ex < 0.01 && left.ex - right.ex < 0.01;
		if (thin) {
			rx = lx;
		}
		int const x0 = lx < 0 ? 0 : lx;
		int const x1 = rx > 255 ? 255 : rx;
		double const width = (double) (right.x - left.x);
		// The span's position and depth along it, two pixels at a time (1/W follows for the pixels
		// drawn).
		double fs[258];
		int32_t depthInts[260];
#if !defined(__arm__)
		f64x2 const zero = { 0, 0 }, tiny = { 1e-9, 1e-9 };
		f64x2 const iwLeft = { left.iw, left.iw }, iwStep = { right.iw - left.iw, right.iw - left.iw };
		// A W-buffered span's W, which is also the reciprocal its colors and coordinates take (recip2).
		double ws[260];
#endif
#if defined(__arm__)
		// 32-bit ARM's NEON has no doubles: the same operations a lane at a time, where the vectors
		// would go through memory.
		{
			double const dLeft = left.depth, dStep = right.depth - left.depth;
			double const iwL = left.iw, iwS = right.iw - left.iw;
			bool const wBuffered = p->wBuffer;
			int const along = x0 - left.x;
			double next0 = width > 0 ? (double) along / width : 0, next1 = width > 0 ? (double) (along + 1) / width : 0;
			// The positions and the width are integers of 9 bits and a sign, where the corrected
			// quotient is the division's (checked for every pair).
			double const per = fused && width > 0 ? 1 / width : 0;
			for (int x = x0; x <= x1; x += 2) {
				double f0 = next0, f1 = next1;
				if (width > 0) {
					next0 = quotient1((double) (x + 2 - left.x), width, per, fused);
					next1 = quotient1((double) (x + 3 - left.x), width, per, fused);
				}
				f0 = f0 < 0 ? 0 : f0;
				f1 = f1 < 0 ? 0 : f1;
				f0 = f0 > 1 ? 1 : f0;
				f1 = f1 > 1 ? 1 : f1;
				fs[x] = f0;
				fs[x + 1] = f1;
				if (wBuffered) {
					depthInts[x] = wDepth(1.0 / (iwL + iwS * f0));
					depthInts[x + 1] = wDepth(1.0 / (iwL + iwS * f1));
				} else {
					depthInts[x] = (int32_t) (dLeft + dStep * f0);
					depthInts[x + 1] = (int32_t) (dLeft + dStep * f1);
				}
			}
		}
#else
		{
			f64x2 const w2 = { width, width }, two = { 2, 2 }, one = { 1, 1 }, top = { 0xFFFFFF, 0xFFFFFF };
			f64x2 const dLeft = { left.depth, left.depth }, dStep = { right.depth - left.depth, right.depth - left.depth };
			// Each pair's division starts a pair ahead, so an in-order core works on while it runs.
			f64x2 along = { (double) (x0 - left.x), (double) (x0 + 1 - left.x) };
			f64x2 next = width > 0 ? along / w2 : zero;
			// The positions and the width are integers of 9 bits and a sign, where the corrected
			// quotient is the division's (checked for every pair).
			f64x2 const per = width > 0 ? recip2(w2) : zero;
			bool const wBuffered = p->wBuffer;
			next = pick2(next < zero, zero, next);
			next = pick2(next > one, one, next);
			f64x2 nextW = wBuffered ? one / (iwLeft + iwStep * next) : zero;
			for (int x = x0; x <= x1; x += 2) {
				f64x2 const f = next, w = nextW;
				along += two;
				if (width > 0) {
					next = quotient2(along, w2, per);
					next = pick2(next < zero, zero, next);
					next = pick2(next > one, one, next);
				}
				f64x2 d;
				if (!wBuffered) {
					d = dLeft + dStep * f;
				} else {
					nextW = one / (iwLeft + iwStep * next);
					d = pick2(w > top, top, w);
					if (!byW) {
						memcpy(&ws[x], &w, sizeof(w));
					}
				}
				memcpy(&fs[x], &f, sizeof(f));
				// Depths are below 2^24, so the signed conversion is the unsigned one.
				i32x2 const di = toInt2(d);
				memcpy(&depthInts[x], &di, sizeof(di));
			}
		}
#endif
		// The pixels that pass the depth and stencil tests, then their colors and texture
		// coordinates two at a time, their texels, their blending four at a time, and the writes.
		int at[258], drawn = 0;
		uint8_t edges[260], unders[260];
		bool anyUnder = false;
		int x = x0;
		// With anti-aliasing, an opaque polygon's pixel behind an edge pixel but in front of the layer
		// under it goes into that layer instead (unders), so a mesh's edges blend with their neighbors
		// rather than with what is behind the mesh.
		bool const under = (d3 & 0x10) && !p->translucent && !wire && mode != 3;
		// Four at a time where the test is the plain or the equal depth test alone.
		if (!wire && mode != 3) {
			i32x4 const lx = { left.x, left.x, left.x, left.x }, rx2 = { right.x, right.x, right.x, right.x };
			i32x4 const ramp = { 0, 1, 2, 3 };
			bool const rowEdge = y == p->minY || y == p->maxY;
			for (; x + 3 <= x1; x += 4) {
				i32x4 const xs = x + ramp;
				i32x4 const d = load4i(&depthInts[x]);
				i32x4 const old = load4i((const int32_t*) &g->depthBuf[y][x]);
				i32x4 const pass = depthEqual ? (i32x4) (d + 0x200 >= old) & (i32x4) (d <= old + 0x200) : (i32x4) (d < old);
				i32x4 const edge = (i32x4) (xs <= lx) | (i32x4) (xs >= rx2);
				bool const inside = x > left.x && x + 3 < right.x;
				if ((inside || rowEdge) && all4(pass)) {
					store4i(&at[drawn], xs);
					store4b(&edges[drawn], rowEdge ? 0x01010101u : 0);
					store4b(&unders[drawn], 0);
					drawn += 4;
					continue;
				}
				i32x4 beneath = { 0, 0, 0, 0 };
				if (under && load4b(&g->coverage[y][x]) != 0x1F1F1F1Fu) {
					for (int i = 0; i < 4; ++i) {
						beneath[i] = !pass[i] && g->coverage[y][x + i] < 31 && (uint32_t) d[i] < g->belowDepth[y][x + i] ? -1 : 0;
					}
					anyUnder |= !none4(beneath);
				}
				if (none4(pass | beneath)) {
					continue;
				}
				// Every pixel is written and those that pass are kept, without branches.
				for (int i = 0; i < 4; ++i) {
					edges[drawn] = rowEdge || edge[i];
					unders[drawn] = beneath[i] != 0;
					at[drawn] = x + i;
					drawn -= pass[i] | beneath[i];
				}
			}
		}
		for (; x <= x1; ++x) {
			bool const edge = x <= left.x || x >= right.x || y == p->minY || y == p->maxY;
			if (wire && !edge) {
				continue;
			}
			uint32_t const depth = (uint32_t) depthInts[x];
			uint32_t const old = g->depthBuf[y][x];
			// "Equal" allows +/-200h.
			bool const pass = depthEqual ? (depth + 0x200 >= old && depth <= old + 0x200) : depth < old;
			if (mode == 3) {
				// Shadow polygons: ID 0 marks the stencil where it passes the depth test; the others
				// draw where it isn't marked, over pixels of another ID, clearing it as they go.
				if (id == 0) {
					if (pass) {
						g->stencil[y][x] = 1;
					}
					continue;
				}
				if (g->stencil[y][x]) {
					g->stencil[y][x] = 0;
					continue;
				}
				if (!pass || g->attrId[y][x] == id) {
					continue;
				}
			} else if (!pass) {
				if (under && g->coverage[y][x] < 31 && depth < g->belowDepth[y][x]) {
					edges[drawn] = edge;
					unders[drawn] = true;
					anyUnder = true;
					at[drawn++] = x;
				}
				continue;
			}
			edges[drawn] = edge;
			unders[drawn] = false;
			at[drawn++] = x;
		}
		if (!drawn) {
			continue;
		}
		at[drawn] = at[drawn - 1];
		// Whether the pixels are a run without gaps. Then positions are read from the span as they lie,
		// the one after an odd count's last being the last's again.
		bool const run = at[drawn - 1] - at[0] == drawn - 1;
		if (run) {
			fs[at[drawn - 1] + 1] = fs[at[drawn - 1]];
#if !defined(__arm__)
			ws[at[drawn - 1] + 1] = ws[at[drawn - 1]];
#endif
		}
		// Anti-aliasing (DISP3DCNT bit 4), for opaque polygons: how much of each pixel the polygon
		// covers, from 1 to 31 (all of it) in 32nds. Beside an edge that moves a pixel or less a line,
		// the share of the pixel on the polygon's side of where it crosses the line; along an x-major
		// edge's pixels on the line, rising from the outside in.
		uint8_t covs[258];
		bool const aa = (d3 & 0x10) && !p->translucent && !wire && mode != 3;
		if (aa) {
			// Pixels past the left edge's and before the right edge's are covered whole: only those from
			// each end inwards are worked out.
			memset(covs, 31, (size_t) drawn);
			int from = 0, to = drawn;
			while (from < drawn && (left.xMajor ? at[from] <= left.runMax : at[from] + 1 - left.ex < 1)) {
				++from;
			}
			while (to > from && (right.xMajor ? at[to - 1] >= right.runMin : right.ex - at[to - 1] < 1)) {
				--to;
			}
			for (int k = 0; k < drawn; ++k) {
				if (k == from) {
					k = to;
					if (k >= drawn) {
						break;
					}
				}
				int const px = at[k];
				double c = 1;
				if (left.xMajor) {
					if (px >= left.runMin && px <= left.runMax) {
						c = (double) (px - left.runMin + 1) / (left.runMax - left.runMin + 2);
					}
				} else {
					double const l = px + 1 - left.ex;
					c = l < c ? l : c;
				}
				if (right.xMajor) {
					if (px >= right.runMin && px <= right.runMax) {
						double const r = (double) (right.runMax - px + 1) / (right.runMax - right.runMin + 2);
						c = r < c ? r : c;
					}
				} else if (!thin) {
					double const r = right.ex - px;
					c = r < c ? r : c;
				}
				int const v = (int) (c * 31 + 0.5);
				covs[k] = (uint8_t) (v < 1 ? 1 : v > 31 ? 31 : v);
			}
		}
		int32_t vrs[260], vgs[260], vbs[260], tss[260], tts[260];
#if defined(__arm__)
		// A lane at a time on 32-bit ARM, as the span above: the same operations, the same elements
		// written (pairs, the last pixel twice where the count is odd).
		{
			double const lr = left.r, sr = right.r - left.r, lg = left.g, sg = right.g - left.g;
			double const lb = left.b, sb = right.b - left.b, ls = left.s, ss = right.s - left.s;
			double const lt = left.t, st = right.t - left.t;
			double const iwLeft = left.iw, iwStep = right.iw - left.iw;
			double const w = (double) (p->v[0].w ? p->v[0].w : 1);
			int const pairs = (drawn + 1) & ~1;
			for (int k = 0; byW && k < pairs; ++k) {
				double const f = fs[at[k]];
				int32_t const r = (int32_t) nudged((lr + sr * f) * w);
				vrs[k] = r;
				vgs[k] = sameG ? r : (int32_t) nudged((lg + sg * f) * w);
				vbs[k] = sameB ? r : (int32_t) nudged((lb + sb * f) * w);
				if (textured) {
					tss[k] = (int32_t) nudged((ls + ss * f) * w) >> 4;
					tts[k] = (int32_t) nudged((lt + st * f) * w) >> 4;
				}
			}
			// The next pixel's 1/W (and its reciprocal where fused) starts a pixel ahead, so an
			// in-order core works on while the division runs.
			double fNext = 0, iwNext = 1, yNext = 0;
			if (!byW) {
				fNext = fs[at[0]];
				iwNext = iwLeft + iwStep * fNext;
				iwNext = iwNext == 0 ? 1e-9 : iwNext;
				yNext = fused ? 1 / iwNext : 0;
			}
			for (int k = 0; !byW && k < pairs; ++k) {
				double const f = fNext, iw = iwNext, y = yNext;
				if (k + 1 < pairs) {
					fNext = fs[at[k + 1]];
					iwNext = iwLeft + iwStep * fNext;
					iwNext = iwNext == 0 ? 1e-9 : iwNext;
					yNext = fused ? 1 / iwNext : 0;
				}
				// Colors are in 0-63.
				int32_t const r = (int32_t) nudged(quotient1(lr + sr * f, iw, y, fused));
				vrs[k] = r;
				vgs[k] = sameG ? r : (int32_t) nudged(quotient1(lg + sg * f, iw, y, fused));
				vbs[k] = sameB ? r : (int32_t) nudged(quotient1(lb + sb * f, iw, y, fused));
				if (textured) {
					tss[k] = (int32_t) nudged(quotient1(ls + ss * f, iw, y, fused)) >> 4;
					tts[k] = (int32_t) nudged(quotient1(lt + st * f, iw, y, fused)) >> 4;
				}
			}
		}
#else
		(void) fused;
		{
			f64x2 const lr = { left.r, left.r }, sr2 = { right.r - left.r, right.r - left.r };
			f64x2 const lg = { left.g, left.g }, sg2 = { right.g - left.g, right.g - left.g };
			f64x2 const lb = { left.b, left.b }, sb2 = { right.b - left.b, right.b - left.b };
			f64x2 const ls = { left.s, left.s }, ss2 = { right.s - left.s, right.s - left.s };
			f64x2 const lt = { left.t, left.t }, st2 = { right.t - left.t, right.t - left.t };
			double const w = (double) (p->v[0].w ? p->v[0].w : 1);
			f64x2 const wv = { w, w };
			const double* const along = &fs[at[0]];
			for (int k = 0; byW && k < drawn; k += 2) {
				f64x2 f;
				if (run) {
					memcpy(&f, &along[k], sizeof(f));
				} else {
					f = (f64x2) { fs[at[k]], fs[at[k + 1]] };
				}
				i32x2 const r = toInt2(nudged2((lr + sr2 * f) * wv));
				i32x2 const gg = sameG ? r : toInt2(nudged2((lg + sg2 * f) * wv));
				i32x2 const bb = sameB ? r : toInt2(nudged2((lb + sb2 * f) * wv));
				memcpy(&vrs[k], &r, sizeof(r));
				memcpy(&vgs[k], &gg, sizeof(gg));
				memcpy(&vbs[k], &bb, sizeof(bb));
				if (textured) {
					i32x2 const ts = toInt2(nudged2((ls + ss2 * f) * wv)) >> 4;
					i32x2 const tt = toInt2(nudged2((lt + st2 * f) * wv)) >> 4;
					memcpy(&tss[k], &ts, sizeof(ts));
					memcpy(&tts[k], &tt, sizeof(tt));
				}
			}
			for (int k = 0; !byW && k < drawn; k += 2) {
				f64x2 f;
				if (run) {
					memcpy(&f, &along[k], sizeof(f));
				} else {
					f = (f64x2) { fs[at[k]], fs[at[k + 1]] };
				}
				f64x2 iw = iwLeft + iwStep * f;
				i64x2 const none = iw == zero;
				iw = pick2(none, tiny, iw);
#if defined(__aarch64__)
				f64x2 per;
				if (p->wBuffer) {
					f64x2 w;
					if (run) {
						memcpy(&w, &ws[at[0] + k], sizeof(w));
					} else {
						w = (f64x2) { ws[at[k]], ws[at[k + 1]] };
					}
					per = pick2(none, 1 / tiny, w);
				} else {
					per = recip2(iw);
				}
#else
				f64x2 const per = recip2(iw);
#endif
				// Colors are in 0-63.
				i32x2 const r = toInt2(nudged2(quotient2(lr + sr2 * f, iw, per)));
				i32x2 const gg = sameG ? r : toInt2(nudged2(quotient2(lg + sg2 * f, iw, per)));
				i32x2 const bb = sameB ? r : toInt2(nudged2(quotient2(lb + sb2 * f, iw, per)));
				memcpy(&vrs[k], &r, sizeof(r));
				memcpy(&vgs[k], &gg, sizeof(gg));
				memcpy(&vbs[k], &bb, sizeof(bb));
				if (textured) {
					i32x2 const ts = toInt2(nudged2(quotient2(ls + ss2 * f, iw, per))) >> 4;
					i32x2 const tt = toInt2(nudged2(quotient2(lt + st2 * f, iw, per))) >> 4;
					memcpy(&tss[k], &ts, sizeof(ts));
					memcpy(&tts[k], &tt, sizeof(tt));
				}
			}
		}
#endif
		int32_t trs[260], tgs[260], tbs[260], tas[260], srs[260], sgs[260], sbs[260];
		uint32_t const param = p->texParam;
		int const texWidth = 8 << ((param >> 20) & 7), texHeight = 8 << ((param >> 23) & 7);
		if (decoded) {
			// Read as they are blended, four at a time; lanes past the last pixel read texel 0.
			for (int k = drawn; k < ((drawn + 3) & ~3); ++k) {
				tss[k] = tts[k] = 0;
			}
		} else {
			for (int k = 0; k < drawn; ++k) {
				int tr = 63, tg = 63, tb = 63, ta = 31;
				if (textured) {
					texel(nds, p->texParam, p->palette, tss[k], tts[k], &tr, &tg, &tb, &ta);
					if (debug3d.pixel && debugPolygon >= 0 && debug3d.pixelX == at[k] && debug3d.pixelY == y) {
						fprintf(stderr, "pixel %d,%d poly %d s %d t %d rgb %d %d %d a %d f %.3f left.x %d right.x %d\n", at[k], y, debugPolygon, tss[k], tts[k], tr, tg, tb, ta, fs[at[k]], left.x, right.x);
					}
				}
				trs[k] = tr;
				tgs[k] = tg;
				tbs[k] = tb;
				tas[k] = ta;
			}
		}
		// Toon and highlight shading take their color from the table at the red component.
		if (mode == 2) {
			for (int k = 0; k < drawn; ++k) {
				uint16_t c = g->r.toonTable[(vrs[k] >> 1) & 31];
				srs[k] = expand(c & 0x1F);
				sgs[k] = expand((c >> 5) & 0x1F);
				sbs[k] = expand((c >> 10) & 0x1F);
			}
		}
		for (int k = drawn; k < ((drawn + 3) & ~3); ++k) {
			vrs[k] = vgs[k] = vbs[k] = trs[k] = tgs[k] = tbs[k] = tas[k] = srs[k] = sgs[k] = sbs[k] = 0;
		}
		// Texture blending ("DS 3D Texture Blending"); alpha is 5-bit, so its product is over 32.
		uint32_t colors[260];
		int const va = wire ? 31 : polyAlpha;
		for (int k = 0; k < drawn; k += 4) {
			i32x4 const vr = load4i(&vrs[k]), vg = load4i(&vgs[k]), vb = load4i(&vbs[k]);
			i32x4 tr, tg, tb, ta;
			if (decoded) {
				i32x4 const s4 = wrap4(load4i(&tss[k]), texWidth, param & (1u << 16), param & (1u << 18));
				i32x4 const t4 = wrap4(load4i(&tts[k]), texHeight, param & (1u << 17), param & (1u << 19));
				i32x4 const index = (t4 << texShift) + s4;
				u32x4 const v = { decoded[index[0]], decoded[index[1]], decoded[index[2]], decoded[index[3]] };
				tr = (i32x4) (v & 63);
				tg = (i32x4) ((v >> 6) & 63);
				tb = (i32x4) ((v >> 12) & 63);
				ta = (i32x4) (v >> 24);
			} else {
				tr = load4i(&trs[k]);
				tg = load4i(&tgs[k]);
				tb = load4i(&tbs[k]);
				ta = load4i(&tas[k]);
			}
			i32x4 const vav = { va, va, va, va };
			i32x4 r = vr, gr = vg, b = vb, a = vav;
			switch (mode) {
			case 1:
				if (textured) {
					i32x4 const inv = 63 - ta;
					i32x4 const mr = div64(tr * ta + vr * inv), mg = div64(tg * ta + vg * inv), mb = div64(tb * ta + vb * inv);
					i32x4 const zero = (i32x4) (ta == 0), full = (i32x4) (ta == 31);
					r = pick4(zero, vr, pick4(full, tr, mr));
					gr = pick4(zero, vg, pick4(full, tg, mg));
					b = pick4(zero, vb, pick4(full, tb, mb));
				}
				break;
			case 2: {
				i32x4 const sr = load4i(&srs[k]), sg = load4i(&sgs[k]), sb = load4i(&sbs[k]);
				r = div64((tr + 1) * (sr + 1) - 1);
				gr = div64((tg + 1) * (sg + 1) - 1);
				b = div64((tb + 1) * (sb + 1) - 1);
				if (d3 & 2) {
					i32x4 const top = { 63, 63, 63, 63 };
					r = pick4((i32x4) (r + sr > 63), top, r + sr);
					gr = pick4((i32x4) (gr + sg > 63), top, gr + sg);
					b = pick4((i32x4) (b + sb > 63), top, b + sb);
				}
				a = div32((ta + 1) * (vav + 1) - 1);
				break;
			}
			default:
				if (textured) {
					r = div64((tr + 1) * (vr + 1) - 1);
					gr = div64((tg + 1) * (vg + 1) - 1);
					b = div64((tb + 1) * (vb + 1) - 1);
					a = div32((ta + 1) * (vav + 1) - 1);
				}
				break;
			}
			// As pack has it.
			store4i((int32_t*) &colors[k], r | gr << 6 | b << 12 | a << 24);
		}
		uint32_t* const outRow = g->out[y];
		uint32_t* const depthRow = g->depthBuf[y];
		// Opaque pixels side by side four at a time, unless the alpha test leaves those out too.
		bool const four = !debug3d.dump && !((d3 & 4) && g->r.alphaRef >= 31);
		uint32_t const ids = (uint32_t) id * 0x01010101u, fogs = fog ? F_FOG * 0x01010101u : 0;
		int one = 0;
		for (int k = 0; k < drawn; ++k) {
			if (four && k >= one) {
				while (k + 3 < drawn && at[k + 3] == at[k] + 3 && !(anyUnder && load4b(&unders[k])) && all4((i32x4) ((load4i((const int32_t*) &colors[k]) >> 24) == 31))) {
					int const x = at[k];
					i32x4 const color = load4i((const int32_t*) &colors[k]);
					if (aa) {
						store4i((int32_t*) &g->below[y][x], load4i((const int32_t*) &outRow[x]));
						store4i((int32_t*) &g->belowDepth[y][x], load4i((const int32_t*) &depthRow[x]));
						store4b(&g->coverage[y][x], load4b(&covs[k]));
					} else if (d3 & 0x10) {
						store4b(&g->coverage[y][x], 0x1F1F1F1Fu);
					}
					store4i((int32_t*) &outRow[x], color);
					store4i((int32_t*) &depthRow[x], load4i(&depthInts[x]));
					store4b(&g->attrId[y][x], ids);
					store4b(&g->flags[y][x], fogs | load4b(&edges[k]) * F_EDGE);
					k += 4;
				}
				if (k >= drawn) {
					break;
				}
				// The next four one at a time.
				one = k + 4;
			}
			int const x = at[k];
			uint32_t const color = colors[k];
			int r = (int) (color & 63), gr = (int) ((color >> 6) & 63), b = (int) ((color >> 12) & 63), a = (int) (color >> 24);
			uint32_t const depth = (uint32_t) depthInts[x];
			// Alpha test; fully transparent pixels draw nothing.
			if (a == 0 || ((d3 & 4) && a <= g->r.alphaRef)) {
				continue;
			}
			// Into the layer under an edge pixel (anti-aliasing): opaque pixels alone.
			if (unders[k]) {
				if (a == 31) {
					g->below[y][x] = pack(r, gr, b, 31);
					g->belowDepth[y][x] = depth;
				}
				continue;
			}
			if (a < 31) {
				// Not twice over a translucent pixel of the same polygon ID.
				if ((g->flags[y][x] & F_TRANS) && g->transId[y][x] == id) {
					continue;
				}
				uint32_t const oldPixel = g->out[y][x];
				int const oa = (int) ((oldPixel >> 24) & 0x1F);
				if ((d3 & 8) && oa != 0) {
					int orr = (int) (oldPixel & 63), og = (int) ((oldPixel >> 6) & 63), ob = (int) ((oldPixel >> 12) & 63);
					r = (r * (a + 1) + orr * (31 - a)) / 32;
					gr = (gr * (a + 1) + og * (31 - a)) / 32;
					b = (b * (a + 1) + ob * (31 - a)) / 32;
					a = a > oa ? a : oa;
				}
				g->out[y][x] = pack(r, gr, b, a);
				if (d3 & 0x10) {
					g->coverage[y][x] = 31;
				}
				// The fog flag ANDs with a translucent polygon's.
				g->flags[y][x] = (uint8_t) ((g->flags[y][x] & (fog ? 0xFF : ~F_FOG)) | F_TRANS);
				g->transId[y][x] = (uint8_t) id;
				if (updateDepth) {
					g->depthBuf[y][x] = depth;
				}
			} else {
				if (debug3d.dump) {
					debugWriter[y][x] = (int16_t) debugPolygon;
				}
				if (aa) {
					// What the pixel showed before, which an edge blends with.
					g->below[y][x] = g->out[y][x];
					g->belowDepth[y][x] = g->depthBuf[y][x];
					g->coverage[y][x] = covs[k];
				} else if (d3 & 0x10) {
					g->coverage[y][x] = 31;
				}
				g->out[y][x] = pack(r, gr, b, 31);
				g->depthBuf[y][x] = depth;
				g->attrId[y][x] = (uint8_t) id;
				g->flags[y][x] = (uint8_t) ((fog ? F_FOG : 0) | (edges[k] ? F_EDGE : 0));
			}
		}
	}
}

static __attribute__((noinline)) void renderPolygonPlain(struct NDS* nds, const struct Polygon* p, int bandTop, int bandBottom) {
	drawPolygon(nds, p, bandTop, bandBottom, false, false);
}

static __attribute__((noinline)) void renderPolygonByW(struct NDS* nds, const struct Polygon* p, int bandTop, int bandBottom) {
	drawPolygon(nds, p, bandTop, bandBottom, true, false);
}

#if defined(FUSED_COPY)
static __attribute__((noinline, target("fpu=neon-vfpv4"))) void renderPolygonFused(struct NDS* nds, const struct Polygon* p, int bandTop, int bandBottom) {
	drawPolygon(nds, p, bandTop, bandBottom, false, true);
}

// The copy takes VFPv4 and NEON (Linux's HWCAP_VFPv4 and HWCAP_NEON).
static bool fusedOk(void) {
	unsigned long const hwcap = getauxval(AT_HWCAP);
	return (hwcap & (1ul << 16)) && (hwcap & (1ul << 12));
}
#endif

// Whether every vertex has the same W, a power of two (a 0 counting as 1, as edgeEnd takes it): the
// quotients by 1/W are then products by W.
static bool sameSimpleW(const struct Polygon* p) {
	bool sameW = true;
	for (int i = 1; i < p->count; ++i) {
		sameW &= p->v[i].w == p->v[0].w;
	}
	int32_t const w = p->v[0].w ? p->v[0].w : 1;
	return sameW && w > 0 && !(w & (w - 1));
}

// Draws a polygon's lines from bandTop to bandBottom, with the products where byW (sameSimpleW).
static void renderPolygon(struct NDS* nds, const struct Polygon* p, int bandTop, int bandBottom, bool byW) {
	if (byW) {
		renderPolygonByW(nds, p, bandTop, bandBottom);
		return;
	}
#if defined(FUSED_COPY)
	if (fusedOk()) {
		renderPolygonFused(nds, p, bandTop, bandBottom);
		return;
	}
#endif
	renderPolygonPlain(nds, p, bandTop, bandBottom);
}

// Auto-sorted translucent polygons draw from the top of the screen down.
static int compareTranslucent(const void* a, const void* b) {
	const struct Polygon* pa = *(const struct Polygon* const*) a;
	const struct Polygon* pb = *(const struct Polygon* const*) b;
	if (pa->maxY != pb->maxY) {
		return pa->maxY - pb->maxY;
	}
	if (pa->minY != pb->minY) {
		return pa->minY - pb->minY;
	}
	return pa < pb ? -1 : pa > pb;
}

// The rear plane's depth and ID, which edge marking also compares against at the screen edges.
static uint32_t rearDepth(const struct Gpu3D* g) {
	uint32_t const cd = g->r.clearDepth & 0x7FFF;
	return cd * 0x200 + ((cd + 1) / 0x8000) * 0x1FF;
}

// Draws the lines from top to bottom: the rear plane, then the polygons in order (phase 0), or
// edge marking and fog once every band has its polygons (phase 1).
static void renderBand(struct NDS* nds, int top, int bottom, int phase) {
	struct Gpu3D* g = nds->gpu3d;
	uint16_t const d3 = g->r.disp3dcnt;
	uint32_t const cc = g->r.clearColor;
	int const clearAlpha = (int) ((cc >> 16) & 0x1F);
	int const clearId = (int) ((cc >> 24) & 0x3F);
	uint32_t const clearDepth = rearDepth(g);
	if (phase == 0) {
		// The rear plane: CLEAR_COLOR and CLEAR_DEPTH, or bitmaps in texture slots 2 and 3.
		uint32_t const plain = pack(expand(cc & 0x1F), expand((cc >> 5) & 0x1F), expand((cc >> 10) & 0x1F), clearAlpha);
		for (int y = top; y <= bottom; ++y) {
			if (debug3d.dump) {
				memset(debugWriter[y], 0xFF, sizeof(debugWriter[y]));
			}
			memset(g->attrId[y], clearId, sizeof(g->attrId[y]));
			memset(g->transId[y], 0xFF, sizeof(g->transId[y]));
			memset(g->stencil[y], 0, sizeof(g->stencil[y]));
			if (d3 & 0x10) {
				memset(g->coverage[y], 31, sizeof(g->coverage[y]));
			}
			if (!(d3 & 0x4000)) {
				u32x4 const color = { plain, plain, plain, plain };
				u32x4 const depth = { clearDepth, clearDepth, clearDepth, clearDepth };
				for (int x = 0; x < 256; x += 4) {
					memcpy(&g->out[y][x], &color, sizeof(color));
					memcpy(&g->depthBuf[y][x], &depth, sizeof(depth));
				}
				memset(g->flags[y], (cc & 0x8000) ? F_FOG : 0, sizeof(g->flags[y]));
				continue;
			}
			for (int x = 0; x < 256; ++x) {
				int bx = (x + (g->r.clearOffset & 0xFF)) & 255;
				int by = (y + ((g->r.clearOffset >> 8) & 0xFF)) & 255;
				uint32_t off = (uint32_t) (by * 256 + bx) * 2;
				uint16_t c = texWord16(nds, 0x40000 + off);
				uint16_t dd = texWord16(nds, 0x60000 + off);
				uint32_t d = dd & 0x7FFFu;
				g->out[y][x] = pack(expand(c & 0x1F), expand((c >> 5) & 0x1F), expand((c >> 10) & 0x1F), (c & 0x8000) ? 31 : 0);
				g->depthBuf[y][x] = d * 0x200 + ((d + 1) / 0x8000) * 0x1FF;
				g->flags[y][x] = (dd & 0x8000) ? F_FOG : 0;
			}
		}
		for (int i = 0; i < g->orderCount; ++i) {
			if (g->orderLines[i].maxY >= top && g->orderLines[i].minY <= bottom) {
				const struct Polygon* poly = g->order[i];
				debugPolygon = (int) (poly - g->lastPolys);
				renderPolygon(nds, poly, top, bottom, g->orderLines[i].byW);
			}
		}
		return;
	}
	// Edge marking: opaque polygon edges next to a pixel of another ID further away; at the screen
	// edges, against the rear plane's ID.
	if ((d3 & 0x20) && !debug3d.noEdge) {
		static const int dx[4] = { -1, 1, 0, 0 }, dy[4] = { 0, 0, -1, 1 };
		for (int y = top; y <= bottom; ++y) {
			for (int x = 0; x < 256; ++x) {
				// Eight pixels at a time without an edge among them.
				if (!(x & 7)) {
					uint64_t flags8;
					memcpy(&flags8, &g->flags[y][x], 8);
					if (!(flags8 & 0x0101010101010101ull * F_EDGE)) {
						x += 7;
						continue;
					}
				}
				if (!(g->flags[y][x] & F_EDGE)) {
					continue;
				}
				int const id = g->attrId[y][x];
				uint32_t const dep = g->depthBuf[y][x];
				bool mark = false;
				for (int k = 0; k < 4 && !mark; ++k) {
					int nx = x + dx[k], ny = y + dy[k];
					int nid = clearId;
					uint32_t ndep = clearDepth;
					if (nx >= 0 && nx < 256 && ny >= 0 && ny < 192) {
						nid = g->attrId[ny][nx];
						ndep = g->depthBuf[ny][nx];
					}
					mark = nid != id && dep < ndep;
				}
				if (debug3d.pixel && debug3d.pixelX == x && debug3d.pixelY == y) {
					fprintf(stderr, "edge %d,%d id %d depth %06x mark %d |", x, y, id, dep, mark);
					for (int k = 0; k < 4; ++k) {
						int nx = x + dx[k], ny = y + dy[k];
						if (nx >= 0 && nx < 256 && ny >= 0 && ny < 192) {
							fprintf(stderr, " (%d,%d id %d d %06x)", nx, ny, g->attrId[ny][nx], g->depthBuf[ny][nx]);
						}
					}
					fprintf(stderr, "\n");
				}
				if (mark) {
					uint16_t c = g->r.edgeColor[id >> 3];
					int a = (int) ((g->out[y][x] >> 24) & 0x1F);
					g->out[y][x] = pack(expand(c & 0x1F), expand((c >> 5) & 0x1F), expand((c >> 10) & 0x1F), a);
				}
			}
		}
	}
	// Fog by depth through the density table (worked out per depth in fogTableFor), four pixels at
	// a time.
	if (d3 & 0x80) {
		uint32_t const fc = g->r.fogColor;
		uint32_t const fr = (uint32_t) expand(fc & 0x1F), fg = (uint32_t) expand((fc >> 5) & 0x1F), fb = (uint32_t) expand((fc >> 10) & 0x1F);
		uint32_t const fa = (fc >> 16) & 0x1F;
		u32x4 const colorR = { fr, fr, fr, fr }, colorG = { fg, fg, fg, fg }, colorB = { fb, fb, fb, fb }, colorA = { fa, fa, fa, fa };
		bool const alphaOnly = d3 & 0x40;
		for (int y = top; y <= bottom; ++y) {
			for (int x = 0; x < 256; x += 4) {
				uint32_t flags4;
				memcpy(&flags4, &g->flags[y][x], 4);
				if (!(flags4 & 0x01010101u * F_FOG)) {
					continue;
				}
				u32x4 const fogged = { g->flags[y][x] & F_FOG, g->flags[y][x + 1] & F_FOG, g->flags[y][x + 2] & F_FOG, g->flags[y][x + 3] & F_FOG };
				u32x4 const d = { g->fogDensity[g->depthBuf[y][x] >> 9], g->fogDensity[g->depthBuf[y][x + 1] >> 9], g->fogDensity[g->depthBuf[y][x + 2] >> 9], g->fogDensity[g->depthBuf[y][x + 3] >> 9] };
				u32x4 const inv = 128 - d;
				u32x4 px;
				memcpy(&px, &g->out[y][x], sizeof(px));
				u32x4 r = px & 63, gg = (px >> 6) & 63, b = (px >> 12) & 63, a = (px >> 24) & 0x1F;
				// Below 2^16 in every lane, so 16-bit multiplies do.
				if (!alphaOnly) {
					r = (mul16u(colorR, d) + mul16u(r, inv)) >> 7;
					gg = (mul16u(colorG, d) + mul16u(gg, inv)) >> 7;
					b = (mul16u(colorB, d) + mul16u(b, inv)) >> 7;
				}
				a = (mul16u(colorA, d) + mul16u(a, inv)) >> 7;
				u32x4 const out = r | gg << 6 | b << 12 | a << 24;
				u32x4 const mask = (u32x4) (fogged != 0);
				px = (out & mask) | (px & ~mask);
				memcpy(&g->out[y][x], &px, sizeof(px));
			}
		}
	}
	// Anti-aliasing: an opaque polygon's edge pixels mixed with what they covered, by how much of
	// each the polygon covers. Over a transparent pixel the color stays and the coverage becomes the
	// alpha.
	if (d3 & 0x10) {
		for (int y = top; y <= bottom; ++y) {
			for (int x = 0; x < 256; ++x) {
				if (!(x & 7)) {
					uint64_t c8;
					memcpy(&c8, &g->coverage[y][x], 8);
					if (c8 == 0x1F1F1F1F1F1F1F1Full) {
						x += 7;
						continue;
					}
				}
				int const c = g->coverage[y][x];
				if (c >= 31) {
					continue;
				}
				uint32_t const top = g->out[y][x], back = g->below[y][x];
				int const ta = (int) ((top >> 24) & 0x1F), ba = (int) ((back >> 24) & 0x1F);
				if (ba == 0) {
					g->out[y][x] = (top & 0x3FFFF) | (uint32_t) (ta * c / 31) << 24;
					continue;
				}
				int const r = ((int) (top & 63) * c + (int) (back & 63) * (31 - c)) / 31;
				int const gg = ((int) ((top >> 6) & 63) * c + (int) ((back >> 6) & 63) * (31 - c)) / 31;
				int const b = ((int) ((top >> 12) & 63) * c + (int) ((back >> 12) & 63) * (31 - c)) / 31;
				int const a = (ta * c + ba * (31 - c)) / 31;
				g->out[y][x] = pack(r, gg, b, a);
			}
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

struct Helper {
	struct RenderThread* t;
	// Counted from 1 (the rendering thread is 0).
	int index;
};

static struct Helper helperArgs[MAX_BANDS];

// Task i of a frame: the first two chunks' polygons, then each next chunk's polygons and the edges
// and fog of the chunk two before it, then the last two chunks' edges and fog.
static void taskOf(int i, int* phase, int* chunk) {
	if (i < 2) {
		*phase = 0;
		*chunk = i;
	} else if (i >= TASKS - 2) {
		*phase = 1;
		*chunk = i - TASKS + CHUNKS;
	} else if (i & 1) {
		*phase = 1;
		*chunk = (i - 3) / 2;
	} else {
		*phase = 0;
		*chunk = i / 2 + 1;
	}
}

static void chunksReset(struct RenderThread* t) {
	atomic_store(&t->nextTask, 0);
	for (int c = 0; c < CHUNKS; ++c) {
		atomic_store(&t->done[0][c], false);
		atomic_store(&t->done[1][c], false);
	}
}

static void chunkRun(struct NDS* nds, struct RenderThread* t, int phase, int c) {
	renderBand(nds, c * CHUNK, c * CHUNK + CHUNK - 1, phase);
	atomic_store(&t->done[phase][c], true);
	if (phase && atomic_load(&t->lineWaiters)) {
		pthread_mutex_lock(&t->mutex);
		pthread_cond_broadcast(&t->lineCond);
		pthread_mutex_unlock(&t->mutex);
	}
}

// Whether the polygons that a chunk's edges and fog need, its own and those of the chunks beside
// it, are drawn.
static bool chunkReady(struct RenderThread* t, int c) {
	for (int n = c > 0 ? c - 1 : 0; n <= c + 1 && n < CHUNKS; ++n) {
		if (!atomic_load_explicit(&t->done[0][n], memory_order_acquire)) {
			return false;
		}
	}
	return true;
}

// Takes tasks until there are none left. A chunk's edges and fog that must wait for polygons other
// threads are drawing are put off, in order, while there are other tasks to do.
static void chunksWork(struct NDS* nds, struct RenderThread* t) {
	int later[CHUNKS], first = 0, last = 0;
	bool more = true;
	for (int spins = 0; more || first < last;) {
		if (first < last && chunkReady(t, later[first])) {
			chunkRun(nds, t, 1, later[first++]);
			spins = 0;
			continue;
		}
		int const i = more ? atomic_fetch_add(&t->nextTask, 1) : TASKS;
		if (i < TASKS) {
			int phase, c;
			taskOf(i, &phase, &c);
			if (phase) {
				later[last++] = c;
			} else {
				chunkRun(nds, t, 0, c);
			}
			continue;
		}
		more = false;
		// Spinning, then yielding: the thread with the chunk may be waiting for a core.
		if (first < last) {
			if (++spins < SPINS) {
				relax();
			} else {
				sched_yield();
			}
		}
	}
}

// Whether a helper is to draw the frame of generation now, or stop.
static bool helperCalled(const struct Helper* h, unsigned now, unsigned seen) {
	return now != seen && (h->index < (int) (now & 15) || atomic_load(&h->t->stop));
}

static void* bandHelper(void* argument) {
	struct Helper* h = argument;
	struct RenderThread* t = h->t;
	unsigned seen = 0;
	int const spinFor = ndsIdleSpins(), yields = ndsIdleYields();
	for (;;) {
		unsigned now;
		int spins = 0;
		while (!helperCalled(h, now = atomic_load_explicit(&t->generation, memory_order_acquire), seen)) {
			if (++spins < spinFor) {
				relax();
			} else if (spins < spinFor + yields) {
				sched_yield();
			} else {
				pthread_mutex_lock(&t->bandMutex);
				atomic_fetch_or(&t->sleeping, 1u << h->index);
				while (!helperCalled(h, atomic_load(&t->generation), seen)) {
					pthread_cond_wait(&t->bandCond[h->index], &t->bandMutex);
				}
				atomic_fetch_and(&t->sleeping, ~(1u << h->index));
				pthread_mutex_unlock(&t->bandMutex);
			}
		}
		seen = now;
		if (atomic_load(&t->stop)) {
			return NULL;
		}
		chunksWork(t->nds, t);
		atomic_fetch_add_explicit(&t->finished, 1, memory_order_release);
	}
}

// Draws a frame's chunks with the helpers, and returns when every task is done.
static void renderChunks(struct NDS* nds) {
	struct RenderThread* t = nds->gpu3d->thread;
	if (t->bands > 1 && !t->helpers) {
		t->nds = nds;
		pthread_mutex_init(&t->bandMutex, NULL);
		for (int i = 1; i < t->bands; ++i) {
			helperArgs[i] = (struct Helper) { t, i };
			pthread_cond_init(&t->bandCond[i], NULL);
			if (pthread_create(&t->helper[t->helpers], NULL, bandHelper, &helperArgs[i]) != 0) {
				pthread_cond_destroy(&t->bandCond[i]);
				break;
			}
			++t->helpers;
		}
		t->bands = t->helpers + 1;
		t->base = t->base < t->bands ? t->base : t->bands;
	}
	int const draw = atomic_load_explicit(&t->drawers, memory_order_relaxed) < t->bands ? atomic_load_explicit(&t->drawers, memory_order_relaxed) : t->bands;
	if (draw <= 1) {
		chunksWork(nds, t);
		return;
	}
	atomic_store(&t->finished, 0);
	// Sequentially consistent, as is the helpers' marking themselves asleep, so either a helper going
	// to sleep sees this frame or this sees it asleep.
	atomic_store(&t->generation, (atomic_load_explicit(&t->generation, memory_order_relaxed) & ~15u) + 16 + (unsigned) draw);
	unsigned const asleep = atomic_load(&t->sleeping) & ((1u << draw) - 2);
	if (asleep) {
		pthread_mutex_lock(&t->bandMutex);
		for (int i = 1; i < draw; ++i) {
			if (asleep & (1u << i)) {
				pthread_cond_signal(&t->bandCond[i]);
			}
		}
		pthread_mutex_unlock(&t->bandMutex);
	}
	chunksWork(nds, t);
	int spins = 0;
	while (atomic_load_explicit(&t->finished, memory_order_acquire) != (unsigned) draw - 1) {
		if (++spins < SPINS) {
			relax();
		} else {
			sched_yield();
		}
	}
}

// The fog density for each depth, interpolated between the table's boundaries; kept while the fog
// registers stay the same.
static void fogTableFor(struct Gpu3D* g, uint16_t d3) {
	int const shift = (d3 >> 8) & 15;
	uint16_t const key[3] = { (uint16_t) shift, g->r.fogOffset, 0 };
	if (g->fogValid && !memcmp(key, g->fogKey, sizeof(key)) && !memcmp(g->r.fogTable, g->fogKeyTable, 32)) {
		return;
	}
	memcpy(g->fogKey, key, sizeof(key));
	memcpy(g->fogKeyTable, g->r.fogTable, 32);
	g->fogValid = true;
	uint32_t const step = 0x400u >> shift;
	for (uint32_t z = 0; z < 0x8000; ++z) {
		int density;
		if (!step) {
			density = z <= g->r.fogOffset ? g->r.fogTable[0] : g->r.fogTable[31];
		} else if (z <= (uint32_t) g->r.fogOffset + step) {
			density = g->r.fogTable[0];
		} else {
			uint32_t pos = (z - g->r.fogOffset) / step - 1;
			uint32_t frac = (z - g->r.fogOffset) % step;
			density = pos >= 31 ? g->r.fogTable[31] : (int) ((g->r.fogTable[pos] * (step - frac) + g->r.fogTable[pos + 1] * frac) / step);
		}
		g->fogDensity[z] = (uint8_t) (density >= 127 ? 128 : density);
	}
}

// The order a frame's polygons are drawn in (g->order): the opaque ones as they were sent, then the
// translucent ones and shadows. And the fog's density for each depth, with fog on.
static void orderFrame(struct NDS* nds) {
	struct Gpu3D* g = nds->gpu3d;
	uint16_t const d3 = g->r.disp3dcnt;
	int const count = g->lastCount;
	const struct Polygon* polys = g->lastPolys;
	static const struct Polygon* translucent[MAX_POLYGONS];
	int nt = 0;
	g->orderCount = 0;
	for (int i = 0; i < count; ++i) {
		if (polys[i].translucent || ((polys[i].attr >> 4) & 3) == 3) {
			translucent[nt++] = &polys[i];
		} else {
			g->order[g->orderCount++] = &polys[i];
		}
	}
	if (!g->lastSort) {
		qsort(translucent, (size_t) nt, sizeof(translucent[0]), compareTranslucent);
	}
	for (int i = 0; i < nt; ++i) {
		g->order[g->orderCount++] = translucent[i];
	}
	for (int i = 0; i < g->orderCount; ++i) {
		const struct Polygon* p = g->order[i];
		g->orderLines[i].minY = (int16_t) p->minY;
		g->orderLines[i].maxY = (int16_t) p->maxY;
		g->orderLines[i].byW = sameSimpleW(p);
	}
	if (d3 & 0x80) {
		fogTableFor(g, d3);
	}
}

static void renderFrame(struct NDS* nds) {
	struct Gpu3D* g = nds->gpu3d;
	uint16_t const d3 = g->r.disp3dcnt;
	int const count = g->lastCount;
	struct Polygon* polys = g->lastPolys;
	if (debug3d.dump && debug3d.dumpFrame == g->r.frame) {
		for (int i = 0; i < count; ++i) {
			const struct Polygon* pp = &polys[i];
			fprintf(stderr, "poly %d attr %08x tex %08x pal %04x n %d:", i, pp->attr, pp->texParam, pp->palette, pp->count);
			for (int k = 0; k < pp->count; ++k) {
				const struct Vertex* v = &pp->v[k];
				fprintf(stderr, " [%d,%d d%06x | %d %d %d %d | c%d,%d,%d st%d,%d]", v->sx, v->sy, v->depth, v->x, v->y, v->z, v->w, v->r, v->g, v->b, v->s, v->t);
			}
			fprintf(stderr, "\n");
		}
	}
	if (debug3d.log) {
		int opaque = 0, shadows = 0;
		for (int i = 0; i < count; ++i) {
			opaque += !polys[i].translucent;
			shadows += ((polys[i].attr >> 4) & 3) == 3;
		}
		fprintf(stderr, "3d frame %u: %d polygons (%d opaque, %d shadow), clear %08x depth %04x, disp3dcnt %04x, viewport %08x | commands %u vertices %u culled %u far %u clipped %u swaps %u fifo %d swapPending %d\n", g->r.frame, count, opaque, shadows, g->r.clearColor, g->r.clearDepth, d3, g->viewport, debugCommands, debugVertices, debugCulled, debugFar, debugClipped, debugSwaps, g->fifoCount, g->swapPending);
	}
	uint32_t lastParam = 0, lastPalette = 0;
	const uint32_t* lastTex = NULL;
	for (int i = 0; i < count; ++i) {
		uint32_t const param = polys[i].texParam;
		g->polyTex[i] = NULL;
		if (!(d3 & 1) || !((param >> 26) & 7)) {
			continue;
		}
		if (!lastTex || param != lastParam || polys[i].palette != lastPalette) {
			lastParam = param;
			lastPalette = polys[i].palette;
			lastTex = texDecoded(nds, param, lastPalette);
		}
		g->polyTex[i] = lastTex;
	}
	orderFrame(nds);
	chunksReset(g->thread);
	if (!(debug3d.dump && debug3d.dumpFrame == g->r.frame)) {
		renderChunks(nds);
		return;
	}
	// A frame being listed: each phase over all lines, the polygons' writers listed in between.
	renderBand(nds, 0, 191, 0);
	{
		FILE* f = fopen("writers.txt", "w");
		for (int y = 0; y < 192; ++y) {
			for (int x = 0; x < 256; ++x) {
				fprintf(f, "%d %d %d %06x id %d d %06x fl %d\n", x, y, debugWriter[y][x], g->out[y][x] & 0x3FFFF, g->attrId[y][x], g->depthBuf[y][x], g->flags[y][x]);
			}
		}
		fclose(f);
	}
	renderBand(nds, 0, 191, 1);
	for (int c = 0; c < CHUNKS; ++c) {
		atomic_store(&g->thread->done[0][c], true);
		atomic_store(&g->thread->done[1][c], true);
	}
}

static void* renderThread(void* argument) {
	struct RenderThread* t = argument;
	pthread_mutex_lock(&t->mutex);
	for (;;) {
		while (!t->pending && !t->quit) {
			pthread_cond_wait(&t->cond, &t->mutex);
		}
		if (t->quit) {
			break;
		}
		pthread_mutex_unlock(&t->mutex);
		renderFrame(t->nds);
		pthread_mutex_lock(&t->mutex);
		t->pending = false;
		atomic_store(&t->busy, false);
		pthread_cond_broadcast(&t->cond);
	}
	pthread_mutex_unlock(&t->mutex);
	return NULL;
}

static void startRender(struct NDS* nds);
// Whether the frame gpu3dRender sets up waits (frame skipping): when the next frame is to be skipped,
// but not if it captures, as a capture draws its lines. DISPCAPCNT's enable set at line 214 is for the
// next frame, as a capture clears it at line 191.
static bool deferring(struct NDS* nds) {
	return nds->gpu3d->thread->deferNext && !(nds->dispcapcnt & 0x80000000u);
}

// The frame the renderer drew, written out where the software renderer would have drawn it.
static void rendererFinish(struct NDS* nds) {
	struct RenderThread* t = nds->gpu3d->thread;
	t->rendererDrawing = false;
	t->renderer.finish(t->renderer.user, nds, nds->gpu3d->out);
	video2dRelease3d();
}

bool gpu3dRendererDrawing(const struct NDS* nds) {
	const struct RenderThread* t = nds->gpu3d->thread;
	return t->rendererDrawing && !t->deferred;
}

void gpu3dSync(struct NDS* nds) {
	struct Gpu3D* g = nds->gpu3d;
	if (g->thread->deferred) {
		startRender(nds);
	}
	if (g->thread->rendererDrawing) {
		rendererFinish(nds);
	}
	if (!g->inFlight) {
		return;
	}
	struct RenderThread* t = g->thread;
	pthread_mutex_lock(&t->mutex);
	while (t->pending) {
		pthread_cond_wait(&t->cond, &t->mutex);
	}
	pthread_mutex_unlock(&t->mutex);
	g->inFlight = false;
}

// gpu3dSetAntiAlias's.
static bool antiAlias = true;

void gpu3dSetAntiAlias(bool follow) {
	antiAlias = follow;
}

// Takes the time of the last frame (the CPU side's, which waits for the 3D frame and whose threads
// the ones drawing it take turns with where there are few cores), run with the count set at the
// frame before, and sets the count for the next. Frames with the 3D engine off don't count.
static void chooseBands(struct RenderThread* t, int64_t frameTime) {
	if (!t->enabled || t->bands <= t->base) {
		return;
	}
	if (!t->tryFrame) {
		if (--t->untilTry > 0) {
			return;
		}
		t->tryTime[0] = t->tryTime[1] = 0;
	} else {
		// The first frame of each window is left out: its count's threads were just woken.
		int const at = t->tryFrame - 1;
		if (at % TRY_WINDOW) {
			t->tryTime[(at / TRY_WINDOW) & 1] += frameTime;
		}
		bool const last = t->tryFrame == TRY_WINDOW * TRY_WINDOWS;
		bool const lost = t->tryFrame == 2 * TRY_WINDOW && t->tryTime[1] > t->tryTime[0] + t->tryTime[0] / TRY_MARGIN;
		if (last || lost) {
			bool const more = last && t->tryTime[1] < t->tryTime[0] - t->tryTime[0] / TRY_MARGIN;
			atomic_store_explicit(&t->drawers, more ? t->bands : t->base, memory_order_relaxed);
			t->tryEvery = more != t->more ? TRY_EVERY : t->tryEvery * 2 < TRY_MOST ? t->tryEvery * 2 : TRY_MOST;
			t->more = more;
			t->tryFrame = 0;
			t->untilTry = t->tryEvery;
			return;
		}
	}
	atomic_store_explicit(&t->drawers, ((t->tryFrame / TRY_WINDOW) & 1) ? t->bands : t->base, memory_order_relaxed);
	t->tryFrame++;
}

void gpu3dRender(struct NDS* nds) {
	struct Gpu3D* g = nds->gpu3d;
	struct RenderThread* t = g->thread;
	int64_t const busy = ndsBusyNanos();
	int64_t const frameTime = busy - t->lastBusy;
	t->lastBusy = busy;
	gpu3dSyncGeometry(nds);
	// The CPU side's matrices go after a frame without reads of them (the geometry engine's are the
	// same now).
	g->cpuMatrices &= g->cpuMatricesRead;
	g->cpuMatricesRead = false;
	readDebug3d();
	if (!(nds->powcnt1 & 4)) {
		// A deferred frame would be cleared here, as it is.
		t->deferred = false;
		gpu3dSync(nds);
		video2dSync(nds);
		memset(g->target ? g->frame2 : g->frame, 0, sizeof(g->frame));
		g->lastValid = false;
		nds->video3dFrames++;
		return;
	}
	chooseBands(t, frameTime);
	// The registers go to the frame being drawn only once it's done: a frame like the last one
	// leaves it drawing on.
	struct RenderRegs r;
	memset(&r, 0, sizeof(r));
	memcpy(r.edgeColor, g->edgeColor, sizeof(r.edgeColor));
	r.alphaRef = g->alphaRef;
	r.clearColor = g->clearColor;
	r.clearDepth = g->clearDepth;
	r.clearOffset = g->clearOffset;
	r.fogColor = g->fogColor;
	r.fogOffset = g->fogOffset;
	memcpy(r.fogTable, g->fogTable, sizeof(r.fogTable));
	memcpy(r.toonTable, g->toonTable, sizeof(r.toonTable));
	r.disp3dcnt = antiAlias ? nds->disp3dcnt : nds->disp3dcnt & ~0x10;
	memcpy(r.texture, nds->vramPageTexture, sizeof(r.texture));
	memcpy(r.texPalette, nds->vramPageTexPalette, sizeof(r.texPalette));
	int const buffer = g->geometry ^ 1;
	int const count = g->polyCount[buffer];
	if (g->lastValid && !debug3d.dump && count == g->lastCount && g->manualSort[buffer] == g->lastSort && nds->vramMaps == g->lastMaps && !memcmp(&r, &g->lastR, sizeof(r)) && !memcmp(g->polys[buffer], g->lastPolys, (size_t) count * sizeof(struct Polygon))) {
		// A deferred frame like this one, for a frame that will be drawn, starts now as it would have.
		if (t->deferred && !deferring(nds)) {
			startRender(nds);
		}
		return;
	}
	// A deferred frame no line drew is replaced by this one.
	t->deferred = false;
	gpu3dSync(nds);
	g->lastR = r;
	g->r = r;
	texVramCopy(nds, g->r.texture, 32);
	texVramCopy(nds, g->r.texPalette, 8);
	g->lastCount = count;
	g->lastSort = g->manualSort[buffer];
	g->lastMaps = nds->vramMaps;
	memcpy(g->lastPolys, g->polys[buffer], (size_t) count * sizeof(struct Polygon));
	g->lastValid = true;
	nds->video3dFrames++;
	video2dDrawnA(nds, g->queuedAtFlip);
	g->queuedAtFlip = video2dQueued();
	g->target ^= 1;
	g->out = g->target ? g->frame2 : g->frame;
	atomic_store_explicit(&t->rendered[g->target], false, memory_order_relaxed);
	g->r.buffer = buffer;
	g->r.frame = nds->frame;
	if (deferring(nds)) {
		t->deferred = true;
		return;
	}
	startRender(nds);
}

// Draws the frame gpu3dRender set up: on the render thread, or here without one.
static void startRender(struct NDS* nds) {
	struct Gpu3D* g = nds->gpu3d;
	struct RenderThread* t = g->thread;
	t->deferred = false;
	if (t->renderer.draw) {
		orderFrame(nds);
		struct Gpu3dScene const scene = { g->order, g->orderCount, &g->r, g->fogDensity };
		if (t->renderer.draw(t->renderer.user, nds, &scene)) {
			t->rendererDrawing = true;
			atomic_store_explicit(&t->rendered[g->target], true, memory_order_relaxed);
			return;
		}
	}
	if (!t->enabled) {
		renderFrame(nds);
		return;
	}
	if (!t->started) {
		t->nds = nds;
		pthread_mutex_init(&t->mutex, NULL);
		pthread_cond_init(&t->cond, NULL);
		pthread_cond_init(&t->lineCond, NULL);
		if (pthread_create(&t->thread, NULL, renderThread, t) != 0) {
			t->enabled = false;
			renderFrame(nds);
			return;
		}
		t->started = true;
	}
	chunksReset(t);
	atomic_store(&t->drawing, g->target);
	pthread_mutex_lock(&t->mutex);
	t->pending = true;
	atomic_store(&t->busy, true);
	pthread_cond_broadcast(&t->cond);
	pthread_mutex_unlock(&t->mutex);
	g->inFlight = true;
}

void gpu3dSkipNext(struct NDS* nds, bool skip) {
	nds->gpu3d->thread->deferNext = skip;
}

void gpu3dNeed(struct NDS* nds) {
	struct RenderThread* t = nds->gpu3d->thread;
	if (t->deferred) {
		startRender(nds);
	}
	if (t->rendererDrawing) {
		rendererFinish(nds);
	}
}

void gpu3dSetRenderer(struct NDS* nds, const struct Gpu3dRenderer* renderer) {
	gpu3dSync(nds);
	struct RenderThread* t = nds->gpu3d->thread;
	atomic_store(&t->rendered[0], false);
	atomic_store(&t->rendered[1], false);
	t->renderer = renderer ? *renderer : (struct Gpu3dRenderer) { 0 };
	// The next frame is drawn even if it's like the last one: the new renderer has no picture of it.
	nds->gpu3d->lastValid = false;
}

void gpu3dTexels(struct NDS* nds, uint32_t param, uint32_t palette, uint8_t* texels) {
	int const width = 8 << ((param >> 20) & 7);
	int const height = 8 << ((param >> 23) & 7);
	for (int y = 0; y < height; ++y) {
		for (int x = 0; x < width; ++x) {
			int r, gr, b, a;
			texel(nds, param, palette, x, y, &r, &gr, &b, &a);
			uint8_t* out = texels + ((size_t) y * (size_t) width + (size_t) x) * 4;
			out[0] = (uint8_t) r;
			out[1] = (uint8_t) gr;
			out[2] = (uint8_t) b;
			out[3] = (uint8_t) a;
		}
	}
}

uint64_t gpu3dTextureStamp(struct NDS* nds, uint32_t param, uint32_t palette) {
	struct TexPage pages[TEX_PAGES];
	uint32_t start, length;
	texPaletteRange(nds, param, palette, &start, &length);
	int const count = texPalettePages(nds, start, length, pages, texPages(nds, param, pages));
	// FNV-1a over the pages' memory and when they last changed, with the parameters and the palette.
	uint64_t h = 0xCBF29CE484222325ull;
	uint64_t const words[2] = { param & 0x3FF0FFFFu, palette };
	for (int i = 0; i < 2 + 2 * count; ++i) {
		uint64_t const v = i < 2 ? words[i] : (i & 1) ? pages[(i - 2) / 2].gen : pages[(i - 2) / 2].memory;
		for (int b = 0; b < 64; b += 8) {
			h = (h ^ ((v >> b) & 0xFF)) * 0x100000001B3ull;
		}
	}
	return h;
}

void gpu3dRearBitmap(struct NDS* nds, uint16_t* colors, uint16_t* depths) {
	for (uint32_t i = 0; i < 256 * 256; ++i) {
		colors[i] = texWord16(nds, 0x40000 + i * 2);
		depths[i] = texWord16(nds, 0x60000 + i * 2);
	}
}

const uint32_t* gpu3dFrameLine(struct NDS* nds, int line, int buffer) {
	struct Gpu3D* const g = nds->gpu3d;
	struct RenderThread* t = g->thread;
	int const y = line < 0 ? 0 : line > 191 ? 191 : line;
	if (atomic_load(&t->busy) && atomic_load(&t->drawing) == buffer) {
		// While a frame is drawn, the line's chunk.
		atomic_bool* const done = &t->done[1][y / CHUNK];
		for (int spins = 0; spins < SPINS && !atomic_load_explicit(done, memory_order_acquire); ++spins) {
			relax();
		}
		if (!atomic_load_explicit(done, memory_order_acquire)) {
			pthread_mutex_lock(&t->mutex);
			atomic_fetch_add(&t->lineWaiters, 1);
			while (!atomic_load(done)) {
				pthread_cond_wait(&t->lineCond, &t->mutex);
			}
			atomic_fetch_sub(&t->lineWaiters, 1);
			pthread_mutex_unlock(&t->mutex);
		}
	}
	return (buffer ? g->frame2 : g->frame)[y];
}

int gpu3dBuffer(const struct NDS* nds) {
	return nds->gpu3d->target;
}

bool gpu3dRendered(const struct NDS* nds, int buffer) {
	return atomic_load_explicit(&nds->gpu3d->thread->rendered[buffer & 1], memory_order_relaxed);
}

const uint32_t* gpu3dLine(struct NDS* nds, int line) {
	struct Gpu3D* const g = nds->gpu3d;
	gpu3dSync(nds);
	return (g->target ? g->frame2 : g->frame)[line < 0 ? 0 : line > 191 ? 191 : line];
}

// A state holds the engine up to its per-pixel buffers (refilled by each frame drawn), then the
// polygons in both lists. The frame drawn last stays, as the 2D engines still show it. What points
// somewhere and what is kept to save work go in as zeros (see state.c): gpu3dStateLoad takes those from
// the running engine, or works them out again.
static size_t stateHead(void) {
	return offsetof(struct Gpu3D, depthBuf);
}

static void clearBytes(uint8_t* at, size_t offset, size_t size) {
	memset(at + offset, 0, size);
}

#define CLEAR3D(at, field) clearBytes(at, offsetof(struct Gpu3D, field), sizeof(((struct Gpu3D*) 0)->field))

size_t gpu3dStateRoom(void) {
	return stateHead() + 2 * (size_t) MAX_POLYGONS * sizeof(struct Polygon);
}

void gpu3dStateBegin(struct NDS* nds) {
	if (nds->gpu3d->thread->deferred) {
		startRender(nds);
	}
	gpu3dSyncGeometry(nds);
}

size_t gpu3dStateSize(struct NDS* nds) {
	struct Gpu3D* g = nds->gpu3d;
	gpu3dSyncGeometry(nds);
	return stateHead() + (size_t) (g->polyCount[0] + g->polyCount[1]) * sizeof(struct Polygon);
}

void gpu3dStateSave(struct NDS* nds, uint8_t* out) {
	struct Gpu3D* g = nds->gpu3d;
	gpu3dSync(nds);
	gpu3dSyncGeometry(nds);
	memcpy(out, g, stateHead());
	CLEAR3D(out, thread);
	CLEAR3D(out, geo);
	CLEAR3D(out, inFlight);
	CLEAR3D(out, cpuMatrices);
	CLEAR3D(out, cpuMatricesRead);
	CLEAR3D(out, cpu);
	CLEAR3D(out, polys);
	CLEAR3D(out, r.texture);
	CLEAR3D(out, r.texPalette);
	// (The frame the registers were taken at, for NDS_3DDUMP, and the polygon list drawn: a scene like
	// the last one isn't drawn again, which a state's next frame always is.)
	CLEAR3D(out, r.frame);
	CLEAR3D(out, r.buffer);
	CLEAR3D(out, fogDensity);
	CLEAR3D(out, fogKey);
	CLEAR3D(out, fogKeyTable);
	CLEAR3D(out, fogValid);
	CLEAR3D(out, texCache);
	CLEAR3D(out, polyTex);
	CLEAR3D(out, lastR);
	CLEAR3D(out, lastPolys);
	CLEAR3D(out, lastCount);
	CLEAR3D(out, lastSort);
	CLEAR3D(out, lastValid);
	CLEAR3D(out, lastMaps);
	CLEAR3D(out, order);
	CLEAR3D(out, orderCount);
	// The frame drawn last goes where frame is.
	if (g->target) {
		memcpy(out + offsetof(struct Gpu3D, frame), g->frame2, sizeof(g->frame));
	}
	out += stateHead();
	for (int b = 0; b < 2; ++b) {
		memcpy(out, g->polys[b], (size_t) g->polyCount[b] * sizeof(struct Polygon));
		// The vertices past a polygon's count are what an earlier one left in its place: zeros here.
		int const most = (int) (sizeof(g->polys[b][0].v) / sizeof(g->polys[b][0].v[0]));
		for (int i = 0; i < g->polyCount[b]; ++i) {
			int const count = g->polys[b][i].count < 0 ? 0 : g->polys[b][i].count > most ? most : g->polys[b][i].count;
			memset(out + offsetof(struct Polygon, v) + (size_t) count * sizeof(struct Vertex), 0, (size_t) (most - count) * sizeof(struct Vertex));
			out += sizeof(struct Polygon);
		}
	}
}

bool gpu3dStateLoad(struct NDS* nds, const uint8_t* in, size_t size) {
	struct Gpu3D* g = nds->gpu3d;
	if (size < stateHead()) {
		return false;
	}
	int counts[2];
	int geometry;
	memcpy(counts, in + offsetof(struct Gpu3D, polyCount), sizeof(counts));
	memcpy(&geometry, in + offsetof(struct Gpu3D, geometry), sizeof(geometry));
	if (counts[0] < 0 || counts[0] > MAX_POLYGONS || counts[1] < 0 || counts[1] > MAX_POLYGONS || (geometry & ~1)
	    || size != stateHead() + (size_t) (counts[0] + counts[1]) * sizeof(struct Polygon)) {
		return false;
	}
	// A frame deferred and not yet drawn is the old machine's: it isn't drawn now.
	g->thread->deferred = false;
	gpu3dSync(nds);
	gpu3dSyncGeometry(nds);
	struct Polygon* polys[2] = { g->polys[0], g->polys[1] };
	struct RenderThread* thread = g->thread;
	struct GeometryThread* geo = g->geo;
	struct Polygon* last = g->lastPolys;
	struct TexCache* texCache = g->texCache;
	// Run-ahead goes back to a state each frame: where a renderer's picture is of the frame the state
	// shows, that buffer stays the one shown.
	int kept = -1;
	for (int b = 0; b < 2; ++b) {
		if (gpu3dRendered(nds, b) && !memcmp(in + offsetof(struct Gpu3D, frame), b ? g->frame2 : g->frame, sizeof(g->frame))) {
			kept = b;
		}
	}
	memcpy(g, in, stateHead());
	in += stateHead();
	g->polys[0] = polys[0];
	g->polys[1] = polys[1];
	g->thread = thread;
	g->geo = geo;
	g->lastPolys = last;
	g->texCache = texCache;
	g->target = 0;
	if (kept == 1) {
		memcpy(g->frame2, g->frame, sizeof(g->frame));
		g->target = 1;
	}
	for (int b = 0; b < 2; ++b) {
		atomic_store_explicit(&thread->rendered[b], b == kept, memory_order_relaxed);
	}
	g->inFlight = false;
	g->cpuMatrices = false;
	g->cpuMatricesRead = false;
	geo->safeVertices = 0;
	// The fog table is worked out again, and the next frame isn't compared with the last one drawn
	// (the state's fields for these are zeros). The decoded textures stay: they are kept by their VRAM's
	// generation, which goes up where the state changes it (state.c).
	g->fogValid = false;
	g->lastValid = false;
	for (int b = 0; b < 2; ++b) {
		memcpy(g->polys[b], in, (size_t) counts[b] * sizeof(struct Polygon));
		in += (size_t) counts[b] * sizeof(struct Polygon);
	}
	return true;
}
