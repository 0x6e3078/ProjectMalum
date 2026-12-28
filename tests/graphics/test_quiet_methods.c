// Host test of the quiet request numbers: v3d_jobs.h (shared with the kernel) and malum_request() in the plug-in.
#include <assert.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

typedef uint32_t mach_port_t;
typedef int kern_return_t;
#define KERN_SUCCESS 0
#define kIOReturnUnsupported ((kern_return_t)0xe00002c7)
#define kIOReturnNotFound ((kern_return_t)0xe00002f0)
#define IOConnectCallStructMethod(c, s, p, n, o, size) (-1)
#define IOConnectCallScalarMethod(c, s, p, n, o, count) ((void)(o), (void)(count), scalar(c, s, p, n))

#include "../../drivers/v3d71/v3d_jobs.h"

enum { NEW_KERNEL = 1, OLD_KERNEL = 2, CLOSED = 3 };
static unsigned calls;

// What uc_externalMethod answers to a release.
static kern_return_t scalar(mach_port_t kernel, uint32_t selector, const uint64_t *input, unsigned count) {
    ++calls;
    assert(count == 1 && *input == 0);
    if (kernel == CLOSED) return 0x10000003;
    if (kernel == NEW_KERNEL) selector = malum_plain_method(selector);
    return selector == MALUM_RELEASE_BUFFER ? kIOReturnNotFound : kIOReturnUnsupported;
}

// malum_request() asks once per process, so every kernel gets its own copy of it.
#define malum_probe_gpu probe_a
#define malum_request request_a
#include "v3d/iokit_probe.h"
#undef malum_probe_gpu
#undef malum_request
#define malum_probe_gpu probe_b
#define malum_request request_b
#include "iokit_probe_again.h"

int main(void) {
    // com.apple.WebKit.GPU's message filter: IOAccelerator methods it allows without a report on arm64 (27.2.1)
    static const uint32_t silent[] = {0,  2,  5,  6,  7,  8,  9,   10,  14,  15,  16, 17,
                                      28, 29, 30, 31, 39, 40, 256, 258, 261, 263, 264};
    static const uint32_t busy[] = {MALUM_RELEASE_BUFFER, MALUM_SUBMIT_CL2, MALUM_SUBMIT_TFU2,
                                    MALUM_SUBMIT_CSD2};
    for (unsigned i = 0; i < 4; ++i) {
        const uint32_t quiet = malum_quiet_method(busy[i]);
        bool listed = false;
        for (unsigned j = 0; j < sizeof silent / sizeof *silent; ++j)
            listed |= silent[j] == quiet;
        assert(listed && quiet > MALUM_SUBMIT_CSD2);
        assert(malum_plain_method(quiet) == busy[i]);
        for (unsigned j = 0; j < i; ++j)
            assert(malum_quiet_method(busy[j]) != quiet);
    }
    // everything else keeps its number in both directions
    for (uint32_t s = 0; s < 300; ++s) {
        bool moved = false;
        for (unsigned i = 0; i < 4; ++i)
            moved |= s == busy[i] || s == malum_quiet_method(busy[i]);
        if (!moved) assert(malum_quiet_method(s) == s && malum_plain_method(s) == s);
        assert(malum_plain_method(malum_plain_method(s)) == malum_plain_method(s));
    }

    // a dead connection decides nothing; after that the kernel is asked once
    assert(request_a(CLOSED, MALUM_SUBMIT_CL2) == MALUM_SUBMIT_CL2 && calls == 1);
    assert(request_a(NEW_KERNEL, MALUM_SUBMIT_CL2) == MALUM_QUIET_SUBMIT_CL2 && calls == 2);
    assert(request_a(NEW_KERNEL, MALUM_RELEASE_BUFFER) == MALUM_QUIET_RELEASE_BUFFER);
    assert(request_a(NEW_KERNEL, MALUM_SYNC_BUFFER) == MALUM_SYNC_BUFFER && calls == 2);
    // a kernel without them keeps getting the numbers it knows
    assert(request_b(OLD_KERNEL, MALUM_SUBMIT_TFU2) == MALUM_SUBMIT_TFU2 && calls == 3);
    assert(request_b(OLD_KERNEL, MALUM_SUBMIT_CSD2) == MALUM_SUBMIT_CSD2 && calls == 3);
    puts("quiet methods PASS");
}
