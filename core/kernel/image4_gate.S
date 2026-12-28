// AppleImage4::start calls image4_gate where it called kmod_expert_finalize (inject_el1_shim.py, ensure_image4_gate).
// That function waits without a limit for IOAESAccelerator, which the Pi does not have, so the driver never finished
// starting and IOKit never became quiet. The gate leaves it out; the boot-arg malum_image4_wait=1 calls it as before.
// Position-independent, pure .text; x18 is XNU's platform register and stays untouched.

    .text
    .global image4_gate
image4_gate:                        // x0 = kmod_expert_finalize's argument
    stp     x29, x30, [sp, #-32]!
    mov     x29, sp
    str     x0, [sp, #16]
    str     xzr, [sp, #24]
    adr     x0, 2f
    add     x1, sp, #24
    mov     w2, #4
    bl      image4_parse_boot_argn  // PE_parse_boot_argn(name, &value, 4); value stays 0 when the word is absent
    ldr     w8, [sp, #24]
    ldr     x0, [sp, #16]
    ldp     x29, x30, [sp], #32
    cbz     w8, 1f
    b       image4_finalize
1:  ret
2:  .asciz  "malum_image4_wait"
    .balign 4
