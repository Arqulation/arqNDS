/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 * Licensed under the GNU General Public License, version 2 or (at your option) any later version: see LICENSE. */

// Online play through a community replacement for Nintendo's Wi-Fi Connection servers. The wifi chip
// (wifi.c) hears an access point of the emulator's own, "arqNDS", which takes the console's frames
// to the host's network: it hands out an address (DHCP), asks a chosen DNS server for names (the
// community server's, which answers Nintendo's server names with its own machines), and carries UDP
// and TCP through the host's sockets. The game's connection settings in the firmware get an entry
// for the access point; the firmware itself, a file of the user's, is never written.

#ifndef ARQ_NDS_ONLINE_H
#define ARQ_NDS_ONLINE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

struct NDS;
struct LinkFrame;

// The access point's name and channel (6).
#define ONLINE_SSID "arqNDS"
enum { ONLINE_MHZ = 2437 };

// Wiimmfi's DNS server, which answers the DS games' server names.
#define ONLINE_WIIMMFI_DNS "95.217.77.181"

// Starts the access point. dns is an IPv4 address, or "system" for the host's own DNS server (the
// first in /etc/resolv.conf: for a server of one's own, with its names in that DNS). Not while linked
// to other copies. False, with why in error, when it can't start.
bool onlineStart(struct NDS*, const char* dns, char* error, size_t size);
void onlineStop(struct NDS*);
bool onlineOn(const struct NDS*);

// The game's three connection entries in the firmware (300h bytes: what a frontend keeps, so the
// console's Wi-Fi Connection ID, which games make on their first connection and keep in their save
// too, stays the same from one run to the next).
enum { ONLINE_SETTINGS_SIZE = 0x300 };
uint8_t* onlineSettings(struct NDS*);

// The wifi chip's side (wifi.c): a frame the console sent; the next time the access point has
// something to do (INT64_MAX when off) and doing it; the console reset.
void onlineSend(struct NDS*, const struct LinkFrame*);
int64_t onlineNext(const struct NDS*);
void onlineStep(struct NDS*, int64_t when);
void onlineRebase(struct NDS*);

// The DSi's own wifi chip's side (dsiwifi.c), which deals in packets rather than frames: the access
// point's address and the body of its beacon (at most 256 bytes; its size, 0 when off), and a packet
// the console sent. Packets for the console go to dsiWifiDeliver.
size_t onlineNetwork(const struct NDS*, uint8_t mac[6], uint8_t* body);
void onlineEthernet(struct NDS*, const uint8_t* from, uint16_t type, const uint8_t* data, size_t size);

#endif
