/* SPDX-License-Identifier: MIT
 *
 * The first code of the boot image: the header of a Linux arm64 Image, for U-Boot's booti, and the way to rk3588_loader.c. Runs
 * at EL2 with the MMU and the data cache off, wherever booti puts it (a multiple of 2 MiB).
 *
 * U-Boot's `go` does not work, and the loader refuses it: `go` leaves the MMU and the caches on, and devices that can still
 * write into memory that is the kernel's by then. booti switches all that off. */
    .section .text.head, "ax"
    .global _start
_start:
    b       entry                   /* code0 */
    .long   0                       /* code1 */
    .quad   0                       /* text_offset */
    .quad   0                       /* image_size: written by rk3588_pack.py (payloads included) */
    .quad   0x8                     /* flags: little-endian, page size unspecified, any 2 MiB-aligned base */
    .quad   0, 0, 0                 /* res2..res4 */
    .ascii  "ARM\x64"               /* magic */
    .long   0                       /* res5 */

    .text
entry:
    msr     daifset, #0xf
    adr     x1, stack_end
    mov     sp, x1
    mov     x2, x0                  /* the device tree, as Linux's boot protocol has it */
    adr     x0, _start
    mrs     x1, sctlr_el2
    bl      loader_main             /* does not return */
1:  wfe
    b       1b

    .bss
    .balign 16
    .space  0x2000
stack_end:
