/* Userspace hardware verification probe for RK3588 Mali-G610 Milestone B4a (BO/VM/CSF UAPI).
 *
 * Exercises MALUM_MALI_GET_INFO, MALUM_MALI_GET_FB_VA, MALUM_MALI_BO_ALLOC, IOConnectMapMemory64,
 * MALUM_MALI_SUBMIT_CSF (64, 256, and 1024 Valhall threads on High-DRAM BOs), negative opcode &
 * handle rejection checks, and MALUM_MALI_BO_FREE from macOS 27.2.1 userspace.
 */

#include <IOKit/IOKitLib.h>
#include <mach/mach.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "../../malum-kext/rk3588_mali_uapi.h"

static uint64_t cs_move48(uint8_t dst, uint64_t imm) {
    return (1ULL << 56) | ((uint64_t)dst << 48) | (imm & 0x0000FFFFFFFFFFFFULL);
}
static uint64_t cs_move32(uint8_t dst, uint32_t imm) {
    return (2ULL << 56) | ((uint64_t)dst << 48) | (uint64_t)imm;
}
static uint64_t cs_req_resource(uint32_t bits) { return (34ULL << 56) | (uint64_t)bits; }
static uint64_t cs_set_sb_entry(uint8_t ep, uint8_t other) {
    return (23ULL << 56) | (uint64_t)(ep & 0xFu) | ((uint64_t)(other & 0xFu) << 4);
}
static uint64_t cs_run_compute(uint16_t task_inc, uint8_t axis) {
    return (4ULL << 56) | ((uint64_t)(axis & 3u) << 14) | (uint64_t)(task_inc & 0x3FFFu);
}

static const uint64_t kValhallShader[8] = {
    0x00a0c20000003c3cULL, /* IADD.u32 r2, r60, r60                  */
    0x00a0c20000000202ULL, /* IADD.u32 r2, r2, r2                    */
    0x0110c0524b00003cULL, /* IADD_IMM.i32 r0, r60, #0x524B0000      */
    0x00a0c40000000280ULL, /* IADD.u32 r4, u0.w0, r2                 */
    0x0091c50000000081ULL, /* MOV.i32 r5, u0.w1                      */
    0x0061400218000004ULL, /* STORE.i32.slot0 @r0, [r4:r5], offset:0 */
    0x0800c00000000000ULL, /* NOP.wait0                              */
    0x7800c00000000000ULL, /* NOP.end                                */
};

static int alloc_and_map_bo(io_connect_t conn, uint64_t size, uint64_t flags, uint32_t *out_handle,
                            uint64_t *out_gpu_va, void **out_cpu_va, uint64_t *out_aligned) {
    const uint64_t in[2] = {size, flags};
    uint64_t out[3] = {0, 0, 0};
    uint32_t out_cnt = 3;
    kern_return_t kr = IOConnectCallScalarMethod(conn, MALUM_MALI_BO_ALLOC, in, 2, out, &out_cnt);
    if (kr != KERN_SUCCESS || out_cnt != 3) {
        fprintf(stderr, "FAIL: MALUM_MALI_BO_ALLOC(size=%llu flags=%llu) -> 0x%x\n",
                (unsigned long long)size, (unsigned long long)flags, kr);
        return 0;
    }
    mach_vm_address_t addr = 0;
    mach_vm_size_t map_sz = 0;
    /* IOUserClient::mapClientMemory64 overrides clientMemoryForType cache bits with caller flags;
     * kIOMapCopybackCache avoids Device-memory DC ZVA alignment faults in memset/memcpy. */
    const IOOptionBits map_opts = kIOMapAnywhere | ((flags & MALUM_MALI_BO_UNCACHED) ? kIOMapWriteThruCache : kIOMapCopybackCache);
    kr = IOConnectMapMemory64(conn, (uint32_t)out[0], mach_task_self(), &addr, &map_sz, map_opts);
    if (kr != KERN_SUCCESS || !addr || map_sz < out[2]) {
        fprintf(stderr, "FAIL: IOConnectMapMemory64(handle=0x%llx) -> 0x%x\n",
                (unsigned long long)out[0], kr);
        return 0;
    }
    *out_handle = (uint32_t)out[0];
    *out_gpu_va = out[1];
    *out_cpu_va = (void *)(uintptr_t)addr;
    *out_aligned = out[2];
    return 1;
}

