/* Runs core/kext/kext_runtime.cpp on an emulated Arm processor (tests/test_kext_runtime.py). The kpi_IOLog here reads its
 * arguments the way Darwin's does: all of them from the stack, eight bytes each. */
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

extern "C" {
void malum_darwin_iolog_tramp(const char *fmt, const uint64_t *args, size_t count);
void *memcpy(void *dst, const void *src, size_t n);
void *memset(void *dst, int c, size_t n);
uint64_t call_and_compare(const char *fmt, const uint64_t *args, size_t count);

const char *g_fmt;
uint64_t g_seen[16], g_sp;
size_t g_take;
}

__asm__(".text\n"
        ".global kpi_IOLog\n"
        "kpi_IOLog:\n"
        "  adrp x9, g_fmt\n  str x0, [x9, :lo12:g_fmt]\n"
        "  mov x10, sp\n"
        "  adrp x9, g_sp\n  str x10, [x9, :lo12:g_sp]\n"
        "  adrp x9, g_take\n  ldr x11, [x9, :lo12:g_take]\n"
        "  adrp x9, g_seen\n  add x9, x9, :lo12:g_seen\n"
        "1: cbz x11, 2f\n"
        "  ldr x12, [x10], #8\n  str x12, [x9], #8\n"
        "  sub x11, x11, #1\n  b 1b\n"
        /* what a function may leave behind in the registers that are not its caller's */
        "2: mov x1, #-1\n  mov x2, #-1\n  mov x3, #-1\n  mov x4, #-1\n  mov x5, #-1\n"
        "  ret\n"
        /* 0 if the stack and the frame pointer are as before the call */
        ".global call_and_compare\n"
        "call_and_compare:\n"
        "  stp x29, x30, [sp, #-32]!\n  str x19, [sp, #16]\n"
        "  mov x29, sp\n  mov x19, sp\n"
        "  bl malum_darwin_iolog_tramp\n"
        "  mov x9, sp\n  eor x0, x9, x19\n  eor x10, x29, x19\n  orr x0, x0, x10\n"
        "  mov sp, x19\n  ldr x19, [sp, #16]\n  ldp x29, x30, [sp], #32\n"
        "  ret\n");

static int fail(const char *what, size_t n) {
    printf("%s, %zu\n", what, n);
    return 1;
}

int main() {
    static const char text[] = "a text";
    uint64_t args[16];
    for (size_t i = 0; i < 16; ++i)
        args[i] = 0x1122334455667700ull + i;
    for (size_t n = 0; n <= 16; ++n) {
        for (uint64_t &s : g_seen)
            s = 0;
        g_take = n;
        if (call_and_compare(text, n ? args : nullptr, n) != 0) return fail("stack not restored", n);
        if (g_fmt != text) return fail("another text", n);
        if (g_sp % 16 != 0) return fail("stack not aligned", n);
        for (size_t i = 0; i < n; ++i)
            if (g_seen[i] != args[i]) return fail("wrong argument", n);
    }

    uint8_t from[40], to[40];
    for (size_t offset = 0; offset < 8; ++offset)
        for (size_t n = 0; n <= 24; ++n) {
            for (size_t i = 0; i < 40; ++i) {
                from[i] = static_cast<uint8_t>(i + 1);
                to[i] = 0xee;
            }
            if (memcpy(to + offset, from + 3, n) != to + offset) return fail("memcpy's result", n);
            for (size_t i = 0; i < 40; ++i)
                if (to[i] != (i >= offset && i < offset + n ? i - offset + 4 : 0xee)) return fail("memcpy", n);
            if (memset(to + offset, 0x15a, n) != to + offset) return fail("memset's result", n);
            for (size_t i = 0; i < 40; ++i)
                if (to[i] != (i >= offset && i < offset + n ? 0x5a : 0xee)) return fail("memset", n);
        }
    puts("ok");
    return 0;
}
