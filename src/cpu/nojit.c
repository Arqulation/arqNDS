/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 * Licensed under the GNU General Public License, version 2 or (at your option) any later version: see LICENSE. */
#include "jit-internal.h"

// For a host with no backend: nothing is compiled, and Fast mode runs the block interpreter.

bool backendInit(struct Jit* jit) {
	(void) jit;
	return false;
}

bool backendCompile(struct Jit* jit, int core, struct Block* block, const struct JitInst* insts, struct JitLink* links, int* linkCount) {
	(void) jit;
	(void) core;
	(void) block;
	(void) insts;
	(void) links;
	(void) linkCount;
	return false;
}

void backendPatchJump(uint8_t* site, const void* target) {
	(void) site;
	(void) target;
}
