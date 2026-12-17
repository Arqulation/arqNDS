/* Copyright (c) 2026 Magnominus
 * SPDX-License-Identifier: GPL-2.0-or-later */

// Lua scripts (script.c has what a script can do).

#ifndef ARQ_NDS_SCRIPT_H
#define ARQ_NDS_SCRIPT_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

struct NDS;

// Loads and runs a script, which stays until ndsScriptStop or another is loaded. False, with why in
// error (Lua's message), when it can't load or its first run fails.
bool ndsScriptLoad(struct NDS*, const char* path, char* error, size_t size);
void ndsScriptStop(void);
// What the script drew over a screen (0 top, 1 bottom) this frame: 256x192 pixels, 0xAARRGGBB, to
// lay over the picture; NULL when it drew nothing there.
const uint32_t* ndsScriptOverlay(int screen);

// Set while a script runs; then each frame's start and end go through it (nds.c).
extern bool ndsScripting;
void scriptFrameStart(struct NDS*);
void scriptFrameEnd(struct NDS*);

#endif
