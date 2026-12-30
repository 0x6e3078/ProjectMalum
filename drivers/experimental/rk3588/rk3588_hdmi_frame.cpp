/* SPDX-License-Identifier: MIT */
/* IOMFB frame info on frame start, using the 26B131 tag ABI in display_frame_info.hpp. */
#include "display_frame_info.hpp"
#include "display_hotplug.hpp"
#include "rk3588_iomfb.hpp"
#include "vma2_kpi.hpp"

namespace malum::rk3588_hdmi {
namespace hotplug = malum::display::hotplug;
namespace info = malum::display::frameinfo;
static IOLock *g_notify_lock;
static hotplug::NotifyTable<void> g_notify{};
bool init_notifications() noexcept {
    g_notify_lock = kpi_IOLockAlloc();
    return g_notify_lock != nullptr;
}

void notify_forget(void *uc) noexcept {
    if (!g_notify_lock) return;
    void *drop[hotplug::kNotifyTypes]{};
    uint32_t n = 0u;
    kpi_IOLockLock(g_notify_lock);
    g_notify.remove(uc, [&](void *p) {
        if (n < hotplug::kNotifyTypes) drop[n++] = p;
    });
    kpi_IOLockUnlock(g_notify_lock);
    for (uint32_t i = 0u; i < n; ++i)
        kpi_ipc_port_release_send(drop[i]);
}

IOReturn register_port(void *self, void *port, uint32_t type, bool closed) noexcept {
    if (!g_notify_lock) return kIOReturnNotReady;
    if (type != hotplug::kNotifyHotPlug && type != hotplug::kNotifyFrameInfo) return kIOReturnUnsupported;
    void *old = nullptr;
    kpi_IOLockLock(g_notify_lock);
    const IOReturn rc = g_notify.register_port_if_open(closed, self, type, port, [&](void *p) { old = p; });
    kpi_IOLockUnlock(g_notify_lock);
    if (old) kpi_ipc_port_release_send(old);
    return rc;
}

IOReturn frame_method(void *self, task_t task, uint32_t selector, IOExternalMethodArguments *a) noexcept {
    if (selector == 74) {
        const uint64_t tag = a->scalarInput && a->scalarInputCount ? a->scalarInput[0] : 0;
        if (tag >= info::kTags) return kIOReturnBadArgument;
        if (a->structureOutput && a->structureOutputSize) {
            if (a->structureOutputSize < sizeof(info::kTagNames[0])) return kIOReturnBadArgument;
            mem_zero(a->structureOutput, a->structureOutputSize);
            mem_copy(a->structureOutput, info::kTagNames[tag], sizeof(info::kTagNames[0]));
        }
        if (a->scalarOutput && a->scalarOutputCount >= 2) {
            a->scalarOutput[0] = info::kTags;
            a->scalarOutput[1] = 0;
            a->scalarOutputCount = 2;
        }
        return kIOReturnSuccess;
    }
    if (!a->scalarInput || a->scalarInputCount < (selector == 72 ? 3u : 2u)) return kIOReturnBadArgument;
    const auto *in = a->scalarInput;
    IOReturn rc = kIOReturnSuccess;
    kpi_IOLockLock(g_notify_lock);
    if (selector == 72) {
        if (in[2] != hotplug::kNotifyFrameInfo && in[2] != hotplug::kNotifyHotPlug)
            rc = kIOReturnUnsupported;
        else
            rc = g_notify.set_notify(self, in[0], in[1], static_cast<uint32_t>(in[2]),
                                     [&](void *port, uint64_t cb, uint64_t rf, uint64_t ref[8]) {
                                         kpi_IOUserClient_setAsyncReference64(ref, port, cb, rf, task);
                                     });
    } else if (in[0] == hotplug::kNotifyFrameInfo) {
        if (in[1] >= (1u << info::kTags))
            rc = kIOReturnBadArgument;
        else if (!g_notify.set_tags(self, static_cast<uint32_t>(in[1])))
            rc = kIOReturnNotReady;
    } else
        rc = kIOReturnUnsupported;
    kpi_IOLockUnlock(g_notify_lock);
    return rc;
}

// The CanDrop sends are nonblocking. The table lock pins the port through the send.
static void send_frame(const void *client, uint32_t id, uint64_t requested, uint64_t ticks) noexcept {
    g_notify.for_frame_info(0, client, [&](auto &entry) {
        auto &i = entry.info;
        if (ticks <= i.last) return;
        uint64_t args[info::kMaxArgs];
        const auto count = info::message(args, i.tags, id, ticks, i.last, requested);
        if (kpi_IOUserClient_sendAsyncResult64WithOptions(i.ref, kIOReturnSuccess, args, count, 1u) ==
            kIOReturnSuccess)
            i.last = ticks;
    });
}

void note_frame(void *client, uint32_t id, uint64_t requested, uint64_t ticks) noexcept {
    kpi_IOLockLock(g_notify_lock);
    send_frame(client, id, requested, ticks);
    kpi_IOLockUnlock(g_notify_lock);
}

void notify_connection(bool online) noexcept {
    kpi_IOLockLock(g_notify_lock);
    g_notify.for_each_hotplug([&](auto &entry) {
        uint64_t state = online;
        const auto rc =
            kpi_IOUserClient_sendAsyncResult64WithOptions(entry.hotplug_ref, kIOReturnSuccess, &state, 1, 1u);
        if (rc != kIOReturnSuccess) klog("[RK3588-HDMI] hotplug notification failed %x\n", unsigned(rc));
    });
    kpi_IOLockUnlock(g_notify_lock);
}
} // namespace malum::rk3588_hdmi
