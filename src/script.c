/* Copyright (c) 2026 Magnominus
 * SPDX-License-Identifier: GPL-2.0-or-later */

// Lua scripts (Lua 5.4, deps/lua). A script runs once when loaded, and registers functions the frame
// calls: emu.oninput's before each frame (where input.set gives the frame's input), emu.onframe's
// after it (where it reads memory and draws). What it draws goes into an overlay of its own over each
// screen, cleared as each frame starts, which frontends lay over the picture: the screens the machine
// makes stay as they are, and so do their hashes.
//
//   emu.frame()                          the machine's frame count
//   emu.oninput(f), emu.onframe(f)       f called before or after each frame (nil to stop)
//   emu.print(...)                       as print, to the log
//   memory.read8/16/32(address [, cpu])  little-endian; cpu "arm9" (the default) or "arm7", as that
//   memory.write8/16/32(address, value [, cpu])   CPU's own reads and writes: an I/O register's read
//                                        does what the CPU's would (a FIFO gives its next word)
//   input.get()                          {a=, b=, select=, start=, right=, left=, up=, down=, r=, l=,
//                                        x=, y= booleans, touch=true/false, touchx=, touchy=, lid=}
//   input.set(t)                         in oninput: the keys t names pressed (true) or released
//                                        (false), the pen at touchx, touchy while touch is true; what t
//                                        leaves out stays as the frontend gave it
//   gui.pixel(screen, x, y, color)       screen "top" or "bottom"; color 0xRRGGBB, or 0xAARRGGBB with
//   gui.line(screen, x0, y0, x1, y1, color)       AA from 1 (clear) to FF (opaque)
//   gui.rect(screen, x, y, w, h, color [, fill])
//   gui.text(screen, x, y, text [, color [, back]])   3x5 capitals, 4 pixels a character
//   gui.clear()
//
// Every frame the machine runs calls them, run-ahead's and netplay's again-run frames too, so a script
// that writes memory writes it the same on each.

#include "nds.h"
#include "script.h"

#include "lauxlib.h"
#include "lua.h"
#include "lualib.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

bool ndsScripting;

static struct {
	lua_State* L;
	struct NDS* nds;
	int onInput, onFrame;
	uint32_t overlay[2][NDS_WIDTH * NDS_HEIGHT];
	bool drawn[2];
	// Inside oninput: input.set may give the frame's input.
	bool inputTime;
} script = { .onInput = LUA_NOREF, .onFrame = LUA_NOREF };

// ASCII 32 to 126, 3x5: bit 14 the top row's left pixel, bit 0 the bottom row's right.
static const uint16_t font[95] = {
0x0000, 0x2482, 0x5A00, 0x5F7D, 0x3C9E, 0x52A5, 0x2AAB, 0x2400, 0x1491, 0x4494, 0x0AA8, 0x05D0,
0x0014, 0x01C0, 0x0002, 0x12A4, 0x7B6F, 0x2C97, 0x73E7, 0x72CF, 0x5BC9, 0x79CF, 0x79EF, 0x7252,
0x7BEF, 0x7BCF, 0x0410, 0x0414, 0x1511, 0x0E38, 0x4454, 0x72C2, 0x7BE7, 0x2BED, 0x6BAE, 0x3923,
0x6B6E, 0x79A7, 0x79A4, 0x396B, 0x5BED, 0x7497, 0x126A, 0x5BAD, 0x4927, 0x5FED, 0x6B6D, 0x2B6A,
0x6BA4, 0x2B73, 0x6BAD, 0x388E, 0x7492, 0x5B6F, 0x5B6A, 0x5BFD, 0x5AAD, 0x5A92, 0x72A7, 0x6926,
0x4889, 0x324B, 0x2A00, 0x0007, 0x4400, 0x2BED, 0x6BAE, 0x3923, 0x6B6E, 0x79A7, 0x79A4, 0x396B,
0x5BED, 0x7497, 0x126A, 0x5BAD, 0x4927, 0x5FED, 0x6B6D, 0x2B6A, 0x6BA4, 0x2B73, 0x6BAD, 0x388E,
0x7492, 0x5B6F, 0x5B6A, 0x5BFD, 0x5AAD, 0x5A92, 0x72A7, 0x3513, 0x2492, 0x6456, 0x03E0

};

static int screenOf(lua_State* L, int index) {
	if (lua_type(L, index) == LUA_TNUMBER) {
		return (int) lua_tointeger(L, index) ? 1 : 0;
	}
	const char* name = luaL_checkstring(L, index);
	if (!strcmp(name, "top")) {
		return 0;
	}
	if (!strcmp(name, "bottom")) {
		return 1;
	}
	return luaL_error(L, "screen \"%s\": \"top\" or \"bottom\"", name);
}

