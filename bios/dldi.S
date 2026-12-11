@ Copyright (c) 2026 Magnominus
@
@ SPDX-License-Identifier: GPL-2.0-or-later
@ Licensed under the GNU General Public License, version 2 or (at your option) any later version: see LICENSE.
@
@ arqNDS's DLDI driver: what the core patches into homebrew that has a DLDI stub (dldi.c), so that
@ it reaches the SD card image. The header is devkitPro's (calico's dldi.h); the card is reached as a
@ slot-1 flashcard would be, over the card bus: command C0h reads a 512-byte sector and C1h writes
@ one, the sector number in the command's next four bytes, big-endian (cart.c answers them). The
@ code uses no absolute address of its own, so only the header needs moving (no fix flags).

	.syntax unified
	.arm
	.section .text, "ax"

	.equ	EXMEMCNT, 0x04000204
	.equ	AUXSPICNT, 0x040001A0
	.equ	ROMCTRL, 0x040001A4
	.equ	CARDCMD, 0x040001A8
	.equ	CARDDATA, 0x04100010
	@ Start, a 200h-byte block, out of reset.
	.equ	START, 0xA1000000
	.equ	WRITE, 0x40000000

	.global	_start
_start:
	.word	0xBF8DA5ED
	.asciz	" Chishm"
	.byte	1			@ version
	.byte	10			@ driver size, 2^10 bytes (build.sh checks it)
	.byte	0			@ fix flags
	.byte	10			@ allocated space (the stub's goes here)
name:
	.ascii	"arqNDS SD card"
	.space	48 - (. - name)
	.word	_start, end		@ the driver's start and end
	.word	0, 0			@ glue
	.word	0, 0			@ GOT
	.word	0, 0			@ bss
	.ascii	"ARQS"			@ ioType
	.word	0x23			@ read, write, slot 1
	.word	startup, isInserted, readSectors, writeSectors, clearStatus, shutdown

@ Startup: slot 1 to the ARM9 (where the driver runs on the ARM7, the write does nothing).
startup:
	ldr	r0, =EXMEMCNT
	ldrh	r1, [r0]
	bic	r1, r1, #0x800
	strh	r1, [r0]
isInserted:
clearStatus:
shutdown:
	mov	r0, #1
	bx	lr

@ The command for sector r0 (r12 the command byte), and the transfer started with r3's flags.
command:
	ldr	r1, =ROMCTRL
1:	ldr	r2, [r1]
	tst	r2, #0x80000000
	bne	1b
	ldr	r2, =AUXSPICNT
	mov	r3, #0x8000
	strh	r3, [r2]
	ldr	r2, =CARDCMD
	strb	r12, [r2]
	mov	r3, r0, lsr #24
	strb	r3, [r2, #1]
	mov	r3, r0, lsr #16
	strb	r3, [r2, #2]
	mov	r3, r0, lsr #8
	strb	r3, [r2, #3]
	strb	r0, [r2, #4]
	mov	r3, #0
	strb	r3, [r2, #5]
	strb	r3, [r2, #6]
	strb	r3, [r2, #7]
	str	r11, [r1]
	bx	lr

@ readSectors(sector, count, buffer): words from the card, to a buffer at any alignment.
readSectors:
	stmfd	sp!, {r4-r7, r11, lr}
	mov	r4, r0
	mov	r5, r1
	mov	r6, r2
	ldr	r11, =START
2:	cmp	r5, #0
	beq	9f
	mov	r0, r4
	mov	r12, #0xC0
	bl	command
	ldr	r7, =CARDDATA
3:	ldr	r2, [r1]
	tst	r2, #0x80000000
	beq	5f
	tst	r2, #0x00800000
	beq	3b
	ldr	r3, [r7]
	tst	r6, #3
	streq	r3, [r6], #4
	beq	3b
	strb	r3, [r6], #1
	mov	r3, r3, lsr #8
	strb	r3, [r6], #1
	mov	r3, r3, lsr #8
	strb	r3, [r6], #1
	mov	r3, r3, lsr #8
	strb	r3, [r6], #1
	b	3b
5:	add	r4, r4, #1
	sub	r5, r5, #1
	b	2b
9:	mov	r0, #1
	ldmfd	sp!, {r4-r7, r11, lr}
	bx	lr

@ writeSectors(sector, count, buffer): words to the card, from a buffer at any alignment.
writeSectors:
	stmfd	sp!, {r4-r7, r11, lr}
	mov	r4, r0
	mov	r5, r1
	mov	r6, r2
	ldr	r11, =START | WRITE
2:	cmp	r5, #0
	beq	9f
	mov	r0, r4
	mov	r12, #0xC1
	bl	command
	ldr	r7, =CARDDATA
3:	ldr	r2, [r1]
	tst	r2, #0x80000000
	beq	5f
	tst	r2, #0x00800000
	beq	3b
	tst	r6, #3
	ldreq	r3, [r6], #4
	beq	4f
	ldrb	r3, [r6], #1
	ldrb	r2, [r6], #1
	orr	r3, r3, r2, lsl #8
	ldrb	r2, [r6], #1
	orr	r3, r3, r2, lsl #16
	ldrb	r2, [r6], #1
	orr	r3, r3, r2, lsl #24
4:	str	r3, [r7]
	b	3b
5:	add	r4, r4, #1
	sub	r5, r5, #1
	b	2b
9:	mov	r0, #1
	ldmfd	sp!, {r4-r7, r11, lr}
	bx	lr

	.pool
end:
