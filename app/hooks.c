/* Copyright (c) 2026 Magnominus
 * SPDX-License-Identifier: GPL-2.0-or-later */

// What arqNDS adds to the shared app (app-hooks.h has what each hook is for).

#include "app-hooks.h"
#include "rc_consoles.h"
#include "ui.h"

#include <stdio.h>
#include <sys/stat.h>

// A DSi title (unit code 03h in the header) is the DSi's; anything else is the DS's.
static uint32_t cheevosConsole(const uint8_t* data, size_t size) {
	if (data && size > 0x12 && data[0x12] == 3) {
		return RC_CONSOLE_NINTENDO_DSI;
	}
	return RC_CONSOLE_NINTENDO_DS;
}

// In libretro.c: where the two screens are in the picture, for a second display.
bool arqNdsScreenParts(float firstPart[4], float secondPart[4]);

// In libretro.c: input movies (src/movie.c), and whether one is recording (1) or playing (2).
bool arqNdsMovie(int what, const char* path, char* error, size_t size);
int arqNdsMovieMode(void);

// A game's movie: one file beside its save, recorded over each time.
static void moviePath(char* path, size_t size) {
	snprintf(path, size, "%s/%s.arqmovie", saveDirectory, app.gameName);
}

static void movieAction(int what, int delta) {
	(void) delta;
	char path[PATH_SIZE + NAME_SIZE + 16], error[128];
	moviePath(path, sizeof(path));
	if (!arqNdsMovie(what, path, error, sizeof(error))) {
		osd("Movie: %s", error);
	} else if (what) {
		osd(what == 1 ? "Recording a movie" : "Playing the movie");
		uiCloseMenu();
	} else {
		osd("Movie stopped");
	}
}

static void extrasRows(void) {
	if (!app.loaded) {
		return;
	}
	int const mode = arqNdsMovieMode();
	if (mode == 1 || mode == 2) {
		addItem(mode == 1 ? "Stop Recording Movie" : "Stop Movie", movieAction, 0);
		helpFor(mode == 1 ? "Ends the movie; its file keeps what was recorded." : "Stops playing the movie; you play on from here.");
		return;
	}
	char path[PATH_SIZE + NAME_SIZE + 16];
	moviePath(path, sizeof(path));
	struct stat info;
	bool const have = stat(path, &info) == 0;
	addItem("Record Movie", movieAction, 1);
	items[itemCount - 1].confirm = have;
	helpFor("Records what you press, touch and say from now on, with a state to start from, into this game's movie beside its save (over the last one). States can't be loaded while it records.");
	if (have) {
		addItem("Play Movie", movieAction, 2);
		helpFor("Plays this game's movie back from its start, exactly as it was recorded; the controls come back when it ends.");
	}
}

const struct AppHooks appHooks = {
	.extrasRows = extrasRows,
	.cheevosConsole = cheevosConsole,
	.secondScreen = arqNdsScreenParts,
};
