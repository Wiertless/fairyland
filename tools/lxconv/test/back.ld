/* nopie test: .rodata (with pointers) after .text in the R+X segment, as GNU ld lays out: a trailing R part */
SECTIONS {
  . = 0x400000 + SIZEOF_HEADERS;
  .text : { *(.text .text.*) }
  . = ALIGN(0x4000);
  .rodata : { *(.rodata .rodata.*) }
}
