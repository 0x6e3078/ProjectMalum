/* IONVRAMController with its bank in memory, like AppleVirtIONVRAM without the host device. nvram_persist.cpp
 * keeps a copy on the startup disk. See nvram_controller.hpp.
 * Ported from Pectin (github.com/Cosmo/pectin, 342ff47) by Cosmo. */
#include "nvram_controller.hpp"
#include "platform_helpers.hpp"
#include "nvram_persist.hpp"
#include "vma2_kpi.hpp"

namespace malum::nvram {
namespace {

static_assert(in_bank(0, 0x4000, 0x4000) && in_bank(0x3fff, 1, 0x4000));
static_assert(!in_bank(0, 0, 0x4000) && !in_bank(0x4000, 1, 0x4000) && !in_bank(1, ~0ull, 0x4000));

constexpr char kName[] = "MalumNVRAM";
constexpr uint32_t kObjectBytes = 512u;
constexpr uint32_t kFinishMs = 3000u; /* a save takes a few ms */

struct Controller {
    CustomMetaClass meta;
    IOLock *lock;
    uint8_t *bank;
    uint32_t bank_size;
    IOService *service;
};
Controller g_nv{};

IOReturn copy_range(uint64_t offset, uint8_t *buffer, uint64_t length, bool write) noexcept {
    if (!buffer || !in_bank(offset, length, g_nv.bank_size)) return kIOReturnBadArgument;
    platform::ScopedIoLock guard(g_nv.lock);
    uint8_t *at = g_nv.bank + offset;
    mem_copy(write ? at : buffer, write ? buffer : at, static_cast<size_t>(length));
    return kIOReturnSuccess;
}

IOReturn nv_read(void *, uint64_t offset, uint8_t *buffer, uint64_t length) noexcept {
    return copy_range(offset, buffer, length, false);
}
IOReturn nv_write(void *, uint64_t offset, uint8_t *buffer, uint64_t length) noexcept {
    return copy_range(offset, buffer, length, true);
}
/* Success even when nothing could be saved: the variables are still good in memory, and an error would make
 * IODTNVRAM serialize them again at every sync. The reason is logged and in MalumNVRAMStore. */
IOReturn nv_sync(void *) noexcept {
    platform::ScopedIoLock guard(g_nv.lock);
    save(g_nv.bank, g_nv.bank_size);
    return kIOReturnSuccess;
}
void nv_no_destroy(void *) noexcept {}
const OSMetaClass *nv_get_meta(const void *) noexcept {
    return g_nv.meta.as_meta();
}

/* malum_pack.py gives us the same bank as nvram-proxy-data, which macOS removes from /chosen after reading. */
bool load_bank() noexcept {
    auto *chosen = kpi_IOBSDRegistryEntryForDeviceTree("/chosen");
    if (!chosen) return false;
    OSObject *prop = kpi_IORegistryEntry_copyProperty(chosen, "malum-nvram-bank");
    kpi_OSObject_release(reinterpret_cast<const OSObject *>(chosen));
    if (!prop) return false;
    if (kpi_OSMetaClassBase_metaCast(prop, "OSData")) {
        const uint32_t size = kpi_OSData_getLength(prop);
        const void *bytes = kpi_OSData_getBytesNoCopy(prop);
        if (size && bytes && (g_nv.bank = static_cast<uint8_t *>(kpi_IOMallocData(size)))) {
            mem_copy(g_nv.bank, bytes, size);
            g_nv.bank_size = size;
        }
    }
    kpi_OSObject_release(prop);
    return g_nv.bank != nullptr;
}

IOService *attach_controller(IOService *provider) noexcept {
    void *mod = kpi_OSMetaClass_preModLoad("com.apple.driver.FairPlayIOKit");
    const bool ok = g_nv.meta.init(kName, &kpi_gMetaClass_IONVRAMController, kObjectBytes,
                                   [](const OSMetaClass *) noexcept -> OSObject * { return nullptr; });
    if (mod) kpi_OSMetaClass_postModLoad(mod);
    if (!ok) return nullptr;

    uint64_t *vptr = clone_vtable(kpi_vtable_IONVRAMController, kpi::kVtableSlotsIONVRAMController);
    void *obj = vptr ? kpi_IOMallocData(kObjectBytes) : nullptr;
    if (!obj) return nullptr;
    set_vslot(vptr, kpi::kSlotDtorD1, nv_no_destroy);
    set_vslot(vptr, kpi::kSlotDtorD0, nv_no_destroy);
    set_vslot(vptr, kpi::kSlotGetMetaClass, nv_get_meta);
    set_vslot(vptr, kpi::kSlotNvramSync, nv_sync);
    set_vslot(vptr, kpi::kSlotNvramRead, nv_read);
    set_vslot(vptr, kpi::kSlotNvramWrite, nv_write);

    mem_zero(obj, kObjectBytes);
    auto *svc = static_cast<IOService *>(obj);
    kpi_IONVRAMController_ctor(svc, g_nv.meta.as_meta());
    install_vptr(svc, vptr);
    kpi_OSMetaClass_instanceConstructed(g_nv.meta.as_meta());
    if (kpi_IOService_init(svc, nullptr) && kpi_IOService_attach(svc, provider)) return svc;
    kpi_IOFreeData(obj, kObjectBytes);
    return nullptr;
}

} // namespace

/* IONVRAMController::registerService hands the controller to IODTNVRAM and then publishes IONVRAM. */
bool register_controller() noexcept {
    if (g_nv.service) return true;
    int on = 1;
    kpi_PE_parse_boot_argn("malum_nvram", &on, sizeof(on));
    if (on == 0) return false;

    IOService *resources = kpi_IOService_getResourceService();
    IOService *svc = nullptr;
    if (resources && (g_nv.lock = kpi_IOLockAlloc()) && load_bank()) svc = attach_controller(resources);
    if (!svc) {
        klog("[MALUM-NVRAM] no controller (bank=%u bytes)\n", g_nv.bank_size);
        return false;
    }
    kpi_IORegistryEntry_setName(svc, kName, nullptr);
    kpi_IORegistryEntry_setPropStr(svc, "IOClass", kName);
    kpi_IOService_start(svc, resources);
    g_nv.service = svc;
    kpi_IONVRAMController_registerService(svc, 0u);
    klog("[MALUM-NVRAM] controller registered, %u byte bank in memory\n", g_nv.bank_size);
    return true;
}

void root_device_resolved(const char *root_name) noexcept {
    if (g_nv.service) attach_store(root_name, g_nv.service);
}

void save_again() noexcept {
    (void)nv_sync(nullptr);
}

/* On a thread of its own: a disk that no longer answers must not stop the shutdown. */
void quiesce() noexcept {
    static bool done;
    if (!g_nv.service) return;
    const auto finish = [](void *) noexcept {
        {
            platform::ScopedIoLock guard(g_nv.lock);
            finish_saving(g_nv.bank, g_nv.bank_size);
        }
        __atomic_store_n(&done, true, __ATOMIC_RELEASE);
        kpi_IOExitThread();
    };
    bool ok = kpi_IOCreateThread(finish, nullptr) != nullptr;
    for (uint32_t ms = 0; ok && !__atomic_load_n(&done, __ATOMIC_ACQUIRE); ms += 5u) {
        kpi_IOSleep(5u);
        ok = ms < kFinishMs;
    }
    if (!ok) klog("[MALUM-NVRAM] the save before the shutdown did not finish\n");
}

} // namespace malum::nvram
