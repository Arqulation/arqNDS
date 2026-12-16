/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 * Licensed under the GNU General Public License, version 2 or (at your option) any later version: see LICENSE. */
#ifndef ARQ_NDS_VIDEO_H
#define ARQ_NDS_VIDEO_H

#include <stdbool.h>
#include <stdint.h>

struct NDS;

// The ARM9's display registers: engine A at 000h-06Fh (with DISPSTAT and VCOUNT), engine B at
// 1000h-106Fh.
uint16_t videoReadRegister(struct NDS*, uint32_t offset);
void videoWriteRegister(struct NDS*, uint32_t offset, uint16_t value, uint16_t mask);
void video2dFrameStart(struct NDS*);
const uint8_t* vramSlot(const struct NDS*, uint16_t mask, int slot);

// Where engine A's 3D shows on its screen, for a picture that draws the 3D at a higher resolution
// than the 2D (the GPU renderer's). With it on, each line engine A draws leaves a word per pixel in
// rows 0-191: 0 where no 3D is on top, else how the 3D pixel goes (bits 18-20: 1 as it is, 2 blended
// by its alpha over the layer below, 3 brightened, 4 darkened) and the layer below it (RGB666 in bits
// 0-17). Row 192 has a word per line: BLDY's factor (bits 0-4), the master brightness's factor (5-9)
// and mode (10-11), BG0HOFS (12-20), the 3D frame's buffer (21), whether engine A is on the top
// screen (22) and whether the line shows engine A's graphics (23). It's only read between frames.
void video2dKeep3dInfo(struct NDS*, bool on);
const uint32_t (*video2d3dInfo(void))[256];

#endif
