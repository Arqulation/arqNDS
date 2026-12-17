/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 * Licensed under the GNU General Public License, version 2 or (at your option) any later version: see LICENSE. */
#ifndef ARQ_NDS_LINK_H
#define ARQ_NDS_LINK_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// Local wireless: copies of arqNDS on one machine share a channel, a file they all map, and hear
// each other's wifi frames (wifi.c). They run in lockstep: every LINK_STEP microseconds of console
// time each waits until the others are no more than LINK_SLACK behind it. A frame is heard a
// preamble (96 us at least) after it is sent, and LINK_STEP + LINK_SLACK is no more than that, so a
// frame is always known before it is heard, at the same time on every copy, and a linked run is as
// repeatable as one alone. A copy that stops (a frontend's menu, a debugger) holds the others for up
// to two seconds; after that they go on without waiting for it until it catches up.

struct NDS;

enum { LINK_FRAME_MAX = 2400, LINK_PEERS = 4, LINK_STEP = 32, LINK_SLACK = 64 };

// A frame on the air: heard from start (the preamble over) to end, in the hearer's time (nds->now).
// data is the IEEE header and body without the checksum, length bytes; rate as the RX header has it
// (0Ah or 14h); aid the sender's W_AID_LOW, which tells a multiplay master whose reply it is (the
// hardware tells by the time slot).
struct LinkFrame {
	int64_t start, end;
	uint16_t rate, length;
	uint8_t aid, from;
	uint8_t data[LINK_FRAME_MAX];
};

// Joins the channel in the file at path (made if there is none). The copy comes in at the time the
// others have come to.
bool linkJoin(struct NDS*, const char* path, char* error, size_t errorSize);
void linkLeave(struct NDS*);
bool linkJoined(const struct NDS*);
// How many copies are on the channel, this one included (0 when not joined).
int linkPeers(const struct NDS*);
// Sends a frame (start and end in this copy's time).
void linkSend(struct NDS*, const struct LinkFrame*);
// The time of the next step (INT64_MAX when not joined); the wifi chip's event (wifi.c) takes it:
// linkStep then waits for the others and gives the frames they sent to wifiHear.
int64_t linkNext(const struct NDS*);
void linkStep(struct NDS*, int64_t when);
// The console was reset (its time starts again): the channel's time goes on from where this copy was.
void linkRebase(struct NDS*);

// The wifi chip's side (wifi.c): a frame heard, and the link come or gone.
void wifiHear(struct NDS*, const struct LinkFrame*);
void wifiLinkChanged(struct NDS*);

#endif
