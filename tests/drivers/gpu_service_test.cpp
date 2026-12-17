#include "v3d_service_class.hpp"
#include <initializer_list>
#include <cassert>
#include <cstdio>
#include <cstring>

using namespace ravyn;
using namespace ravyn::v3d_svc;

namespace {
enum class Fail { Table, Object, Initialize, Attach, Start, None };
Fail fail;
alignas(16) uint8_t object[512];
uint64_t methods[10], parent;
auto *provider = reinterpret_cast<IOService *>(&parent);
auto *client = reinterpret_cast<IOService *>(object);
unsigned constructed, initialized, attached, started, detached, released;
ServiceClass<sizeof object> service{};
}

extern "C" void *kpi_IOMallocData(size_t n) {
    if (n == sizeof methods) return fail == Fail::Table ? nullptr : methods;
    assert(n == sizeof object);
    memset(object, 0x66, n);
    return fail == Fail::Object ? nullptr : object;
}
extern "C" void kpi_IOUserClient_ctor(void *memory, const OSMetaClass *meta) {
    assert(memory == object && meta == service.type.as_meta());
    for (auto byte : object) assert(!byte);
    ++constructed;
}
extern "C" void kpi_OSMetaClass_instanceConstructed(const OSMetaClass *meta) {
    assert(meta == service.type.as_meta());
    uint64_t *table;
    memcpy(&table, object, sizeof table);
    assert(table == methods + 2 && table[3] == 71 && table[4] == 92);
}
extern "C" bool kpi_IOService_attach(IOService *node, IOService *parentNode) {
    assert(node == client && parentNode == provider && initialized == 1);
    ++attached;
    return fail != Fail::Attach;
}
extern "C" bool kpi_IOService_start(IOService *node, IOService *parentNode) {
    assert(node == client && parentNode == provider && attached == 1);
    ++started;
    return fail != Fail::Start;
}
extern "C" void kpi_IOService_detach(IOService *node, IOService *parentNode) {
    assert(node == client && parentNode == provider && started == 1 && !released);
    ++detached;
}
extern "C" void kpi_OSObject_release(const OSObject *node) {
    assert(node == reinterpret_cast<const OSObject *>(object));
    ++released;
}

int main() {
    const uint64_t base[10] = {0, 0, 0, 0, 0, 0, 92};
    auto configure = [](uint64_t *table) { table[3] = 71; };
    fail = Fail::Table;
    assert(!service.prepare(base, 8, configure) && !service.methods);
    fail = Fail::None;
    assert(service.prepare(base, 8, configure) && base[5] == 0);
    auto init = [](IOService *node) {
        assert(client == node && constructed == 1);
        ++initialized;
        return fail != Fail::Initialize;
    };
    assert(service.open(provider, nullptr, init) == kIOReturnBadArgument && !constructed);
    const Fail cases[] = {Fail::Object, Fail::Initialize, Fail::Attach, Fail::Start, Fail::None};
    for (auto failure : cases) {
        fail = failure;
        constructed = initialized = attached = started = detached = released = 0;
        auto *sentinel = reinterpret_cast<IOUserClient *>(provider);
        auto *reply = sentinel;
        const auto result = service.open(provider, &reply, init);
        assert(constructed == unsigned(fail != Fail::Object) && initialized == constructed);
        assert(attached == unsigned(fail >= Fail::Attach) && started == unsigned(fail >= Fail::Start));
        assert(detached == unsigned(fail == Fail::Start));
        if (fail == Fail::None) {
            assert(!released && result == kIOReturnSuccess && reply == reinterpret_cast<IOUserClient *>(client));
        } else {
            assert(released == constructed && reply == sentinel);
            assert(result == (fail == Fail::Object ? kIOReturnNoMemory : kIOReturnError));
        }
    }

    for (bool ok : {false, true}) {
        Publication entry{};
        unsigned calls = 0;
        auto build = [&] {
            assert(!entry.current());
            assert(!entry.install([&] { assert(false); return provider; }));
            ++calls;
            return ok ? provider : nullptr;
        };
        assert(entry.install(build) == ok && entry.install(build) == ok);
        assert(calls == 1 && entry.current() == (ok ? provider : nullptr));
    }
    puts("PASS GPU class construction, client release and one-time publication");
}
