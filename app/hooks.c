/* Copyright (c) 2026 Magnominus
 * SPDX-License-Identifier: GPL-2.0-or-later */

// What arqNDS adds to the shared app (app-hooks.h has what each hook is for).

#include "app-hooks.h"
#include "rc_consoles.h"

// A DSi title (unit code 03h in the header) is the DSi's; anything else is the DS's.
static uint32_t cheevosConsole(const uint8_t* data, size_t size) {
	if (data && size > 0x12 && data[0x12] == 3) {
		return RC_CONSOLE_NINTENDO_DSI;
	}
	return RC_CONSOLE_NINTENDO_DS;
}

// In libretro.c: where the two screens are in the picture, for a second display.
bool arqNdsScreenParts(float firstPart[4], float secondPart[4]);

const struct AppHooks appHooks = {
	.cheevosConsole = cheevosConsole,
	.secondScreen = arqNdsScreenParts,
};
