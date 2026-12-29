// SPDX-License-Identifier: MIT
/* Host test: MaliScheduler<Model, N> + TilerHeapPool<MockAlloc> against a hostile multi-slot model GPU.
 *
 * Verifies:
 *   - Hardware AS/CSG isolation across 1-slot and multi-slot configurations (no cross-client memory access,
 *     no stale TLB/cache access after revoke/evict).
 *   - Unforgeable completion (a shader writing its fence page early is caught by MCU rb_out->extract).
 *   - Multi-slot concurrent execution (slow/hung client on slot 1 does NOT block WindowServer on slot 0).
 *   - LRU slot eviction + high-priority slot preservation when active clients exceed hardware slots.
 *   - Level-1 per-slot containment (Fault / PageFault / TimedOut tears down ONLY the offending slot;
 *     PageFault unloads AS before stopping CSG).
 *   - Live CS_TILER_OOM growth (valid -> grows & continues; invalid -> contained as Fault).
 *   - Level-2 GPU reset & FW reload (recovers stuck CSG / stuck AS / GpuFault and restores full service;
 *     if reset itself fails, latches lost() and keeps unreleased memory quarantined via DeviceDone).
 *   - TilerHeapPool create/link/grow/exhaust/invalid/destroy/rollback/DeviceDone invariants.
 */

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <functional>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include "rk3588_mali_csf_proto.hpp"
#include "rk3588_mali_heap.hpp"
#include "rk3588_mali_queue.hpp"

using namespace malum;
using namespace malum::rk3588_mali;

