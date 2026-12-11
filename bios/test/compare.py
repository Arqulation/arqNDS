#!/usr/bin/env python3
# Copyright (c) 2026 Magnominus
#
# SPDX-License-Identifier: GPL-2.0-or-later
# Licensed under the GNU General Public License, version 2 or (at your option) any later version: see LICENSE.
#
# compare.py console.bin builtin.bin: the words where the two dumps of 2100000h (100000h bytes)
# differ, by processor and test.
import sys

a, b = (open(p, 'rb').read() for p in sys.argv[1:3])
for cpu, base in (('ARM9', 0), ('ARM7', 0x80000)):
    done = [int.from_bytes(d[base:base + 4], 'little') == 0xD0E0D0E0 for d in (a, b)]
    print(cpu, 'finished' if all(done) else 'NOT finished: console %s, built-in %s' % tuple(done))
    t, shown, differ = 0, {}, 0
    for i in range(base + 4, base + 0x80000, 4):
        x = int.from_bytes(a[i:i + 4], 'little')
        y = int.from_bytes(b[i:i + 4], 'little')
        if x >> 16 == 0x7E57 and x == y:
            t, n = x & 0xFFFF, 0
        if x != y:
            differ += 1
            shown[t] = shown.get(t, 0) + 1
            if shown[t] <= 6:
                print('  test %2d +%03x: console %08x, built-in %08x' % (t, i - base, x, y))
    print('  %d words differ' % differ, {k: v for k, v in shown.items()})
