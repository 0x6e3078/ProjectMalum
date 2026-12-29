// SPDX-License-Identifier: MIT
// What the display publishes for a monitor that takes HDR10: publish_iomfb_display_attributes() and hdr_peak() are
// taken as they are (display_colors.inc). The kernel's dictionaries, arrays and IOAVFamily's elements are models.
#include "display_edid.hpp"
#include "display_modes.hpp"
#include "display_scanout.hpp"
#include "display_scanout_ring.hpp"
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <string>
#include <vector>

#define CHECK(cond)                                                                                          \
    do {                                                                                                     \
        if (!(cond)) {                                                                                       \
            std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                             \
            std::exit(1);                                                                                    \
        }                                                                                                    \
    } while (0)

namespace malum {
struct OSObject {
    uint8_t raw[0x40]{}; // the element's own fields: the driver writes its id at 0x10 and its score at 0x18
    std::map<std::string, OSObject *> keys;
    std::vector<const OSObject *> items;
    uint64_t number = 0ULL;
    uint32_t depth = 0u, eotf = 0u, colorimetry = 0u;
    const OSObject *colors = nullptr;

    uint64_t id() const noexcept {
        uint64_t v;
        std::memcpy(&v, raw + 0x10, sizeof(v));
        return v;
    }
};
using OSMetaClass = uint64_t;
struct IOService {
    std::map<std::string, OSObject *> properties;
};
namespace hdmi_kms {
bool is_supported() noexcept {
    return true;
}
} // namespace hdmi_kms
namespace bootdev {
const char *g_cmdline;
const char *firmware_cmdline() noexcept {
    return g_cmdline;
}
} // namespace bootdev
} // namespace malum

using malum::OSObject;

const char *g_boot_args;
const char *kpi_PE_boot_args() noexcept {
    return g_boot_args;
}

// The model never frees: the lists are read after the driver has released its references.
const uint64_t kpi_gMetaClass_IOAVVideoTimingElement = 1ULL, kpi_gMetaClass_IOAVVideoColorElement = 1ULL;
int kpi_OSKextLoadKextWithIdentifier(const char *) noexcept {
    return 0;
}
OSObject *kpi_OSArray_withCapacity(unsigned) noexcept {
    return new OSObject;
}
OSObject *kpi_OSDictionary_withCapacity(unsigned) noexcept {
    return new OSObject;
}
bool kpi_OSArray_setObject(OSObject *array, const OSObject *object) noexcept {
    array->items.push_back(object);
    return true;
}
void kpi_OSObject_release(const OSObject *) noexcept {}
bool kpi_IORegistryEntry_setPropObj(malum::IOService *service, const char *key, OSObject *value) noexcept {
    service->properties[key] = value;
    return true;
}
bool kpi_PE_parse_boot_argn(const char *, void *, int) noexcept {
    return false;
}
OSObject *kpi_IOAVVideoColorElement_withCapabilities(uint32_t, uint32_t depth, uint32_t, uint32_t,
                                                     uint32_t eotf, uint32_t colorimetry, bool, void *,
                                                     void *, void *, void *) noexcept {
    auto *o = new OSObject;
    o->depth = depth;
    o->eotf = eotf;
    o->colorimetry = colorimetry;
    return o;
}
OSObject *kpi_IOAVVideoTimingElement_withData(const void *, uint32_t, uint32_t) noexcept {
    return new OSObject;
}
void kpi_IOAVVideoTimingElement_setIsPreferred(OSObject *, bool) noexcept {}
void kpi_IOAVVideoTimingElement_setColorElements(OSObject *timing, OSObject *colors) noexcept {
    timing->colors = colors;
}

namespace malum::display {

#include "display_colors_mode.inc"

struct DisplayState {
    struct {
        uint32_t width = 1920u, height = 1080u;
    } fb;
    uint8_t edid_raw[mbox::kEdidMaxBytes]{};
    bool has_edid = true, fixed_timing = false;
    mbox::EdidMode edid_mode{};
    DisplayModeEntry modes[4]{};
    uint32_t mode_count = 0u;
};

template <class... A> void klog(const char *, A...) noexcept {}
void dict_set_subdict(OSObject *d, const char *key, OSObject *value) noexcept {
    d->keys[key] = value;
}
void dict_set_u32(OSObject *d, const char *key, uint32_t value) noexcept {
    (d->keys[key] = new OSObject)->number = value;
}
void dict_set_bool(OSObject *d, const char *key, bool value) noexcept {
    dict_set_u32(d, key, value);
}
void dict_set_str(OSObject *, const char *, const char *) noexcept {}
OSObject *make_color_point_dict(uint32_t, uint32_t, uint32_t) noexcept {
    return new OSObject;
}
bool edid_colors_wanted() noexcept {
    return false;
}

#include "display_colors.inc"

} // namespace malum::display

