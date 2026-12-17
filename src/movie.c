/* Copyright (c) 2026 Magnominus
 * SPDX-License-Identifier: GPL-2.0-or-later */

// Input movies: a save state, then what the player did each frame. The machine is repeatable (the
// same state and the same input make the same frames), so playing a movie back gives the run that was
// recorded, on any build that loads the state.
//
// The file, little-endian: "ARQNDSMV", the version (1), a hash of the game's header, the state's
// size, flags (bit 0: recorded in Fast mode; the rest 0), the state, then a record per frame:
//   keys (16 bits, KEYINPUT as the machine has it: a bit clear while held),
//   flags: bits 0-1 X and Y (EXTKEYIN, clear while held), bit 2 the pen down, bit 3 the lid closed,
//          bit 4 the microphone heard something, bit 5 the GBA slot's devices changed,
//   the pen's x and y (a byte each),
//   with bit 5: the paddle (16 bits), the Piano's keys (16), the Guitar Grip's frets and the sunlight
//          (a byte each), which then hold until they change again,
//   with bit 4: the microphone's sample count (16 bits) and its samples (signed 16-bit).
// A DSi's cameras are not in it, nor the link between copies (a movie can't start while linked).

#include "nds.h"
#include "cart.h"
#include "link.h"
#include "online.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { VERSION = 1, HEADER = 24 };

static struct {
	int mode;
	bool applying;
	FILE* out;
	uint8_t* in;
	size_t inSize, at;
	long frame;
	// The GBA slot's devices as last recorded or played.
	uint16_t paddle, piano;
	uint8_t frets, sunlight;
} movie;

static uint32_t gameHash(const struct NDS* nds) {
	uint32_t h = 2166136261u;
	for (uint32_t i = 0; nds->cart && i < 0x160 && i < nds->cart->size; ++i) {
		h = (h ^ nds->cart->rom[i]) * 16777619u;
	}
	return h;
}

static void put16(uint8_t* p, uint32_t v) {
	p[0] = (uint8_t) v;
	p[1] = (uint8_t) (v >> 8);
}

static void put32(uint8_t* p, uint32_t v) {
	put16(p, v);
	put16(p + 2, v >> 16);
}

static uint32_t get16(const uint8_t* p) {
	return (uint32_t) p[0] | (uint32_t) p[1] << 8;
}

static uint32_t get32(const uint8_t* p) {
	return get16(p) | get16(p + 2) << 16;
}

static void fail(char* error, size_t size, const char* text) {
	if (error && size) {
		snprintf(error, size, "%s", text);
	}
}

bool movieHolds(void) {
	return movie.mode == NDS_MOVIE_PLAYING && !movie.applying;
}

void ndsMovieStop(struct NDS* nds) {
	(void) nds;
	if (movie.out) {
		fclose(movie.out);
	}
	free(movie.in);
	memset(&movie, 0, sizeof(movie));
}

int ndsMovieMode(const struct NDS* nds) {
	(void) nds;
	return movie.mode;
}

long ndsMovieFrame(const struct NDS* nds) {
	(void) nds;
	return movie.frame;
}

static void slotNow(const struct NDS* nds, uint16_t* paddle, uint16_t* piano, uint8_t* frets, uint8_t* sunlight) {
	*paddle = nds->paddle;
	*piano = nds->pianoKeys;
	*frets = nds->guitarFrets;
	*sunlight = (uint8_t) slot2Sunlight(nds);
}

bool ndsMovieRecord(struct NDS* nds, const char* path, char* error, size_t size) {
	ndsMovieStop(nds);
	if (linkJoined(nds) || onlineOn(nds)) {
		fail(error, size, linkJoined(nds) ? "Not while linked to other copies" : "Not while online");
		return false;
	}
	size_t const stateSize = ndsStateSize(nds);
	uint8_t* const state = malloc(HEADER + stateSize);
	if (!state || !ndsSaveState(nds, state + HEADER, stateSize)) {
		free(state);
		fail(error, size, "The state couldn't be made");
		return false;
	}
	memcpy(state, "ARQNDSMV", 8);
	put32(state + 8, VERSION);
	put32(state + 12, gameHash(nds));
	put32(state + 16, (uint32_t) stateSize);
	put32(state + 20, nds->fast ? 1 : 0);
	FILE* const f = fopen(path, "wb");
	bool const written = f && fwrite(state, 1, HEADER + stateSize, f) == HEADER + stateSize;
	free(state);
	if (!written) {
		if (f) {
			fclose(f);
		}
		fail(error, size, "The movie's file couldn't be written");
		return false;
	}
	movie.out = f;
	movie.mode = NDS_MOVIE_RECORDING;
	slotNow(nds, &movie.paddle, &movie.piano, &movie.frets, &movie.sunlight);
	// The first record carries the slot's devices as they are.
	movie.paddle ^= 0xFFFF;
	return true;
}