int main(void) {
    io_service_t svc = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("RavynRk3588Accelerator"));
    if (!svc) {
        fprintf(stderr, "FAIL: RavynRk3588Accelerator not found\n");
        return 1;
    }
    io_connect_t conn = IO_OBJECT_NULL;
    kern_return_t kr = IOServiceOpen(svc, mach_task_self(), 0, &conn);
    IOObjectRelease(svc);
    if (kr != KERN_SUCCESS || !conn) {
        fprintf(stderr, "FAIL: IOServiceOpen -> 0x%x\n", kr);
        return 1;
    }

    MalumMaliInfo info;
    size_t info_sz = sizeof(info);
    memset(&info, 0, sizeof(info));
    kr = IOConnectCallStructMethod(conn, MALUM_MALI_GET_INFO, NULL, 0, &info, &info_sz);
    if (kr != KERN_SUCCESS || info_sz != sizeof(info)) {
        fprintf(stderr, "FAIL: MALUM_MALI_GET_INFO -> 0x%x (sz=%zu)\n", kr, info_sz);
        IOServiceClose(conn);
        return 1;
    }
    printf("MALI INFO: abi=%u flags=0x%x id=0x%08x cores=%u L2=%uKiB VA=%ub PA=%ub fw=0x%08x submits=%llu faults=%llu\n",
           info.abi_version, info.flags, info.gpu_id, info.shader_cores, info.l2_bytes / 1024u,
           info.va_bits, info.pa_bits, info.fw_version, (unsigned long long)info.submit_count,
           (unsigned long long)info.fault_count);
    if ((info.flags & MALUM_MALI_FLAG_COMPUTE_VERIFIED) == 0u) {
        fprintf(stderr, "FAIL: Mali compute not verified in kernel\n");
        IOServiceClose(conn);
        return 1;
    }

    uint64_t fb_out[5] = {0};
    uint32_t fb_cnt = 5;
    kr = IOConnectCallScalarMethod(conn, MALUM_MALI_GET_FB_VA, NULL, 0, fb_out, &fb_cnt);
    if (kr != KERN_SUCCESS || fb_cnt != 5 || fb_out[0] == 0) {
        fprintf(stderr, "FAIL: MALUM_MALI_GET_FB_VA -> 0x%x\n", kr);
        IOServiceClose(conn);
        return 1;
    }
    printf("MALI FB VA: 0x%llx size=%llu (%llux%llu stride=%llu)\n",
           (unsigned long long)fb_out[0], (unsigned long long)fb_out[1], (unsigned long long)fb_out[2],
           (unsigned long long)fb_out[3], (unsigned long long)fb_out[4]);

    uint32_t shader_h = 0, work_h = 0;
    uint64_t shader_va = 0, work_va = 0, shader_sz = 0, work_sz = 0;
    void *shader_cpu = NULL, *work_cpu = NULL;
    if (!alloc_and_map_bo(conn, 16384, MALUM_MALI_BO_EXEC, &shader_h, &shader_va, &shader_cpu, &shader_sz) ||
        !alloc_and_map_bo(conn, 32768, 0, &work_h, &work_va, &work_cpu, &work_sz)) {
        IOServiceClose(conn);
        return 1;
    }
    printf("MALI BOs: shader h=0x%x va=0x%llx (%llu B) | work h=0x%x va=0x%llx (%llu B)\n",
           shader_h, (unsigned long long)shader_va, (unsigned long long)shader_sz,
           work_h, (unsigned long long)work_va, (unsigned long long)work_sz);

    /* Upload Valhall shader + SPD/TSD/FAU descriptors into High-DRAM BOs from userspace. */
    memcpy(shader_cpu, kValhallShader, sizeof(kValhallShader));
    uint8_t *work = (uint8_t *)work_cpu;
    uint32_t *spd = (uint32_t *)(work + 0x000);
    uint32_t *tsd = (uint32_t *)(work + 0x040);
    uint64_t *fau = (uint64_t *)(work + 0x080);
    uint32_t *out_buf = (uint32_t *)(work + 0x1000);

    memset(work, 0, (size_t)work_sz);
    spd[0] = 8u | (1u << 4);
    spd[1] = 1u << 12; /* Preload r60 = global_invocation_id.x */
    spd[2] = (uint32_t)(shader_va & 0xFFFFFFFFULL);
    spd[3] = (uint32_t)(shader_va >> 32);
    tsd[1] = 31u; /* MALI_LOCAL_STORAGE_NO_WORKGROUP_MEM */
    fau[0] = work_va + 0x1000ULL;

    /* Negative contract check: disallowed CSF opcode (CALL = 32) must be rejected. */
    MalumMaliCsfSubmit bad_req;
    memset(&bad_req, 0, sizeof(bad_req));
    bad_req.cmd_count = 1;
    bad_req.cmds[0] = 32ULL << 56;
    uint64_t sub_out[2] = {0, 0};
    uint32_t sub_cnt = 2;
    kr = IOConnectCallMethod(conn, MALUM_MALI_SUBMIT_CSF, NULL, 0, &bad_req, sizeof(bad_req),
                             sub_out, &sub_cnt, NULL, NULL);
    if (kr == KERN_SUCCESS) {
        fprintf(stderr, "FAIL: kernel accepted disallowed CSF CALL opcode!\n");
        IOServiceClose(conn);
        return 1;
    }

    /* Run 3 real Valhall compute dispatches from userspace (64, 256, and 1024 threads). */
    const uint32_t job_counts[3] = {4u, 16u, 64u};
    const uint64_t fau_ptr = (work_va + 0x080ULL) | (1ULL << 56);
    for (int run = 0; run < 3; ++run) {
        const uint32_t jobs_x = job_counts[run];
        const uint32_t threads = jobs_x * 16u;
        memset(out_buf, 0, (threads + 16u) * sizeof(uint32_t));

        MalumMaliCsfSubmit req;
        memset(&req, 0, sizeof(req));
        req.timeout_us = 1000000u;
        req.bo_count = 2u;
        req.bo_handles[0] = shader_h;
        req.bo_handles[1] = work_h;
        uint32_t n = 0;
        req.cmds[n++] = cs_req_resource(1u);
        req.cmds[n++] = cs_set_sb_entry(0u, 0u);
        req.cmds[n++] = cs_move48(0u, 0ULL);
        req.cmds[n++] = cs_move32(8u, (uint32_t)(fau_ptr & 0xFFFFFFFFULL));
        req.cmds[n++] = cs_move32(9u, (uint32_t)(fau_ptr >> 32));
        req.cmds[n++] = cs_move48(16u, work_va + 0x000ULL);
        req.cmds[n++] = cs_move48(24u, work_va + 0x040ULL);
        req.cmds[n++] = cs_move32(32u, 0u);
        req.cmds[n++] = cs_move32(33u, 15u); /* WG = 16x1x1 */
        req.cmds[n++] = cs_move32(34u, 0u);
        req.cmds[n++] = cs_move32(35u, 0u);
        req.cmds[n++] = cs_move32(36u, 0u);
        req.cmds[n++] = cs_move32(37u, jobs_x);
        req.cmds[n++] = cs_move32(38u, 1u);
        req.cmds[n++] = cs_move32(39u, 1u);
        req.cmds[n++] = cs_run_compute(1u, 0u);
        req.cmd_count = n;

        sub_cnt = 2;
        kr = IOConnectCallMethod(conn, MALUM_MALI_SUBMIT_CSF, NULL, 0, &req, sizeof(req),
                                 sub_out, &sub_cnt, NULL, NULL);
        if (kr != KERN_SUCCESS || sub_cnt != 2) {
            fprintf(stderr, "FAIL: MALUM_MALI_SUBMIT_CSF run %d (%u threads) -> 0x%x\n", run, threads, kr);
            IOServiceClose(conn);
            return 1;
        }
        uint32_t matched = 0;
        for (uint32_t tid = 0; tid < threads; ++tid) {
            if (out_buf[tid] == 0x524B0000u + tid) ++matched;
        }
        if (matched != threads || out_buf[threads] != 0u) {
            fprintf(stderr, "FAIL: run %d mismatch %u/%u (first=0x%08x guard=0x%08x)\n",
                    run, matched, threads, out_buf[0], out_buf[threads]);
            IOServiceClose(conn);
            return 1;
        }
        printf("PASS run %d: %u/%u Valhall threads verified (0x%08x..0x%08x) seq=%llu elapsed=%llu us\n",
               run, matched, threads, out_buf[0], out_buf[threads - 1u],
               (unsigned long long)sub_out[0], (unsigned long long)sub_out[1]);
    }

    const uint64_t fh0 = shader_h, fh1 = work_h;
    if (IOConnectCallScalarMethod(conn, MALUM_MALI_BO_FREE, &fh0, 1, NULL, NULL) != KERN_SUCCESS ||
        IOConnectCallScalarMethod(conn, MALUM_MALI_BO_FREE, &fh1, 1, NULL, NULL) != KERN_SUCCESS) {
        fprintf(stderr, "FAIL: MALUM_MALI_BO_FREE failed\n");
        IOServiceClose(conn);
        return 1;
    }
    /* Negative contract check: double-free must fail with NotFound. */
    if (IOConnectCallScalarMethod(conn, MALUM_MALI_BO_FREE, &fh0, 1, NULL, NULL) == KERN_SUCCESS) {
        fprintf(stderr, "FAIL: double-free unexpectedly succeeded\n");
        IOServiceClose(conn);
        return 1;
    }
    IOServiceClose(conn);
    printf("ALL B4a USERSPACE MALI-G610 CHECKS PASSED!\n");
    return 0;
}
