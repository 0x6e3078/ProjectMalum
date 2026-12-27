/* SPDX-License-Identifier: MIT
 *
 * Runs instead of the word emitter of Rosetta's translators, the function that appends one AArch64 instruction to
 * the translated code. It replaces instructions that the Cortex-A76 lacks or that need the x86 floating-point mode
 * of Apple cores with a few ordinary ones, and marks what it can't replace: a marked instruction is UNALLOCATED,
 * keeps its registers and traps to the EL1 shim (nep_emulate.h).
 *
 * rosetta_nep_patch.py holds this file compiled (HOOK_WORDS); build_rosetta_hook.py makes that list.
 *
 * Rosetta keeps XMM0 to XMM15 in v0 to v15 and temporaries in v24 to v31. The replacements borrow v30, v31 and
 * x30. x30 is only used by calls. For v30 and v31 the hook asks Rosetta's own allocator.
 *
 * From Pectin's tools/rosetta/hook.c (372ef627), MIT, Copyright (c) 2026 pectin contributors. The allocator's mask,
 * packed FMIN/FMAX, compares into another register and the estimates are Malum's.
 */
#include <stdint.h>

/* The code buffer sits 16 bytes into the translator's state; the allocator's mask of free vector registers is at
 * +532 there. Within an x86 instruction the allocator only takes registers, so one that is free here holds nothing. */
struct code {
    uint32_t *data;
    uint64_t size, capacity;
    uint8_t other[492];
    uint32_t free;
};
_Static_assert(__builtin_offsetof(struct code, free) == 516, "the allocator's mask");

void append(struct code *code, uint32_t w); /* the emitter without the hook */
void hook(struct code *code, uint32_t w);

#define MASK 30u
#define RESULT 31u
#define ZERO 31u
#define LINK 30u
#define WIDE (1u << 22)
#define MARK (1u << 31)

static inline uint32_t registers(uint32_t d, uint32_t n, uint32_t m) {
    return m << 16 | n << 5 | d;
}

static inline int is_arithmetic(uint32_t w) { /* FMUL FDIV FADD FSUB FMAX FMIN */
    return (w & 0xffa00c00u) == 0x1e200800u && (w >> 12 & 15u) <= 5u;
}

static inline int is_unary(uint32_t w) { /* FSQRT FCVT FRINTN/P/M/Z/A/X/I */
    return (w & 0xffa07c00u) == 0x1e204000u && (w >> 15 & 63u) <= 15u && (0xdf38u >> (w >> 15 & 15u) & 1u);
}

static void move(struct code *code, uint32_t d, uint32_t n) { /* MOV Vd.16B, Vn.16B */
    append(code, 0x4ea01c00u | registers(d, n, n));
}

static void insert(struct code *code, uint32_t d, uint32_t wide) { /* MOV Vd.S[0], V31.S[0] or the D form */
    append(code, 0x6e0007e0u | (wide ? 8u : 4u) << 16 | d);
}

/* Puts the result of w into v31. The shim makes the NaN that x86 would. */
static void append_checked(struct code *code, uint32_t w) {
    append(code, w | RESULT);
    append(code, 0x5e20e400u | (w & WIDE) | registers(MASK, RESULT, RESULT)); /* FCMEQ, 0 for NaN */
    append(code, 0x1e260000u | registers(LINK, MASK, 0));                     /* FMOV W30, S30 */
    append(code, 0x37000000u | 2u << 5 | LINK);                               /* TBNZ W30, #0, .+8 */
    append(code, w | RESULT | MARK);
}

static void append_arithmetic(struct code *code, uint32_t w) {
    const uint32_t d = w & 31u, n = w >> 5 & 31u, m = w >> 16 & 31u, wide = w & WIDE, opcode = w >> 12 & 15u;
    if (opcode < 4u) {
        append_checked(code, w & ~31u);
    } else { /* x86 returns the second operand unless the comparison is true */
        append(code, 0x7ea0e400u | wide | (opcode == 4u ? registers(RESULT, n, m) : registers(RESULT, m, n)));
        append(code, 0x2e601c00u | registers(RESULT, n, m)); /* FCMGT, BSL */
    }
    if (d != n) move(code, d, n);
    insert(code, d, wide);
}

