# The DSi's DSP: notes

arqNDS's DSP is its own code: the Teak core in `src/dsp/teak.c` and the DSi side in `src/dsidsp.c`.
These notes say where the behaviour came from. Teakra (wwylele, MIT licence, the Teak emulator used
by Citra and melonDS) was read for notes only, as Flycast was for arqDC. None of its code is copied.

## Sources

- GBATEK, "DSi XpertTeak DSP": the ARM9's registers at 4004300h (PDATA, PADR, PCFG, PSTS, the
  semaphores, CMD0-2 and REP0-2) and how titles upload code through NWRAM.
- Teakra's documents (`decoder.md`, `register.md`, `mmio.md`, `apbp.md`, `icu.md`, `timer.md`,
  `dma.md`, `btdmp.md`, `ahbm.md`, `miu.md`): the instruction encodings, the registers and their
  shadows, and the DSP's peripherals and their addresses within its MMIO window.
- Teakra's interpreter, read for the order of a step (repeat count, then the block-repeat loop end,
  then the instruction, then interrupts) and for edge cases its documents leave out.
- Teakra's hardware test vectors (`teaklite2_tests_result.bin`): each case holds the registers and
  two 512-word memory windows before and after one instruction, recorded on a 3DS's DSP (the same
  TeakLite II core). The maintainer approved downloading them on 2026-12-16.

## The core

- Instructions are decoded once, at start-up, into a 65536-entry table. Each row is the opcode's
  fixed bits plus its fields (raw, sign-extended, register names, constants), and two rows may never
  claim the same opcode (`teakDecodeClashes` counts any that do).
- Accumulators are 40 bits, kept sign-extended in 64. Products are 33 bits (p and pe), with the
  ps shift applied when they are read.
- `brr` to itself marks the core idle until an interrupt. The DSi side then skips ahead to the next
  timer or audio event instead of stepping the loop.

`tools/teaktest FILE` replays the vectors. 81,883 of 82,852 cases pass, and none fail. The other
969 are skipped: modulo addressing with a "minus one" offset (hardware behaviour unknown, and
unimplemented in Teakra too) and a few undefined register slots. A deliberately broken zero flag
makes 1,678 cases fail, so the checker does catch faults.

## The DSi side

- Program memory is the NWRAM-B banks MBK gives the DSP (master 2 or 3), 16K words per slot. Data
  memory is NWRAM-C's banks the same way, under the MMIO window (8000h by default; MIU 11Eh moves it).
- The DSP runs two cycles per ARM9 cycle of `nds->now`, in the same slices as the ARMs, after them.
  One instruction is counted as one cycle.
- Peripherals: the ARM9 port (APBP) with its commands, replies and semaphores; the interrupt unit;
  both timers; DMA (done all at once when a channel is enabled, with external addresses going to the
  ARM9's bus); and the audio port (BTDMP), whose transmit FIFO gives a stereo sample every 4096 DSP
  cycles into a ring the mixer reads. SNDEXCNT's ratio mixes that with the DS sound.
- The audio port's receive side is the microphone: while it is enabled (29Eh bit 15) and SNDEXCNT bit
  15 runs the I2S clock, a sample arrives every 4096 DSP cycles (2816 at 47.61 kHz), as a stereo pair
  of the same value, into a FIFO of 16 words (status 2C0h, data 2C4h, flushed by 2C8h bit 2). The
  FIFO filling up raises the port's interrupt; samples arriving at a full one are lost.
- MMIO +0x01A reads the chip ID, 0xC902 (Teakra's `mmio.cpp`). Nintendo's DSP firmware checks it at
  start-up and, on a mismatch, halts in a branch to itself before it answers the ARM9, which then
  polls PSTS forever.
- Waits that poll memory are skipped like a branch to itself. Nintendo's firmware loops on a flag
  through calls, so a backward branch's target is watched (dropped for another after 64 other
  backward branches): reached ten times in a row with nothing written (data that changed, MMIO, a
  timer's counter read) and the core identical to the time before, the DSP waits until the next
  timer, audio sample or ARM9 access to its registers, or until NWRAM is mapped anew. The
  detector's state is part of struct DsiDsp, so states stay exact. On one title this took the DSP
  from 2.5 billion steps to 85 million over 1200 frames, with the same pictures.
- Behaviour Nintendo's audio firmware relies on, checked against Teakra's and melonDS's handling:
  a DMA transfer starts when its channel's 1DEh is written with the start bit (bit 14; the
  firmware writes 40C0h), not when 184h's enable bits rise; the audio port's FIFO-empty interrupt
  goes to the interrupt unit whether or not its own TIR bit is set; and writing PCFG with the read
  start flag clear stops a read (a free-running one included) and empties the read FIFO, which
  the ARM9 side waits for before its next transfer.
- `ARQ_DSPTRACE` set in the environment prints the ARM9's DSP register traffic, the DSP's MMIO writes
  and a periodic line with its PC, for debugging only.
- The DSP is created the first time a title touches 4004300h-400433Fh. It lives beside the machine,
  not inside struct NDS or struct Dsi, so state layouts are unchanged. A state carries it as an
  extras section (bit 2) only once it exists, so other titles' states are byte-identical to before.
