/* SPDX-License-Identifier: Apache-2.0 */
ENTRY(pxa_gba_query_backend)
SECTIONS
{
    . = 0;
    .pxa_module : {
        KEEP(*(.text.pxa_entry))
        *(.text .text.*)
        *(.rodata .rodata.* .srodata .srodata.*)
    }
    .unexpected : {
        *(.data .data.* .sdata .sdata.* .bss .bss.* .sbss .sbss.* COMMON)
        *(.got .got.* .igot .igot.* .plt .plt.* .iplt .iplt.* .dynamic)
        *(.preinit_array* .init_array* .fini_array*)
    }
    ASSERT(pxa_gba_query_backend == 0, "module entry is not at the beginning")
    ASSERT(SIZEOF(.unexpected) == 0, "module has writable globals or dynamic references")
    /DISCARD/ : { *(.comment .note.* .eh_frame .eh_frame.* .riscv.attributes) }
}