static uint32_t colorOf(lua_State* L, int index, uint32_t otherwise) {
	if (lua_isnoneornil(L, index)) {
		return otherwise;
	}
	uint32_t const c = (uint32_t) luaL_checkinteger(L, index);
	return c <= 0xFFFFFF ? c | 0xFF000000u : c;
}

static void plot(int screen, int x, int y, uint32_t color) {
	if (x < 0 || y < 0 || x >= NDS_WIDTH || y >= NDS_HEIGHT || !(color >> 24)) {
		return;
	}
	uint32_t* const p = &script.overlay[screen][y * NDS_WIDTH + x];
	uint32_t const a = color >> 24;
	if (a == 255 || !(*p >> 24)) {
		*p = color;
	} else {
		// Over what the script drew before: the two mixed, the result as opaque as either.
		uint32_t const b = *p;
		uint32_t out = (a > (b >> 24) ? a : (b >> 24)) << 24;
		for (int shift = 0; shift < 24; shift += 8) {
			uint32_t const top = color >> shift & 255, under = b >> shift & 255;
			out |= ((top * a + under * (255 - a)) / 255) << shift;
		}
		*p = out;
	}
	script.drawn[screen] = true;
}

static int guiPixel(lua_State* L) {
	plot(screenOf(L, 1), (int) luaL_checkinteger(L, 2), (int) luaL_checkinteger(L, 3), colorOf(L, 4, 0xFFFFFFFF));
	return 0;
}

static int guiLine(lua_State* L) {
	int const s = screenOf(L, 1);
	int x0 = (int) luaL_checkinteger(L, 2), y0 = (int) luaL_checkinteger(L, 3);
	int const x1 = (int) luaL_checkinteger(L, 4), y1 = (int) luaL_checkinteger(L, 5);
	uint32_t const c = colorOf(L, 6, 0xFFFFFFFF);
	int const dx = abs(x1 - x0), dy = -abs(y1 - y0), sx = x0 < x1 ? 1 : -1, sy = y0 < y1 ? 1 : -1;
	int err = dx + dy;
	for (int steps = 0; steps < 4096; ++steps) {
		plot(s, x0, y0, c);
		if (x0 == x1 && y0 == y1) {
			break;
		}
		int const e2 = 2 * err;
		if (e2 >= dy) {
			err += dy;
			x0 += sx;
		}
		if (e2 <= dx) {
			err += dx;
			y0 += sy;
		}
	}
	return 0;
}

static int guiRect(lua_State* L) {
	int const s = screenOf(L, 1);
	int const x = (int) luaL_checkinteger(L, 2), y = (int) luaL_checkinteger(L, 3);
	int const w = (int) luaL_checkinteger(L, 4), h = (int) luaL_checkinteger(L, 5);
	uint32_t const c = colorOf(L, 6, 0xFFFFFFFF);
	bool const fill = lua_toboolean(L, 7);
	for (int j = 0; j < h && j < NDS_HEIGHT * 2; ++j) {
		for (int i = 0; i < w && i < NDS_WIDTH * 2; ++i) {
			if (fill || j == 0 || j == h - 1 || i == 0 || i == w - 1) {
				plot(s, x + i, y + j, c);
			}
		}
	}
	return 0;
}

static int guiText(lua_State* L) {
	int const s = screenOf(L, 1);
	int x = (int) luaL_checkinteger(L, 2);
	int const startX = x;
	int y = (int) luaL_checkinteger(L, 3);
	const char* text = luaL_checkstring(L, 4);
	uint32_t const c = colorOf(L, 5, 0xFFFFFFFF), back = colorOf(L, 6, 0);
	for (; *text; ++text) {
		if (*text == '\n') {
			x = startX;
			y += 6;
			continue;
		}
		int const ch = (unsigned char) *text;
		uint16_t const glyph = ch >= 32 && ch < 127 ? font[ch - 32] : font['?' - 32];
		for (int row = -1; row < 6; ++row) {
			for (int col = -1; col < 4; ++col) {
				bool const on = row >= 0 && row < 5 && col >= 0 && col < 3 && (glyph >> (14 - (row * 3 + col)) & 1);
				if (on) {
					plot(s, x + col, y + row, c);
				} else if (back >> 24) {
					plot(s, x + col, y + row, back);
				}
			}
		}
		x += 4;
	}
	return 0;
}

static int guiClear(lua_State* L) {
	(void) L;
	memset(script.overlay, 0, sizeof(script.overlay));
	script.drawn[0] = script.drawn[1] = false;
	return 0;
}

