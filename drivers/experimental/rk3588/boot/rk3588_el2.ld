/* SPDX-License-Identifier: MIT
 * Linked at EL2_PA (rk3588_boot_data.py), which rk3588_pack.py passes as el2_pa. */
ENTRY(_start)
PHDRS { text PT_LOAD FLAGS(5); data PT_LOAD FLAGS(6); }
SECTIONS
{
    . = el2_pa;
    .text : { KEEP(*(.text.head)) *(.text*) } :text
    .rodata : ALIGN(16) { *(.rodata*) } :text
    .data : ALIGN(64) { *(.data*) } :data
    .bss (NOLOAD) : ALIGN(16) { __bss_start = .; *(.bss*) *(COMMON) . = ALIGN(16); __bss_end = .; } :data
    /DISCARD/ : { *(.comment*) *(.note*) *(.eh_frame*) }
}