/* FMAX and FMIN on vectors, the same way. */
static int append_packed(struct code *code, uint32_t w) {
    const uint32_t d = w & 31u, n = w >> 5 & 31u, m = w >> 16 & 31u;
    /* Without a free register, a destination that is no operand can take the mask. */
    const uint32_t t = code->free >> RESULT ? RESULT : d;
    if (t == d && (d == n || d == m)) return 0;
    append(code,
           0x2ea0e400u | (w & (1u << 30 | WIDE)) | (w >> 23 & 1u ? registers(t, m, n) : registers(t, n, m)));
    append(code, 0x2e601c00u | (w & 1u << 30) | registers(t, n, m)); /* FCMGT, BSL */
    if (t != d) move(code, d, t);
    return 1;
}

/* FRINT32 and FRINT64 (FEAT_FRINTTS): round, and give -2^31 or -2^63 for NaN and results out of range. */
static int append_rounding(struct code *code, uint32_t w) {
    const uint32_t d = w & 31u, n = w >> 5 & 31u, wide = w & WIDE;
    const int vector = (w & 0x9fbfec00u) == 0x0e21e800u;
    const uint32_t q = vector ? w & 1u << 30 : 0u;
    const uint32_t exact = w >> (vector ? 29 : 15) & 1u, far = w >> (vector ? 12 : 16) & 1u;
    if (vector && (wide ? !q : far)) return 0;

    /* FCVTZS sets the exception flags. Its result is not used. FRINTZ or FRINTX rounds. */
    const uint32_t round =
        vector ? (exact ? 0x2e219800u : 0x0ea19800u) | q | wide : (exact ? 0x1e274000u : 0x1e25c000u) | wide;
    const uint32_t from = exact ? d : n, convert = 0x1e380000u | far << 31 | wide | ZERO;
    if (exact) append(code, round | registers(d, n, 0));
    if (vector && wide && !far) {
        append(code, convert | from << 5);
        append(code, 0x4e183c00u | registers(LINK, from, 0));   /* MOV X30, Vn.D[1] */
        append(code, 0x9e670000u | registers(RESULT, LINK, 0)); /* FMOV D31, X30 */
        append(code, convert | RESULT << 5);
    } else {
        append(code, (vector ? 0x0ea1b800u | q | wide | RESULT : convert) | from << 5);
    }
    if (!exact) append(code, round | registers(d, n, 0));

    /* The limit, and whether its magnitude is above the result's: MOVZ, DUP or FMOV, FACGT, BIF */
    append(code, (wide ? 0xd2e00000u | (far ? 0xc3e0u : 0xc1e0u) << 5
                       : 0x52a00000u | (far ? 0xdf00u : 0xcf00u) << 5) |
                     LINK);
    if (vector)
        append(code, (wide ? 0x4e080c00u : 0x4e040c00u) | registers(RESULT, LINK, 0));
    else
        append(code, (wide ? 0x9e670000u : 0x1e270000u) | registers(RESULT, LINK, 0));
    append(code, (vector ? 0x2ea0ec00u | q : 0x7ea0ec00u) | wide | registers(MASK, RESULT, d));
    append(code, 0x2ee01c00u | q | registers(d, RESULT, MASK));
    return 1;
}

/* UBFX or SBFX of bit 26 after MRS NZCV reads the x86 parity flag, which only Apple cores have there.
 * Reads bit 28 (V) instead, which means "unordered" after an FP comparison, see AXFLAG below. */
static uint32_t with_parity(const struct code *code, uint32_t w) {
    const uint32_t status = 0xd53b4200u | (w >> 5 & 31u); /* MRS Xn, NZCV */
    const uint64_t count = code->size / 4u;
    for (uint64_t back = 1; back <= 4u && back <= count; ++back) {
        const uint32_t before = code->data[count - back];
        if (before == status) return w + 0x00020800u;  /* both bit positions from 26 to 28 */
        if (((before ^ status) & 31u) == 0u) return w; /* something else wrote the register */
    }
    return w;
}

