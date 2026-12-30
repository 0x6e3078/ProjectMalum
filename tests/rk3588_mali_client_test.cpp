// SPDX-License-Identifier: MIT
#include "g610_client.hpp"
#include <cstdio>
#include <thread>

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
