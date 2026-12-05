/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 * Licensed under the GNU General Public License, version 2 or (at your option) any later version: see LICENSE. */
#include "dsi.h"

#include <stdlib.h>
#include <string.h>

// The DSi's two cameras: Aptina MT9V113 sensors on the I2C bus (ARM7) and the camera interface
// (ARM9) that takes their picture a few scanlines at a time through CAM_DAT, usually by NDMA
// ("DSi Cameras", "DSi Aptina Camera Initialization"). The sensors answer their registers and
// sequencer at once; a picture comes from the frontend's image for that camera, or test bars.

enum {
	REG_CHIP_VERSION = 0x0000,
	REG_PLL_CONTROL = 0x0014,
	REG_STANDBY_CONTROL = 0x0018,
	REG_RESET_MISC = 0x001A,
	REG_MCU_ADDRESS = 0x098C,
	REG_MCU_DATA = 0x0990,
	REG_CORE_301A = 0x301A,
	MCU_SEQ_CMD = 0x2103,
	MCU_SEQ_STATE = 0x2104,
	MCU_OUTPUT_WIDTH_A = 0x2703,
	MCU_OUTPUT_HEIGHT_A = 0x2705,
	MCU_OUTPUT_WIDTH_B = 0x2707,
	MCU_OUTPUT_HEIGHT_B = 0x2709,
	MCU_READ_MODE_A = 0x2717,
	MCU_READ_MODE_B = 0x272D,
	SEQ_STATE_PREVIEW = 3,
	SEQ_STATE_CAPTURE = 7,
	SEQ_STATE_STANDBY = 9,
};

static uint16_t mcu16(const struct Aptina* a, uint32_t at) {
	return (uint16_t) (a->mcu[at & 0x7FFF] << 8 | a->mcu[(at + 1) & 0x7FFF]);
}

static void setMcu16(struct Aptina* a, uint32_t at, uint16_t value) {
	a->mcu[at & 0x7FFF] = (uint8_t) (value >> 8);
	a->mcu[(at + 1) & 0x7FFF] = (uint8_t) value;
}

// The power-on values GBATEK lists.
void aptinaReset(struct Aptina* a) {
	memset(a, 0, sizeof(*a));
	static const uint16_t defaults[][2] = {
		{ 0x0000, 0x2280 }, { 0x0010, 0x0366 }, { 0x0012, 0x00F5 }, { 0x0014, 0x21F9 }, { 0x0018, 0x4029 },
		{ 0x001A, 0x0050 }, { 0x001E, 0x0400 }, { 0x0022, 0x0438 }, { 0x0028, 0x0001 }, { 0x3000, 0x2280 },
		{ 0x3002, 0x0004 }, { 0x3004, 0x0004 }, { 0x3006, 0x04BB }, { 0x3008, 0x064B }, { 0x300A, 0x0512 },
		{ 0x300C, 0x0886 }, { 0x3012, 0x0010 }, { 0x3014, 0x00F6 }, { 0x3016, 0x0111 },
	};
	for (size_t i = 0; i < sizeof(defaults) / sizeof(defaults[0]); ++i) {
		a->regs[defaults[i][0] / 2] = defaults[i][1];
	}
	a->mcu[0x2102] = 0x0F;
	a->mcu[MCU_SEQ_CMD] = 0x01;
	a->mcu[MCU_SEQ_STATE] = SEQ_STATE_STANDBY;
	setMcu16(a, MCU_OUTPUT_WIDTH_A, 640);
	setMcu16(a, MCU_OUTPUT_HEIGHT_A, 480);
	setMcu16(a, MCU_OUTPUT_WIDTH_B, 640);
	setMcu16(a, MCU_OUTPUT_HEIGHT_B, 480);
}

static bool awake(const struct Aptina* a) {
	return !(a->regs[REG_STANDBY_CONTROL / 2] & 1);
}