using namespace malum::display;

int main(int argc, char **argv) {
    CHECK(argc == 4); // sdr|hdr|hdr10bit: what is expected, then the boot-args and cmdline.txt
    const bool offered = std::strcmp(argv[1], "sdr") != 0;
    const bool ten_bits = !std::strcmp(argv[1], "hdr10bit");
    g_boot_args = argv[2];
    malum::bootdev::g_cmdline = argv[3];
    read_option();

    // The monitor of issue #69: everything fits at 8 bits per color. At 10, 4K at 60 Hz doesn't.
    DisplayState d;
    d.edid_mode.is_hdmi = d.edid_mode.scdc_supported = true;
    d.edid_mode.max_tmds_mhz = 600u;
    d.edid_mode.hdr.pq = d.edid_mode.hdr.metadata = d.edid_mode.hdr.ten_bits = d.edid_mode.hdr.wide = true;
    d.edid_mode.hdr.peak = hdr::usual_peak;
    const struct {
        uint32_t w, h, mhz, pclk;
        bool fits;
    } modes[] = {{3840u, 2160u, 60000u, 594000000u, !ten_bits},
                 {3840u, 2160u, 30000u, 297000000u, true},
                 {1920u, 1080u, 120000u, 297000000u, true}};
    for (const auto &m : modes) {
        auto &e = d.modes[d.mode_count];
        e.timing_id = 1000u + d.mode_count++;
        e.width = m.w;
        e.height = m.h;
        e.refresh_mhz = m.mhz;
        e.pclk_hz = m.pclk;
    }
    malum::IOService service;
    publish_iomfb_display_attributes(d, &service);

    const auto *timings = service.properties["TimingElements"];
    CHECK(timings && timings->items.size() == d.mode_count);
    for (uint32_t i = 0; i < d.mode_count; ++i) {
        const auto *colors = timings->items[i]->colors;
        const bool both = offered && modes[i].fits;
        CHECK(colors && colors->items.size() == (both ? 2u : 1u));
        const auto &sdr = *colors->items[0];
        CHECK(sdr.id() == kColorIdBase && sdr.depth == 8u && sdr.eotf == 0u && sdr.colorimetry == 10u);
        if (both) CHECK(colors->items[1]->id() == kColorIdHdr && colors->items[1]->eotf == 2u);
        // A request for HDR10 is accepted exactly where it was listed.
        CHECK((hdr_peak(d.edid_mode, modes[i].pclk) != 0u) == both);
    }
    CHECK(service.properties["ColorElements"]->items.size() == (offered ? 2u : 1u));
    auto &attributes = service.properties["DisplayAttributes"]->keys;
    for (const char *key : {"SupportsPQEOTF", "SupportsBT2020YCC", "SupportsHDRStaticMetadataType1"})
        CHECK(attributes[key]->number == (offered ? 1u : 0u));
    CHECK((attributes.count("Luminance") != 0u) == offered);
    CHECK(attributes["DefaultColorSpaceIsSRGB"]->number == (offered ? 0u : 1u)); // Display P3 with HDR

    // How far HDR goes above white, for macOS in a virtual machine. An M28U says 102 (454 nits).
    const auto headroom = [&](uint8_t peak) {
        d.edid_mode.hdr.peak = peak;
        publish_iomfb_display_attributes(d, &service);
        auto &caps = service.properties["ParavirtBrightnessCaps"]->keys;
        CHECK(caps.size() == 2u && caps["BuiltIn"]->number == 0u);
        const uint32_t bits = static_cast<uint32_t>(caps["EDRPotentialHeadroom"]->number);
        float value;
        std::memcpy(&value, &bits, sizeof(value));
        return value;
    };
    CHECK((service.properties.count("ParavirtBrightnessCaps") != 0u) == offered);
    if (offered) {
        const float m28u = headroom(102u), not_given = headroom(0u), dim = headroom(1u);
        CHECK(m28u > 2.2f && m28u < 2.3f);
        CHECK(not_given > 4.9f && not_given < 5.1f);
        CHECK(dim == 1.0f);
    }
}
