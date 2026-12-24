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
// each other's wifi frames (wifi.c). Copies on other machines link over the network instead
// (linkJoinNet), with the looser timing described there. They run in lockstep: every LINK_STEP microseconds of console
// time each waits until the others are no more than LINK_SLACK behind it. A frame is heard a
// preamble (96 us at least) after it is sent, and LINK_STEP + LINK_SLACK is no more than that, so a
// frame is always known before it is heard, at the same time on every copy, and a linked run is as
// repeatable as one alone. A copy that stops (a frontend's menu, a debugger) holds the others for up
// to two seconds; after that they go on without waiting for it until it catches up.

struct NDS;

enum { LINK_FRAME_MAX = 2400, LINK_PEERS = 4, LINK_STEP = 32, LINK_SLACK = 64, LINK_PORT = 7474 };

// A frame on the air: heard from start (the preamble over) to end, in the hearer's time (nds->now).
// data is the IEEE header and body without the checksum, length bytes; rate as the RX header has it
// (0Ah or 14h); aid the sender's W_AID_LOW, which tells a multiplay master whose reply it is (the
// hardware tells by the time slot); channel the radio channel it went on (1-14, 0 every channel).
// late is how far the link moved the frame back for a copy that was ahead of its sender (the
// network link's looser timing, or a copy that was away): an acknowledgement still answers it from
// its real end.
struct LinkFrame {
	int64_t start, end, late;
	uint16_t rate, length;
	uint8_t aid, from, channel, unused;
	uint8_t data[LINK_FRAME_MAX];
};

// Joins the channel in the file at path (made if there is none). The copy comes in at the time the
// others have come to.
bool linkJoin(struct NDS*, const char* path, char* error, size_t errorSize);
// Links over the network (TCP; not on Windows). host: this copy takes others in on port (0 for
// LINK_PORT) and says so to the local network once a second (UDP broadcast to LINK_PORT + 1).
// Otherwise address is "host", "host:port", or "auto" to join the first copy heard saying so within
// ten seconds. The copies wait for each other only as closely as wifi.c asks: a multiplay slave
// stays behind its master (wifiLinkMaster), and a copy that wants answers by a time (replies to its
// command, an acknowledgement) waits there until the others have heard its frame and run past that
// time (linkBarrier, MSG_SYNC); else each may be up to
// LINK_NET_SLACK us ahead, and a frame that comes late is heard from then on. Not repeatable as the
// file's channel is.
enum { LINK_NET_SLACK = 1000 };
bool linkJoinNet(struct NDS*, bool host, const char* address, int port, char* error, size_t errorSize);
// On the network link: this copy will send nothing more before `until` (its time), and waits until
// every other copy has come to it, so that what they sent by then is heard. Nothing on the file's
// channel, which is always in step.
void linkBarrier(struct NDS*, int64_t until);
// This copy's time on the channel, in cycles (for log lines that copies write side by side).
int64_t linkChannelTime(const struct NDS*);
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
// The access point has something to do sooner than it had.
void wifiOnlineChanged(struct NDS*);
// The peer this copy answers as a multiplay slave, which it stays behind (-1 none).
int wifiLinkMaster(const struct NDS*);
// How long after a frame's end its sender waits for answers to it (an acknowledgement, or a multiplay
// command's replies), in microseconds; 0 for none.
int64_t wifiAnswerWindow(const struct LinkFrame* frame);

#endif
