#pragma once
#include "v3d_jobs.h"

namespace malum::v3d::diagnostics {

// Warm up once, then time a sequence of eight submissions. A failed
// submission ends the sequence immediately. The compute counter also
// requires a nonzero single-dispatch duration.
constexpr unsigned repetitions = 8;

struct Timing {
    uint64_t first_us = 0, series_us = 0;
    bool started = false, complete = false;
};

template <class Submit, class Clock> Timing measure(Submit submit, Clock clock, bool require_duration) {
    Timing t;
    if (!submit(&t.first_us) || (require_duration && !t.first_us)) return t;
    t.started = true;
    const auto start = clock();
    unsigned finished = 0;
    while (finished < repetitions && submit(nullptr))
        ++finished;
    t.series_us = clock() - start;
    t.complete = finished == repetitions;
    return t;
}

namespace copy {
constexpr uint32_t width = 1024, height = 768;
constexpr uint32_t pixels = width * height, bytes = pixels * sizeof(uint32_t);

inline void prepare(uint32_t *from, uint32_t *to) {
    uint32_t pattern = 0;
    for (unsigned i = 0; i != pixels; ++i, pattern += 2654435761u) {
        from[i] = pattern ^ 0xff000000u;
        to[i] = 0xdeadbeefu;
    }
}

constexpr MalumTfuJob request(uint32_t from, uint32_t to) {
    MalumTfuJob job{};
    job.icfg = 101u << 16; // Raster input, RGBA8UI.
    job.iia = from;
    job.ioa = to;
    job.iis = width;
    job.ioc = width << 16;
    job.ios = (height << 16) | width;
    return job;
}

inline unsigned mismatches(const uint32_t *from, const uint32_t *to) {
    unsigned differences = 0;
    for (unsigned i = 0; i != pixels; ++i)
        differences += from[i] != to[i];
    return differences;
}

constexpr uint32_t megabytes_per_second(uint64_t us) {
    return us ? uint32_t(uint64_t(bytes) * 2 * repetitions / us) : 0;
}
} // namespace copy

namespace compute {
constexpr unsigned groups = 1024, batches = 16, lanes = 16;
constexpr unsigned instructions = 512, words = instructions + 6;

// Dual issue on V3D 7.1. Register pairs are disjoint between successive
// instructions and reused every fourth instruction. Add and multiply
// each contribute one operation per lane.
constexpr uint64_t arithmetic(unsigned bank) {
    const uint64_t a = bank * 4, c = a + 2;
    const uint64_t add = (5ull << 24) | (a << 32) | (a << 6) | (a + 1);
    const uint64_t mul = (21ull << 58) | (c << 38) | (c << 18) | ((c + 1) << 12);
    return add | mul;
}

inline void prepare(uint64_t *program) {
    constexpr uint64_t nop = 0x38000000bb03f000ull;
    constexpr uint64_t thread_switch = 1ull << 53;
    for (unsigned i = 0; i < instructions; i += 4)
        for (unsigned bank = 0; bank < 4; ++bank)
            program[i + bank] = arithmetic(bank);
    // The job starts in its last thread section (SINGLE_SEG), so one switch ends the thread.
    // A second one would reach the next thread on the same QPU and cut that short.
    for (unsigned i = 0; i < 6; ++i)
        program[instructions + i] = nop | (i < 1 ? thread_switch : 0);
}

constexpr MalumCsdJob request(uint32_t revision, uint32_t code, uint32_t uniforms) {
    constexpr unsigned schedule = (1u << 26) | (15u << 20) | ((batches - 1) << 12) | (1u << 8);
    const unsigned count = groups * batches - (revision < 6);
    return {{groups << 16, 1u << 16, 1u << 16, schedule, count, code | 6u, uniforms}, 0};
}

struct Rate {
    uint32_t measured;
    uint64_t peak;
    constexpr bool plausible() const { return !peak || measured <= peak; }
};

// Tenths of a GFLOP/s. The four-wide ALU executes a batch in four cycles.
constexpr Rate rate(uint64_t us, uint32_t qpus, uint32_t hz) {
    constexpr uint64_t operations = uint64_t(repetitions) * groups * batches * lanes * instructions * 2;
    const auto measured = us ? uint32_t((operations / 100) / us) : 0;
    return {measured, uint64_t(qpus) * 8 * (hz / 1000000) / 100};
}
} // namespace compute
} // namespace malum::v3d::diagnostics