void hook(struct code *code, uint32_t w) {
    const uint32_t d = w & 31u, n = w >> 5 & 31u, m = w >> 16 & 31u, wide = w & WIDE;
    if (is_arithmetic(w)) {
        if (code->free >> MASK == 3u)
            append_arithmetic(code, w);
        else
            append(code, w | MARK);
        return;
    }

    /* With one input, only an instruction that writes over an XMM register in place has an upper part to keep. */
    if (is_unary(w) && d == n && d < 16u) {
        const uint32_t opcode = w >> 15 & 15u;
        if (code->free >> MASK != 3u) {
            append(code, w | MARK);
            return;
        }
        if (opcode == 3u)
            append_checked(code, w & ~31u);
        else
            append(code, w | RESULT);
        insert(code, d, opcode == 4u ? 0u : opcode == 5u ? 1u : wide);
        return;
    }

    /* FCMEQ FCMGE FCMGT: Vm is x86's first operand, the upper part comes from there. */
    if ((w & 0xdf20fc00u) == 0x5e20e400u && d < 16u && (w >> 29 & 1u || !(w >> 23 & 1u))) {
        if (code->free >> RESULT) {
            append(code, w | RESULT);
            if (d != m) move(code, d, m);
            insert(code, d, wide);
            return;
        }
        if (d != m && d != n) {
            move(code, d, m);
            w = (w & ~(31u << 16)) | d << 16;
        }
        if ((w >> 16 & 31u) == d) w = w >> 29 & 1u ? (w & ~(1u << 29)) | 1u << 11 : w | 1u << 23;
        append(code, w);
        return;
    }
    if ((w & 0xbf20fc00u) == 0x0e20f400u && append_packed(code, w)) return;

    /* FRECPE and FRSQRTE, .4S and scalar single: always marked, see nep_emulate.h. */
    if ((w & 0xdffffc00u) == 0x4ea1d800u) w ^= 0x40400000u;
    if ((w & 0xdffffc00u) == 0x5ea1d800u) w ^= 0x3000u;

    if (((w & 0xffbe7c00u) == 0x1e284000u || (w & 0x9fbfec00u) == 0x0e21e800u) && code->free >> MASK == 3u &&
        append_rounding(code, w))
        return;

    /* AXFLAG (FEAT_FlagM2) follows each FCMP. V stays set for "unordered". */
    if (w == 0xd500405fu && code->size >= 4u &&
        (code->data[code->size / 4u - 1u] & 0xff20fc07u) == 0x1e202000u) {
        append(code, 0x9a9f17feu); /* CSET X30, EQ             equal 1, greater 0 */
        append(code, 0xda9eb3feu); /* CSINV X30, XZR, X30, LT  equal -2, greater -1, less 0 */
        append(code, 0xba427bc5u); /* CCMN X30, #2, #5, VC */
        return;
    }
    /* CFINV (FEAT_FlagM): invert PSTATE.C (bit 29) using scratch X30. */
    if (w == 0xd500401fu) {
        append(code, 0xd53b421eu); /* MRS X30, NZCV */
        append(code, 0xd26303deu); /* EOR X30, X30, #(1 << 29) */
        append(code, 0xd51b421eu); /* MSR NZCV, X30 */
        return;
    }
    /* XAFLAG (FEAT_FlagM2): x86 FP flags -> Arm flags using scratch W30. */
    if (w == 0xd500403fu) {
        append(code, 0x1a9f07feu); /* CSET W30, NE */
        append(code, 0x54000062u); /* B.HS +12 */
        append(code, 0x7a411be3u); /* CCMP WZR, #1, #3, NE */
        append(code, 0x14000002u); /* B +8 */
        append(code, 0x710003dfu); /* CMP W30, #0 */
        return;
    }
    /* SETF8 / SETF16 Wn (FEAT_FlagM): N=Wn<7/15>, Z=(Wn<7/15:0>==0), V=Wn<8/16>^Wn<7/15>, C unchanged. */
    if ((w & 0xffffbc1fu) == 0x3a00080du) {
        const uint32_t lsl = (w & (1u << 14)) ? 0x5311401eu : 0x5309201eu; /* LSL W30, Wn, #15 or #23 */
        append(code, lsl | (n << 5));
        append(code, 0x540000a3u); /* B.CC +20 */
        append(code, 0x2b1e03dfu); /* ADDS WZR, W30, W30 */
        append(code, 0xd53b421eu); /* MRS X30, NZCV */
        append(code, 0xb26303deu); /* ORR X30, X30, #(1 << 29) */
        append(code, 0x14000004u); /* B +16 */
        append(code, 0x2b1e03dfu); /* ADDS WZR, W30, W30 */
        append(code, 0xd53b421eu); /* MRS X30, NZCV */
        append(code, 0x9262fbdeu); /* AND X30, X30, #~(1 << 29) */
        append(code, 0xd51b421eu); /* MSR NZCV, X30 */
        return;
    }
    if ((w & 0x3fbffc00u) == 0x131a6800u) w = with_parity(code, w);
    append(code, w);
}
