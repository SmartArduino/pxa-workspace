ENTRY(entry)
SECTIONS {
 . = 0x2f010000;
 .text : { *(.entry) *(.text .text.*) *(.rodata .rodata.*) *(.data .data.*) }
 .bss : { *(.bss .bss.*) }
 ASSERT(. < 0x2f030000, "overflow")
}
