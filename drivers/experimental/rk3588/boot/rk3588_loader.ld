/* SPDX-License-Identifier: MIT
 *
 * Linked at 0 and run wherever booti places it: the packer rejects any dynamic relocation. The payloads
 * follow at PAYLOAD_ALIGN past __bss_end, so the stack never overlaps them. */
ENTRY(_start)

SECTIONS
{
    . = 0;
    .text : { KEEP(*(.text.head)) *(.text*) }
    .rodata : { *(.rodata*) }
    .data : { *(.data*) }
    . = ALIGN(16);
    __bss_start = .;
    .bss (NOLOAD) : { *(.bss*) *(COMMON) }
    . = ALIGN(16);
    __bss_end = .;
    /DISCARD/ : { *(.comment) *(.note*) *(.eh_frame*) *(.interp) *(.dynsym) *(.dynstr) *(.hash) *(.gnu.hash) }
}
