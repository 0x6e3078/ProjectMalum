// SPDX-License-Identifier: MIT
//
// flagmscan: how many FEAT_FlagM / FlagM2 sites in real Rosetta 2 output flagm_sites.h would turn into NOPs.
//
// Reads raw arm64 code (a dump of translated code, page aligned) and runs flagm_site_nop() on every CFINV, RMIF,
// SETF8, SETF16, AXFLAG and XAFLAG in it, one 16 KiB page at a time as the shim does, once with the strict rules
// and once with FS_OPT_CALLS. Prints per-instruction totals and, for the sites that stay, what stopped the search.
//
// Build (host):  cc -O2 -I.. flagmscan.c -o flagmscan          Usage: flagmscan FILE [FILE...]
// Build (Mac, x86_64, scans its own address space under Rosetta):
//   clang -arch x86_64 -O2 -I.. -DFLAGMSCAN_SELF flagmscan.c -o flagmscan    Usage: flagmscan
// The self mode scans every executable mapping whose file name ends in ".aot" and every executable mapping in
// the shared region that holds translated code (it skips the x86_64 text by looking for arm64 RET words).
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "flagm_sites.h"

enum { KINDS = 6, MODES = 2, PAGE_WORDS = 4096, REASONS = 15 };
static const char *const kind_names[KINDS] = {"cfinv", "rmif", "setf8", "setf16", "axflag", "xaflag"};
static const char *const mode_names[MODES] = {"strict", "calls"};
static const uint32_t mode_opts[MODES] = {0u, FS_OPT_CALLS};
static const char *const reason_names[REASONS] = {
    "left window/page",
    "budget",
    "read by b.cond",
    "read by csel/ccmp/adc",
    "read by flagm",
    "bl after x86 push",
    "bl after ret",
    "other bl",
    "ret",
    "br",
    "blr",
    "svc/brk/udf",
    "mrs nzcv",
    "read by fp",
    "other",
};
static uint64_t total[KINDS], nop[MODES][KINDS], reasons[MODES][KINDS][REASONS];
static uint64_t words_scanned;

static int kind_of(uint32_t w) {
    if (w == 0xd500401fu) return 0;
    if ((w & 0xffe07c10u) == 0xba000400u) return 1;
    if ((w & 0xfffffc1fu) == 0x3a00080du) return 2;
    if ((w & 0xfffffc1fu) == 0x3a00480du) return 3;
    if (w == 0xd500405fu) return 4;
    if (w == 0xd500403fu) return 5;
    return -1;
}

// prev: the word before the one that stopped the search (only meaningful for BL)
static int reason_of(uint32_t why, uint32_t prev) {
    if (why == FS_WHY_WINDOW) return 0;
    if (why == FS_WHY_BUDGET) return 1;
    if ((why & 0xff000000u) == 0x54000000u) return 2;
    if ((why & 0x1fe00000u) == 0x1a800000u || (why & 0x1fe00000u) == 0x1a400000u ||
        ((why & 0x1fe00000u) == 0x1a000000u && (why & 0xfc00u) == 0u))
        return 3;
    if (kind_of(why) >= 0) return 4;
    if ((why & 0xfc000000u) == 0x94000000u) {
        if (prev == FS_INSN_ROSETTA_PUSH_RET) return 5;
        if ((prev & FS_INSN_RET_MASK) == FS_INSN_RET) return 6;
        return 7;
    }
    if ((why & FS_INSN_RET_MASK) == FS_INSN_RET) return 8;
    if ((why & 0xfffffc1fu) == 0xd61f0000u) return 9;
    if ((why & 0xfffffc1fu) == 0xd63f0000u) return 10;
    if ((why & 0xff000000u) == 0xd4000000u || (why & 0xffff0000u) == 0u) return 11;
    if ((why & 0xffffffe0u) == 0xd53b4200u) return 12;
    if ((why & 0xff200c00u) == 0x1e200400u || (why & 0xff200c00u) == 0x1e200c00u) return 13;
    return 14;
}

// The word before the first occurrence of `why` after idx in the page (good enough for a diagnostic).
static uint32_t prev_of(const uint32_t *page, uint32_t n, uint32_t idx, uint32_t why) {
    for (uint32_t j = idx + 1u; j < n; ++j)
        if (page[j] == why) return page[j - 1u];
    return 0u;
}

static const uint32_t *scan_base; // for the verbose listing: offsets are counted from here

static void scan(const uint32_t *code, uint64_t nwords) {
    scan_base = code;
    for (uint64_t base = 0; base < nwords; base += PAGE_WORDS) {
        const uint32_t n = (uint32_t)(nwords - base < PAGE_WORDS ? nwords - base : PAGE_WORDS);
        const uint32_t *page = code + base;
        for (uint32_t i = 0; i < n; ++i) {
            const int k = kind_of(page[i]);
            if (k < 0) continue;
            ++total[k];
            for (int m = 0; m < MODES; ++m) {
                uint32_t why = 0;
                if (flagm_site_nop(page, n, i, mode_opts[m], &why)) {
                    ++nop[m][k];
                } else {
                    const int r = reason_of(why, prev_of(page, n, i, why));
                    ++reasons[m][k][r];
                    if (m == MODES - 1 && getenv("FLAGMSCAN_VERBOSE"))
                        printf("kept %s at word 0x%llx: %s (0x%08x)\n", kind_names[k],
                               (unsigned long long)(code + base + i - scan_base), reason_names[r], why);
                }
            }
        }
        words_scanned += n;
    }
}

static void report(void) {
    printf("scanned %llu words\n", (unsigned long long)words_scanned);
    for (int m = 0; m < MODES; ++m) {
        uint64_t t = 0, p = 0;
        printf("-- %s\n", mode_names[m]);
        for (int k = 0; k < KINDS; ++k) {
            t += total[k];
            p += nop[m][k];
            if (!total[k]) continue;
            printf("%-7s sites=%-9llu nop=%-9llu (%.1f%%)\n", kind_names[k], (unsigned long long)total[k],
                   (unsigned long long)nop[m][k], 100.0 * (double)nop[m][k] / (double)total[k]);
            for (int r = 0; r < REASONS; ++r)
                if (reasons[m][k][r])
                    printf("        kept: %-24s %llu\n", reason_names[r],
                           (unsigned long long)reasons[m][k][r]);
        }
        printf("all     sites=%-9llu nop=%-9llu (%.1f%%)\n", (unsigned long long)t, (unsigned long long)p,
               t ? 100.0 * (double)p / (double)t : 0.0);
    }
}

#ifdef FLAGMSCAN_SELF
#include <libproc.h>
#include <mach/mach.h>
#include <mach/mach_vm.h>
#include <unistd.h>

int main(void) {
    mach_vm_address_t addr = 0;
    natural_t depth = 0;
    for (;;) {
        mach_vm_size_t size = 0;
        vm_region_submap_info_data_64_t info;
        mach_msg_type_number_t cnt = VM_REGION_SUBMAP_INFO_COUNT_64;
        if (mach_vm_region_recurse(mach_task_self(), &addr, &size, &depth, (vm_region_recurse_info_t)&info,
                                   &cnt) != KERN_SUCCESS)
            break;
        if (info.is_submap) {
            depth++;
            continue;
        }
        if ((info.protection & (VM_PROT_READ | VM_PROT_EXECUTE)) == (VM_PROT_READ | VM_PROT_EXECUTE)) {
            char path[PROC_PIDPATHINFO_MAXSIZE] = {0};
            proc_regionfilename(getpid(), addr, path, sizeof path);
            const size_t len = strlen(path);
            const int aot = len > 4 && strcmp(path + len - 4, ".aot") == 0;
            int take = aot;
            if (!aot && depth > 0) {
                // translated code: arm64 RET words are common; in x86_64 text they are rare
                const uint32_t *w = (const uint32_t *)(uintptr_t)addr;
                uint64_t rets = 0, sample = size / 4 < 1u << 20 ? size / 4 : 1u << 20;
                for (uint64_t i = 0; i < sample; ++i)
                    rets += (w[i] & FS_INSN_RET_MASK) == FS_INSN_RET;
                take = rets * 2000u > sample;
                fprintf(stderr, "region %016llx %llx rets=%llu/%llu -> %s\n", (unsigned long long)addr,
                        (unsigned long long)size, (unsigned long long)rets, (unsigned long long)sample,
                        take ? "arm64" : "skip");
            }
            if (take) scan((const uint32_t *)(uintptr_t)addr, size / 4);
        }
        addr += size;
    }
    report();
    return 0;
}
#else
int main(int argc, char **argv) {
    if (argc < 2) {
        fprintf(stderr, "usage: flagmscan FILE [FILE...]\n");
        return 2;
    }
    for (int a = 1; a < argc; ++a) {
        FILE *f = fopen(argv[a], "rb");
        if (!f) {
            perror(argv[a]);
            return 1;
        }
        fseek(f, 0, SEEK_END);
        const long sz = ftell(f);
        fseek(f, 0, SEEK_SET);
        uint32_t *buf = malloc((size_t)sz + 4);
        if (!buf || fread(buf, 1, (size_t)sz, f) != (size_t)sz) {
            fprintf(stderr, "%s: read failed\n", argv[a]);
            return 1;
        }
        fclose(f);
        scan(buf, (uint64_t)sz / 4);
        free(buf);
    }
    report();
    return 0;
}
#endif
