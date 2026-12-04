/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 * Licensed under the GNU General Public License, version 2 or (at your option) any later version: see LICENSE. */
#ifndef ARQ_NDS_SPU_H
#define ARQ_NDS_SPU_H

#include <stdint.h>

struct NDS;
struct Spu;

struct Spu* spuCreate(void);
void spuDestroy(struct Spu*);
void spuReset(struct NDS*);
void spuStart(struct NDS*);
void spuEvent(struct NDS*, int64_t when);
uint32_t spuRead(struct NDS*, uint32_t address, int size);
void spuWrite(struct NDS*, uint32_t address, uint32_t value, int size);

// Wifi, on the ARM7 at 4800000h.
uint32_t wifiRead(struct NDS*, uint32_t address, int size);
void wifiWrite(struct NDS*, uint32_t address, uint32_t value, int size);

#endif
