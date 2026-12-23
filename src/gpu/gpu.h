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
// The frame comes back at the console's resolution, each pixel the render's at the middle of its block,
// into gpu3d.c's frame, for the 2D engines and display capture as before. gpuPicture draws a frontend's
// picture at the render's resolution: the 2D engines' screens at the console's, with the 3D at the
// render's wherever it shows.
//
// Line polygons (no area) are drawn as the 3D engine draws them at 1x, and at a larger scale stay a 1x
// pixel thick (scene.vert). Left for later: the 2D engines at the render's resolution; GPUs without
// framebuffer fetch.

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "gfx.h"
#include "gpu3d-scene.h"

struct Gpu;

// The renderer on a device, drawing at scale times the console's resolution (1 to 8), or NULL with the
// reason in error. fast: the Fast mode, which draws whole triangles with the GPU's own depth test and
// blending, without the 3D engine's edges, fog, anti-aliasing, shadow polygons or line-by-line rules,
// and needs no framebuffer fetch.
struct Gpu* gpuCreate(GfxDevice* device, int scale, bool fast, char* error, size_t errorSize);
void gpuDestroy(struct Gpu* gpu);
// What gpu3dSetRenderer takes to have the renderer draw the frames.
struct Gpu3dRenderer gpuRenderer(struct Gpu* gpu);
int gpuScale(const struct Gpu* gpu);
// Texture upscaling: textures go into the atlas at 1, 2 or 4 times their size, made larger with
// Scale2x (twice for 4), or with smooth an xBR-style filter that blends along edges, and are read there
// at that many texels a console texel. Before the first frame only. False when the larger atlas can't be
// made (the textures stay as they were).
bool gpuSetTextureScale(struct Gpu* gpu, int factor, bool smooth);

// The largest layout gpuPicture takes, at the console's resolution.
enum { GPU_LAYOUT_MAX_W = 2880, GPU_LAYOUT_MAX_H = 2880 };
// The largest inset screen, at the layout's resolution (three times the console's).
enum { GPU_UNDER_W = 768, GPU_UNDER_H = 576 };

// Draws the picture into target, scale times width by height (gpuScale, or less for a layout whose screens are
// all enlarged): layout is the screens as laid out at the
// console's resolution (0xFFRRGGBB, width a row), info video2d3dInfo's words (video.h), and top and bottom
// where the screens are in it and how many of its pixels a console pixel is (x below 0 for one not shown;
// where they overlap, the one with fewer is on top); copy, a second showing of one
// (x below 0 for none; then 1 for the top screen, 0 for the bottom, and its pixels a console pixel); and turns, the quarter turns
// clockwise the picture is given (the target the other way round for an odd count). The 3D frames at the render's resolution are
// drawn from the first call on, so the first picture has the console's.
// The background image (which 0), behind the screens in the space around them, or the overlay image
// (which 1), over everything: width by height 0xAARRGGBB words stretched over the picture as shown, or
// NULL for none. False when the texture can't be made (then there's none).
bool gpuSetImage(struct Gpu* gpu, int which, const uint32_t* pixels, int width, int height);
// under and insetAlpha make an inset screen see-through: insetAlpha 256ths of it shows over the large
// screen, whose layout pixels under it are in under (the inset's size, a row its width); 256 (or under
// NULL) for none.
// sources is video2dSourceInfo's words, for the screens' captured texels, and affine video2dAffine's
// (or NULL), for the rotated and scaled BGs sampled again at the render's resolution.
struct Video2dAffine;
void gpuPicture(struct Gpu* gpu, GfxTexture* target, int scale, const uint32_t* layout, int width, int height, const uint32_t (*info)[256],
                const uint32_t (*sources)[256], struct Video2dAffine* affine, const int top[3], const int bottom[3], const int copy[4],
                int turns, const uint32_t* under, int insetAlpha);
// The frame's display capture (video2dCapture's, which it marks taken) made again at the render's
// resolution, into the renderer's copy of the bank, for the pictures after this one.
struct Video2dCapture;
void gpuCapture(struct Gpu* gpu, struct Video2dCapture* capture);

#endif
