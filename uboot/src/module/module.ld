ENTRY(module_install)
SECTIONS {
  . = 0x88000000;
  __module_start = .;
  .text : { *(.text .text.*) }
  .rodata : { *(.rodata .rodata.*) }
  .data : { *(.data .data.*) }
  .contract : ALIGN(8) { KEEP(*(.contract)) }
  __bss_start = .;
  .bss : ALIGN(64) { *(.bss .bss.* COMMON) }
  __bss_end = .;
  __module_end = ALIGN(4096);
  /DISCARD/ : { *(.comment) *(.note*) *(.eh_frame*) }
}
