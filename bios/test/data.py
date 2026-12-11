#!/usr/bin/env python3
# Copyright (c) 2026 Magnominus
#
# SPDX-License-Identifier: GPL-2.0-or-later
# Licensed under the GNU General Public License, version 2 or (at your option) any later version: see LICENSE.
#
# data.py OUT.h: the test's data, and the same data in each of the BIOS's compressed formats
# (GBATEK's "BIOS Decompression Functions"), written as C arrays.
import sys

def lcg():
    x = 12345
    while True:
        x = (x * 1103515245 + 12345) & 0x7FFFFFFF
        yield x >> 16

def raw_data():
    r = lcg()
    words = [b'tile', b'map ', b'sprite', b'\x00\x00\x00\x00', b'\xff\xee\xdd', b'palette']
    out = bytearray()
    while len(out) < 512:
        k = next(r) % 10
        if k < 5:
            out += words[next(r) % len(words)]
        elif k < 7:
            out += bytes([next(r) % 24 + 0x40]) * (next(r) % 20 + 1)
        else:
            out += bytes([next(r) % 24 + 0x40 for _ in range(next(r) % 6 + 1)])
    return bytes(out[:512])

def header(kind, size):
    return bytes([kind, size & 0xFF, size >> 8 & 0xFF, size >> 16 & 0xFF])

def lz77(data, nearest=1):
    out = bytearray(header(0x10, len(data)))
    i = 0
    while i < len(data):
        flags_at = len(out)
        out.append(0)
        for block in range(8):
            if i >= len(data):
                break
            best, best_back = 0, 0
            for back in range(nearest, min(i, 4096) + 1):
                n = 0
                while n < 18 and i + n < len(data) and data[i + n - back] == data[i + n]:
                    n += 1
                if n > best:
                    best, best_back = n, back
            if best >= 3:
                out[flags_at] |= 0x80 >> block
                out += bytes([(best - 3) << 4 | (best_back - 1) >> 8, (best_back - 1) & 0xFF])
                i += best
            else:
                out.append(data[i])
                i += 1
    return bytes(out)

def rl(data):
    out = bytearray(header(0x30, len(data)))
    i, literal = 0, bytearray()
    def flush():
        while literal:
            part = literal[:128]
            out.append(len(part) - 1)
            out.extend(part)
            del literal[:128]
    while i < len(data):
        n = 1
        while i + n < len(data) and n < 130 and data[i + n] == data[i]:
            n += 1
        if n >= 3:
            flush()
            out += bytes([0x80 | (n - 3), data[i]])
            i += n
        else:
            literal.append(data[i])
            i += 1
    flush()
    return bytes(out)

def huffman(data, bits):
    symbols = []
    for b in data:
        symbols += [b & 0xF, b >> 4] if bits == 4 else [b]
    counts = {}
    for s in symbols:
        counts[s] = counts.get(s, 0) + 1
    # Trees as nested pairs, the two least frequent joined first.
    nodes = sorted(((c, n, s) for n, (s, c) in enumerate(sorted(counts.items()))), key=lambda t: (t[0], t[1]))
    nodes = [(c, n, s) for c, n, s in nodes]
    serial = len(nodes)
    while len(nodes) > 1:
        nodes.sort(key=lambda t: (t[0], t[1]))
        a, b = nodes.pop(0), nodes.pop(0)
        nodes.append((a[0] + b[0], serial, (a[2], b[2])))
        serial += 1
    tree = nodes[0][2]
    codes = {}
    def walk(t, code):
        if isinstance(t, tuple):
            walk(t[0], code + '0')
            walk(t[1], code + '1')
        else:
            codes[t] = code
    walk(tree, '')
    # The table: root at 1, each inner node's pair of children together at an even place, laid out
    # breadth first.
    table = {1: None}
    queue, free = [(tree, 1)], 2
    while queue:
        t, at = queue.pop(0)
        pair = free
        free += 2
        offset = (pair - (at & ~1) - 2) // 2
        assert 0 <= offset < 64
        value = offset
        for i, child in enumerate(t):
            if isinstance(child, tuple):
                queue.append((child, pair + i))
            else:
                table[pair + i] = child
                value |= 0x80 if i == 0 else 0x40
        table[at] = value
    size = free if free % 4 == 0 else free + 2
    tablebytes = bytearray(size)
    tablebytes[0] = size // 2 - 1
    for at, v in table.items():
        tablebytes[at] = v
    stream = ''.join(codes[s] for s in symbols)
    stream += '0' * (-len(stream) % 32)
    words = bytearray()
    for i in range(0, len(stream), 32):
        words += int(stream[i:i + 32], 2).to_bytes(4, 'little')
    return header(0x20 | bits, len(data)) + bytes(tablebytes) + bytes(words)

def diff(data, unit):
    out = bytearray(header(0x80 | unit, len(data)))
    if unit == 1:
        prev = 0
        for b in data:
            out.append((b - prev) & 0xFF)
            prev = b
    else:
        prev = 0
        for i in range(0, len(data), 2):
            v = data[i] | data[i + 1] << 8
            out += ((v - prev) & 0xFFFF).to_bytes(2, 'little')
            prev = v
    return bytes(out)

def array(name, data):
    data = data + bytes(-len(data) % 4)
    lines = ['static const uint8_t %s[%d] __attribute__((aligned(4))) = {' % (name, len(data))]
    for i in range(0, len(data), 16):
        lines.append('\t' + ', '.join('0x%02x' % b for b in data[i:i + 16]) + ',')
    return lines + ['};', '']

raw = raw_data()
out = ['// Generated by data.py.', '']
out += array('raw', raw)
out += array('lz', lz77(raw))
out += array('lzSafe', lz77(raw, nearest=2))
out += array('rlData', rl(raw))
out += array('huff8', huffman(raw[:256], 8))
out += array('huff4', huffman(raw, 4))
out += array('diff8', diff(raw, 1))
out += array('diff16', diff(raw, 2))
open(sys.argv[1], 'w').write('\n'.join(out))