static bool arm7Of(lua_State* L, int index) {
	if (lua_isnoneornil(L, index)) {
		return false;
	}
	const char* cpu = luaL_checkstring(L, index);
	if (!strcmp(cpu, "arm7")) {
		return true;
	}
	if (strcmp(cpu, "arm9")) {
		luaL_error(L, "cpu \"%s\": \"arm9\" or \"arm7\"", cpu);
	}
	return false;
}

static int readSized(lua_State* L, int size) {
	uint32_t const address = (uint32_t) luaL_checkinteger(L, 1);
	bool const arm7 = arm7Of(L, 2);
	uint32_t const v = arm7 ? ndsRead7(script.nds, address, size) : ndsRead9(script.nds, address, size);
	lua_pushinteger(L, size == 1 ? (v & 0xFF) : size == 2 ? (v & 0xFFFF) : v);
	return 1;
}

static int writeSized(lua_State* L, int size) {
	uint32_t const address = (uint32_t) luaL_checkinteger(L, 1);
	uint32_t const value = (uint32_t) luaL_checkinteger(L, 2);
	if (arm7Of(L, 3)) {
		ndsWrite7(script.nds, address, value, size);
	} else {
		ndsWrite9(script.nds, address, value, size);
	}
	return 0;
}

static int read8(lua_State* L) {
	return readSized(L, 1);
}

static int read16(lua_State* L) {
	return readSized(L, 2);
}

static int read32(lua_State* L) {
	return readSized(L, 4);
}

static int write8(lua_State* L) {
	return writeSized(L, 1);
}

static int write16(lua_State* L) {
	return writeSized(L, 2);
}

static int write32(lua_State* L) {
	return writeSized(L, 4);
}

// The keys by name: KEYINPUT's bit, or EXTKEYIN's (from 16).
static const struct {
	const char* name;
	int bit;
} keyNames[] = {
	{ "a", 0 }, { "b", 1 }, { "select", 2 }, { "start", 3 }, { "right", 4 }, { "left", 5 }, { "up", 6 }, { "down", 7 },
	{ "r", 8 }, { "l", 9 }, { "x", 16 }, { "y", 17 },
};

static int inputGet(lua_State* L) {
	struct NDS* const nds = script.nds;
	lua_createtable(L, 0, 16);
	for (size_t i = 0; i < sizeof(keyNames) / sizeof(keyNames[0]); ++i) {
		int const bit = keyNames[i].bit;
		bool const held = bit < 16 ? !(nds->keys >> bit & 1) : !(nds->extKeys >> (bit - 16) & 1);
		lua_pushboolean(L, held);
		lua_setfield(L, -2, keyNames[i].name);
	}
	lua_pushboolean(L, nds->touching);
	lua_setfield(L, -2, "touch");
	lua_pushinteger(L, nds->touchX);
	lua_setfield(L, -2, "touchx");
	lua_pushinteger(L, nds->touchY);
	lua_setfield(L, -2, "touchy");
	lua_pushboolean(L, nds->extKeys & 0x80);
	lua_setfield(L, -2, "lid");
	return 1;
}

static int inputSet(lua_State* L) {
	luaL_checktype(L, 1, LUA_TTABLE);
	if (!script.inputTime) {
		return luaL_error(L, "input.set: only in an emu.oninput function");
	}
	struct NDS* const nds = script.nds;
	uint16_t keys = nds->keys, ext = nds->extKeys & 3;
	for (size_t i = 0; i < sizeof(keyNames) / sizeof(keyNames[0]); ++i) {
		int const type = lua_getfield(L, 1, keyNames[i].name);
		if (type != LUA_TNIL) {
			bool const held = lua_toboolean(L, -1);
			int const bit = keyNames[i].bit;
			if (bit < 16) {
				keys = held ? (uint16_t) (keys & ~(1u << bit)) : (uint16_t) (keys | 1u << bit);
			} else {
				ext = held ? (uint16_t) (ext & ~(1u << (bit - 16))) : (uint16_t) (ext | 1u << (bit - 16));
			}
		}
		lua_pop(L, 1);
	}
	ndsSetKeys(nds, keys, ext);
	if (lua_getfield(L, 1, "touch") != LUA_TNIL) {
		bool const touching = lua_toboolean(L, -1);
		lua_getfield(L, 1, "touchx");
		lua_getfield(L, 1, "touchy");
		int const x = lua_isinteger(L, -2) ? (int) lua_tointeger(L, -2) : nds->touchX;
		int const y = lua_isinteger(L, -1) ? (int) lua_tointeger(L, -1) : nds->touchY;
		lua_pop(L, 2);
		ndsSetTouch(nds, touching, x, y);
	}
	lua_pop(L, 1);
	return 0;
}