namespace {

std::atomic<int> g_failures{0};
const char *g_case = "";
#define CHECK(cond)                                                                                          \
    do {                                                                                                     \
        if (!(cond)) {                                                                                       \
            std::fprintf(stderr, "FAIL %s:%d: %s [%s]\n", __FILE__, __LINE__, #cond, g_case);                \
            g_failures.fetch_add(1, std::memory_order_relaxed);                                              \
        }                                                                                                    \
    } while (0)

struct Memory {
    std::mutex mu;
    std::map<int, uintptr_t> owner;
    std::map<uint64_t, std::map<uint64_t, int>> tables;
};
Memory g_memory;

enum class Kind : uint64_t {
    Good = 1,
    Endless,
    Faulty,
    PageFaulty,
    FakesItsFence,
    TilerOomValid,
    TilerOomInvalid,
    GpuFaulty,
};

struct ModelSlot {
    bool started = false;
    uint64_t root = 0;
    std::map<uint64_t, int> translations;
    std::set<int> dirty;
    std::vector<std::pair<uintptr_t, Kind>> jobs;
    int steps = 0;
    uint64_t ring_insert = 0;
    uint64_t ring_extract = 0;
    uint64_t job_ring_end = 0;
    bool oom_raised = false;
    bool oom_handled = false;
};

struct Model {
    bool stopping = false;
    bool fail_live_detach = false;
    bool never_ends = false, never_suspends = false, never_unloads = false, never_flushes = false,
         never_loads = false, never_starts = false, reset_fails = false;
    bool full = false;
    bool clock_stands = false;
    unsigned start_us = 0;
    std::function<void(uint32_t)> on_wake;

    std::mutex sched_mu;
    std::mutex space_mu;
    std::mutex hw_mu;
    bool space_locked = false;

    ModelSlot slots[7]{};
    std::map<uintptr_t, volatile uint64_t *> fence_of;
    std::map<uintptr_t, uint64_t> suspended_cs_state;
    uint64_t active_cs_state[7]{};

    static constexpr uint32_t kRelaxUs = 20u;
    std::atomic<int> starts{0}, resumes{0}, suspends{0}, ends{0}, unloads_before_end{0}, reports{0},
        resets{0}, ooms{0};
    std::atomic<uint64_t> time{0};
    std::function<void()> meanwhile;
    std::function<void()> on_report, on_oom;
    std::function<void(uint32_t)> on_wait_step;

    void use_locked(int page, uintptr_t client) {
        std::lock_guard<std::mutex> g(g_memory.mu);
        if (g_memory.owner[page] != client) {
            std::fprintf(stderr, "client %lu's job reached page %d of %lu [%s]\n", (unsigned long)client,
                         page, (unsigned long)g_memory.owner[page], g_case);
            g_failures.fetch_add(1, std::memory_order_relaxed);
        }
    }

    void write_back_slot_locked(ModelSlot &sl) {
        std::lock_guard<std::mutex> g(g_memory.mu);
        for (const int page : sl.dirty) {
            CHECK(g_memory.owner[page] != 0u);
        }
        sl.dirty.clear();
    }

    void step_slot(uint32_t s) {
        std::lock_guard<std::mutex> hg(hw_mu);
        auto &sl = slots[s];
        if (!sl.started || sl.jobs.empty()) {
            time.fetch_add(20, std::memory_order_relaxed);
            return;
        }
        const Kind kind = sl.jobs.front().second;
        time.fetch_add(20, std::memory_order_relaxed);
        const uintptr_t client = sl.jobs.front().first;
        if (sl.root != 0u) {
            std::lock_guard<std::mutex> mg(g_memory.mu);
            for (const auto &[va, page] : g_memory.tables[sl.root])
                sl.translations.emplace(va, page);
        }
        for (const auto &[va, page] : sl.translations) {
            use_locked(page, client);
            sl.dirty.insert(page);
        }
        ++sl.steps;
        if (kind == Kind::FakesItsFence) {
            /* Malicious shader writes client fence early WITHOUT retiring MCU extract! */
            *fence_of[client] = 1;
            return;
        }
        if ((kind == Kind::TilerOomValid || kind == Kind::TilerOomInvalid) && sl.steps == 2 &&
            !sl.oom_raised) {
            sl.oom_raised = true;
            return;
        }
        const bool completable = kind == Kind::Good || (kind == Kind::TilerOomValid && sl.oom_handled);
        if (sl.steps >= 3 && completable) {
            write_back_slot_locked(sl);
            sl.jobs.erase(sl.jobs.begin());
            sl.steps = 0;
            sl.ring_extract = sl.job_ring_end;
            *fence_of[client] = 1;
        }
    }

    void lock_sched() { sched_mu.lock(); }
    void unlock_sched() { sched_mu.unlock(); }
    void lock_space() {
        space_mu.lock();
        CHECK(!space_locked);
        space_locked = true;
    }
    void unlock_space() {
        CHECK(space_locked);
        space_locked = false;
        space_mu.unlock();
    }
    void wake_slot(uint32_t s) {
        if (on_wake) on_wake(s);
    }

    bool start_group(uint32_t s, const Space &space) {
        time.fetch_add(start_us);
        starts.fetch_add(1, std::memory_order_relaxed);
        std::lock_guard<std::mutex> hg(hw_mu);
        if (never_starts) return false;
        CHECK(slots[s].root != 0u && slots[s].jobs.empty());
        slots[s].started = true;
        auto it = suspended_cs_state.find(space.owner);
        if (it != suspended_cs_state.end()) {
            resumes.fetch_add(1, std::memory_order_relaxed);
            active_cs_state[s] = it->second;
            suspended_cs_state.erase(it);
        } else {
            active_cs_state[s] = 0xCAFE0000ULL | space.owner;
            slots[s].ring_insert = 0;
            slots[s].ring_extract = 0;
            slots[s].job_ring_end = 0;
        }
        return true;
    }

    bool suspend_group(uint32_t s, uintptr_t owner) {
        suspends.fetch_add(1, std::memory_order_relaxed);
        std::lock_guard<std::mutex> hg(hw_mu);
        if (never_suspends || never_ends) return false;
        if (!slots[s].started) return true;
        suspended_cs_state[owner] = active_cs_state[s];
        active_cs_state[s] = 0ULL;
        slots[s].started = false;
        slots[s].jobs.clear();
        slots[s].steps = 0;
        slots[s].oom_raised = false;
        slots[s].oom_handled = false;
        return true;
    }

    bool has_suspended(uintptr_t owner) {
        std::lock_guard<std::mutex> hg(hw_mu);
        return suspended_cs_state.count(owner) != 0;
    }

    void drop_suspended(uintptr_t owner) {
        std::lock_guard<std::mutex> hg(hw_mu);
        suspended_cs_state.erase(owner);
    }

    bool stop_group(uint32_t s) {
        ends.fetch_add(1, std::memory_order_relaxed);
        std::lock_guard<std::mutex> hg(hw_mu);
        if (never_ends) return false;
        if (!slots[s].started) return true;
        active_cs_state[s] = 0ULL;
        slots[s].started = false;
        slots[s].jobs.clear();
        slots[s].steps = 0;
        slots[s].oom_raised = false;
        slots[s].oom_handled = false;
        return true;
    }

    bool load_space(uint32_t s, uint64_t root_pa) {
        CHECK(space_locked);
        std::lock_guard<std::mutex> hg(hw_mu);
        CHECK(!slots[s].started);
        write_back_slot_locked(slots[s]);
        slots[s].translations.clear();
        slots[s].root = root_pa; /* even on failure, HW may have latched it */
        return !never_loads;
    }

    bool unload_space(uint32_t s) {
        CHECK(space_locked);
        std::lock_guard<std::mutex> hg(hw_mu);
        if (slots[s].started) unloads_before_end.fetch_add(1, std::memory_order_relaxed);
        if (never_unloads || (fail_live_detach && slots[s].started)) return false;
        write_back_slot_locked(slots[s]);
        slots[s].translations.clear();
        slots[s].root = 0;
        return true;
    }

    bool flush_space(uint32_t s) {
        CHECK(space_locked);
        std::lock_guard<std::mutex> hg(hw_mu);
        if (never_flushes) return false;
        write_back_slot_locked(slots[s]);
        slots[s].translations.clear();
        return true;
    }

    bool ring_has_room(uint32_t s, const JobPayload &) {
        std::lock_guard<std::mutex> hg(hw_mu);
        return !full || slots[s].jobs.empty();
    }

    void submit(uint32_t s, const Space &space, const JobPayload &job) {
        std::lock_guard<std::mutex> hg(hw_mu);
        auto &sl = slots[s];
        CHECK(sl.started && sl.root == space.root_pa);
        CHECK((job.cmds != nullptr && job.cmd_count == 1u) || (job.cmds == nullptr && job.call_va != 0ULL));
        *space.fence = 0;
        fence_of[space.owner] = space.fence;
        const Kind kind = (job.cmds != nullptr) ? static_cast<Kind>(job.cmds[0]) : Kind::Good;
        sl.ring_insert += 64u;
        sl.job_ring_end = sl.ring_insert;
        sl.oom_raised = false;
        sl.oom_handled = false;
        sl.jobs.push_back({space.owner, kind});
    }

    JobState poll(uint32_t s, const Space &space) {
        step_slot(s);
        if (meanwhile) meanwhile();
        std::lock_guard<std::mutex> hg(hw_mu);
        auto &sl = slots[s];
        if (!sl.jobs.empty()) {
            const Kind kind = sl.jobs.front().second;
            if (sl.steps >= 2) {
                if (kind == Kind::Faulty) return JobState::Fault;
                if (kind == Kind::PageFaulty) return JobState::PageFault;
                if (kind == Kind::GpuFaulty) return JobState::GpuFault;
            }
            if (sl.oom_raised && !sl.oom_handled) return JobState::TilerOom;
        }
        return (*space.fence != 0u && sl.ring_extract >= sl.job_ring_end) ? JobState::Done
                                                                          : JobState::Running;
    }

    bool handle_tiler_oom(uint32_t s, const Space &) {
        ooms.fetch_add(1, std::memory_order_relaxed);
        if (on_oom) on_oom();
        std::lock_guard<std::mutex> hg(hw_mu);
        auto &sl = slots[s];
        if (sl.jobs.empty()) return false;
        if (sl.jobs.front().second == Kind::TilerOomInvalid) return false;
        sl.oom_handled = true;
        return true;
    }

    uint32_t wait_step(uint32_t s, const Space &, uint32_t) {
        if (on_wait_step) on_wait_step(s);
        std::this_thread::yield();
        return kRelaxUs;
    }

    void report(uint32_t s, JobState state, uint32_t) {
        {
            std::lock_guard<std::mutex> hg(hw_mu);
            CHECK(state != JobState::Done && slots[s].started);
            reports.fetch_add(1, std::memory_order_relaxed);
        }
        if (on_report) on_report();
    }

    bool reset_gpu() {
        resets.fetch_add(1, std::memory_order_relaxed);
        std::lock_guard<std::mutex> hg(hw_mu);
        if (reset_fails) return false;
        /* Full hardware reset stops all groups and wipes all AS bindings. */
        never_ends = false;
        never_suspends = false;
        never_unloads = false;
        never_flushes = false;
        never_loads = false;
        never_starts = false;
        suspended_cs_state.clear();
        for (uint32_t i = 0u; i < 7u; ++i) {
            write_back_slot_locked(slots[i]);
            slots[i] = {};
            active_cs_state[i] = 0ULL;
        }
        return true;
    }

    uint64_t now_us() { return clock_stands ? frozen_time : time.load(std::memory_order_relaxed); }
    uint64_t frozen_time = 0;
    std::function<void()> on_relax;
    void relax() {
        if (on_relax) on_relax();
        std::this_thread::yield();
    }
};

template <uint32_t N> struct Client {
    MaliScheduler<Model, N> &sched;
    uintptr_t id;
    uint32_t prio = 0;
    uint8_t ring[kGpuCs0RingBytes]{};
    volatile uint64_t fence = 0;
    bool has_state = false;

    uint64_t root() const { return id * 0x1000u; }
    void map(uint64_t va, int page) {
        {
            std::lock_guard<std::mutex> g(g_memory.mu);
            g_memory.owner[page] = id;
            g_memory.tables[root()][va] = page;
        }
        sched.tables_changed(id);
    }
    bool free(uint64_t va) {
        int page = 0;
        {
            std::lock_guard<std::mutex> g(g_memory.mu);
            auto &tbl = g_memory.tables[root()];
            page = tbl.at(va);
            tbl.erase(va);
        }
        const bool done = static_cast<bool>(sched.revoke(id));
        if (done) {
            std::lock_guard<std::mutex> g(g_memory.mu);
            g_memory.owner[page] = 0;
        }
        return done;
    }
    bool close() {
        const bool done = static_cast<bool>(sched.evict(id));
        if (done) {
            std::lock_guard<std::mutex> g(g_memory.mu);
            for (auto &[page, owner] : g_memory.owner)
                if (owner == id) owner = 0;
            g_memory.tables[root()].clear();
        }
        return done;
    }
    JobResult run(Kind kind, uint32_t timeout_us = 1000u, uint32_t *out_elapsed = nullptr) {
        const uint64_t cmd = static_cast<uint64_t>(kind);
        const JobPayload job{&cmd, 1u, 0ULL, 0u};
        uint32_t elapsed = 0;
        const JobResult r =
            sched.run({id, root(), ring, &fence, false, prio, &has_state}, job, timeout_us, elapsed);
        if (out_elapsed) *out_elapsed = elapsed;
        return r;
    }
    JobResult run_call(uint64_t call_va, uint32_t call_size, uint32_t timeout_us = 1000u) {
        const JobPayload job{nullptr, 0u, call_va, call_size};
        uint32_t elapsed = 0;
        return sched.run({id, root(), ring, &fence, false, prio, &has_state}, job, timeout_us, elapsed);
    }
};

template <uint32_t N> struct Bench {
    MaliScheduler<Model, N> sched{};
    Client<N> a{sched, 1, 1}, b{sched, 2, 0}, c{sched, 3, 0}, d{sched, 4, 0};

    explicit Bench(const char *name) {
        g_case = name;
        {
            std::lock_guard<std::mutex> g(g_memory.mu);
            g_memory.owner.clear();
            g_memory.tables.clear();
        }
        sched.configure_slots(N);
        a.map(0x40000000u, 10);
        a.map(0x40004000u, 11);
        b.map(0x40000000u, 20);
        b.map(0x40008000u, 21);
        c.map(0x40000000u, 30);
        d.map(0x40000000u, 40);
    }
    Model &gpu() { return sched.hw(); }
    void settle() {
        for (int i = 0; i < 20; ++i)
            for (uint32_t s = 0; s < N; ++s)
                gpu().step_slot(s);
    }
    ~Bench() {
        settle();
        CHECK(!gpu().space_locked);
    }
};

void single_slot_invariants() {
    {
        Bench<1> t("1-slot good + CS_CALL");
        CHECK(t.a.run(Kind::Good) == JobResult::Done);
        CHECK(t.a.run_call(0x40000000ULL, 64u) == JobResult::Done);
        CHECK(t.gpu().starts == 1);
        CHECK(t.b.run(Kind::Good) == JobResult::Done);
        CHECK(t.a.run(Kind::Good) == JobResult::Done);
        CHECK(t.gpu().starts == 3 && t.gpu().reports == 0 && !t.sched.lost());
    }
    for (const Kind kind : {Kind::Endless, Kind::Faulty, Kind::PageFaulty}) {
        Bench<1> t("1-slot bad jobs");
        const JobResult want = kind == Kind::Endless ? JobResult::TimedOut : JobResult::Faulted;
        CHECK(t.a.run(kind) == want);
        CHECK(!t.gpu().slots[0].started && t.gpu().slots[0].root == 0u && t.gpu().reports == 1);
        CHECK(t.gpu().unloads_before_end == (kind == Kind::PageFaulty ? 1 : 0));
        CHECK(t.b.run(Kind::Good) == JobResult::Done);
        CHECK(t.a.run(Kind::Good) == JobResult::Done);
        CHECK(t.a.close());
        CHECK(t.b.run(Kind::Good) == JobResult::Done && !t.sched.lost());
    }
    {
        Bench<1> t("faked fence caught by MCU extract");
        /* Shader writes fence=1 early, but rb_out->extract stays behind -> times out & contained! */
        CHECK(t.a.run(Kind::FakesItsFence, 400u) == JobResult::TimedOut);
        CHECK(!t.gpu().slots[0].started && t.gpu().slots[0].root == 0u);
        CHECK(t.a.free(0x40000000u));
        CHECK(t.b.run(Kind::Good) == JobResult::Done);
    }
    {
        Bench<1> t("free while running + stopped clock");
        int calls = 0;
        t.gpu().meanwhile = [&] {
            if (++calls == 2) {
                CHECK(t.a.free(0x40004000u) && t.b.free(0x40008000u));
                t.a.map(0x40004000u, 12);
            }
        };
        t.gpu().clock_stands = true;
        CHECK(t.a.run(Kind::Endless, 400u) == JobResult::TimedOut && calls > 10);
        t.gpu().meanwhile = nullptr;
        CHECK(t.b.run(Kind::Good) == JobResult::Done);
    }
}

void multi_slot_isolation_and_lru() {
    {
        Bench<3> t("multi-slot parallel + LRU + priority preservation");
        /* Fill all 3 slots: a (prio 1), b (prio 0), c (prio 0). Zero restarts on reuse! */
        CHECK(t.a.run(Kind::Good) == JobResult::Done);
        CHECK(t.b.run(Kind::Good) == JobResult::Done);
        CHECK(t.c.run(Kind::Good) == JobResult::Done);
        CHECK(t.gpu().starts == 3);
        CHECK(t.a.run(Kind::Good) == JobResult::Done);
        CHECK(t.b.run(Kind::Good) == JobResult::Done);
        CHECK(t.gpu().starts == 3); /* stayed resident in their own slots! */

        /* 4th client d arrives: must evict lowest-priority LRU (c), NOT high-priority a! */
        CHECK(t.d.run(Kind::Good) == JobResult::Done);
        CHECK(t.gpu().starts == 4);
        CHECK(t.a.run(Kind::Good) == JobResult::Done);
        CHECK(t.gpu().starts == 4); /* a (WindowServer) was NOT evicted! */
    }
    {
        Bench<3> t("Level-1 fault in B does NOT disturb A");
        CHECK(t.a.run(Kind::Good) == JobResult::Done);
        CHECK(t.b.run(Kind::Good) == JobResult::Done);
        const int starts_before = t.gpu().starts;
        CHECK(t.b.run(Kind::PageFaulty) == JobResult::Faulted);
        CHECK(t.gpu().unloads_before_end == 1);
        /* A's slot was never stopped or unloaded! */
        CHECK(t.a.run(Kind::Good) == JobResult::Done);
        CHECK(t.gpu().starts == starts_before);
        CHECK(t.gpu().resets == 0 && !t.sched.lost());
    }
    {
        Bench<3> t("concurrent threads: hung app on slot 1 does NOT stall WindowServer on slot 0");
        CHECK(t.a.run(Kind::Good) == JobResult::Done);
        /* The model's clock runs with every poll of any thread. So the app hangs until WindowServer is done, and only
         * then does the clock jump past the app's limit. Behind the app, WindowServer would reach its own limit. */
        std::atomic<bool> ws_ok{true}, ws_done{false};
        t.gpu().meanwhile = [&] {
            if (ws_done.exchange(false)) t.gpu().time.fetch_add(1000000000u);
        };
        std::thread bad_app([&] {
            const JobResult r = t.b.run(Kind::Endless, 1000000000u);
            if (r != JobResult::TimedOut) ws_ok = false;
        });
        while (t.gpu().starts < 2)
            std::this_thread::yield();
        for (int i = 0; i < 8; ++i) {
            if (t.a.run(Kind::Good, 100000000u) != JobResult::Done) ws_ok = false;
        }
        ws_done = true;
        bad_app.join();
        CHECK(ws_ok.load());
        CHECK(!t.sched.lost() && t.gpu().resets == 0);
    }
    {
        Bench<3> t("live CS_TILER_OOM growth & invalid OOM containment");
        CHECK(t.a.run(Kind::TilerOomValid) == JobResult::Done);
        CHECK(t.gpu().ooms == 1 && !t.sched.lost());
        CHECK(t.b.run(Kind::TilerOomInvalid) == JobResult::Faulted);
        CHECK(t.gpu().ooms == 2 && !t.sched.lost());
        CHECK(t.a.run(Kind::Good) == JobResult::Done);
    }
    {
        Bench<2> t("CSG suspend/resume preserves CS0 state across slot eviction");
        /* a (prio 1) and b (prio 0) occupy both slots; mark b's CS0 state (simulating HEAP_SET). */
        CHECK(t.a.run(Kind::Good) == JobResult::Done);
        CHECK(t.b.run(Kind::Good) == JobResult::Done);
        t.gpu().active_cs_state[1] = 0xBEEF1234ULL;
        /* c arrives -> evicts b via CSG SUSPEND (NOT Terminate!). */
        CHECK(t.c.run(Kind::Good) == JobResult::Done);
        CHECK(t.gpu().suspends == 1 && t.gpu().ends == 0);
        CHECK(t.gpu().suspended_cs_state[t.b.id] == 0xBEEF1234ULL);
        /* b returns -> evicts c via SUSPEND and resumes b with its CS0 state intact! */
        CHECK(t.b.run(Kind::Good) == JobResult::Done);
        CHECK(t.gpu().resumes == 1 && t.gpu().active_cs_state[1] == 0xBEEF1234ULL);
        /* Closing suspended c drops its saved suspend state cleanly. */
        CHECK(t.c.close());
        CHECK(t.gpu().suspended_cs_state.count(t.c.id) == 0u);
        /* Fault on b uses Terminate (NOT Suspend) so next b submit starts fresh. */
        CHECK(t.b.run(Kind::Faulty) == JobResult::Faulted);
        CHECK(t.gpu().suspended_cs_state.count(t.b.id) == 0u);
        const int resumes_before = t.gpu().resumes;
        CHECK(t.b.run(Kind::Good) == JobResult::Done);
        CHECK(t.gpu().resumes == resumes_before);
    }
}

void level2_gpu_reset_and_quarantine() {
    {
        Bench<1> t("live detach failure resolved after termination");
        t.gpu().fail_live_detach = true;
        CHECK(t.a.run(Kind::PageFaulty) == JobResult::Faulted);
        CHECK(t.gpu().unloads_before_end == 1 && !t.gpu().resets && t.a.close());
    }
    {
        Bench<1> t("detaching a faulted AS does not release a running group");
        t.gpu().never_ends = t.gpu().reset_fails = true;
        CHECK(t.a.run(Kind::PageFaulty) == JobResult::Faulted);
        CHECK(t.sched.lost() && !t.a.close());
    }
    {
        Bench<1> t("unconfirmed terminate and reset keep the client wired");
        CHECK(t.a.run(Kind::Good) == JobResult::Done);
        t.gpu().never_ends = true;
        t.gpu().reset_fails = true;
        CHECK(!t.a.close());
        CHECK(t.sched.lost() && !t.a.close());
    }
    {
        Bench<1> t("start ACK timeout still requires termination");
        t.gpu().never_starts = true;
        t.gpu().never_ends = true;
        t.gpu().reset_fails = true;
        CHECK(t.a.run(Kind::Good) == JobResult::Refused);
        CHECK(!t.a.close());
    }
    {
        Bench<1> t("OOM at deadline must not restart the job");
        CHECK(t.a.run(Kind::TilerOomValid, 40) == JobResult::TimedOut && t.gpu().ooms == 0);
    }
    {
        Bench<3> t("Level-2 GPU reset recovers stuck CSG and restores service");
        CHECK(t.a.run(Kind::Good) == JobResult::Done);
        t.gpu().never_ends = true;
        CHECK(t.b.run(Kind::Endless, 400u) == JobResult::TimedOut);
        /* Containment failed -> Level-2 reset succeeded -> GPU back online! */
        CHECK(t.sched.reset_count() == 1u && !t.sched.lost());
        CHECK(t.a.run(Kind::Good) == JobResult::StateLost); /* a was idle, only this tells it */
        CHECK(t.a.run(Kind::Good) == JobResult::Done);
        CHECK(t.b.run(Kind::Good) == JobResult::Done); /* b had its error */
    }
    {
        Bench<3> t("Level-2 GPU reset on GpuFault");
        CHECK(t.a.run(Kind::GpuFaulty) == JobResult::Faulted);
        CHECK(t.sched.reset_count() == 1u && !t.sched.lost());
        CHECK(t.b.run(Kind::Good) == JobResult::Done);
    }
    {
        /* A GPU fault is global: every client that waits sees the same one. Hold both until both have seen it. */
        Bench<3> t("one GpuFault seen by two clients resets the GPU once");
        std::atomic<int> seen{0};
        t.gpu().on_report = [&] {
            seen.fetch_add(1);
            while (seen.load() < 2)
                std::this_thread::yield();
        };
        JobResult rb = JobResult::Done;
        std::thread other([&] { rb = t.b.run(Kind::GpuFaulty, 1000000u); });
        const JobResult ra = t.a.run(Kind::GpuFaulty, 1000000u);
        other.join();
        CHECK((ra == JobResult::Faulted && rb == JobResult::Reset) ||
              (ra == JobResult::Reset && rb == JobResult::Faulted));
        CHECK(t.sched.reset_count() == 1u && !t.sched.lost());
        CHECK(t.a.run(Kind::Good) == JobResult::Done && t.b.run(Kind::Good) == JobResult::Done);
    }
    {
        Bench<2> t("failed Level-2 reset latches lost() and quarantines loaded AS memory");
        t.gpu().never_ends = true;
        t.gpu().never_unloads = true;
        t.gpu().reset_fails = true;
        CHECK(t.a.run(Kind::Endless, 400u) == JobResult::TimedOut);
        CHECK(t.sched.lost());
        CHECK(t.b.run(Kind::Good) == JobResult::Refused);
        CHECK(!t.a.close()); /* a's AS never unloaded and reset failed -> quarantined! */
        CHECK(t.b.free(0x40000000u) && t.b.close()); /* b was never loaded -> safe to free */
    }
    {
        Bench<2> t("flush failure during revoke quarantines page until next submit resets");
        CHECK(t.a.run(Kind::Good) == JobResult::Done);
        t.gpu().never_flushes = true;
        CHECK(!t.a.free(0x40000000u)); /* flush failed -> page NOT freed */
        CHECK(t.b.free(0x40000000u));  /* b not loaded -> safe */
        /* Next submit of a detects flush_failed -> escalates to Level-2 reset, which takes a's state. */
        CHECK(t.a.run(Kind::Good) == JobResult::StateLost);
        CHECK(t.a.run(Kind::Good) == JobResult::Done);
        CHECK(t.sched.reset_count() == 1u && !t.sched.lost());
    }
}

void concurrent_deadlines() {
    {
        Bench<2> t("a hung job keeps its deadline while two other jobs wait and finish");
        auto &m = t.gpu();
        unsigned waits = 0;
        unsigned wakes = 0;
        m.on_wake = [&](uint32_t) { ++wakes; };
        m.on_wait_step = [&](uint32_t s) {
            if (s == 1)
                ++waits;
            else {
                CHECK(t.b.run(Kind::Good) == JobResult::Done);
                CHECK(t.c.run(Kind::Good) == JobResult::Done);
            }
        };
        uint32_t elapsed = 0;
        CHECK(t.a.run(Kind::Endless, 140, &elapsed) == JobResult::TimedOut);
        CHECK(elapsed == 160 && waits == 4 && !wakes && !m.resets);
    }
    {
        Bench<2> t("both slots reach the deadline together");
        auto &m = t.gpu();
        std::atomic<unsigned> waiting{0};
        m.on_wait_step = [&](uint32_t) {
            if (++waiting == 2) m.time.fetch_add(1000);
            while (m.time < 1000)
                std::this_thread::yield();
        };
        JobResult other{};
        std::thread b([&] { other = t.b.run(Kind::Endless); });
        CHECK(t.a.run(Kind::Endless) == JobResult::TimedOut);
        b.join();
        CHECK(other == JobResult::TimedOut && m.ends == 2 && !m.resets);
    }
    for (bool shutdown : {false, true}) {
        Bench<2> t("GPU fault wakes a waiting job during reset or shutdown");
        auto &m = t.gpu();
        std::atomic<bool> waiting{false}, woke{false};
        m.on_wake = [&](uint32_t s) {
            if (!s) woke = true;
        };
        m.on_wait_step = [&](uint32_t s) {
            if (s) return;
            waiting = true;
            while (!woke)
                std::this_thread::yield();
            if (shutdown) {
                for (;;) {
                    std::lock_guard<std::mutex> lock(m.sched_mu);
                    if (m.stopping) break;
                }
            }
        };
        JobResult other{};
        std::thread a([&] { other = t.a.run(Kind::Endless); });
        while (!waiting)
            std::this_thread::yield();
        std::thread b([&] { CHECK(t.b.run(Kind::GpuFaulty) == JobResult::Faulted); });
        if (shutdown) {
            while (!woke)
                std::this_thread::yield();
            CHECK(t.sched.force_reset(true));
        }
        a.join();
        b.join();
        CHECK(other == JobResult::Reset && m.resets == 1 && !t.sched.lost());
        CHECK(t.c.run(Kind::Good) == (shutdown ? JobResult::Refused : JobResult::Done));
        if (shutdown) CHECK(!t.sched.force_reset());
        CHECK(m.resets == 1);
    }
    {
        Bench<1> t("a stopped timer still bounds slot acquisition");
        t.gpu().clock_stands = true;
        t.gpu().on_wait_step = [&](uint32_t) {
            uint32_t elapsed = 0;
            CHECK(t.b.run(Kind::Good, 40, &elapsed) == JobResult::TimedOut && elapsed == 40);
        };
        CHECK(t.a.run(Kind::Endless, 20) == JobResult::TimedOut);
    }
    {
        Bench<1> t("group preparation consumes the budget before submission");
        t.gpu().start_us = 100;
        uint32_t elapsed = 0;
        CHECK(t.a.run(Kind::Good, 100, &elapsed) == JobResult::TimedOut);
        CHECK(elapsed == 100 && t.gpu().fence_of.empty());
    }
    {
        Bench<1> t("a job that finished counts, also when that is seen after its limit");
        CHECK(t.a.run(Kind::Good, 50) == JobResult::Done);
    }
}

void lost_state() {
    {
        Bench<3> t("a full reset is reported once to each idle client, suspended or not");
        for (auto *client : {&t.a, &t.b, &t.c, &t.d})
            CHECK(client->run(Kind::Good) == JobResult::Done);
        CHECK(t.gpu().suspends == 1);
        CHECK(t.sched.force_reset());
        const int starts = t.gpu().starts;
        for (auto *client : {&t.a, &t.b, &t.c, &t.d})
            CHECK(client->run(Kind::Good) == JobResult::StateLost);
        CHECK(t.gpu().starts == starts); /* nothing ran */
        for (auto *client : {&t.a, &t.b, &t.c, &t.d})
            CHECK(client->run(Kind::Good) == JobResult::Done);
    }
    {
        Bench<1> t("a failed suspend is reported to the client that lost its registers, a good one isn't");
        CHECK(t.a.run(Kind::Good) == JobResult::Done && t.b.run(Kind::Good) == JobResult::Done);
        CHECK(t.a.run(Kind::Good) == JobResult::Done && t.gpu().resumes == 1);
        t.gpu().never_suspends = true;
        CHECK(t.b.run(Kind::Good) == JobResult::Done && t.gpu().resets == 0);
        CHECK(t.a.run(Kind::Good) == JobResult::StateLost && t.a.run(Kind::Good) == JobResult::Done);
        CHECK(t.b.run(Kind::Good) == JobResult::StateLost); /* and a's return took b's */
    }
    {
        Bench<2> t("a client that never ran, or whose last stream failed, has nothing to lose");
        CHECK(t.sched.force_reset() && t.a.run(Kind::Good) == JobResult::Done);
        CHECK(t.a.run(Kind::Faulty) == JobResult::Faulted && t.a.run(Kind::Good) == JobResult::Done);
        CHECK(t.a.run(Kind::GpuFaulty) == JobResult::Faulted && t.a.run(Kind::Good) == JobResult::Done);
    }
    {
        /* Each relax() is 20 us: the other job needs more than half a second for its heap. */
        Bench<2> t("a reset waits for a job that is getting memory");
        auto &m = t.gpu();
        std::atomic<unsigned> relaxed{0};
        std::atomic<bool> growing{false};
        m.on_relax = [&] { relaxed.fetch_add(1); };
        m.on_oom = [&] {
            growing = true;
            while (relaxed.load() < 100000)
                std::this_thread::yield();
        };
        JobResult grown = JobResult::Done;
        std::thread other([&] { grown = t.b.run(Kind::TilerOomValid, 1000000u); });
        while (!growing.load())
            std::this_thread::yield();
        CHECK(t.sched.force_reset() && !t.sched.lost());
        other.join();
        CHECK(grown == JobResult::Reset && t.b.run(Kind::Good) == JobResult::Done);
    }
}

struct MockHeapAlloc {
    struct ChunkMem {
        uint64_t gpu_va;
        void *kvaddr;
        void *backing;
    };
    uint32_t max_allocs = 100u;
    uint32_t allocs = 0u;
    uint32_t frees = 0u;
    uint32_t unmaps = 0u;
    bool revoke_ok = true;
    std::map<uint64_t, uint64_t> header_next;
    std::set<uint32_t> zeroed_ctxs;
    std::set<uint64_t> live_chunks;

    bool alloc_chunk(uint32_t chunk_size, uint64_t &io_va_cursor, ChunkMem &out) {
        if (allocs >= max_allocs) return false;
        const uint64_t span = static_cast<uint64_t>(chunk_size) + kHeapVaGuard;
        if (io_va_cursor + span > kHeapVaLimit) return false;
        out = {io_va_cursor, nullptr, nullptr};
        io_va_cursor += span;
        ++allocs;
        live_chunks.insert(out.gpu_va);
        return true;
    }
    void zero_and_link_header(const ChunkMem &cm, uint64_t next_encoded) {
        header_next[cm.gpu_va] = next_encoded;
    }
    void zero_heap_ctx(uint32_t slot) { zeroed_ctxs.insert(slot); }
    void unmap_chunk(const ChunkMem &, uint32_t) { ++unmaps; }
    void free_chunk(const ChunkMem &cm, uint32_t) {
        ++frees;
        live_chunks.erase(cm.gpu_va);
    }
    DeviceDone revoke_for_destroy() { return DeviceDone::when(revoke_ok); }
};

void tiler_heap_pool_tests() {
    g_case = "tiler heap pool";
    TilerHeapPool<MockHeapAlloc> pool{};
    MockHeapAlloc alloc{};
    HeapCreateOut out{};

    {
        TilerHeapPool<MockHeapAlloc> limited{};
        MockHeapAlloc chunks{};
        uint64_t grown = 1;
        CHECK(limited.create(chunks, 128u << 10, 1, 2, 0, out) == HeapCreateStatus::Ok);
        CHECK(limited.grow(chunks, out.heap_ctx_gpu_va, 1, 0, 0, grown) == HeapGrowStatus::Exhausted);
        CHECK(!grown && chunks.allocs == 1);
    }

    /* Reject invalid chunk sizes, alignments, and counts. */
    CHECK(pool.create(alloc, 64u * 1024u, 1u, 4u, 5u, out) == HeapCreateStatus::BadArg);
    CHECK(pool.create(alloc, 16u * 1024u * 1024u, 1u, 4u, 5u, out) == HeapCreateStatus::BadArg);
    CHECK(pool.create(alloc, 128u * 1024u + 4096u, 1u, 4u, 5u, out) == HeapCreateStatus::BadArg);
    CHECK(pool.create(alloc, 256u * 1024u, 0u, 4u, 5u, out) == HeapCreateStatus::BadArg);
    CHECK(pool.create(alloc, 256u * 1024u, 5u, 4u, 5u, out) == HeapCreateStatus::BadArg);
    CHECK(pool.create(alloc, 256u * 1024u, 1u, MALUM_MALI_HEAP_MAX_CHUNKS + 1u, 5u, out) ==
          HeapCreateStatus::BadArg);
    CHECK(alloc.allocs == 0u);

    /* Create heap with 2 initial chunks of 256 KiB (max 3, target_in_flight 2). */
    CHECK(pool.create(alloc, 256u * 1024u, 2u, 3u, 2u, out) == HeapCreateStatus::Ok);
    CHECK(out.handle == kHeapHandleBase && out.heap_ctx_gpu_va == kGpuHeapCtxVa);
    CHECK(alloc.allocs == 2u && alloc.zeroed_ctxs.count(0u) == 1u);
    CHECK(pool.chunk_count_for(out.handle) == 2u);
    /* Head chunk links to tail chunk with (tail_va & ~0xFFF) | (256K >> 12). */
    const uint64_t tail_va = kHeapVaBase;
    const uint64_t head_va = kHeapVaBase + 256u * 1024u + kHeapVaGuard;
    CHECK(out.first_chunk_gpu_va == head_va);
    CHECK(alloc.header_next[tail_va] == 0ULL);
    CHECK(alloc.header_next[head_va] == (tail_va | (256u * 1024u >> 12)));

    /* Grow via valid CS_TILER_OOM counters (frag_end <= vt_end < vt_start). */
    uint64_t grown = 0ULL;
    CHECK(pool.grow(alloc, out.heap_ctx_gpu_va, 2u, 1u, 0u, grown) == HeapGrowStatus::Grew);
    CHECK((grown & 0xFFFULL) == (256u * 1024u >> 12) && pool.chunk_count_for(out.handle) == 3u);

    /* Max chunks reached -> Exhausted (0, NOT Invalid!). */
    CHECK(pool.grow(alloc, out.heap_ctx_gpu_va, 2u, 1u, 0u, grown) == HeapGrowStatus::Exhausted &&
          grown == 0ULL);

    /* Invalid counters or invalid heap ctx -> Invalid. */
    CHECK(pool.grow(alloc, out.heap_ctx_gpu_va, 2u, 2u, 0u, grown) == HeapGrowStatus::Invalid);
    CHECK(pool.grow(alloc, out.heap_ctx_gpu_va, 3u, 1u, 2u, grown) == HeapGrowStatus::Invalid);
    CHECK(pool.grow(alloc, kGpuHeapCtxVa + 32u, 2u, 1u, 0u, grown) == HeapGrowStatus::Invalid);
    CHECK(pool.grow(alloc, kGpuHeapCtxVa + 64u, 2u, 1u, 0u, grown) == HeapGrowStatus::Invalid);

    /* Target in-flight limit check. */
    HeapCreateOut out2{};
    CHECK(pool.create(alloc, 128u * 1024u, 1u, 4u, 1u, out2) == HeapCreateStatus::Ok);
    CHECK(pool.grow(alloc, out2.heap_ctx_gpu_va, 3u, 2u, 0u, grown) == HeapGrowStatus::Exhausted &&
          grown == 0ULL);
    CHECK(pool.grow(alloc, out2.heap_ctx_gpu_va, 2u, 1u, 1u, grown) == HeapGrowStatus::Grew && grown != 0ULL);

    /* Rollback on mid-create allocation failure frees already-allocated chunks. */
    alloc.max_allocs = alloc.allocs + 1u;
    HeapCreateOut out_fail{};
    CHECK(pool.create(alloc, 128u * 1024u, 2u, 4u, 5u, out_fail) == HeapCreateStatus::NoMemory);
    CHECK(alloc.frees == 1u);

    /* Destroy with DeviceDone(false) quarantines chunks (does NOT free!). */
    alloc.revoke_ok = false;
    const uint32_t frees_before = alloc.frees;
    CHECK(pool.destroy(alloc, out2.handle));
    CHECK(alloc.frees == frees_before);

    /* Destroy with DeviceDone(true) frees all chunks cleanly. */
    alloc.revoke_ok = true;
    CHECK(pool.destroy(alloc, out.handle));
    CHECK(alloc.frees == frees_before + 3u && pool.active_heap_count() == 0u);
    alloc.max_allocs = 100;
    HeapCreateOut replacement{};
    CHECK(pool.create(alloc, 128u * 1024u, 1, 2, 1, replacement) == HeapCreateStatus::Ok);
    CHECK(replacement.handle != out.handle && !pool.destroy(alloc, out.handle));
    pool.destroy_all(alloc, DeviceDone::when(true));
    CHECK(alloc.live_chunks.empty());

    /* The addresses start again once no heap is left: 4,000 times five 2 MiB chunks are more than the whole range. */
    TilerHeapPool<MockHeapAlloc> again{};
    MockHeapAlloc many{};
    many.max_allocs = ~0u;
    for (unsigned i = 0u; i < 4000u; ++i) {
        CHECK(again.create(many, 2u << 20, 5u, 5u, 5u, out) == HeapCreateStatus::Ok);
        CHECK(again.destroy(many, out.handle));
    }
    CHECK(many.live_chunks.empty());
}

void words() {
    g_case = "words";
    const uint32_t cs = kCsStateStart | kCsIdleSyncWait | kCsIdleEmpty | kCsExtractEvent;
    CHECK(make_cs_start_req(0u) == cs);
    CHECK(make_csg_start_req(0u) == (kCsgStateStart | kCsgEndpointConfig));
    for (const uint32_t ack : {kCsFault, kCsFatal, kCsFault | kCsFatal | kCsStateStart, kCsTilerOom}) {
        CHECK(!cs_fault_pending(make_cs_start_req(ack), ack));
        CHECK(((make_cs_start_req(ack) ^ ack) & kCsEventMask) == 0u);
        CHECK((make_cs_start_req(ack) & ~kCsEventMask) == cs);
    }
    CHECK(cs_fault_pending(cs, cs | kCsFault) && cs_fault_pending(cs | kCsFatal, cs));
    CHECK(cs_tiler_oom_pending(cs, cs | kCsTilerOom) && !cs_fault_pending(cs, cs | kCsTilerOom));
    CHECK(csg_progress_timeout_pending(0u, kCsgProgressTimerEvent));
    CHECK(cs_call(92u, 94u) == ((32ULL << 56) | (92ULL << 40) | (94ULL << 32)));
    CHECK(cs_error_barrier() == (47ULL << 56));
    CHECK(cs_sync_add64(0u, 0u, 94u, 92u, 0u, true) ==
          ((51ULL << 56) | (92ULL << 40) | (94ULL << 32) | 1ULL));
    constexpr auto tail = cs_job_epilogue(92, 94);
    CHECK(kEpilogueWords == 10 && tail.words[3] == cs_wait(2) && tail.words[4] == 0x2200000000000000ULL);
    CHECK(tail.words[8] == cs_sync_add64(0, 0, 94, 92, 0, true) && tail.words[9] == cs_error_barrier());
    CHECK(cs_padded_bytes(kCallPrefixWords) == 128 && cs_padded_bytes(7) == 192 &&
          cs_padded_bytes(256) == 2176);
    CHECK(ring_has_room(4096, 192, cs_padded_bytes(7)) && !ring_has_room(4096, 128, cs_padded_bytes(7)));
    CHECK(ring_has_room(0u, 0u, kGpuCs0RingBytes) && !ring_has_room(0u, 0u, kGpuCs0RingBytes + 64u));
    CHECK(ring_has_room(8192u, 6144u, 2048u) && !ring_has_room(8192u, 6144u, 2112u));
    CHECK(!ring_has_room(64u, 128u, 64u));
}

} // namespace

int main() {
    single_slot_invariants();
    multi_slot_isolation_and_lru();
    level2_gpu_reset_and_quarantine();
    concurrent_deadlines();
    lost_state();
    tiler_heap_pool_tests();
    words();
    if (g_failures.load() != 0) return 1;
    std::puts("PASS rk3588 mali scheduler & tiler heap");
    return 0;
}
