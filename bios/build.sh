#!/bin/sh
# Copyright (c) 2026 Magnominus
#
# SPDX-License-Identifier: GPL-2.0-or-later
# Licensed under the GNU General Public License, version 2 or (at your option) any later version: see LICENSE.
#
# build.sh: builds the replacement BIOS for each processor with an ARM cross compiler, and writes
# them out as ../src/bios-image.c, which the core is built with. CROSS is the compiler's prefix:
# arm-none-eabi- by default (Debian and Ubuntu package gcc-arm-none-eabi); any ARM GCC will do.
set -e
here=$(cd "$(dirname "$0")" && pwd)
CROSS=${CROSS:-arm-none-eabi-}
out=$here/out
mkdir -p "$out"
python3 "$here/tables.py"
COMMON="-Os -ffreestanding -fno-builtin -fno-tree-loop-distribute-patterns -nostdlib -mfloat-abi=soft -Wall -Wextra -Werror"
build() {
	cpu=$1 base=$2 size=$3 flags=$4
	sed "s/BASE/$base/" "$here/bios.ld" > "$out/bios$cpu.ld"
	${CROSS}gcc $COMMON $flags -DBIOS_ARM$cpu -c "$here/start.S" -o "$out/start$cpu.o"
	${CROSS}gcc $COMMON $flags -DBIOS_ARM$cpu -c "$here/swi.c" -o "$out/swi$cpu.o"
	${CROSS}gcc $COMMON $flags -T "$out/bios$cpu.ld" -Wl,--no-warn-rwx-segments -Wl,-z,noexecstack -o "$out/bios$cpu.elf" "$out/start$cpu.o" "$out/swi$cpu.o"
	if ${CROSS}objdump -h "$out/bios$cpu.elf" | grep -E '\.(data|bss)' | grep -v ' 00000000 ' > /dev/null; then
		echo "bios$cpu has writable data" >&2
		exit 1
	fi
	${CROSS}objcopy -O binary "$out/bios$cpu.elf" "$out/bios$cpu.bin"
	used=$(wc -c < "$out/bios$cpu.bin")
	if [ "$used" -gt "$size" ]; then
		echo "bios$cpu is $used bytes, over $size" >&2
		exit 1
	fi
	truncate -s "$size" "$out/bios$cpu.bin"
	echo "bios$cpu: $used bytes of $size"
}
build 9 0xFFFF0000 4096 "-march=armv5te -mthumb"
build 7 0x00000000 16384 "-march=armv4t -marm -mthumb-interwork"
python3 "$here/image.py" "$out/bios9.bin" "$out/bios7.bin" "$here/../src/bios-image.c"
