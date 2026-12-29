// SPDX-License-Identifier: MIT
/* Adapted from panthor_sched.c, panthor_fw.c and panthor_fw.h, Linux v6.14, used under MIT.
 * Copyright 2023 Collabora ltd.
 * Doorbells from panthor_regs.h, Linux v6.14, used under MIT.
 * Copyright 2018 Marty E. Plummer <hanetzer@startmail.com>
 * Copyright 2019 Linaro, Ltd, Rob Herring <robh@kernel.org>
 * Copyright 2023 Collabora ltd.
 * Register definitions based on mali_kbase_gpu_regmap.h and mali_kbase_gpu_regmap_csf.h
 * (C) COPYRIGHT 2010-2022 ARM Limited. All rights reserved.
 */
#pragma once
#include "g610_mcu.hpp"
#include "rk3588_mali_csf_proto.hpp"
#include "rk3588_mali_queue.hpp"
#include "rk3588_mali_uapi.h"

namespace malum::g610 {
using namespace rk3588_mali;

constexpr unsigned queue_count = 7;
constexpr uint32_t queue_offset = 0x140000, queue_va = 0x4100000, queue_bytes = 8192;
constexpr uint32_t suspend_offset = 0x180000, suspend_va = 0x4200000, suspend_bytes = 8u << 20;
static_assert(suspend_offset + suspend_bytes <= region_bytes - 0x40000);

// All CSF addresses here are MCU VAs in AS0. Ring and fence addresses in
// the command stream itself are in the client's AS. Device access, no aliases.
using Words = volatile uint32_t *;
inline void put64(Words p, uint64_t v) noexcept {
    p[0] = uint32_t(v);
    p[1] = uint32_t(v >> 32);
}
inline uint64_t get64(Words p) noexcept {
    return p[0] | (uint64_t{p[1]} << 32);
}
inline void toggle(Words in, Words out, unsigned word, uint32_t bits) noexcept {
    in[word] = (in[word] & ~bits) | (~out[word] & bits);
}

struct Channel {
    Words group{}, response{}, stream{}, result{};
    volatile uint64_t *input{}, *output{};
    uint64_t end{};
    uint8_t address_reg{};

    bool layout(Words ctrl, Words shared, volatile uint8_t *io) noexcept {
        const auto locate = [shared](uint32_t va, unsigned n) -> Words {
            return shared_range(va, n) ? shared + (va - shared_va) / 4 : nullptr;
        };
        group = locate(ctrl[1], 88);
        response = locate(ctrl[2], 32);
        stream = locate(ctrl[17], 88);
        result = locate(ctrl[18], 216);
        const uint32_t caps = ctrl[16];
        const unsigned registers = (caps & 255) + 1;
        if (!group || !response || !stream || !result || registers < 4 || registers % 2 ||
            ((caps >> 8) & 255) != 8 || (caps & 0x70000) != 0x70000)
            return false;
        address_reg = registers - 4;
        input = reinterpret_cast<volatile uint64_t *>(io);
        output = input + 512;
        return true;
    }

    void program(unsigned slot, const Space &space, uint64_t shaders, uint32_t suspend, bool resume,
                 uint64_t cursor) noexcept {
        const auto va = queue_va + slot * queue_bytes;
        end = cursor;
        input[0] = cursor;
        input[1] = cursor;
        output[0] = cursor;
        output[1] = 0;
        stream[1] = make_cs_config(0, slot + 1);
        stream[3] = ~0u;
        put64(stream + 4, kGpuCs0RingVa);
        stream[6] = kGpuCs0RingBytes;
        put64(stream + 8, 0);
        put64(stream + 10, 0);
        put64(stream + 12, va);
        put64(stream + 14, va + 4096);
        stream[0] = make_cs_start_req(result[0]);
        put64(group + 8, shaders);
        put64(group + 10, shaders);
        group[12] = 1;
        const unsigned cores = __builtin_popcountll(shaders);
        // Shared endpoints can deadlock at equal CSG priority (panthor_sched.c).
        static_assert(queue_count <= 8);
        group[13] = make_csg_ep_req(cores, cores, 1, slot + (space.priority ? 8u : 0u));
        put64(group + 16, suspend);
        put64(group + 18, 0);
        group[20] = slot + 1;
        // Completion uses extract and fence. No host idle or sync-update handler.
        group[1] = ~(kCsgSyncUpdate | kCsgIdle);
        group[3] = response[3];
        toggle(group, response, 2, 1);
        group[0] = resume ? make_csg_resume_req(response[0]) : make_csg_start_req(response[0]);
    }

    static bool valid_job(const JobPayload &j) noexcept {
        if (j.cmds)
            return !j.call_va && !j.call_size && j.cmd_count &&
                   j.cmd_count <= kGpuCs0RingBytes / 8 - kEpilogueWords;
        return !j.cmd_count && j.call_va >= 4096 && j.call_va < kPanthorUserVaRange && j.call_size &&
               j.call_size <= MALUM_MALI_MAX_CALL_BYTES && j.call_size <= kPanthorUserVaRange - j.call_va &&
               !((j.call_va | j.call_size) & 7);
    }
    static unsigned length(const JobPayload &j) noexcept {
        return cs_padded_bytes(j.cmds ? j.cmd_count : kCallPrefixWords);
    }
    bool room(const JobPayload &j) const noexcept {
        return valid_job(j) && end <= UINT64_MAX - length(j) &&
               rk3588_mali::ring_has_room(end, output[0], length(j));
    }

    // The caller validated the call against the pinned bindings. Inline words
    // are reserved for kernel tests. The ring is GPU read-only.
    void emit(const Space &space, const JobPayload &j) noexcept {
        auto *ring = reinterpret_cast<volatile uint64_t *>(space.ring_va);
        const auto next = end + length(j);
        const auto word = [&](uint64_t v) {
            ring[(end / 8) & 511] = v;
            end += 8;
        };
        const uint8_t addr = address_reg, value = addr + 2;
        if (j.cmds) {
            for (unsigned i = 0; i < j.cmd_count; i++)
                word(j.cmds[i]);
        } else {
            word(cs_move32(value, j.latest_flush));
            word(cs_flush_cache2(3, 3, 2, 0, value, 0));
            word(cs_move48(addr, j.call_va));
            word(cs_move32(value, j.call_size));
            word(cs_wait(1));
            word(cs_call(addr, value));
        }
        for (auto v : cs_job_epilogue(addr, value).words)
            word(v);
        while (end < next)
            word(0);
    }

    JobState poll(uint64_t fence, uint32_t error) const noexcept {
        group[3] = response[3]; // Acknowledge notification before sampling events.
        const uint32_t req = stream[0], ack = result[0];
        if (cs_fault_pending(req, ack) || ((req ^ ack) & kCsProtmPending) ||
            csg_progress_timeout_pending(group[0], response[0]) || error)
            return JobState::Fault;
        if (cs_tiler_oom_pending(req, ack)) return JobState::TilerOom;
        // The client can write its own fence. Also require the AS0 extract position.
        if (output[0] != end || !fence) return JobState::Running;
        return fence == 1 ? JobState::Done : JobState::Fault;
    }
};

} // namespace malum::g610