static int emuFrame(lua_State* L) {
	lua_pushinteger(L, script.nds->frame);
	return 1;
}

static int setCallback(lua_State* L, int* ref) {
	if (!lua_isnoneornil(L, 1)) {
		luaL_checktype(L, 1, LUA_TFUNCTION);
	}
	luaL_unref(L, LUA_REGISTRYINDEX, *ref);
	*ref = LUA_NOREF;
	if (!lua_isnoneornil(L, 1)) {
		lua_pushvalue(L, 1);
		*ref = luaL_ref(L, LUA_REGISTRYINDEX);
	}
	return 0;
}

static int emuOnInput(lua_State* L) {
	return setCallback(L, &script.onInput);
}

static int emuOnFrame(lua_State* L) {
	return setCallback(L, &script.onFrame);
}

static int emuPrint(lua_State* L) {
	int const n = lua_gettop(L);
	for (int i = 1; i <= n; ++i) {
		fprintf(stderr, "%s%s", i > 1 ? "\t" : "", luaL_tolstring(L, i, NULL));
		lua_pop(L, 1);
	}
	fputc('\n', stderr);
	return 0;
}

static void addTable(lua_State* L, const char* name, const luaL_Reg* functions) {
	lua_newtable(L);
	luaL_setfuncs(L, functions, 0);
	lua_setglobal(L, name);
}

bool ndsScriptLoad(struct NDS* nds, const char* path, char* error, size_t size) {
	ndsScriptStop();
	lua_State* const L = luaL_newstate();
	if (!L) {
		snprintf(error, size, "Lua couldn't start");
		return false;
	}
	luaL_openlibs(L);
	static const luaL_Reg emu[] = { { "frame", emuFrame }, { "oninput", emuOnInput }, { "onframe", emuOnFrame }, { "print", emuPrint }, { NULL, NULL } };
	static const luaL_Reg memory[] = { { "read8", read8 }, { "read16", read16 }, { "read32", read32 }, { "write8", write8 },
		{ "write16", write16 }, { "write32", write32 }, { NULL, NULL } };
	static const luaL_Reg input[] = { { "get", inputGet }, { "set", inputSet }, { NULL, NULL } };
	static const luaL_Reg gui[] = { { "pixel", guiPixel }, { "line", guiLine }, { "rect", guiRect }, { "text", guiText }, { "clear", guiClear }, { NULL, NULL } };
	addTable(L, "emu", emu);
	addTable(L, "memory", memory);
	addTable(L, "input", input);
	addTable(L, "gui", gui);
	lua_pushcfunction(L, emuPrint);
	lua_setglobal(L, "print");
	script.L = L;
	script.nds = nds;
	ndsScripting = true;
	if (luaL_loadfile(L, path) != LUA_OK || lua_pcall(L, 0, 0, 0) != LUA_OK) {
		snprintf(error, size, "%s", lua_tostring(L, -1));
		ndsScriptStop();
		return false;
	}
	return true;
}

void ndsScriptStop(void) {
	if (script.L) {
		lua_close(script.L);
	}
	script.L = NULL;
	script.nds = NULL;
	script.onInput = script.onFrame = LUA_NOREF;
	script.inputTime = false;
	memset(script.overlay, 0, sizeof(script.overlay));
	script.drawn[0] = script.drawn[1] = false;
	ndsScripting = false;
}

// Calls a registered function; an error stops the script, saying why.
static void call(int ref) {
	lua_State* const L = script.L;
	if (ref == LUA_NOREF || !L) {
		return;
	}
	lua_rawgeti(L, LUA_REGISTRYINDEX, ref);
	if (lua_pcall(L, 0, 0, 0) != LUA_OK) {
		fprintf(stderr, "arqNDS: the script stopped: %s\n", lua_tostring(L, -1));
		ndsScriptStop();
	}
}

void scriptFrameStart(struct NDS* nds) {
	script.nds = nds;
	if (script.drawn[0] || script.drawn[1]) {
		memset(script.overlay, 0, sizeof(script.overlay));
		script.drawn[0] = script.drawn[1] = false;
	}
	script.inputTime = true;
	call(script.onInput);
	script.inputTime = false;
}

void scriptFrameEnd(struct NDS* nds) {
	script.nds = nds;
	call(script.onFrame);
}

const uint32_t* ndsScriptOverlay(int screen) {
	return ndsScripting && screen >= 0 && screen < 2 && script.drawn[screen] ? script.overlay[screen] : NULL;
}
