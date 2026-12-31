// SPDX-License-Identifier: MIT
/* Native macOS IOHIDDevice subclass (`MalumRk3588USB2HIDDevice`) for RK3588 USB 2.0 OHCI.
 *
 * Publishes enumerated USB 2.0 keyboards, mice, and composite HID interfaces under
 * `MalumRk3588USB2Host` so stock Apple `AppleUserHIDEventDriver` feeds events to WindowServer.
 */

#include <stddef.h>
#include <stdint.h>

#include "rk3588_usb2_hid.hpp"

namespace malum::rk3588_usb2 {
namespace {

constexpr uint32_t kProvInstanceSz = 0x180u;
constexpr uint32_t kHidInstanceSz = 0x400u;
constexpr uint32_t kHidStateOff = 0x380u;

struct HidClassState {
    IOService *usb_provider;
    CustomMetaClass prov_meta;
    CustomMetaClass hid_meta;
    uint64_t *prov_vptr;
    uint64_t *hid_vptr;
    bool ready;
};

HidClassState *g_hid_cls = nullptr;

const OSMetaClass *usb2_prov_getMetaClass(const void *) noexcept {
    return g_hid_cls->prov_meta.as_meta();
}
const OSMetaClass *usb2_hid_getMetaClass(const void *) noexcept {
    return g_hid_cls->hid_meta.as_meta();
}
OSObject *alloc_null(const OSMetaClass *) noexcept {
    return nullptr;
}
void dtor_noop(void *) noexcept {}

inline HidSlot *hid_slot_of(const void *self) noexcept {
    return *reinterpret_cast<HidSlot *const *>(static_cast<const uint8_t *>(self) + kHidStateOff);
}

OSObject *hid_newTransportString(const void *) noexcept {
    return kpi_OSString_withCString("USB");
}
OSObject *hid_newManufacturerString(const void *) noexcept {
    return kpi_OSString_withCString("Project Malum RK3588 USB2");
}

OSObject *hid_newProductString(const void *self) noexcept {
    const HidSlot *h = hid_slot_of(self);
    if (!h) return kpi_OSString_withCString("RK3588 USB2 HID");
    if (h->proto == 1u) return kpi_OSString_withCString("RK3588 USB2 Keyboard");
    if (h->proto == 2u) return kpi_OSString_withCString("RK3588 USB2 Mouse");
    return kpi_OSString_withCString("RK3588 USB2 HID Device");
}

OSObject *hid_newVendorIDNumber(const void *self) noexcept {
    const HidSlot *h = hid_slot_of(self);
    return kpi_OSNumber_withNumber(h ? h->vid : 0x05ACu, 32u);
}

OSObject *hid_newProductIDNumber(const void *self) noexcept {
    const HidSlot *h = hid_slot_of(self);
    return kpi_OSNumber_withNumber(h ? h->pid : 0x024Fu, 32u);
}

OSObject *hid_newPrimaryUsagePageNumber(const void *) noexcept {
    return kpi_OSNumber_withNumber(0x01u /* Generic Desktop */, 32u);
}

OSObject *hid_newPrimaryUsageNumber(const void *self) noexcept {
    const HidSlot *h = hid_slot_of(self);
    const uint64_t usage = (h && h->proto == 2u) ? 0x02u /* Mouse */ : 0x06u /* Keyboard */;
    return kpi_OSNumber_withNumber(usage, 32u);
}

IOReturn hid_newReportDescriptor(const void *self, IOMemoryDescriptor **out_desc) noexcept {
    const HidSlot *h = hid_slot_of(self);
    if (!h || !out_desc || h->report_desc_len == 0u) return kIOReturnError;
    IOBufferMemoryDescriptor *bmd =
        kpi_IOBufferMemoryDescriptor_withOptions(kIODirectionInOut, h->report_desc_len, 1u);
    if (!bmd) return kIOReturnNoMemory;
    void *dst = kpi_IOBufferMemoryDescriptor_getBytesNoCopy(bmd);
    if (!dst) {
        kpi_OSObject_release(reinterpret_cast<const OSObject *>(bmd));
        return kIOReturnNoMemory;
    }
    mem_copy(dst, h->report_desc, h->report_desc_len);
    *out_desc = reinterpret_cast<IOMemoryDescriptor *>(bmd);
    return kIOReturnSuccess;
}

IOReturn hid_setReport(void *self, IOMemoryDescriptor *report, uint32_t type, uint32_t options) noexcept {
    HidSlot *h = hid_slot_of(self);
    if (!h || !h->active || !report) return kIOReturnBadArgument;
    if (type != 1u /* kIOHIDReportTypeOutput */) return kIOReturnUnsupported;
    const IOByteCount len = kpi_IOMemoryDescriptor_getLength(report);
    if (len == 0u || len > sizeof(h->out_report)) return kIOReturnBadArgument;
    h->out_len = static_cast<uint8_t>(kpi_IOMemoryDescriptor_readBytes(report, 0u, h->out_report, len));
    h->out_report_id = static_cast<uint8_t>(options & 0xFFu);
    __atomic_store_n(&h->out_pending, 1u, __ATOMIC_RELEASE);
    return kIOReturnSuccess;
}

struct IOHIDCompletion {
    void *target;
    void (*action)(void *target, void *parameter, IOReturn status, uint32_t buffer_size_remaining);
    void *parameter;
};

IOReturn hid_setReportAsync(void *self, IOMemoryDescriptor *report, uint32_t type, uint32_t options, uint32_t,
                            IOHIDCompletion *completion) noexcept {
    const IOReturn ret = hid_setReport(self, report, type, options);
    if (completion && completion->action) {
        completion->action(completion->target, completion->parameter, ret, 0u);
    }
    return ret;
}

bool ensure_hid_classes() noexcept {
    if (g_hid_cls && g_hid_cls->ready) return true;
    if (!g_hid_cls) {
        auto *st = static_cast<HidClassState *>(kpi_IOMallocData(sizeof(HidClassState)));
        if (!st) return false;
        mem_zero(st, sizeof(HidClassState));
        g_hid_cls = st;
    }
    IOService *resources = kpi_IOService_getResourceService();
    if (!resources) return false;

    void *mod = kpi_OSMetaClass_preModLoad("com.apple.driver.FairPlayIOKit");
    const bool ok1 = g_hid_cls->prov_meta.init("MalumRk3588USB2Host", &kpi_gMetaClass_IOService,
                                               kProvInstanceSz, alloc_null);
    const bool ok2 = g_hid_cls->hid_meta.init("MalumRk3588USB2HIDDevice", &kpi_gMetaClass_IOHIDDevice,
                                              kHidInstanceSz, alloc_null);
    if (mod) kpi_OSMetaClass_postModLoad(mod);
    if (!ok1 || !ok2) return false;

    g_hid_cls->prov_vptr = clone_vtable(kpi_vtable_IOService, kpi::kVtableSlotsIOService);
    g_hid_cls->hid_vptr = clone_vtable(kpi_vtable_IOHIDDevice, kpi::kVtableSlotsIOHIDDevice);
    void *prov_mem = kpi_IOMallocData(kProvInstanceSz);
    if (!g_hid_cls->prov_vptr || !g_hid_cls->hid_vptr || !prov_mem) {
        if (prov_mem) kpi_IOFreeData(prov_mem, kProvInstanceSz);
        return false;
    }

    mem_zero(prov_mem, kProvInstanceSz);
    set_vslot(g_hid_cls->prov_vptr, kpi::kSlotDtorD1, dtor_noop);
    set_vslot(g_hid_cls->prov_vptr, kpi::kSlotDtorD0, dtor_noop);
    set_vslot(g_hid_cls->prov_vptr, kpi::kSlotGetMetaClass, usb2_prov_getMetaClass);

    auto *prov = static_cast<IOService *>(prov_mem);
    kpi_IOService_ctor(prov, g_hid_cls->prov_meta.as_meta());
    install_vptr(prov, g_hid_cls->prov_vptr);
    kpi_OSMetaClass_instanceConstructed(g_hid_cls->prov_meta.as_meta());
    if (!kpi_IOService_init(prov, nullptr)) {
        kpi_IOFreeData(prov_mem, kProvInstanceSz);
        return false;
    }
    kpi_IORegistryEntry_setName(prov, "MalumRk3588USB2Host", nullptr);
    kpi_IORegistryEntry_setPropStr(prov, "IOClass", "MalumRk3588USB2Host");
    if (!kpi_IOService_attach(prov, resources)) {
        kpi_IOFreeData(prov_mem, kProvInstanceSz);
        return false;
    }
    kpi_IOService_start(prov, resources);
    kpi_IOService_registerService(prov, 0u);
    g_hid_cls->usb_provider = prov;

    set_vslot(g_hid_cls->hid_vptr, kpi::kSlotDtorD1, dtor_noop);
    set_vslot(g_hid_cls->hid_vptr, kpi::kSlotDtorD0, dtor_noop);
    set_vslot(g_hid_cls->hid_vptr, kpi::kSlotGetMetaClass, usb2_hid_getMetaClass);
    set_vslot(g_hid_cls->hid_vptr, kpi::kSlotHidNewTransportString, hid_newTransportString);
    set_vslot(g_hid_cls->hid_vptr, kpi::kSlotHidNewManufacturerString, hid_newManufacturerString);
    set_vslot(g_hid_cls->hid_vptr, kpi::kSlotHidNewProductString, hid_newProductString);
    set_vslot(g_hid_cls->hid_vptr, kpi::kSlotHidNewVendorIDNumber, hid_newVendorIDNumber);
    set_vslot(g_hid_cls->hid_vptr, kpi::kSlotHidNewProductIDNumber, hid_newProductIDNumber);
    set_vslot(g_hid_cls->hid_vptr, kpi::kSlotHidNewPrimaryUsageNumber, hid_newPrimaryUsageNumber);
    set_vslot(g_hid_cls->hid_vptr, kpi::kSlotHidNewPrimaryUsagePageNumber, hid_newPrimaryUsagePageNumber);
    set_vslot(g_hid_cls->hid_vptr, kpi::kSlotHidNewReportDescriptor, hid_newReportDescriptor);
    set_vslot(g_hid_cls->hid_vptr, kpi::kSlotHidSetReport, hid_setReport);
    set_vslot(g_hid_cls->hid_vptr, kpi::kSlotHidSetReportAsync, hid_setReportAsync);

    g_hid_cls->ready = true;
    return true;
}

} // namespace

bool publish_iohid_device(HidSlot &h) noexcept {
    if (!ensure_hid_classes() || !g_hid_cls->usb_provider) return false;
    void *obj = kpi_IOMallocData(kHidInstanceSz);
    if (!obj) return false;
    mem_zero(obj, kHidInstanceSz);
    *reinterpret_cast<HidSlot **>(static_cast<uint8_t *>(obj) + kHidStateOff) = &h;

    kpi_IOHIDDevice_ctor(obj, g_hid_cls->hid_meta.as_meta());
    install_vptr(obj, g_hid_cls->hid_vptr);
    kpi_OSMetaClass_instanceConstructed(g_hid_cls->hid_meta.as_meta());
    if (!kpi_IOHIDDevice_init(obj, nullptr)) {
        kpi_IOFreeData(obj, kHidInstanceSz);
        return false;
    }

    auto *svc = static_cast<IOService *>(obj);
    const char *name =
        h.proto == 2u ? "MalumUSB2Mouse" : (h.proto == 1u ? "MalumUSB2Keyboard" : "MalumUSB2HID");
    kpi_IORegistryEntry_setName(svc, name, nullptr);
    kpi_IORegistryEntry_setPropStr(svc, "IOClass", "MalumRk3588USB2HIDDevice");
    kpi_IORegistryEntry_setPropStr(svc, "Transport", "USB");
    kpi_IORegistryEntry_setPropU64(svc, "VendorID", h.vid, 32u);
    kpi_IORegistryEntry_setPropU64(svc, "ProductID", h.pid, 32u);
    kpi_IORegistryEntry_setPropU64(svc, "PrimaryUsagePage", 0x01u, 32u);
    kpi_IORegistryEntry_setPropU64(svc, "PrimaryUsage", h.proto == 2u ? 0x02u : 0x06u, 32u);
    kpi_IORegistryEntry_setPropStr(svc, "HIDDefaultBehavior", "");
    if (!kpi_IOService_attach(svc, g_hid_cls->usb_provider)) {
        kpi_IOFreeData(obj, kHidInstanceSz);
        return false;
    }
    if (!kpi_IOHIDDevice_start(obj, g_hid_cls->usb_provider)) {
        kpi_IOService_terminate(svc, 0u);
        return false;
    }
    kpi_IOService_registerService(svc, 0u);
    h.iohid_obj = obj;
    klog("[RK3588-USB2] OHCI%u addr=%u if#%u: published IOHIDDevice (%s vid=%#06x pid=%#06x mps=%u "
         "repDesc=%uB)\n",
         h.hc_idx, h.dev_addr, h.if_num, h.proto == 2u ? "Mouse" : (h.proto == 1u ? "Keyboard" : "HID"),
         h.vid, h.pid, h.ep_mps, h.report_desc_len);
    return true;
}

void terminate_iohid_device(HidSlot &h) noexcept {
    if (h.iohid_obj) {
        kpi_IOService_terminate(static_cast<IOService *>(h.iohid_obj), 0u);
        h.iohid_obj = nullptr;
    }
    if (h.report_bmd) {
        kpi_OSObject_release(reinterpret_cast<const OSObject *>(h.report_bmd));
        h.report_bmd = nullptr;
        h.report_kbuf = nullptr;
    }
}

} // namespace malum::rk3588_usb2