// The sequencer takes a command when awake and is done with it at once (SEQ_CMD reads 0).
static void sequencer(struct Aptina* a) {
	if (!awake(a) || !a->mcu[MCU_SEQ_CMD]) {
		return;
	}
	switch (a->mcu[MCU_SEQ_CMD]) {
	case 1:
		a->mcu[MCU_SEQ_STATE] = SEQ_STATE_PREVIEW;
		break;
	case 2:
		a->mcu[MCU_SEQ_STATE] = SEQ_STATE_CAPTURE;
		break;
	case 3:
		a->mcu[MCU_SEQ_STATE] = SEQ_STATE_STANDBY;
		break;
	default:
		if (a->mcu[MCU_SEQ_STATE] == SEQ_STATE_STANDBY) {
			a->mcu[MCU_SEQ_STATE] = SEQ_STATE_PREVIEW;
		}
		break;
	}
	a->mcu[MCU_SEQ_CMD] = 0;
}

static uint16_t aptinaRead16(const struct Aptina* a, uint16_t index) {
	uint16_t const mcuAddress = a->regs[REG_MCU_ADDRESS / 2];
	switch (index) {
	case REG_PLL_CONTROL:
		// Locks as soon as it is enabled.
		return (uint16_t) ((a->regs[index / 2] & 0x7FFF) | (a->regs[index / 2] & 2 ? 0x8000 : 0));
	case REG_STANDBY_CONTROL:
		return (uint16_t) ((a->regs[index / 2] & ~0x4000) | (awake(a) ? 0 : 0x4000));
	case REG_CORE_301A:
		return (uint16_t) ((a->regs[index / 2] & ~4) | (awake(a) ? 4 : 0));
	}
	if (index >= REG_MCU_DATA && index < REG_MCU_DATA + 16) {
		uint32_t const n = (index - REG_MCU_DATA) / 2u;
		if (mcuAddress & 0x8000) {
			return a->mcu[(mcuAddress + n) & 0x7FFF];
		}
		return mcu16(a, mcuAddress + n * 2);
	}
	return index < 0x4000 ? a->regs[index / 2] : 0;
}

static void aptinaWrite16(struct Aptina* a, uint16_t index, uint16_t value) {
	uint16_t const mcuAddress = a->regs[REG_MCU_ADDRESS / 2];
	if (index >= REG_MCU_DATA && index < REG_MCU_DATA + 16) {
		uint32_t const n = (index - REG_MCU_DATA) / 2u;
		if (mcuAddress & 0x8000) {
			a->mcu[(mcuAddress + n) & 0x7FFF] = (uint8_t) value;
		} else {
			setMcu16(a, mcuAddress + n * 2, value);
		}
		sequencer(a);
		return;
	}
	if (index == REG_RESET_MISC && (value & 1)) {
		// Resetting the SOC brings the registers back to power-on, but for this one.
		aptinaReset(a);
		a->regs[REG_RESET_MISC / 2] = value;
		return;
	}
	if (index < 0x4000 && index != REG_CHIP_VERSION) {
		a->regs[index / 2] = value;
	}
	if (index == REG_STANDBY_CONTROL) {
		if (!awake(a)) {
			a->mcu[MCU_SEQ_STATE] = SEQ_STATE_STANDBY;
		} else {
			sequencer(a);
		}
	}
}

// I2C: after the device byte, a write sends the 16-bit index (MSB first), then data bytes, MSB
// first, at an index that counts up per byte; reads go on from the index last written.
uint8_t aptinaTransfer(struct NDS* nds, int camera, uint8_t value, bool read, bool start) {
	struct Aptina* a = &nds->dsi->aptina[camera];
	if (start) {
		if (!read) {
			a->haveIndex = false;
			a->indexBytes = 0;
		}
		return 0xFF;
	}
	if (read) {
		uint16_t const word = aptinaRead16(a, a->index & ~1);
		uint8_t const b = (uint8_t) (a->index & 1 ? word : word >> 8);
		++a->index;
		return b;
	}
	if (!a->haveIndex) {
		a->index = (uint16_t) (a->index << 8 | value);
		if (++a->indexBytes == 2) {
			a->haveIndex = true;
		}
		return 0xFF;
	}
	if (!(a->index & 1)) {
		a->high = value;
	} else {
		aptinaWrite16(a, a->index & ~1, (uint16_t) (a->high << 8 | value));
	}
	++a->index;
	return 0xFF;
}

bool dsiSetCameraImage(struct NDS* nds, int camera, const uint32_t* pixels, int width, int height) {
	struct Dsi* dsi = nds->dsi;
	if (!dsi || camera < 0 || camera > 1) {
		return false;
	}
	free(dsi->cameraImage[camera]);
	dsi->cameraImage[camera] = NULL;
	if (!pixels) {
		return true;
	}
	if (width <= 0 || height <= 0 || width > 4096 || height > 4096) {
		return false;
	}
	dsi->cameraImage[camera] = malloc((size_t) width * (size_t) height * sizeof(uint32_t));
	if (!dsi->cameraImage[camera]) {
		return false;
	}
	memcpy(dsi->cameraImage[camera], pixels, (size_t) width * (size_t) height * sizeof(uint32_t));
	dsi->cameraWidth[camera] = width;
	dsi->cameraHeight[camera] = height;
	return true;
}

// The camera sending its picture: awake with its parallel output on.
static int activeCamera(const struct Dsi* dsi) {
	if (!(dsi->camera.mcnt & 0x20)) {
		return -1;
	}
	for (int i = 0; i < 2; ++i) {
		const struct Aptina* a = &dsi->aptina[i];
		if (awake(a) && (a->regs[REG_RESET_MISC / 2] & 0x200)) {
			return i;
		}
	}
	return -1;
}

struct Picture {
	int camera;
	int width;
	int height;
	bool flipX;
	bool flipY;
	// The window sent: [x0, x1) and [y0, y1).
	int x0, x1, y0, y1;
};

static bool picture(const struct Dsi* dsi, struct Picture* p) {
	p->camera = activeCamera(dsi);
	if (p->camera < 0) {
		return false;
	}
	const struct Aptina* a = &dsi->aptina[p->camera];
	bool const capture = a->mcu[MCU_SEQ_STATE] == SEQ_STATE_CAPTURE;
	p->width = mcu16(a, capture ? MCU_OUTPUT_WIDTH_B : MCU_OUTPUT_WIDTH_A) & ~1;
	p->height = mcu16(a, capture ? MCU_OUTPUT_HEIGHT_B : MCU_OUTPUT_HEIGHT_A);
	if (p->width <= 0 || p->width > 640 || p->height <= 0 || p->height > 480) {
		return false;
	}
	uint8_t const readMode = (uint8_t) mcu16(a, capture ? MCU_READ_MODE_B : MCU_READ_MODE_A);
	p->flipX = readMode & 1;
	p->flipY = readMode & 2;
	p->x0 = 0;
	p->x1 = p->width;
	p->y0 = 0;
	p->y1 = p->height;
	// Trimming: the window from CAM_SOFS to CAM_EOFS, the end pixel pair and scanline included.
	if (dsi->camera.cnt & 0x4000) {
		int const sx = (int) (dsi->camera.sofs & 0x3FE), sy = (int) ((dsi->camera.sofs >> 16) & 0x1FF);
		int const ex = (int) (dsi->camera.eofs & 0x3FE) + 2, ey = (int) ((dsi->camera.eofs >> 16) & 0x1FF) + 1;
		p->x0 = sx < p->width ? sx : p->width;
		p->x1 = ex < p->width ? ex : p->width;
		p->y0 = sy < p->height ? sy : p->height;
		p->y1 = ey < p->height ? ey : p->height;
		if (p->x1 <= p->x0 || p->y1 <= p->y0) {
			return false;
		}
	}
	return true;
}

