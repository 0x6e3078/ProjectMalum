/* SPDX-License-Identifier: MIT
 *
 * Boot-time RAM window selection and Apple DeviceTree / boot_args relocation for RK3588 boards.
 * Runs at EL2 with MMU and caches off (-mstrict-align, no globals, no libc, no PIE relocations),
 * and is also compiled on the host under ASan/UBSan by tests/test_rk3588_ram.py. */
#ifndef MALUM_RK3588_RAM_H
#define MALUM_RK3588_RAM_H

#include <stdint.h>

#define RK3588_RAM_PLAN_MAGIC 0x334D5252u /* "RRM3" */
#define RK3588_GPU_RESERVE 0xa00000ULL    /* firmware, MCU sections and AS0 tables */
#define RK3588_FW_BYTES 0x45000ULL        /* pinned arch10.8 blob, last bytes of image */
#define RK3588_FDT_MAX 0x100000u          /* 1 MiB upper bound on firmware FDT */
#define RK3588_PAGE_SIZE 0x4000ULL        /* 16 KiB Apple ARM64 page */
#define RK3588_BLOCK_ALIGN 0x2000000ULL   /* 32 MiB XNU early kernel block alignment */
#define RK3588_MMIO_LO 0xF0000000ULL      /* RK3588 peripheral hole below 4 GiB */
#define RK3588_MMIO_HI 0x100000000ULL

enum rk3588_ram_err {
    RK3588_RAM_OK = 0,
    RK3588_RAM_NO_FDT = 1,
    RK3588_RAM_BAD_FDT = 2,
    RK3588_RAM_NO_MEMORY = 3,
    RK3588_RAM_OVERLAP_BANKS = 4,
    RK3588_RAM_BAD_RESERVED = 5,
    RK3588_RAM_EL2_UNCOVERED = 6,
    RK3588_RAM_TOO_LITTLE = 7,
    RK3588_RAM_IMAGE_OVERLAP = 8,
    RK3588_RAM_BAD_PACKED_LAYOUT = 9,
    RK3588_RAM_BANK_TOO_HIGH = 10,
};

/* Packed by rk3588_pack.py right after struct plan::copies[MAX_COPIES]. All fields naturally aligned. */
struct rk3588_ram_plan {
    uint32_t magic;            /* 0 = fixed plan (Plus); RK3588_RAM_PLAN_MAGIC = dynamic FDT detection */
    uint32_t has_ramdisk;      /* 0 or 1 */
    uint64_t el2_lo;           /* EL2 stub RAM coverage start (EL2_PA) */
    uint64_t el2_hi;           /* EL2 stub RAM coverage end */
    uint64_t el2_protect_lo;   /* lowest address the loaded boot image may not overlap */
    uint64_t low_phys_base;    /* 0x42F04000 */
    uint64_t high_phys_base;   /* 0x100F04000 */
    uint64_t high_bank_base;   /* 0x100000000 */
    uint64_t low_ram_ceiling;  /* board ceiling below RK3588 MMIO (<= 0xF0000000) */
    uint64_t min_mem_size;     /* minimum contiguous kernel memory bytes */
    uint64_t virt_base;        /* VIRT_BASE for boot_args cross-check */
    uint64_t packed_phys_base; /* PHYS_BASE baked into packed DT and boot_args */
    uint64_t packed_mem_size;  /* mem_size baked into packed DT and boot_args */
    uint64_t kernel_entry_off; /* kernel_entry_pa - phys_base */
    uint64_t dt_off;           /* DT_PA - PHYS_BASE */
    uint64_t dt_bytes;         /* serialized Apple DeviceTree length */
    uint64_t ba_off;           /* BA_PA - PHYS_BASE */
    uint64_t tc_off;           /* TC_PA - PHYS_BASE */
    uint64_t rd_off;           /* RD_PA - PHYS_BASE */
    uint64_t top_kd_off;       /* topOfKernelData - PHYS_BASE */
    uint64_t dt_dram_base;     /* Apple DT offset of /device-tree/chosen/dram-base (8 B) */
    uint64_t dt_dram_size;     /* Apple DT offset of /device-tree/chosen/dram-size (8 B) */
    uint64_t dt_memory;        /* Apple DT offset of /device-tree/memory/reg (16 B) */
    uint64_t dt_trustcache;    /* Apple DT offset of /device-tree/chosen/memory-map/TrustCache (16 B) */
    uint64_t dt_ramdisk;       /* Apple DT offset of /device-tree/chosen/boot-ramdmg-extents (16 B) */
    uint64_t
        drivers_lo;  /* [drivers_lo, low_phys_base): U-Boot's device tree and DMA memory for the drivers */
    uint64_t dt_gpu; /* optional DT firmware-region pair, zero when absent */
    uint64_t dt_usb_pcie;  /* optional DT /arm-io/pcie/reg addr (8 B), zero when absent */
    uint64_t dt_usb_gic;   /* optional DT /arm-io/gic/reg[2] addr (8 B), zero when absent */
    uint64_t usb_msi_base; /* USB_RAM_ALIAS + (apple_usb_frame_va - VIRT_BASE), zero when absent */
};

struct rk3588_ram_choice {
    uint64_t phys_base;
    uint64_t mem_size;
    uint64_t delta; /* phys_base - packed_phys_base */
    uint64_t kernel_entry_pa;
    uint64_t boot_args_pa;
    uint64_t dt_pa;
    uint64_t bank_end; /* contiguous bank end before reservation clamping */
    uint32_t is_high;  /* 1 = high bank (>= 4 GiB), 0 = low bank */
    uint32_t reserved_pad;
};

/* Hidden, so that the loader calls them directly: its image has no global offset table. */
#pragma GCC visibility push(hidden)
int rk3588_ram_select(const struct rk3588_ram_plan *plan, const uint8_t *fdt, uint64_t fdt_max_bytes,
                      uint64_t image_base, uint64_t image_bytes, struct rk3588_ram_choice *out);

int rk3588_ram_patch(const struct rk3588_ram_plan *plan, const struct rk3588_ram_choice *choice,
                     volatile uint8_t *dt_mem, volatile uint64_t *ba_mem);

const char *rk3588_ram_error_text(int err);
#pragma GCC visibility pop

#endif /* MALUM_RK3588_RAM_H */
