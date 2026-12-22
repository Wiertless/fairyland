/* nopie test: .rodata (with pointers) before .text in the R+X segment: lxconv splits off a leading R part */
SECTIONS {
  . = 0x400000 + SIZEOF_HEADERS;
  .rodata : { *(.rodata .rodata.*) }
  . = ALIGN(0x4000);
  .text : { *(.text .text.*) }
  . = ALIGN(0x4000);
  .eh_frame : { *(.eh_frame) }
}
