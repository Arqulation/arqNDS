@ Copyright (c) 2026 Magnominus
@
@ SPDX-License-Identifier: GPL-2.0-or-later
@ Licensed under the GNU General Public License, version 2 or (at your option) any later version: see LICENSE.
@
@ The replacement BIOS's ARM code, for both processors (BIOS_ARM9 or BIOS_ARM7): the exception
@ vectors, the SWI entry and its table, the IRQ entry, and the functions that need ARM code or their
@ registers set as the console's leave them: Div, Halt, WaitByLoop, SoftReset and GetCRC16's r3.
@ GBATEK's "BIOS Functions" pages give what each does.

	.syntax unified
	.arm

#ifdef BIOS_ARM9
#define DEBUG_VECTOR 0x027FFD9C
@ An ARM-to-C call: the ARM9's C is Thumb code.
#define CALL blx
#else
#define DEBUG_VECTOR 0x0380FFDC
#define CALL bl
#endif

	.section .vectors, "ax"
	.global _start
_start:
	b	reset
	b	exception
	b	swi
	b	exception
	b	exception
	b	exception
	b	irq
	b	exception

	.text

@ The cartridge is booted directly, so nothing runs the reset vector but a jump to it.
reset:
@ Undefined instructions, aborts and FIQs go to the debug handler a game may set ("BIOS RAM
@ Usage"), or stop here.
exception:
	ldr	r12, =DEBUG_VECTOR
	ldr	r12, [r12]
	cmp	r12, #0
	bxne	r12
1:	b	1b

@ SWI: the number is the instruction's comment byte, at lr-2 in ARM and THUMB alike. SPSR, r11, r12
@ and lr go on the supervisor stack, and the function runs in System mode with the caller's IRQ
@ state, on the caller's stack.
swi:
	stmfd	sp!, {r11, r12, lr}
	ldrb	r12, [lr, #-2]
	mrs	r11, spsr
	stmfd	sp!, {r11}
	and	r11, r11, #0x80
	orr	r11, r11, #0x1F
	msr	cpsr_c, r11
	stmfd	sp!, {r2, lr}
	cmp	r12, #0x20
	movhs	r12, #0x01
	adr	r11, swiTable
	ldr	r12, [r11, r12, lsl #2]
	mov	lr, pc
	bx	r12
	ldmfd	sp!, {r2, lr}
	mov	r12, #0xD3
	msr	cpsr_c, r12
	ldmfd	sp!, {r11}
	msr	spsr_cxsf, r11
	ldmfd	sp!, {r11, r12, lr}
	movs	pc, lr

@ The functions by number. The numbers the console lacks jump to zero, as its BIOS does.
swiTable:
	.word	softReset		@ 00
	.word	missing			@ 01
	.word	missing			@ 02
	.word	waitByLoop		@ 03
	.word	intrWait		@ 04
	.word	vblankIntrWait		@ 05
	.word	halt			@ 06
#ifdef BIOS_ARM9
	.word	missing			@ 07
	.word	missing			@ 08
#else
	.word	sleep			@ 07
	.word	soundBias		@ 08
#endif
	.word	div			@ 09
	.word	missing			@ 0A
	.word	cpuSet			@ 0B
	.word	cpuFastSet		@ 0C
	.word	squareRoot		@ 0D
	.word	getCrc16		@ 0E
	.word	isDebugger		@ 0F
	.word	bitUnPack		@ 10
	.word	lz77Normal8		@ 11
	.word	lz77Callback16		@ 12
	.word	huffCallback		@ 13
	.word	rlNormal8		@ 14
	.word	rlCallback16		@ 15
#ifdef BIOS_ARM9
	.word	diff8Normal8		@ 16
	.word	missing			@ 17
	.word	diff16			@ 18
	.word	missing			@ 19
	.word	missing			@ 1A
	.word	missing			@ 1B
	.word	missing			@ 1C
	.word	missing			@ 1D
	.word	missing			@ 1E
	.word	customPost		@ 1F
#else
	.word	missing			@ 16
	.word	missing			@ 17
	.word	missing			@ 18
	.word	missing			@ 19
	.word	getSineTable		@ 1A
	.word	getPitchTable		@ 1B
	.word	getVolumeTable		@ 1C
	.word	getBootProcs		@ 1D
	.word	missing			@ 1E
	.word	customHalt		@ 1F
#endif

	.type missing, %function
missing:
	mov	pc, #0

@ IRQ: the game's handler, its address at the end of the ARM9's DTCM (ARM or THUMB) or of the
@ ARM7's WRAM (ARM), with r0-r3, r12 and lr kept.
irq:
	stmfd	sp!, {r0-r3, r12, lr}
#ifdef BIOS_ARM9
	mrc	p15, 0, r0, c9, c1, 0
	mov	r0, r0, lsr #12
	mov	r0, r0, lsl #12
	add	r0, r0, #0x4000
#else
	mov	r0, #0x04000000
#endif
	adr	lr, 1f
	ldr	pc, [r0, #-4]
1:	ldmfd	sp!, {r0-r3, r12, lr}
	subs	pc, lr, #4

@ The IRQ check bits IntrWait waits on: DTCM+3FF8h, or 380FFF8h.
	.global checkBits
	.type checkBits, %function
checkBits:
#ifdef BIOS_ARM9
	mrc	p15, 0, r0, c9, c1, 0
	mov	r0, r0, lsr #12
	mov	r0, r0, lsl #12
	add	r0, r0, #0x3F00
	add	r0, r0, #0xF8
#else
	ldr	r0, =0x0380FFF8
#endif
	bx	lr

@ Halt until an enabled interrupt is requested: the ARM9 through CP15 (r0 is lost, as on the
@ console), the ARM7 through HALTCNT with every register kept.
	.global halt
	.type halt, %function
halt:
#ifdef BIOS_ARM9
	mov	r0, #0
	mcr	p15, 0, r0, c7, c0, 4
#else
	stmfd	sp!, {r0}
	mov	r12, #0x04000000
	mov	r0, #0x80
	strb	r0, [r12, #0x301]
	ldmfd	sp!, {r0}
#endif
	bx	lr

@ r0 times round a two-instruction loop.
	.global waitByLoop
	.type waitByLoop, %function
waitByLoop:
	subs	r0, r0, #1
	bgt	waitByLoop
	bx	lr

@ Div: r0 / r1, signed, gives the quotient in r0, the remainder (with r0's sign) in r1 and the
@ quotient's magnitude in r3. Dividing by zero never returns, as on the console.
	.type div, %function
div:
	cmp	r1, #0
	beq	div
	stmfd	sp!, {r4, r5}
	mov	r4, r0
	eor	r5, r0, r1
	cmp	r0, #0
	rsblt	r0, r0, #0
	cmp	r1, #0
	rsblt	r1, r1, #0
	mov	r2, #1
1:	cmp	r1, #0x80000000
	cmplo	r1, r0
	movlo	r1, r1, lsl #1
	movlo	r2, r2, lsl #1
	blo	1b
	mov	r3, #0
2:	cmp	r0, r1
	subhs	r0, r0, r1
	orrhs	r3, r3, r2
	movs	r2, r2, lsr #1
	movne	r1, r1, lsr #1
	bne	2b
	cmp	r4, #0
	rsblt	r0, r0, #0
	mov	r1, r0
	movs	r5, r5
	rsbmi	r0, r3, #0
	movpl	r0, r3
	ldmfd	sp!, {r4, r5}
	bx	lr

@ CpuFastSet: r2's bits 0-20 words from r0 to r1, eight at a time and then the rest, or the first
@ word copied that many times with bit 24. The ARM7's refuses a source in the BIOS.
	.type cpuFastSet, %function
cpuFastSet:
#ifndef BIOS_ARM9
	cmp	r0, #0x4000
	bxlo	lr
#endif
	stmfd	sp!, {r4-r10, lr}
	bic	r0, r0, #3
	bic	r1, r1, #3
	mov	r10, r2, lsl #11
	movs	r10, r10, lsr #11
	beq	3f
	tst	r2, #0x01000000
	bne	4f
	subs	r10, r10, #8
	blo	2f
1:	ldmia	r0!, {r2-r9}
	stmia	r1!, {r2-r9}
	subs	r10, r10, #8
	bhs	1b
2:	adds	r10, r10, #8
	beq	3f
5:	ldr	r2, [r0], #4
	str	r2, [r1], #4
	subs	r10, r10, #1
	bne	5b
3:	ldmfd	sp!, {r4-r10, lr}
	bx	lr
4:	ldr	r2, [r0]
	mov	r3, r2
	mov	r4, r2
	mov	r5, r2
	mov	r6, r2
	mov	r7, r2
	mov	r8, r2
	mov	r9, r2
	subs	r10, r10, #8
	blo	7f
6:	stmia	r1!, {r2-r9}
	subs	r10, r10, #8
	bhs	6b
7:	adds	r10, r10, #8
	beq	3b
8:	str	r2, [r1], #4
	subs	r10, r10, #1
	bne	8b
	b	3b

@ GetCRC16: r0 the starting CRC, r1 the address, r2 the length in bytes. Gives the CRC in r0, the end
@ in r1 and the last halfword in r3 (kept when the length is 0), as the console's does.
	.type getCrc16, %function
getCrc16:
	stmfd	sp!, {r1-r3, lr}
	CALL	crc16
	ldmfd	sp!, {r1-r3, lr}
	bic	r2, r2, #1
	add	r1, r1, r2
	cmp	r2, #0
	ldrhne	r3, [r1, #-2]
	bx	lr

@ SoftReset: clears the top 200h bytes of the stack memory, sets each mode's stack and starts the
@ game again in System mode at its entry point (27FFE24h, 27FFE34h).
	.type softReset, %function
softReset:
#ifdef BIOS_ARM9
	mov	r0, #0
	mcr	p15, 0, r0, c7, c10, 4
	mcr	p15, 0, r0, c7, c5, 0
	mcr	p15, 0, r0, c7, c6, 0
	ldr	r0, =0x00012078
	mcr	p15, 0, r0, c1, c0, 0
	mrc	p15, 0, r4, c9, c1, 0
	mov	r4, r4, lsr #12
	mov	r4, r4, lsl #12
	add	r4, r4, #0x4000
	ldr	lr, =0x027FFE24
	sub	r1, r4, #0x40
	sub	r2, r4, #0x60
	sub	r3, r4, #0x140
#else
	ldr	r4, =0x03810000
	ldr	lr, =0x027FFE34
	sub	r1, r4, #0x24
	sub	r2, r4, #0x50
	sub	r3, r4, #0x100
#endif
	ldr	lr, [lr]
	mov	r0, #0xD3
	msr	cpsr_c, r0
	mov	sp, r1
	mov	r0, #0xD2
	msr	cpsr_c, r0
	mov	sp, r2
	mov	r0, #0xDF
	msr	cpsr_c, r0
	mov	sp, r3
	sub	r0, r4, #0x200
	mov	r1, #0
1:	str	r1, [r0], #4
	cmp	r0, r4
	blo	1b
	mov	r0, #0
	mov	r1, #0
	mov	r2, #0
	mov	r3, #0
	mov	r4, #0
	mov	r5, #0
	mov	r6, #0
	mov	r7, #0
	mov	r8, #0
	mov	r9, #0
	mov	r10, #0
	mov	r11, #0
	mov	r12, #0
	bx	lr

	.pool