// What the sensor sees at (x, y) of its output, as 0RGB.
static uint32_t sample(const struct Dsi* dsi, const struct Picture* p, int x, int y) {
	if (p->flipX) {
		x = p->width - 1 - x;
	}
	if (p->flipY) {
		y = p->height - 1 - y;
	}
	const uint32_t* image = dsi->cameraImage[p->camera];
	if (image) {
		int const w = dsi->cameraWidth[p->camera], h = dsi->cameraHeight[p->camera];
		return image[(size_t) (y * h / p->height) * (size_t) w + (size_t) (x * w / p->width)] & 0xFFFFFF;
	}
	// Test bars: white, yellow, cyan, green, magenta, red, blue, black.
	static const uint32_t bars[8] = { 0xC0C0C0, 0xC0C000, 0x00C0C0, 0x00C000, 0xC000C0, 0xC00000, 0x0000C0, 0x101010 };
	return bars[x * 8 / p->width];
}

static int clampByte(int v) {
	return v < 0 ? 0 : v > 255 ? 255 : v;
}

// Two pixels as CAM_DAT gives them: YUV422 (Y0, Cb, Y1, Cr), or that converted to two RGB555
// pixels with GBATEK's formulas.
static uint32_t pixelPair(const struct Dsi* dsi, uint32_t left, uint32_t right) {
	int y[2], cb = 0, cr = 0;
	uint32_t const in[2] = { left, right };
	for (int i = 0; i < 2; ++i) {
		int const r = (int) (in[i] >> 16 & 0xFF), g = (int) (in[i] >> 8 & 0xFF), b = (int) (in[i] & 0xFF);
		y[i] = clampByte((299 * r + 587 * g + 114 * b + 500) / 1000);
		cb += (b - y[i]) * 1000 / 1772;
		cr += (r - y[i]) * 1000 / 1402;
	}
	cb = clampByte(cb / 2 + 128);
	cr = clampByte(cr / 2 + 128);
	if (!(dsi->camera.cnt & 0x2000)) {
		return (uint32_t) y[0] | (uint32_t) cb << 8 | (uint32_t) y[1] << 16 | (uint32_t) cr << 24;
	}
	uint32_t out = 0;
	for (int i = 0; i < 2; ++i) {
		int const r = clampByte(y[i] + (cr - 128) * 1402 / 1000);
		int const g = clampByte(y[i] - (cr - 128) * 714 / 1000 - (cb - 128) * 344 / 1000);
		int const b = clampByte(y[i] + (cb - 128) * 1772 / 1000);
		out |= (uint32_t) ((r >> 3) | (g >> 3) << 5 | (b >> 3) << 10 | 0x8000) << (16 * i);
	}
	return out;
}

// A picture takes two video frames (about 30 per second), sent a block of scanlines at a time
// with a gap of a block after the last one.
static int64_t blockTime(const struct Picture* p, int lines) {
	int const rows = p->y1 - p->y0;
	return (int64_t) NDS_CYCLES_PER_FRAME * 2 * lines / (rows + lines);
}

void cameraEvent(struct NDS* nds) {
	struct Dsi* dsi = nds->dsi;
	struct CameraUnit* c = &dsi->camera;
	int const lines = (c->cnt & 0xF) + 1;
	struct Picture p;
	if (!(c->cnt & 0x8000) || !picture(dsi, &p)) {
		// Nothing to send: look again in a frame.
		ndsSchedule(nds, EV_CAMERA, nds->now + NDS_CYCLES_PER_FRAME);
		return;
	}
	int const rows = p.y1 - p.y0;
	if (c->line >= rows) {
		// The end of a picture.
		c->line = 0;
		c->waitFrame = false;
		if (c->cnt & 0x800) {
			ndsRequestIrq9(nds, IRQ_CAMERA);
		}
		ndsSchedule(nds, EV_CAMERA, nds->now + blockTime(&p, lines));
		return;
	}
	int const count = c->line + lines <= rows ? lines : rows - c->line;
	if (!c->waitFrame) {
		if (c->fifoRead < c->fifoCount) {
			// The last block wasn't read in time.
			c->cnt |= 0x10;
		} else if (!(c->cnt & 0x10)) {
			int n = 0;
			for (int y = c->line; y < c->line + count; ++y) {
				for (int x = p.x0; x + 1 < p.x1; x += 2) {
					c->fifo[n++] = pixelPair(dsi, sample(dsi, &p, x, p.y0 + y), sample(dsi, &p, x + 1, p.y0 + y));
				}
			}
			c->fifoCount = n;
			c->fifoRead = 0;
			ndmaTrigger(nds, true, 0x0B);
		}
	}
	c->line += count;
	ndsSchedule(nds, EV_CAMERA, nds->now + blockTime(&p, count));
}

