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
//
// Engine B has the same from row 193 on (its row 385 with BLDY and the master brightness alone). Each engine's
// words also say where its screen shows a texel that a display capture wrote and that still holds it,
// for the renderer's own copy of it at its resolution: a direct color bitmap BG's (op 1, 3 or 4 as for
// the 3D, or 5 blended by BLDALPHA over the layer below), or with VRAM display (op 1). Then
// video2dSourceInfo has, in rows 0-191 for engine A and 192-383 for engine B, bit 18 set, the bank in
// bits 16-17, the texel (its halfword's offset in the bank) in bits 0-15, and EVA and EVB in bits 19-23
// and 24-28.
void video2dKeep3dInfo(struct NDS*, bool on);
const uint32_t (*video2d3dInfo(void))[256];
const uint32_t (*video2dSourceInfo(void))[256];

// The display capture of the frame drawn last, while video2dKeep3dInfo is on, for the renderer to make
// again at its resolution (lines is 0 for none; the renderer sets it back to 0 once it has it).
struct Video2dCapture {
	int lines;
	// DISPCAPCNT, and the 3D frame's buffer the capture saw
	uint32_t dispcapcnt;
	int buffer3d;
	// Engine A's graphics before master brightness (RGB666), the capture's source A, and its words
	// as video2dKeep3dInfo's, for the 3D alone
	uint32_t graphics[192][256];
	uint32_t info[192][256];
	// Each line's word as video2dKeep3dInfo's row 192 has it (BLDY, BG0HOFS and the 3D buffer)
	uint32_t lineWords[192];
	// Source B: the VRAM halfword, with bit 16 set where it's a texel a capture wrote that still holds
	// it, which is texel (readTexel + line * 256 + x) & 0xFFFF of bank readBank
	uint32_t sourceB[192][256];
	int readBank;
	uint32_t readTexel;
};
struct Video2dCapture* video2dCapture(void);

// The rotated and scaled BGs (BG2 and BG3 in their affine, extended and bitmap modes) and OBJs, for
// the GPU renderer to sample again at its resolution, while video2dKeep3dInfo is on. Where one is on
// top, video2dSourceInfo has bit 31 set, which BG in bit 30 (BG2 or BG3) or for an OBJ bit 17 set and
// its number in bits 0-6, and EVA and EVB in bits 19-23 and 24-28, with video2dKeep3dInfo's words as
// for a captured texel.
//
// Each engine's lines (rows, engine B's after engine A's) have the BG palette's 256 colors (BGR555),
// then BG2's and BG3's registers from word 256 and 272: X and Y as the line starts, PA, PB, PC and PD,
// BGxCNT with the kind in bits 16-18 (0 rotated tiles, 1 extended tiles, 2 256-color bitmap, 3 direct
// color bitmap, 4 large bitmap), DISPCNT's extended palette bit in bit 20 and bit 31 set where the GPU
// can sample it, then the character, screen and bitmap bases. From VIDEO2D_AFFINE_OAM the OAM (a
// word for each two halfwords) and the OBJ palette, then DISPCNT and bit 31 of the next word set where
// the GPU can sample the line's OBJs. memory has each engine's BG VRAM and BG2's and BG3's extended
// palette slots (A's, then B's), then the OBJ VRAM and OBJ extended palettes, as the frame's last line
// saw them. any and objAny say which engines have lines to sample.
enum {
	VIDEO2D_AFFINE_VRAM_B = 0x80000,
	VIDEO2D_AFFINE_EXT = 0xA0000,
	VIDEO2D_AFFINE_OBJ_A = 0xA8000,
	VIDEO2D_AFFINE_OBJ_B = 0xE8000,
	VIDEO2D_AFFINE_OBJ_EXT = 0x108000,
	VIDEO2D_AFFINE_MEMORY = 0x10C000,
	VIDEO2D_AFFINE_OAM = 288,
	VIDEO2D_AFFINE_OBJ_PALETTE = 544,
	VIDEO2D_AFFINE_OBJ_LINE = 800,
	VIDEO2D_AFFINE_ROW = 804,
};
struct Video2dAffine {
	uint32_t rows[2][192][VIDEO2D_AFFINE_ROW];
	bool any[2], objAny[2];
	uint8_t memory[VIDEO2D_AFFINE_MEMORY];
	// A bit for each 16K page of memory copied again since the renderer took it (it clears them)
	uint32_t dirty[3];
};
struct Video2dAffine* video2dAffine(void);

#endif
