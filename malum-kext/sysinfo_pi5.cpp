/* Ported from Pectin (github.com/Cosmo/pectin, 60541f9) by Cosmo; used with permission.
 *
 * Raspberry Pi 5 / CM5 / Pi 500+ firmware facts -> IODeviceTree:/chosen, /product, /cpus
 * for macOS System Information (system_profiler).
 */

#include "sysinfo_pi5.hpp"

#include "vc_mailbox.hpp"
#include "vma2_kpi.hpp"

namespace malum::sysinfo {

namespace {

bool read_mr(uint32_t mr, uint32_t *out) noexcept {
    char cmd[] = "readmr 0";
    cmd[7] = static_cast<char>('0' + mr);
    char resp[160];
    uint32_t status = 1u;
    if (!mbox::gencmd(cmd, resp, sizeof(resp), &status) || status != 0u) return false;
    uint32_t v = 0;
    if (!parse_readmr(resp, &v) || v > 0xFFu) {
        klog("[MALUM-SYSINFO] unexpected '%s' response: %s\n", cmd, resp);
        return false;
    }
    *out = v;
    return true;
}

/* The first `lines` lines of a gencmd response (e.g. date + "version <hash> ..."), one line. */
bool gencmd_line(const char *cmd, uint32_t lines, char *out, uint32_t out_len) noexcept {
    char resp[512];
    uint32_t status = 1u;
    if (!mbox::gencmd(cmd, resp, sizeof(resp), &status) || status != 0u || !resp[0]) return false;
    if (str_eq_prefix(resp, "error=")) return false;
    uint32_t n = 0;
    for (char *p = resp; *p; ++p) {
        if (*p == '\n' && ++n == lines) {
            *p = '\0';
            break;
        }
    }
    one_line(resp, out, out_len);
    return out[0] != '\0';
}

void set_data(IORegistryEntry *entry, const char *key, const void *bytes, uint32_t len) noexcept {
    if (OSData *d = kpi_OSData_withBytes(bytes, len)) {
        kpi_IORegistryEntry_setPropObj(entry, key, reinterpret_cast<OSObject *>(d));
        kpi_OSObject_release(reinterpret_cast<const OSObject *>(d));
    }
}

/* NUL-terminated string as OSData, like the DeviceTree properties it replaces. */
void set_cstr(IORegistryEntry *entry, const char *key, const char *s, uint32_t min_len) noexcept {
    char buf[128];
    mem_zero(buf, sizeof(buf));
    uint32_t n = 0;
    while (s[n] && n + 1u < sizeof(buf)) {
        buf[n] = s[n];
        ++n;
    }
    uint32_t len = n + 1u;
    if (len < min_len && min_len <= sizeof(buf)) len = min_len;
    set_data(entry, key, buf, len);
}

// Publish the Cortex-A76 cluster on the live registry entries. Leaving the
// boot tree alone preserves XNU's single symmetric scheduling tier.
void publish_cpu_cluster(const IORegistryPlane *plane) noexcept {
    constexpr uint32_t count = 4;
    if (!plane || kpi_ml_get_cpu_count() != static_cast<int>(count)) return;
    IORegistryEntry *cpus = kpi_IORegistryEntry_fromPath("/cpus", plane, nullptr, nullptr, nullptr);
    if (!cpus) return;
    IORegistryEntry *cores[count]{};
    char path[] = "/cpus/cpu0";
    uint32_t found = 0;
    for (; found < count; ++found) {
        path[sizeof(path) - 2] = static_cast<char>('0' + found);
        cores[found] = kpi_IORegistryEntry_fromPath(path, plane, nullptr, nullptr, nullptr);
        if (!cores[found]) break;
    }
    if (found == count) {
        for (auto *core : cores)
            set_data(core, "cluster-type", "P", sizeof("P"));
        set_data(cpus, "p-core-count", &count, sizeof(count));
    }
    for (uint32_t i = 0; i < found; ++i)
        kpi_OSObject_release(reinterpret_cast<OSObject *>(cores[i]));
    kpi_OSObject_release(reinterpret_cast<OSObject *>(cpus));
}

void publish_housing_color(IORegistryEntry *chosen) noexcept {
    uint32_t color[4];
    if (format_housing_color(mbox::board_revision(), color))
        set_data(chosen, "housing-color", color, sizeof(color));
}

void publish_product_name(const IORegistryPlane *dt_plane) noexcept {
    if (!dt_plane) return;
    const uint32_t rev = mbox::board_revision();
    char name[96]{};
    const bool have_name = format_product_name(rev, name, sizeof(name));
    const char *soc = decode_soc_name(rev);
    if (!have_name && !soc) return;

    IORegistryEntry *product = kpi_IORegistryEntry_fromPath("/product", dt_plane, nullptr, nullptr, nullptr);
    if (!product) return;
    if (have_name) {
        set_cstr(product, "product-name", name, 0u);
        set_cstr(product, "product-description", name, 0u);
    }
    if (soc) {
        set_cstr(product, "product-soc-name", soc, 0u);
    }
    kpi_OSObject_release(reinterpret_cast<const OSObject *>(product));
    klog("[MALUM-SYSINFO] product-name=\"%s\" product-soc-name=\"%s\" (board_rev=0x%06x)\n",
         have_name ? name : "(unchanged)", soc ? soc : "(unchanged)", rev);
}

/* The vmapple device tree Malum boots with says effective-production-status-ap = 0, i.e. a
 * dev-fused Apple prototype. A Raspberry Pi 5 is shipping silicon, and user space reads this property
 * (IODeviceTree:/chosen) to tell prototypes from production hardware: Geekbench, for one, marks the
 * result as a prototype and the Geekbench Browser silently drops it. Say 1 like any shipping Mac.
 * Only the effective AP value user space reads changes; certificate-production-status and the SEP
 * values stay as booted. Boot-arg malum_devfused=1 keeps the vmapple value. */
void publish_production_status(IORegistryEntry *chosen) noexcept {
    int devfused = 0;
    if (kpi_PE_parse_boot_argn("malum_devfused", &devfused, sizeof(devfused)) && devfused == 1) {
        klog("[MALUM-SYSINFO] malum_devfused=1: effective-production-status-ap left as booted\n");
        return;
    }
    const uint32_t production = 1u;
    set_data(chosen, "effective-production-status-ap", &production, sizeof(production));
    klog("[MALUM-SYSINFO] effective-production-status-ap=1 (shipping BCM2712)\n");
}

} // namespace

void publish() noexcept {
    static bool s_done = false;
    if (s_done || !mbox::is_ready()) return;
    s_done = true;

    const IORegistryPlane *dt_plane = kpi_IORegistryEntry_getPlane("IODeviceTree");
    publish_cpu_cluster(dt_plane);
    IORegistryEntry *chosen =
        dt_plane ? kpi_IORegistryEntry_fromPath("/chosen", dt_plane, nullptr, nullptr, nullptr) : nullptr;
    if (!chosen) {
        klog("[MALUM-SYSINFO] IODeviceTree:/chosen not found; nothing published\n");
        return;
    }

    uint32_t mr5 = 0;
    const char *dram_vendor = nullptr;
    const bool have_mr5 = read_mr(5u, &mr5);
    if (have_mr5) {
        dram_vendor = jedec_vendor_name(mr5);
        const uint32_t vendor_id = mr5;
        set_data(chosen, "dram-vendor-id", &vendor_id, sizeof(vendor_id));
        if (dram_vendor) set_cstr(chosen, "dram-vendor", dram_vendor, 16u);
    }

    char ver[128];
    if (gencmd_line("bootloader_version", 2u, ver, sizeof(ver))) {
        set_cstr(chosen, "system-firmware-version", ver, 0u);
    } else {
        ver[0] = '\0';
    }
    klog("[MALUM-SYSINFO] dram-vendor-id=%u (%s) system-firmware-version=\"%s\"\n", mr5,
         dram_vendor ? dram_vendor : (have_mr5 ? "unlisted JEDEC ID" : "readmr unavailable"), ver);

    publish_production_status(chosen);
    publish_housing_color(chosen);
    kpi_OSObject_release(reinterpret_cast<const OSObject *>(chosen));
    publish_product_name(dt_plane);
}

} // namespace malum::sysinfo
