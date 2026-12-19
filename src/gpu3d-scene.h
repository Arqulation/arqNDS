/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 * Licensed under the GNU General Public License, version 2 or (at your option) any later version: see LICENSE. */
#ifndef ARQ_NDS_GPU3D_SCENE_H
#define ARQ_NDS_GPU3D_SCENE_H

// The 3D engine's frames as a renderer draws them: gpu3d.c's own, in software, or the GPU renderer
// (src/gpu), which draws them instead once gpu3dSetRenderer gives it.

#include <stdbool.h>
#include <stdint.h>

struct NDS;

struct Vertex {
	// Clip coordinates (20.12), then screen position and depth once a polygon is clipped.
	int32_t x, y, z, w;
	int32_t sx, sy;
	uint32_t depth;
	// 6-bit color and 12.4 texture coordinates.
	int32_t r, g, b;
	int32_t s, t;
};

struct Polygon {
	int count;
	struct Vertex v[10];
	uint32_t attr;
	uint32_t texParam;
	uint32_t palette;
	bool front;
	bool translucent;
	bool wBuffer;
	int minY, maxY;
};

// The registers and texture mapping as they were when the frame's rendering began (line 214).
struct RenderRegs {
	uint16_t edgeColor[8];
	uint8_t alphaRef;
	uint32_t clearColor;
	uint16_t clearDepth;
	uint16_t clearOffset;
	uint32_t fogColor;
	uint16_t fogOffset;
	uint8_t fogTable[32];
	uint16_t toonTable[32];
	uint16_t disp3dcnt;
	const uint8_t* texture[32];
	const uint8_t* texPalette[8];
	int buffer;
	uint32_t frame;
};

// A frame to draw: its polygons in the order they're drawn (the opaque ones as they were sent, then
// the translucent ones and shadows, sorted unless the frame asked for them as sent), its registers,
// and with fog on (DISP3DCNT bit 7) the fog's density, 0 to 128, for each depth >> 9.
struct Gpu3dScene {
	const struct Polygon* const* order;
	int count;
	const struct RenderRegs* regs;
	const uint8_t* fogDensity;
};

// A renderer that draws the frames in place of the software one. draw starts drawing a frame, or
// returns false to leave it to the software renderer. finish waits for the frame it drew and writes it
// into out as the software renderer would have: RGB666, with alpha in bits 24-28. Both are called on the
// CPUs' thread: draw at line 214 (or later, for a frame left until it's needed), finish before anything
// reads the frame.
struct Gpu3dRenderer {
	bool (*draw)(void* user, struct NDS* nds, const struct Gpu3dScene* scene);
	void (*finish)(void* user, struct NDS* nds, uint32_t (*out)[256]);
	void* user;
};

// Sets the renderer, or with NULL goes back to the software one. It stays through resets.
void gpu3dSetRenderer(struct NDS*, const struct Gpu3dRenderer* renderer);
// Whether the renderers follow the game's 3D anti-aliasing (DISP3DCNT bit 4), as they do unless this
// turns it off. Every console in the process follows it.
void gpu3dSetAntiAlias(bool follow);
// For a renderer, while it draws a frame: a texture's texels as the software renderer reads them,
// width by height with the rows packed, four bytes each: red, green and blue from 0 to 63, alpha from 0
// to 31. And a value that changes whenever the memory the texture is read from (its texels and its
// palette) changes, to keep it by.
void gpu3dTexels(struct NDS*, uint32_t param, uint32_t palette, uint8_t* texels);
uint64_t gpu3dTextureStamp(struct NDS*, uint32_t param, uint32_t palette);
// The rear plane's bitmap (DISP3DCNT bit 14) as the frame reads it: 256 by 256 color words and depth
// words, from texture slots 2 and 3.
void gpu3dRearBitmap(struct NDS*, uint16_t* colors, uint16_t* depths);

#endif
