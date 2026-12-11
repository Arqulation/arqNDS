#!/usr/bin/env python3
# Copyright (c) 2026 Magnominus
#
# SPDX-License-Identifier: GPL-2.0-or-later
# Licensed under the GNU General Public License, version 2 or (at your option) any later version: see LICENSE.
#
# dldi.py DUMP [second]: checks what the DLDI test (dldi.c) wrote to 2100000h; with "second", that it
# ran on a card the first run had already written to.
import struct
import sys

w = struct.unpack_from('<18I', open(sys.argv[1], 'rb').read())
second = len(sys.argv) > 2
pattern = (0 * 7 + 3) & 0xFF | ((1 * 7 + 3) & 0xFF) << 8 | ((2 * 7 + 3) & 0xFF) << 16 | ((3 * 7 + 3) & 0xFF) << 24
expect = [
    ('finished', 0, 0xD1D1D0E0),
    ('interface type', 1, int.from_bytes(b'ARQS', 'little')),
    ('features: read, write, slot 1', 2, 0x23),
    ('startup', 3, 1),
    ('isInserted', 4, 1),
    ('readSectors', 5, 1),
    ('boot sector signature', 6, 0xAA55),
    ('file system name', 7, int.from_bytes(b'FAT3', 'little')),
    ('sector 400000 before the write', 8, pattern if second else 0),
    ('writeSectors', 9, 1),
    ('readSectors', 10, 1),
    ('bytes read back differing', 11, 0),
    ('readSectors to an unaligned buffer', 12, 1),
    ('bytes read back differing', 13, 0),
    ('readSectors past the end', 14, 1),
    ('what it read', 15, 0),
    ('clearStatus', 16, 1),
    ('shutdown', 17, 1),
]
bad = 0
for name, i, want in expect:
    if w[i] != want:
        bad += 1
        print('%-36s %08x, not %08x' % (name, w[i], want))
print('dldi: %d of %d as expected' % (len(expect) - bad, len(expect)))
sys.exit(1 if bad else 0)
