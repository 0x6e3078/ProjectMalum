/* Ported from Pectin (github.com/Cosmo/pectin, 60541f9) by Cosmo; used with permission. */
/* Native AppleSMC (`MalumPi5SMC` / `MalumPi5SMCClient`) + Apple Silicon `IOHIDEventService`
 * thermal sensors (`MalumPi5ThermalSensor`) for Raspberry Pi 5 / Compute Module 5.
 *
 * Several compatibility keys share one source:
 *   - Tp01, Tp05, TC0P, TC0D and Tg0f share the SoC temperature (mailbox / watchdog cache).
 *   - NVMe SSD temperature: NVMe Admin Get Log Page SMART/Health (when PCIe1 NVMe is online).
 *   - VDD_CORE supplies voltage and current. All PMIC rails are published on MalumPi5Status.
 *   - F0Ac reports measured RPM; F0Mn/F0Mx report calibrated tach limits; F0Md/F0md/FS! /F0Tg
 *     accept manual RPM control with 85 C overtemp, stall, temp-fail, and OC non-stop safeguards.
 *
 * Compiled with `-mgeneral-regs-only`: IEEE-754 binary32 (`'flt '`) conversion uses pure 64-bit
 * integer arithmetic with zero FP/NEON instructions. All runtime metadata lives on the heap
 * (`kpi_IOMallocData`) to preserve `KEXT_RW_MAX` headroom.
 */

#include "smc_pi5.hpp"
#include "smc_keys.hpp"

#include <stddef.h>
#include <stdint.h>

#include "nvme_bcm2712.hpp"
#include "vc_mailbox.hpp"
#include "vma2_kpi.hpp"