bool cameraDataRequest(const struct NDS* nds) {
	const struct CameraUnit* c = &nds->dsi->camera;
	return c->fifoRead < c->fifoCount;
}

uint32_t cameraRead(struct NDS* nds, uint32_t address, int size) {
	struct CameraUnit* c = &nds->dsi->camera;
	uint32_t const a = address & 0xFF;
	uint32_t value = 0;
	switch (a & ~3u) {
	case 0x00:
		value = c->mcnt | (uint32_t) c->cnt << 16;
		break;
	case 0x04:
		if (c->fifoRead < c->fifoCount) {
			value = c->fifo[c->fifoRead++];
		}
		break;
	case 0x10:
		value = c->sofs;
		break;
	case 0x14:
		value = c->eofs;
		break;
	}
	value >>= (a & 3) * 8;
	return size == 4 ? value : size == 2 ? value & 0xFFFF : value & 0xFF;
}

void cameraWrite(struct NDS* nds, uint32_t address, uint32_t value, int size) {
	struct Dsi* dsi = nds->dsi;
	struct CameraUnit* c = &dsi->camera;
	uint32_t const a = address & 0xFF;
	uint32_t const shift = (a & 3) * 8;
	uint32_t const mask = (size == 4 ? 0xFFFFFFFFu : size == 2 ? 0xFFFFu : 0xFFu) << shift;
	value <<= shift;
	bool const running = c->cnt & 0x8000;
	switch (a & ~3u) {
	case 0x00: {
		if (mask & 0xFFFF) {
			uint16_t const m = (uint16_t) (mask & 0x7F);
			c->mcnt = (uint16_t) ((c->mcnt & ~m) | (value & m));
			// Without bit 5 the cameras are held in reset.
			if (!(c->mcnt & 0x20)) {
				aptinaReset(&dsi->aptina[0]);
				aptinaReset(&dsi->aptina[1]);
			}
		}
		if (mask & 0xFFFF0000u) {
			uint16_t const v = (uint16_t) (value >> 16);
			uint16_t m = (uint16_t) ((mask >> 16) & (running ? 0x8F00 : 0xEF0F));
			c->cnt = (uint16_t) ((c->cnt & ~m) | (v & m));
			if (v & (mask >> 16) & 0x20) {
				// Flush: drop the data and the error, and wait for the next picture.
				c->cnt &= (uint16_t) ~0x10;
				c->fifoCount = c->fifoRead = 0;
				c->waitFrame = true;
			}
			if (!running && (c->cnt & 0x8000)) {
				c->line = 0;
				ndsSchedule(nds, EV_CAMERA, nds->now + NDS_CYCLES_PER_LINE);
			} else if (running && !(c->cnt & 0x8000)) {
				ndsUnschedule(nds, EV_CAMERA);
			}
		}
		break;
	}
	case 0x10:
		if (!running) {
			c->sofs = (c->sofs & ~mask) | (value & mask & 0x01FF03FE);
		}
		break;
	case 0x14:
		if (!running) {
			c->eofs = (c->eofs & ~mask) | (value & mask & 0x01FF03FE);
		}
		break;
	}
}
