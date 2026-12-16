/* Ported from Pectin (github.com/Cosmo/pectin, 60541f9) by Cosmo; used with permission.
 * Host test driver for NVMe SMART IOUserClient request decoding, snapshot, and rate-limited sampling.
 */

#include <cstdint>
#include <cstdio>
#include <cstring>

#include "nvme_smart_uc.hpp"

namespace {

int g_failures = 0;

#define CHECK(cond)                                                                             \
    do {                                                                                        \
        if (!(cond)) {                                                                          \
            std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                \
            ++g_failures;                                                                       \
        }                                                                                       \
    } while (0)

struct TestMethodArgs {
    uint32_t asyncWakePort{};
    const uint64_t *scalarInput{};
    uint32_t scalarInputCount{};
    const void *structureInput{};
    uint32_t structureInputSize{};
    void *structureInputDescriptor{};
    uint64_t *scalarOutput{};
    uint32_t scalarOutputCount{};
    uint32_t structureOutputSize{};
    void *structureOutputDescriptor{};
};

void test_smart_requests() {
    using namespace ravyn::nvme::smart;
    Request r{};
    TestMethodArgs a{};
    constexpr uint64_t kAddr = 0x1234567834567890ULL;

    /* Selector 0 (SMARTReadData) */
    CHECK(decode(0u, a, r) == kRetBadArgument);
    a.scalarInput = &kAddr;
    a.scalarInputCount = 1u;
    CHECK(decode(0u, a, r) == kRetSuccess);
    CHECK(r.read == Read::health && r.size == 512u && r.destination == kAddr);

    /* Zero user destination address must be rejected */
    constexpr uint64_t kZeroAddr = 0ULL;
    a.scalarInput = &kZeroAddr;
    CHECK(decode(0u, a, r) == kRetBadArgument);
    a.scalarInput = &kAddr;

    /* Unknown selector */
    CHECK(decode(4u, a, r) == kRetUnsupported);

    /* Reject async wake port, descriptors, and inline structureOutputSize */
    a.asyncWakePort = 1u;
    CHECK(decode(0u, a, r) == kRetBadArgument);
    a.asyncWakePort = 0u;
    int dummy_desc = 0;
    a.structureInputDescriptor = &dummy_desc;
    CHECK(decode(0u, a, r) == kRetBadArgument);
    a.structureInputDescriptor = nullptr;
    a.structureOutputDescriptor = &dummy_desc;
    CHECK(decode(0u, a, r) == kRetBadArgument);
    a.structureOutputDescriptor = nullptr;
    a.structureOutputSize = 4u;
    CHECK(decode(0u, a, r) == kRetBadArgument);
    a.structureOutputSize = 0u;

    /* Selector 18 (GetCriticalWarning) */
    a = {};
    uint64_t output = 0ULL;
    CHECK(decode(18u, a, r) == kRetBadArgument);
    a.scalarOutput = &output;
    a.scalarOutputCount = 1u;
    CHECK(decode(18u, a, r) == kRetSuccess && r.read == Read::warning && r.size == 0u);
    a.scalarInputCount = 1u;
    CHECK(decode(18u, a, r) == kRetBadArgument);
    a.scalarInputCount = 0u;
    a.structureInputSize = 4u;
    CHECK(decode(18u, a, r) == kRetBadArgument);
    a.structureInputSize = 0u;
    a.scalarOutputCount = 2u;
    CHECK(decode(18u, a, r) == kRetBadArgument);

    /* Non-warning selectors must reject scalarOutputCount != 0 */
    a = {};
    a.scalarInput = &kAddr;
    a.scalarInputCount = 1u;
    a.scalarOutput = &output;
    a.scalarOutputCount = 1u;
    CHECK(decode(0u, a, r) == kRetBadArgument);

    /* Selector 1 (GetIdentifyData): unaligned 12-byte packed structureInput */
    a = {};
    uint8_t input[17]{};
    std::memcpy(input + 1, &kAddr, 8u);
    a.structureInput = input + 1;
    a.structureInputSize = 12u;
    CHECK(decode(1u, a, r) == kRetSuccess && r.read == Read::controller && r.destination == kAddr &&
          r.size == 4096u);

    input[9] = 1u;
    CHECK(decode(1u, a, r) == kRetSuccess && r.read == Read::first_namespace && r.destination == kAddr &&
          r.size == 4096u);

    input[9] = 2u;
    CHECK(decode(1u, a, r) == kRetUnsupported);

    /* Selector 5 (GetLogPage): 16-byte packed structureInput, log id 2, NUMD 0..127 */
    CHECK(decode(5u, a, r) == kRetBadArgument); /* wrong size (12 != 16) */
    a.structureInputSize = 16u;
    CHECK(decode(5u, a, r) == kRetSuccess && r.read == Read::health && r.destination == kAddr &&
          r.size == 4u);

    input[13] = 127u;
    CHECK(decode(5u, a, r) == kRetSuccess && r.read == Read::health && r.destination == kAddr &&
          r.size == 512u);

    input[13] = 128u;
    CHECK(decode(5u, a, r) == kRetBadArgument);

    std::memset(input + 13, 0xFF, 4u);
    CHECK(decode(5u, a, r) == kRetBadArgument);

    input[9] = 3u;
    input[13] = 0u;
    CHECK(decode(5u, a, r) == kRetUnsupported);

    /* Null destination inside structureInput rejected for both selector 1 and 5 */
    std::memset(input + 1, 0, 16u);
    input[9] = 2u;
    CHECK(decode(5u, a, r) == kRetBadArgument);
    input[9] = 0u;
    a.structureInputSize = 12u;
    CHECK(decode(1u, a, r) == kRetBadArgument);
}

void test_smart_sampling() {
    using namespace ravyn::nvme;
    SmartHealth summary{};
    smart::HealthLog log{};
    uint8_t dma[512]{};
    unsigned reads = 0u;
    auto fetch = [&]() -> const volatile uint8_t * { return ++reads == 2u ? nullptr : dma; };

    dma[0] = 2u;
    dma[1] = 42u;
    dma[2] = 1u; /* 298 K = 25 C */
    dma[3] = 95u;
    dma[4] = 10u;
    dma[5] = 7u;
    dma[47] = 0x80u;
    dma[144] = 9u; /* unsafe_shutdowns */
    dma[511] = 0xA5u;

    CHECK(log.sample(0ULL, summary, fetch));
    CHECK(reads == 1u);
    CHECK(summary.valid && summary.critical_warning == 2u && summary.temperature_k == 298u);
    CHECK(summary.avail_spare == 95u && summary.avail_spare_thresh == 10u && summary.pct_used == 7u);
    CHECK(summary.unsafe_shutdowns == 9ULL);
    CHECK(std::memcmp(log.bytes, dma, sizeof(dma)) == 0);

    /* Within 30s window: cached snapshot returned without invoking fetch() */
    std::memset(dma, 0, sizeof(dma));
    CHECK(log.sample(29999999ULL, summary, fetch));
    CHECK(reads == 1u && log.bytes[47] == 0x80u && log.bytes[511] == 0xA5u);

    /* At 30s: fetch #2 fails -> available=false, and failure is rate-limited for 30s */
    CHECK(!log.sample(30000000ULL, summary, fetch));
    CHECK(reads == 2u);
    CHECK(!log.sample(59999999ULL, summary, fetch));
    CHECK(reads == 2u);

    /* At 60s: fetch #3 succeeds -> summary & bytes updated */
    dma[5] = 13u;
    CHECK(log.sample(60000000ULL, summary, fetch));
    CHECK(reads == 3u && summary.pct_used == 13u && summary.critical_warning == 0u);
    CHECK(std::memcmp(log.bytes, dma, sizeof(dma)) == 0);
}

void test_smart_snapshot() {
    uint8_t src[64]{};
    uint8_t dst[64]{};
    for (unsigned i = 0u; i < 64u; ++i) src[i] = static_cast<uint8_t>(i * 3u + 7u);
    const volatile uint8_t *vsrc = src;
    ravyn::nvme::smart::snapshot(dst, vsrc);
    CHECK(std::memcmp(dst, src, sizeof(src)) == 0);
}

} // namespace

int main(int argc, char **argv) {
    if (argc != 2) return 2;
    if (std::strcmp(argv[1], "smart_requests") == 0) {
        test_smart_requests();
    } else if (std::strcmp(argv[1], "smart_sampling") == 0) {
        test_smart_sampling();
    } else if (std::strcmp(argv[1], "smart_snapshot") == 0) {
        test_smart_snapshot();
    } else {
        return 2;
    }
    return g_failures == 0 ? 0 : 1;
}
