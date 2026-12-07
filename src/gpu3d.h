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
void gpu3dVBlank(struct NDS*);
void gpu3dRender(struct NDS*);
// Waits for a frame still rendering: before anything it reads changes, and before its output is used.
void gpu3dSync(struct NDS*);
// Waits for the geometry engine's thread to run the commands sent so far: before the CPU reads what
// they leave (registers, RAM counts, DISP3DCNT's overflow bit) and before a frame renders.
void gpu3dSyncGeometry(struct NDS*);
void gpu3dEvent(struct NDS*);
void gpu3dCheckDma(struct NDS*);
// The GXFIFO IRQ holds while its condition does.
void gpu3dCheckIrq(struct NDS*);
// The rendered 3D line for engine A's BG0: 256 pixels, alpha in bits 24-28 (0 = transparent), RGB
// in 6 bits each.
const uint32_t* gpu3dLine(struct NDS*, int line);
// The same, for the 2D engines' thread, which runs only while no frame is rendering.
const uint32_t* gpu3dFrameLine(struct NDS*, int line);
// Save states (state.c), once the geometry thread and the frame being drawn are done: the engine,
// the polygons in both lists and the frame drawn last.
size_t gpu3dStateSize(struct NDS*);
void gpu3dStateSave(struct NDS*, uint8_t* out);
bool gpu3dStateLoad(struct NDS*, const uint8_t* in, size_t size);

#endif
