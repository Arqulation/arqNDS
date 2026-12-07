/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 * Licensed under the GNU General Public License, version 2 or (at your option) any later version: see LICENSE. */
#ifndef ARQ_NDS_SPU_H
#define ARQ_NDS_SPU_H

#include <stddef.h>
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
// Save states (state.c): the channels and capture units as they are.
size_t spuStateSize(void);
void spuStateSave(const struct NDS*, uint8_t* out);
void spuStateLoad(struct NDS*, const uint8_t* in);

// Wifi, on the ARM7 at 4800000h: wifiReset at power on, wifiEvent for EV_WIFI.
void wifiReset(struct NDS*);
void wifiEvent(struct NDS*, int64_t when);
uint32_t wifiRead(struct NDS*, uint32_t address, int size);
void wifiWrite(struct NDS*, uint32_t address, uint32_t value, int size);

#endif