namespace malum::smc {
namespace {

uint32_t read_soc_temp_millic() noexcept {
    uint32_t mc = 0u;
    if (mbox::latest_temperature_millic(&mc) && mc > 0u && mc < 125000u) return mc;
    if (mbox::get_temperature(&mc) && mc > 0u && mc < 125000u) return mc;
    return 0u;
}

void fill_key_value(const KeyDef &def, uint32_t key_count, const fan::Telemetry &ft,
                    SmcKeyData &out) noexcept {
    out.key_info.data_size = def.data_size;
    out.key_info.data_type = def.data_type;
    out.key_info.data_attributes = attributes(def.kind, ft);

    switch (def.kind) {
    case KeyKind::KeyCount:
        put_be32(out.bytes, key_count);
        break;
    case KeyKind::SocTempFlt:
        put_le32(out.bytes, u64_ratio_to_f32_bits(read_soc_temp_millic(), 1000ULL));
        break;
    case KeyKind::SocTempSp78:
        put_sp78_from_millic(out.bytes, read_soc_temp_millic());
        break;
    case KeyKind::NvmeTempFlt: {
        uint32_t mc = 0u;
        (void)nvme::read_temperature_millic(&mc);
        put_le32(out.bytes, u64_ratio_to_f32_bits(mc, 1000ULL));
        break;
    }
    case KeyKind::VddCoreVolt:
    case KeyKind::VddCoreCurr: {
        uint64_t uv = 0ULL;
        uint64_t ua = 0ULL;
        if (!mbox::latest_pmic(&uv, &ua)) {
            out.result = kSmcResultKeyNotFound;
            break;
        }
        const uint64_t reading = def.kind == KeyKind::VddCoreVolt ? uv : ua;
        put_le32(out.bytes, u64_ratio_to_f32_bits(reading, 1000000ULL));
        break;
    }
    case KeyKind::FanNum:
        out.bytes[0] = ft.active ? 1u : 0u;
        break;
    case KeyKind::FanActualRpm:
        put_le32(out.bytes, u64_ratio_to_f32_bits(ft.tach_rpm, 1ULL));
        break;
    case KeyKind::FanMinRpm:
        put_le32(out.bytes, u64_ratio_to_f32_bits(ft.min_rpm, 1ULL));
        break;
    case KeyKind::FanMaxRpm:
        put_le32(out.bytes, u64_ratio_to_f32_bits(ft.max_rpm, 1ULL));
        break;
    case KeyKind::FanTargetRpm:
        put_le32(out.bytes, u64_ratio_to_f32_bits(ft.requested_rpm, 1ULL));
        break;
    case KeyKind::FanModeUpper:
    case KeyKind::FanMode:
        out.bytes[0] = ft.manual ? 1u : 0u;
        break;
    case KeyKind::FanDesc:
        put_fan0_desc(out.bytes);
        break;
    case KeyKind::FanForceBits:
        put_be16(out.bytes, ft.manual ? 1u : 0u);
        break;
    case KeyKind::FanTestMode:
        out.bytes[0] = ft.test_mode ? 1u : 0u;
        break;
    }
}

/* =========================================================================
 * Runtime State (heap-allocated to keep static .bss = 8 bytes)
 * ========================================================================= */
inline constexpr uint32_t kUcInstanceSize = 0x200u;
inline constexpr uint32_t kHidPageAppleVendor = 0xFF00u;
inline constexpr uint32_t kHidUsageTempSensor = 0x0005u;
inline constexpr uint32_t kHidEventTypeTemp = 15u;
inline constexpr uint32_t kSensorSocDie = 0u;
inline constexpr uint32_t kSensorNvme = 1u;

using DtorFn = void (*)(void *);

struct State {
    CustomMetaClass smc_meta;
    CustomMetaClass uc_meta;
    CustomMetaClass hid_meta;
    uint64_t *smc_vptr;
    uint64_t *uc_vptr;
    uint64_t *hid_vptr;
    DtorFn uc_base_dtor;
    void *smc_svc;
    IOWorkLoop *hid_wl;
    uint32_t hid_extra_off;
    uint32_t hid_sensors_registered;
    bool started;
};

State *g = nullptr;

OSObject *no_factory(const OSMetaClass *) noexcept {
    return nullptr;
}
void dtor_noop(void *) noexcept {}
IOReturn smc_unsupported_stub(void *) noexcept {
    return kIOReturnUnsupported;
}

/* ---- MalumPi5SMCClient (IOUserClient) ---- */
const OSMetaClass *uc_getMetaClass(const void *) noexcept {
    return g->uc_meta.as_meta();
}

void uc_dtor_d1(void *self) noexcept {
    if (g && g->uc_base_dtor) g->uc_base_dtor(self);
}

void uc_dtor_d0(void *self) noexcept {
    uc_dtor_d1(self);
    kpi_IOFreeData(self, kUcInstanceSize);
}

IOReturn uc_clientClose(void *self) noexcept {
    kpi_IOService_terminate(static_cast<IOService *>(self), 0u);
    return kIOReturnSuccess;
}

IOReturn uc_externalMethod(void *, uint32_t selector, IOExternalMethodArguments *args,
                           IOExternalMethodDispatch *, OSObject *, void *) noexcept {
    if (!args) return kIOReturnBadArgument;
    if (selector == kSmcSelOpen || selector == kSmcSelClose) return kIOReturnSuccess;
    if (selector != kSmcSelYpc) return kIOReturnUnsupported;

    if (!args->structureInput || args->structureInputSize < sizeof(SmcKeyData) || !args->structureOutput ||
        args->structureOutputSize < sizeof(SmcKeyData)) {
        return kIOReturnBadArgument;
    }

    SmcKeyData in{};
    SmcKeyData out{};
    mem_copy(&in, args->structureInput, sizeof(in));

    fan::Telemetry ft{};
    fan::query_telemetry(ft);
    const bool has_nvme = nvme::is_online();
    const uint32_t nkeys = active_key_count(has_nvme, ft);

    switch (in.data8) {
    case kSmcCmdGetKeyFromIndex: {
        const KeyDef *def = find_key_by_index(in.data32, has_nvme, ft);
        if (!def) {
            out.result = kSmcResultIndexPastEnd;
        } else {
            out.key = def->key;
            out.result = kSmcResultSuccess;
        }
        break;
    }
    case kSmcCmdGetKeyInfo: {
        const KeyDef *def = find_key_by_code(in.key, has_nvme, ft);
        if (!def) {
            out.result = kSmcResultKeyNotFound;
        } else {
            out.key = def->key;
            out.key_info.data_size = def->data_size;
            out.key_info.data_type = def->data_type;
            out.key_info.data_attributes = attributes(def->kind, ft);
            out.result = kSmcResultSuccess;
        }
        break;
    }
    case kSmcCmdReadKey: {
        const KeyDef *def = find_key_by_code(in.key, has_nvme, ft);
        if (!def) {
            out.result = kSmcResultKeyNotFound;
        } else {
            out.key = def->key;
            out.result = kSmcResultSuccess;
            fill_key_value(*def, nkeys, ft, out);
        }
        break;
    }
    case kSmcCmdWriteKey: {
        const WriteOutcome w = decode_write(in, has_nvme, ft);
        out.result = w.result;
        if (w.result == kSmcResultSuccess) {
            bool ok = false;
            switch (w.action) {
            case WriteAction::SetManual:
                ok = fan::set_manual_mode(w.value != 0u);
                break;
            case WriteAction::SetTargetRpm:
                ok = fan::set_target_rpm(w.value);
                break;
            case WriteAction::SetTestMode:
                ok = fan::set_test_mode(w.value != 0u);
                break;
            case WriteAction::None:
                break;
            }
            if (ok)
                out.key = in.key;
            else
                out.result = kSmcResultNotWritable;
        }
        break;
    }
    default:
        out.result = kSmcResultKeyNotFound;
        break;
    }

    mem_copy(args->structureOutput, &out, sizeof(out));
    args->structureOutputSize = sizeof(out);
    return kIOReturnSuccess;
}

/* ---- MalumPi5SMC (AppleSMC subclass) ---- */
const OSMetaClass *smc_getMetaClass(const void *) noexcept {
    return g->smc_meta.as_meta();
}

/* Block stock AppleSMC* kernel driver personalities from attaching while allowing
 * userspace IOServiceMatching("AppleSMC") queries to match cleanly. */
bool smc_matchPropertyTableScore(void *, OSDictionary *, int32_t *) noexcept {
    return false;
}

bool smc_matchPropertyTable(void *, OSDictionary *table) noexcept {
    if (!table) return true;
    const auto *dict = reinterpret_cast<const OSObject *>(table);
    if (kpi_OSDictionary_getObject(dict, "CFBundleIdentifier") != nullptr ||
        kpi_OSDictionary_getObject(dict, "IOClass") != nullptr) {
        return false;
    }
    return true;
}

IOReturn smc_newUserClient5(void *self, task_t owning_task, void *security_id, uint32_t type,
                            OSDictionary *properties, IOUserClient **handler) noexcept {
    if (!handler || !g || !g->uc_vptr) return kIOReturnBadArgument;
    void *mem = kpi_IOMallocData(kUcInstanceSize);
    if (!mem) return kIOReturnNoMemory;
    mem_zero(mem, kUcInstanceSize);

    kpi_IOUserClient_ctor(mem, g->uc_meta.as_meta());
    install_vptr(mem, g->uc_vptr);
    kpi_OSMetaClass_instanceConstructed(g->uc_meta.as_meta());

    auto *uc_svc = static_cast<IOService *>(mem);
    if (!kpi_IOUserClient_initWithTask4(mem, owning_task, security_id, type, properties) ||
        !kpi_IOService_attach(uc_svc, static_cast<IOService *>(self)) ||
        !kpi_IOService_start(uc_svc, static_cast<IOService *>(self))) {
        kpi_OSObject_release(reinterpret_cast<const OSObject *>(mem));
        return kIOReturnError;
    }
    *handler = static_cast<IOUserClient *>(mem);
    return kIOReturnSuccess;
}

IOReturn smc_newUserClient4(void *self, task_t owning_task, void *security_id, uint32_t type,
                            IOUserClient **handler) noexcept {
    return smc_newUserClient5(self, owning_task, security_id, type, nullptr, handler);
}

bool start_smc_service(IOService *resources) noexcept {
    const int smc_krc = kpi_OSKextLoadKextWithIdentifier("com.apple.driver.AppleSMC");
    const bool has_smc_base =
        (smc_krc == 0) && (*reinterpret_cast<const volatile uint64_t *>(&kpi_gMetaClass_AppleSMC) != 0ULL);
    uint32_t svc_size = 0x300u;
    if (has_smc_base) {
        const uint32_t base_sz = kpi_OSMetaClass_getClassSize(&kpi_gMetaClass_AppleSMC);
        if (base_sz > svc_size && base_sz <= 0x2000u) svc_size = (base_sz + 15u) & ~15u;
    }

    const OSMetaClass *super_mc = has_smc_base ? &kpi_gMetaClass_AppleSMC : &kpi_gMetaClass_IOService;
    void *mod = kpi_OSMetaClass_preModLoad("com.apple.driver.FairPlayIOKit");
    const bool ok_meta =
        g->uc_meta.init("MalumPi5SMCClient", &kpi_gMetaClass_IOUserClient, kUcInstanceSize, no_factory) &&
        g->smc_meta.init("MalumPi5SMC", super_mc, svc_size, no_factory);
    if (mod) kpi_OSMetaClass_postModLoad(mod);
    if (!ok_meta) {
        klog("[MALUM-SMC] OSMetaClass init failed\n");
        return false;
    }

    g->uc_vptr = clone_vtable(kpi_vtable_IOUserClient, kpi::kVtableSlotsIOUserClient);
    const uint32_t smc_slots = (kpi::kVtableSlotsAppleSMC > kpi::kVtableSlotsIOService)
                                   ? kpi::kVtableSlotsAppleSMC
                                   : kpi::kVtableSlotsIOService;
    auto *raw_vt = static_cast<uint64_t *>(kpi_IOMallocData((smc_slots + 2u) * sizeof(uint64_t)));
    g->smc_svc = kpi_IOMallocData(svc_size);
    if (!g->uc_vptr || !raw_vt || !g->smc_svc) return false;

    /* Copy IOService vtable and pad AppleSMC-specific slots with safe kIOReturnUnsupported stubs. */
    for (uint32_t i = 0u; i < kpi::kVtableSlotsIOService + 2u; ++i)
        raw_vt[i] = kpi_vtable_IOService[i];
    for (uint32_t i = kpi::kVtableSlotsIOService + 2u; i < smc_slots + 2u; ++i) {
        raw_vt[i] = reinterpret_cast<uint64_t>(smc_unsupported_stub);
    }
    g->smc_vptr = raw_vt + 2;

    g->uc_base_dtor = reinterpret_cast<DtorFn>(g->uc_vptr[kpi::kSlotDtorD1]);
    set_vslot(g->uc_vptr, kpi::kSlotDtorD1, uc_dtor_d1);
    set_vslot(g->uc_vptr, kpi::kSlotDtorD0, uc_dtor_d0);
    set_vslot(g->uc_vptr, kpi::kSlotGetMetaClass, uc_getMetaClass);
    set_vslot(g->uc_vptr, kpi::kSlotUCClientClose, uc_clientClose);
    set_vslot(g->uc_vptr, kpi::kSlotUCExternalMethod, uc_externalMethod);

    set_vslot(g->smc_vptr, kpi::kSlotDtorD1, dtor_noop);
    set_vslot(g->smc_vptr, kpi::kSlotDtorD0, dtor_noop);
    set_vslot(g->smc_vptr, kpi::kSlotGetMetaClass, smc_getMetaClass);
    set_vslot(g->smc_vptr, kpi::kSlotMatchPropertyTableScore, smc_matchPropertyTableScore);
    set_vslot(g->smc_vptr, kpi::kSlotMatchPropertyTable, smc_matchPropertyTable);
    set_vslot(g->smc_vptr, kpi::kSlotNewUserClient5, smc_newUserClient5);
    set_vslot(g->smc_vptr, kpi::kSlotNewUserClient4, smc_newUserClient4);

    mem_zero(g->smc_svc, svc_size);
    auto *svc = static_cast<IOService *>(g->smc_svc);
    kpi_IOService_ctor(svc, g->smc_meta.as_meta());
    install_vptr(svc, g->smc_vptr);
    kpi_OSMetaClass_instanceConstructed(g->smc_meta.as_meta());
    if (!kpi_IOService_init(svc, nullptr)) return false;

    kpi_IORegistryEntry_setName(svc, "AppleSMC", nullptr);
    kpi_IORegistryEntry_setPropStr(svc, "IOClass", "MalumPi5SMC");
    kpi_IORegistryEntry_setPropStr(svc, "IOUserClientClass", "MalumPi5SMCClient");
    kpi_IORegistryEntry_setPropStr(svc, "smc-version", "2.55f0");
    kpi_IORegistryEntry_setPropBool(svc, "Built-In", true);

    if (!kpi_IOService_attach(svc, resources)) return false;
    kpi_IOService_start(svc, resources);
    kpi_IOService_registerService(svc, 0u);
    fan::Telemetry ft{};
    fan::query_telemetry(ft);
    klog("[MALUM-SMC] Published AppleSMC (%s, %u keys, nvme=%u fan=%u)\n",
         has_smc_base ? "AppleSMC subclass" : "IOService fallback", active_key_count(nvme::is_online(), ft),
         nvme::is_online() ? 1u : 0u, ft.active ? 1u : 0u);
    return true;
}

/* ---- MalumPi5ThermalSensor (IOHIDEventService subclass, 0xFF00 / 0x0005) ---- */
const OSMetaClass *hid_getMetaClass(const void *) noexcept {
    return g->hid_meta.as_meta();
}
IOWorkLoop *hid_getWorkLoop(const void *) noexcept {
    return g->hid_wl;
}
uint32_t hid_getPrimaryUsagePage(void *) noexcept {
    return kHidPageAppleVendor;
}
uint32_t hid_getPrimaryUsage(void *) noexcept {
    return kHidUsageTempSensor;
}

bool hid_handleStart(void *self, IOService *provider) noexcept {
    return g && g->hid_wl && kpi_IOHIDEventService_handleStart(self, provider);
}

IOHIDEvent *hid_copyEvent(void *self, uint32_t type, IOHIDEvent *, uint32_t) noexcept {
    if (!g || !self || type != kHidEventTypeTemp) return nullptr;
    const uint32_t sensor_id =
        *reinterpret_cast<const uint32_t *>(static_cast<const uint8_t *>(self) + g->hid_extra_off);
    uint32_t mc = 0u;
    if (sensor_id == kSensorSocDie) {
        mc = read_soc_temp_millic();
    } else if (sensor_id == kSensorNvme) {
        if (!nvme::read_temperature_millic(&mc)) return nullptr;
    } else {
        return nullptr;
    }
    if (mc == 0u || mc >= 125000u) return nullptr;
    const int32_t level_q16 = static_cast<int32_t>((static_cast<uint64_t>(mc) << 16) / 1000ULL);
    return kpi_IOHIDEvent_temperatureEvent(kpi_mach_absolute_time(), level_q16, 0u);
}

bool register_hid_sensor(IOService *resources, uint32_t instance_size, uint32_t sensor_id,
                         const char *reg_name, const char *product_name, uint32_t location_id) noexcept {
    void *obj = kpi_IOMallocData(instance_size);
    if (!obj) return false;
    mem_zero(obj, instance_size);
    kpi_IOHIDEventService_ctor(obj, g->hid_meta.as_meta());
    install_vptr(obj, g->hid_vptr);
    kpi_OSMetaClass_instanceConstructed(g->hid_meta.as_meta());
    *reinterpret_cast<uint32_t *>(static_cast<uint8_t *>(obj) + g->hid_extra_off) = sensor_id;
    if (!kpi_IOHIDEventService_init(obj, nullptr)) return false;

    auto *svc = static_cast<IOService *>(obj);
    kpi_IORegistryEntry_setName(svc, reg_name, nullptr);
    kpi_IORegistryEntry_setPropStr(svc, "IOClass", "MalumPi5ThermalSensor");
    kpi_IORegistryEntry_setPropStr(svc, "Product", product_name);
    kpi_IORegistryEntry_setPropStr(svc, "Manufacturer", "Raspberry Pi");
    kpi_IORegistryEntry_setPropBool(svc, "Built-In", true);
    kpi_IORegistryEntry_setPropU64(svc, "LocationID", location_id, 32u);

    if (!kpi_IOService_attach(svc, resources) || !kpi_IOHIDEventService_start(svc, resources)) {
        klog("[MALUM-SMC] IOHIDEventService::start failed for %s\n", product_name);
        return false;
    }
    ++g->hid_sensors_registered;
    return true;
}

void start_hid_thermal_sensors(IOService *resources) noexcept {
    const int krc = kpi_OSKextLoadKextWithIdentifier("com.apple.iokit.IOHIDFamily");
    const uint32_t base = kpi_OSMetaClass_getClassSize(&kpi_gMetaClass_IOHIDEventService);
    if (krc != 0 || base == 0u || base > 0x400u) {
        klog("[MALUM-SMC] IOHIDFamily unavailable (rc=0x%x base=0x%x); skipping HID sensors\n", krc, base);
        return;
    }
    const uint32_t extra_off = (base + 15u) & ~15u;
    const uint32_t size = extra_off + 16u;
    void *mod = kpi_OSMetaClass_preModLoad("com.apple.iokit.IOHIDFamily");
    if (!mod) return;
    const bool meta_ok =
        g->hid_meta.init("MalumPi5ThermalSensor", &kpi_gMetaClass_IOHIDEventService, size, no_factory);
    const int post_rc = kpi_OSMetaClass_postModLoad(mod);
    if (!meta_ok || post_rc != 0) return;

    g->hid_vptr = clone_vtable(kpi_vtable_IOHIDEventService, kpi::kVtableSlotsIOHIDEventService);
    g->hid_wl = kpi_IOWorkLoop_workLoop();
    g->hid_extra_off = extra_off;
    if (!g->hid_vptr || !g->hid_wl) return;

    set_vslot(g->hid_vptr, kpi::kSlotDtorD1, dtor_noop);
    set_vslot(g->hid_vptr, kpi::kSlotDtorD0, dtor_noop);
    set_vslot(g->hid_vptr, kpi::kSlotGetMetaClass, hid_getMetaClass);
    set_vslot(g->hid_vptr, kpi::kSlotHidSvcGetWorkLoop, hid_getWorkLoop);
    set_vslot(g->hid_vptr, kpi::kSlotHidSvcHandleStart, hid_handleStart);
    set_vslot(g->hid_vptr, kpi::kSlotHidSvcGetPrimaryUsagePage, hid_getPrimaryUsagePage);
    set_vslot(g->hid_vptr, kpi::kSlotHidSvcGetPrimaryUsage, hid_getPrimaryUsage);
    set_vslot(g->hid_vptr, kpi::kSlotHidSvcCopyEvent, hid_copyEvent);

    (void)register_hid_sensor(resources, size, kSensorSocDie, "MalumPi5SoCTempSensor", "PMU tdie1", 0x1001u);
    if (nvme::is_online()) {
        (void)register_hid_sensor(resources, size, kSensorNvme, "MalumPi5NVMeTempSensor", "NAND CH0 temp",
                                  0x1002u);
    }
    klog("[MALUM-SMC] Published %u HID thermal sensor(s) (0xFF00/0x0005)\n", g->hid_sensors_registered);
}

} // namespace

bool start() noexcept {
    if (g && g->started) return true;
    uint32_t enabled = 1u;
    if (kpi_PE_parse_boot_argn("malum_smc", &enabled, sizeof(enabled)) && enabled == 0u) {
        klog("[MALUM-SMC] disabled by boot-arg malum_smc=0\n");
        return false;
    }
    if (!g) {
        g = static_cast<State *>(kpi_IOMallocData(sizeof(State)));
        if (!g) return false;
        mem_zero(g, sizeof(State));
    }
    IOService *resources = kpi_IOService_getResourceService();
    if (!resources) return false;

    const bool smc_ok = start_smc_service(resources);
    start_hid_thermal_sensors(resources);
    g->started = smc_ok || (g->hid_sensors_registered > 0u);
    return g->started;
}

} // namespace malum::smc
