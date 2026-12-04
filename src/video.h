/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 * Licensed under the GNU General Public License, version 2 or (at your option) any later version: see LICENSE. */
#ifndef ARQ_NDS_VIDEO_H
#define ARQ_NDS_VIDEO_H

#include <stdint.h>

struct NDS;

// The ARM9's display registers: engine A at 000h-06Fh (with DISPSTAT and VCOUNT), engine B at
// 1000h-106Fh.
uint16_t videoReadRegister(struct NDS*, uint32_t offset);
void videoWriteRegister(struct NDS*, uint32_t offset, uint16_t value, uint16_t mask);
void video2dFrameStart(struct NDS*);
const uint8_t* vramSlot(const struct NDS*, uint16_t mask, int slot);

#endif
