/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 * Licensed under the GNU General Public License, version 2 or (at your option) any later version: see LICENSE. */
#ifndef ARQ_NDS_GPU_H
#define ARQ_NDS_GPU_H

// The 3D engine's frames drawn on the GPU, with Arqulators' gfx (Vulkan, or GL and GLES 3.0), at a whole
// number of times the console's resolution. gpu3d.c hands each frame over as it would draw it itself
// (gpu3d-scene.h): the rear plane, then the polygons in its order, then edge marking and fog. Each
// polygon's pixels follow the 3D engine's rules in the shaders, which read what the polygons before
// left under them (framebuffer fetch, which the GPU needs for now): the depth test, shadow polygons'
// mask, the polygon modes, alpha test, translucent IDs and blending. Textures are decoded as gpu3d.c's
// texel() reads them into an atlas, and kept until what they're read from changes.
//
// For now the frame comes back at the console's resolution, each pixel the render's at the middle of its
// block, into gpu3d.c's frame, for the 2D engines and display capture as before.
//
// Left for later: line polygons (no area), which the GPU leaves out; the GPU's own picture at its
// resolution, composed with the 2D engines'; GPUs without framebuffer fetch.

#include <stdbool.h>
#include <stddef.h>

#include "gfx.h"
#include "gpu3d-scene.h"

struct Gpu;

// The renderer on a device, drawing at scale times the console's resolution (1 to 8), or NULL with the
// reason in error.
struct Gpu* gpuCreate(GfxDevice* device, int scale, char* error, size_t errorSize);
void gpuDestroy(struct Gpu* gpu);
// What gpu3dSetRenderer takes to have the renderer draw the frames.
struct Gpu3dRenderer gpuRenderer(struct Gpu* gpu);

#endif
