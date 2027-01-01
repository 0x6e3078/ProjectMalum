// SPDX-License-Identifier: MIT
#include "g610_client.hpp"
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <thread>
#include <vector>

using namespace malum::g610;

struct Args {
    unsigned asyncWakePort{}, asyncReferenceCount{};
    void *structureInputDescriptor{}, *structureOutputDescriptor{};
    unsigned scalarInputCount{}, scalarOutputCount{}, structureInputSize{}, structureOutputSize{};
    uint64_t *scalarInput{};
    void *scalarOutput{}, *structureInput{}, *structureOutput{};
};

#define CHECK(test)                                                                                          \
    do {                                                                                                     \
        if (!(test)) {                                                                                       \
            std::fprintf(stderr, "%d: %s\n", __LINE__, #test);                                               \
            return 1;                                                                                        \
        }                                                                                                    \
    } while (0)

static std::mutex real;
static std::condition_variable woken;
struct TestLock {
    void lock() { real.lock(); }
    void unlock() { real.unlock(); }
    void sleep(void *) {
        std::unique_lock<std::mutex> own(real, std::adopt_lock);
        // Long enough that a wakeup that is forgotten fails the test.
        if (woken.wait_for(own, std::chrono::seconds(4)) == std::cv_status::timeout) std::abort();
        own.release();
    }
    void wake(void *) { woken.notify_all(); }
};

int main() {
    CHECK(plane_rights(88, "WindowServer") && plane_rights(0, "WindowServer"));
    CHECK(!plane_rights(501, "WindowServer") && !plane_rights(88, "WindowServerX"));
    CHECK(!plane_rights(0, "root") && !plane_rights(88, "Window") && !plane_rights(88, nullptr));
    CHECK(only_waits(MALUM_MALI_WAIT_SWAP) && !only_waits(MALUM_MALI_ACQUIRE_SCANOUT) &&
          !only_waits(MALUM_MALI_FINISH_SCANOUT));
    int task{}, other{};
    Access a{&task, Access::Idle};
    CHECK(!a.enter(nullptr) && !a.enter(&other) && a.enter(&task));
    a.leave();
    CHECK(a.enter(&task));
    CHECK(a.open(&task) && !a.open(&other) && !a.open(nullptr)); // beside the one that is in
    CHECK(only_waits(MALUM_MALI_SURFACE_WAIT) && !only_waits(MALUM_MALI_SUBMIT_STREAM) &&
          !only_waits(MALUM_MALI_BO_FREE));
    bool acquired{};
    std::thread closing([&] {
        acquired = a.enter(&task);
        a.close();
    });
    closing.join();
    CHECK(!a.open(&task));
    a.leave();
    CHECK(!acquired && !a.enter(&task));

    // Four threads, one inside at a time, and nobody is refused.
    {
        Access gate{&task, Access::Idle};
        unsigned waiting{}, inside{}, calls{};
        bool alone = true;
        std::vector<std::thread> threads;
        for (int t = 0; t < 4; ++t)
            threads.emplace_back([&] {
                for (int i = 0; i < 2000; ++i) {
                    if (!enter(gate, waiting, &task, TestLock{})) return;
                    alone &= ++inside == 1;
                    ++calls;
                    --inside;
                    gate.leave();
                    wake(waiting, TestLock{});
                }
            });
        for (auto &t : threads)
            t.join();
        CHECK(alone && calls == 8000 && !waiting);
        // close() ends the wait of a call that hasn't come in.
        CHECK(enter(gate, waiting, &task, TestLock{}));
        bool in = true;
        std::thread late([&] { in = enter(gate, waiting, &task, TestLock{}); });
        while (!__atomic_load_n(&waiting, __ATOMIC_SEQ_CST))
            std::this_thread::yield();
        gate.close();
        wake(waiting, TestLock{});
        late.join();
        CHECK(!in && !enter(gate, waiting, &other, TestLock{}));
    }
    CHECK(runs_beside(MALUM_MALI_SUBMIT_STREAM) && !runs_beside(MALUM_MALI_VM_BIND));

    Args args{};
    uint64_t in[2]{1, MALUM_MALI_MAX_TIMEOUT_US}, reply[7]{};
    args.scalarInput = in;
    args.scalarOutput = reply;
    args.scalarInputCount = 2;
    args.scalarOutputCount = 2;
    CHECK(scanout_shape(MALUM_MALI_WAIT_SWAP, args));
    in[1] = 1ULL << 32;
    CHECK(!scanout_shape(MALUM_MALI_WAIT_SWAP, args));
    CHECK(scanout_shape(MALUM_MALI_FINISH_SCANOUT, args));
    in[0] = 0;
    CHECK(!scanout_shape(MALUM_MALI_FINISH_SCANOUT, args));
    args.scalarOutputCount = 7;
    CHECK(!scanout_shape(MALUM_MALI_ACQUIRE_SCANOUT, args));
    args.scalarInputCount = 1;
    CHECK(scanout_shape(MALUM_MALI_ACQUIRE_SCANOUT, args));
    args.scalarOutputCount = 6;
    CHECK(!scanout_shape(MALUM_MALI_ACQUIRE_SCANOUT, args));
    args.scalarOutputCount = 7;
    args.scalarInput = nullptr;
    CHECK(!scanout_shape(MALUM_MALI_ACQUIRE_SCANOUT, args));
    args = {};
    MalumMaliStreamSubmit stream{};
    uint64_t out[2]{};
    auto submit = [&] { return shape(args, 0, 2, sizeof(stream)); };
    CHECK(!submit());
    args.structureInputSize = sizeof(stream);
    args.structureInput = &stream;
    args.scalarOutputCount = 2;
    CHECK(!submit());
    args.scalarOutput = out;
    CHECK(submit());
    args.structureInputDescriptor = &stream;
    CHECK(!submit());
    args.structureInputDescriptor = nullptr;
    args.asyncWakePort = 1;
    CHECK(!submit());
    args.asyncWakePort = 0;
    --args.structureInputSize;
    CHECK(!submit());
    args = {};
    MalumMaliInfo info{};
    args.structureOutput = &info;
    args.structureOutputSize = sizeof(info);
    CHECK(shape(args, 0, 0, 0, sizeof(info)));
    CHECK(!shape(args, 0, 0, 0, sizeof(MalumMaliPanthorInfo)));
}
