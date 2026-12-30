/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 * Licensed under the GNU General Public License, version 2 or (at your option) any later version: see LICENSE. */
#ifndef ARQ_NDS_GPU3D_H
#define ARQ_NDS_GPU3D_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

struct NDS;
struct Gpu3D;

struct Gpu3D* gpu3dCreate(void);
void gpu3dDestroy(struct Gpu3D*);
void gpu3dReset(struct NDS*);
uint32_t gpu3dRead(struct NDS*, uint32_t address, int size);
void gpu3dWrite(struct NDS*, uint32_t address, uint32_t value, int size);
// A DMA's words to GXFIFO from main RAM (source stepping by step bytes), as gpu3dWrite takes them.
void gpu3dFifoDma(struct NDS*, uint32_t source, int32_t step, uint32_t count);
void gpu3dVBlank(struct NDS*);
void gpu3dRender(struct NDS*);
// Frame skipping: whether the next frame's lines will be left undrawn. A 3D frame gpu3dRender sets up
// for it is then drawn only if something needs it: gpu3dNeed, before a line is drawn and when a
// capture (which draws its frame) is asked for, or anything that syncs with the render (gpu3dSync).
// It comes out as it would have at line 214, as nothing it reads changes until then without a sync.
void gpu3dSkipNext(struct NDS*, bool skip);
void gpu3dNeed(struct NDS*);
// Whether the GPU renderer is drawing a frame whose output hasn't been taken yet (gpu3dNeed takes it).
bool gpu3dRendererDrawing(const struct NDS*);
// Waits for a frame still rendering: before anything it reads changes, and before its output is used.
void gpu3dSync(struct NDS*);
// Waits for the geometry engine's thread to run the commands sent so far: before the CPU reads what
// they leave (registers, RAM counts, DISP3DCNT's overflow bit) and before a frame renders.
void gpu3dSyncGeometry(struct NDS*);
// For DISP3DCNT: syncs the geometry only when the commands sent since it last was could have
// overflowed polygon or vertex RAM (bit 13).
void gpu3dSyncOverflow(struct NDS*);
void gpu3dEvent(struct NDS*);
void gpu3dCheckDma(struct NDS*);
// The GXFIFO IRQ holds while its condition does.
void gpu3dCheckIrq(struct NDS*);
// The rendered 3D line for engine A's BG0: 256 pixels, alpha in bits 24-28 (0 = transparent), RGB
// in 6 bits each.
const uint32_t* gpu3dLine(struct NDS*, int line);
// The same, for the 2D engines' thread, from the buffer a line was queued with (gpu3dBuffer): it
// waits for a frame that is still rendering. A frame starts at line 214 (gpu3dRender) into the
// other buffer, and the lines after it wait for it here instead of the CPUs at line 0.
const uint32_t* gpu3dFrameLine(struct NDS*, int line, int buffer);
// Which of the two buffers holds the frame drawn last.
int gpu3dBuffer(const struct NDS*);
// Whether a renderer (gpu3dSetRenderer) has its own picture of the frame in that buffer; not where the
// frame came from a state that isn't of a frame it drew last.
bool gpu3dRendered(const struct NDS*, int buffer);
// Save states (state.c), once the geometry thread and the frame being drawn are done: the engine,
// the polygons in both lists and the frame drawn last.
size_t gpu3dStateSize(struct NDS*);
// The most gpu3dStateSize can be (both polygon lists full).
size_t gpu3dStateRoom(void);
// Before a state is saved: a frame deferred starts drawing, and the geometry thread is done.
// gpu3dStateSave waits for the frame, so the rest of the state can be copied while it draws.
void gpu3dStateBegin(struct NDS*);
void gpu3dStateSave(struct NDS*, uint8_t* out);
bool gpu3dStateLoad(struct NDS*, const uint8_t* in, size_t size);

#endif
