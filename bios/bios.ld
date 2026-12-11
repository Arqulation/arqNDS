/* The BIOS image: vectors first, then code and constants. build.sh puts the processor's address in
   place of BASE, and checks that there is no writable data: this is ROM. */
ENTRY(_start)
SECTIONS
{
	. = BASE;
	.text : {
		*(.vectors)
		*(.text .text.*)
		*(.rodata .rodata.*)
	}
	/DISCARD/ : { *(.ARM.exidx*) *(.ARM.attributes) *(.comment) *(.note*) }
}