bool ndsMoviePlay(struct NDS* nds, const char* path, char* error, size_t size) {
	ndsMovieStop(nds);
	if (linkJoined(nds) || onlineOn(nds)) {
		fail(error, size, linkJoined(nds) ? "Not while linked to other copies" : "Not while online");
		return false;
	}
	FILE* const f = fopen(path, "rb");
	if (!f) {
		fail(error, size, "The movie's file couldn't be read");
		return false;
	}
	fseek(f, 0, SEEK_END);
	long const length = ftell(f);
	fseek(f, 0, SEEK_SET);
	uint8_t* const data = length > HEADER ? malloc((size_t) length) : NULL;
	bool const read = data && fread(data, 1, (size_t) length, f) == (size_t) length;
	fclose(f);
	if (!read || memcmp(data, "ARQNDSMV", 8) || get32(data + 8) != VERSION) {
		free(data);
		fail(error, size, "Not an arqNDS movie");
		return false;
	}
	uint32_t const stateSize = get32(data + 16);
	if (get32(data + 12) != gameHash(nds)) {
		free(data);
		fail(error, size, "The movie is of another game");
		return false;
	}
	// The recompiler and the interpreter time some things differently, so a movie plays back in the
	// mode it was recorded in.
	bool const fast = get32(data + 20) & 1;
	if (fast != nds->fast) {
		free(data);
		fail(error, size, fast ? "Recorded in Fast mode: play it in Fast mode" : "Recorded with Fast mode off: play it so");
		return false;
	}
	if ((size_t) length - HEADER < stateSize || !ndsLoadState(nds, data + HEADER, stateSize)) {
		free(data);
		fail(error, size, "The movie's state doesn't load in this build");
		return false;
	}
	movie.in = data;
	movie.inSize = (size_t) length;
	movie.at = HEADER + stateSize;
	movie.mode = NDS_MOVIE_PLAYING;
	slotNow(nds, &movie.paddle, &movie.piano, &movie.frets, &movie.sunlight);
	return true;
}

static void record(struct NDS* nds) {
	uint8_t head[12];
	unsigned flags = (nds->extKeys & 3) | (nds->touching ? 4 : 0) | (nds->extKeys & 0x80 ? 8 : 0);
	uint16_t paddle, piano;
	uint8_t frets, sunlight;
	slotNow(nds, &paddle, &piano, &frets, &sunlight);
	bool const slot = paddle != movie.paddle || piano != movie.piano || frets != movie.frets || sunlight != movie.sunlight;
	flags |= (nds->micCount ? 0x10 : 0) | (slot ? 0x20 : 0);
	put16(head, nds->keys);
	head[2] = (uint8_t) flags;
	head[3] = (uint8_t) nds->touchX;
	head[4] = (uint8_t) nds->touchY;
	size_t n = 5;
	if (slot) {
		put16(head + n, paddle);
		put16(head + n + 2, piano);
		head[n + 4] = frets;
		head[n + 5] = sunlight;
		n += 6;
		movie.paddle = paddle;
		movie.piano = piano;
		movie.frets = frets;
		movie.sunlight = sunlight;
	}
	bool ok = fwrite(head, 1, n, movie.out) == n;
	if (nds->micCount) {
		uint8_t count[2];
		put16(count, (uint32_t) nds->micCount);
		ok = ok && fwrite(count, 1, 2, movie.out) == 2;
		for (int i = 0; ok && i < nds->micCount; ++i) {
			put16(count, (uint16_t) nds->mic[i]);
			ok = fwrite(count, 1, 2, movie.out) == 2;
		}
	}
	if (!ok) {
		fprintf(stderr, "arqNDS: the movie's file couldn't be written; recording stopped\n");
		ndsMovieStop(nds);
		return;
	}
	++movie.frame;
}

// The movie's input is done: the frontend's takes over again.
static void ended(struct NDS* nds) {
	long const frame = movie.frame;
	ndsMovieStop(nds);
	movie.mode = NDS_MOVIE_ENDED;
	movie.frame = frame;
}

static void play(struct NDS* nds) {
	const uint8_t* p = movie.in + movie.at;
	size_t left = movie.inSize - movie.at;
	if (left < 5) {
		ended(nds);
		return;
	}
	unsigned const flags = p[2];
	size_t need = 5 + (flags & 0x20 ? 6 : 0) + (flags & 0x10 ? 2 : 0);
	if (left < need || (flags & 0x10 && left < need + 2 * get16(p + need - 2))) {
		ended(nds);
		return;
	}
	movie.applying = true;
	ndsSetKeys(nds, (uint16_t) get16(p), (uint16_t) (flags & 3));
	ndsSetLid(nds, flags & 8);
	ndsSetTouch(nds, flags & 4, p[3], p[4]);
	size_t n = 5;
	if (flags & 0x20) {
		movie.paddle = (uint16_t) get16(p + n);
		movie.piano = (uint16_t) get16(p + n + 2);
		movie.frets = p[n + 4];
		movie.sunlight = p[n + 5];
		n += 6;
	}
	nds->paddle = movie.paddle;
	ndsSetPianoKeys(nds, movie.piano);
	ndsSetGuitarFrets(nds, movie.frets);
	ndsSetSunlight(nds, movie.sunlight);
	if (flags & 0x10) {
		int const count = (int) get16(p + n);
		n += 2;
		int16_t samples[1024];
		int const kept = count < 1024 ? count : 1024;
		for (int i = 0; i < kept; ++i) {
			samples[i] = (int16_t) get16(p + n + 2 * (size_t) i);
		}
		n += 2 * (size_t) count;
		ndsSetMicrophone(nds, samples, kept);
	} else {
		ndsSetMicrophone(nds, NULL, 0);
	}
	movie.applying = false;
	movie.at += n;
	++movie.frame;
}

void movieFrame(struct NDS* nds) {
	if (movie.mode == NDS_MOVIE_RECORDING) {
		record(nds);
	} else if (movie.mode == NDS_MOVIE_PLAYING) {
		play(nds);
	}
}
