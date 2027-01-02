// SPDX-License-Identifier: MIT
#include <IOKit/IOKitLib.h>
#include <stdlib.h>
#include "v3d/iokit_bo.h"
#include "v3d/gpu_caps.h"

#define CHECK(expr)                                                                                          \
    do {                                                                                                     \
        if (!(expr)) abort();                                                                                \
    } while (0)
static MalumMaliInfo reply;
static int refused;

static void malum_public_log(const char *msg) {
    CHECK(msg && *msg);
    refused++;
}

kern_return_t malum_drm_call_struct(mach_port_t conn, uint32_t op, const void *in, size_t len, void *out,
                                    size_t *size) {
    CHECK(conn == 7 && op == MALUM_MALI_GET_INFO && !in && !len && *size == sizeof(reply));
    memcpy(out, &reply, sizeof(reply));
    return KERN_SUCCESS;
}

kern_return_t malum_drm_call_scalar(mach_port_t conn, uint32_t op, const uint64_t *in, uint32_t count,
                                    uint64_t *out, uint32_t *size) {
    CHECK(conn == 7 && count == 2 && in[1] == MALUM_MALI_BO_UNMAPPED && *size == 3);
    CHECK((op == MALUM_MALI_BO_ALLOC && in[0] == 128) ||
          (op == MALUM_MALI_BO_IMPORT_IOSURFACE && in[0] == 42));
    out[0] = MALUM_MALI_BO_HANDLE_BASE;
    out[1] = 0;
    out[2] = 16384;
    return KERN_SUCCESS;
}

int main(void) {
    unsigned usage = 0;
    CHECK(MALUM_GPU_WS_TEXTURE_IN_BO(80, 1, 4, 4, 64, ++usage) && !usage);
    CHECK(!MALUM_GPU_WS_TEXTURE_IN_BO(80, 1, 2, 2, 16, 0));
    CHECK(MALUM_GPU_WS_TEXTURE_IN_BO(80, 1, 2, 2, 16, 4));
    CHECK(!MALUM_GPU_WS_TEXTURE_IN_BO(80, 1, 4, 4, (40u << 20) + 1, 4));
    MalumGpuInfo info;
    reply.gpu_id = 0xa8070000;
    reply.flags = MALUM_MALI_FLAG_ONLINE;
    reply.abi_version = MALUM_MALI_ABI_VERSION;
    CHECK(!malum_probe_gpu(7, &info));
    reply.flags |= MALUM_MALI_FLAG_PANTHOR_VM;
    CHECK(malum_probe_gpu(7, &info) && !info.iprev && !info.total_qpus);
    reply.abi_version++;
    CHECK(!malum_probe_gpu(7, &info) && refused == 2);
    uint64_t bo[3];
    CHECK(!malum_bo_create(7, 128, bo) && !bo[1] && malum_gpu_storage(bo[0], bo[1]));
    CHECK(!malum_bo_import_surface(7, 42, bo) && !bo[1] && malum_gpu_storage(bo[0], bo[1]));
    CHECK(!malum_gpu_storage(0, 42));
    return 0;
}
