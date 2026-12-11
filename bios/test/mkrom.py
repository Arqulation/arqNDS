#!/usr/bin/env python3
# Copyright (c) 2026 Magnominus
#
# SPDX-License-Identifier: GPL-2.0-or-later
# Licensed under the GNU General Public License, version 2 or (at your option) any later version: see LICENSE.
#
# mkrom.py arm9.bin arm7.bin out.nds TITLE: a DS card image with the two binaries (ARM9 at 2000000h, ARM7
# at 2380000h) and a header with its CRC ("DS Cartridge Header").
import sys

def crc16(data):
    crc = 0xFFFF
    for b in data:
        crc ^= b
        for _ in range(8):
            crc = (crc >> 1) ^ 0xA001 if crc & 1 else crc >> 1
    return crc

arm9 = open(sys.argv[1], 'rb').read()
arm7 = open(sys.argv[2], 'rb').read()
arm9 += bytes(-len(arm9) % 0x200)
arm7 += bytes(-len(arm7) % 0x200)
h = bytearray(0x200)
h[0:12] = sys.argv[4].encode()[:11].ljust(12, b'\0')
h[12:16] = b'####'
h[16:18] = b'00'
def word(at, v):
    h[at:at + 4] = v.to_bytes(4, 'little')
rom9, rom7 = 0x200, 0x200 + len(arm9)
word(0x20, rom9); word(0x24, 0x02000000); word(0x28, 0x02000000); word(0x2C, len(arm9))
word(0x30, rom7); word(0x34, 0x02380000); word(0x38, 0x02380000); word(0x3C, len(arm7))
word(0x60, 0x00586000); word(0x64, 0x001808F8)
word(0x80, rom7 + len(arm7)); word(0x84, 0x4000)
h[0x15E:0x160] = crc16(h[:0x15E]).to_bytes(2, 'little')
open(sys.argv[3], 'wb').write(bytes(h) + arm9 + arm7)
