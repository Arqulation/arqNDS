@ Copyright (c) 2026 Magnominus
@
@ SPDX-License-Identifier: GPL-2.0-or-later
@ Licensed under the GNU General Public License, version 2 or (at your option) any later version: see LICENSE.
@
@ The test's entry: clears its bss and calls main, on the stack the boot left.
	.syntax unified
	.arm
	.section .text.start, "ax"
	.global _start
_start:
	ldr	r0, =__bss_start
	ldr	r1, =__bss_end
	mov	r2, #0
1:	cmp	r0, r1
	strlo	r2, [r0], #4
	blo	1b
	bl	main
2:	b	2b
	.pool
