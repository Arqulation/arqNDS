#!/bin/sh
# Copyright (c) 2026 Magnominus
#
# SPDX-License-Identifier: GPL-2.0-or-later
# Licensed under the GNU General Public License, version 2 or (at your option) any later version: see LICENSE.
#
# build.sh OUT: builds the BIOS test as OUT/biostest.nds, with CROSS as ../build.sh takes it. Run it
# with ndsrun ... --dump9 02100000 100000 FILE under each BIOS, then compare.py the two files. Also the
# DLDI test, OUT/dlditest.nds: ndsrun ... --sd CARD --dump9 02100000 100 FILE, then dldi.py FILE.
set -e
here=$(cd "$(dirname "$0")" && pwd)
CROSS=${CROSS:-arm-none-eabi-}
out=$1
mkdir -p "$out"
python3 "$here/data.py" "$out/data.h"
for test in test dldi; do
	for cpu in 9 7; do
		if [ $cpu = 9 ]; then base=0x02000000 arch=armv5te; else base=0x02380000 arch=armv4t; fi
		sed "s/BASE/$base/" "$here/test.ld" > "$out/$test$cpu.ld"
		${CROSS}gcc -O2 -marm -march=$arch -mfloat-abi=soft -ffreestanding -fno-builtin -nostdlib -Wall -Wno-main \
			-DTEST_ARM$cpu -I "$out" -T "$out/$test$cpu.ld" -Wl,--no-warn-rwx-segments -Wl,-z,noexecstack \
			-o "$out/$test$cpu.elf" "$here/crt0.S" "$here/$test.c"
		${CROSS}objcopy -O binary "$out/$test$cpu.elf" "$out/$test$cpu.bin"
	done
done
python3 "$here/mkrom.py" "$out/test9.bin" "$out/test7.bin" "$out/biostest.nds" ARQBIOSTEST
python3 "$here/mkrom.py" "$out/dldi9.bin" "$out/dldi7.bin" "$out/dlditest.nds" ARQDLDITEST
