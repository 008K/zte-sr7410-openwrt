ENTRY(prefix_boot)
SECTIONS {
 . = 0x840f8000;
 __bootstrap_start = .;
 .text : { *(.text .text.*) }
 .rodata : { *(.rodata .rodata.*) }
 .data : { *(.data .data.*) }
 .bss : { *(.bss .bss.* COMMON) }
 __bootstrap_end = ALIGN(16);
 /DISCARD/ : { *(.comment) *(.note*) *(.eh_frame*) }
}
