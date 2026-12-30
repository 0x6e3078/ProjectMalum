/* Host unit test driver for Phase 7: deterministic root selection (boot_device.cpp),
 * GPT/block I/O helpers (partition_map.hpp, block_io.hpp), and USB storage hardening
 * (usb_attachment.hpp, usb_bulk_storage.hpp).
 *
 * Adapted from Pectin host tests (github.com/Cosmo/pectin, 60541f9) by Cosmo; used with permission.
 */

#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

#include "block_io.hpp"
#include "boot_device.hpp"
#include "netdisk.hpp"
#include "partition_map.hpp"
#include "usb_attachment.hpp"
#include "usb_bulk_storage.hpp"
#include "vma2_kpi.hpp"

namespace {
bool g_network_root = false; // malum_netdisk=2
}
bool malum::netdisk::is_root() noexcept {
    return g_network_root;
}

namespace {

struct Fixture {
    const char *type;
};

Fixture g_chosen{"IORegistryEntry"};
Fixture g_fdt_prop{"OSData"};
Fixture g_dict{"OSDictionary"};
Fixture g_string{"OSString"};
Fixture g_iterator{"OSCollectionIterator"};

// AppleAPFSVolume entries below a partition, as macOS shows them. APFS adds "VolGroupMntFromName" on mounting.
struct Volume {
    const char *type = "AppleAPFSVolume";
    uint64_t partition;
    uint64_t role;
    const char *group;
    const char *mounted_from = nullptr;
};
struct Text {
    const char *type = "OSString";
    std::string text;
};
struct Number {
    const char *type = "OSNumber";
    uint64_t value;
};
std::vector<Volume> g_volumes;
size_t g_next_volume = 0;
// A disk in the registry, from the partition up to the driver.
struct Node {
    const char *type;
    uint64_t id;
    Node *parent;
};
std::vector<Node *> g_nodes;
const char *g_bsd_name = nullptr; // of g_nodes[0]
bool g_by_bsd_name = false;
int g_media_refs = 0;
uint32_t g_slept_ms = 0;
void (*g_while_sleeping)() = nullptr;
bool g_threads_work = false;

uint8_t g_fdt_range[16]{};
bool g_have_range = false;
bool g_dt_root_matching = false;
bool g_dt_boot_uuid = false;
int g_bootdev_arg = -1; // -1 = unset, 0 = disabled, 1 = enabled
std::string g_installed_root_matching;
std::string g_last_uuid_str;
bool g_set_root_matching_called = false;

int hex_val(char c) noexcept {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

int parse_rfc4122_uuid(const char *in, uint8_t out[16]) noexcept {
    if (!in || std::strlen(in) != 36) return -1;
    size_t bi = 0;
    for (size_t i = 0; i < 36;) {
        if (i == 8 || i == 13 || i == 18 || i == 23) {
            if (in[i] != '-') return -1;
            ++i;
            continue;
        }
        const int hi = hex_val(in[i]);
        const int lo = hex_val(in[i + 1]);
        if (hi < 0 || lo < 0) return -1;
        out[bi++] = static_cast<uint8_t>((hi << 4) | lo);
        i += 2;
    }
    return bi == 16 ? 0 : -1;
}

void reset_bootdev_env() {
    std::memset(g_fdt_range, 0, sizeof(g_fdt_range));
    g_have_range = false;
    g_dt_root_matching = false;
    g_dt_boot_uuid = false;
    g_bootdev_arg = -1;
    g_installed_root_matching.clear();
    g_last_uuid_str.clear();
    g_set_root_matching_called = false;
}

// Minimal FDT v17 builder for /chosen, /chosen/bootloader, /chosen/power
struct FdtBuilder {
    std::vector<uint8_t> structs;
    std::vector<uint8_t> strings;

    void push_be32(std::vector<uint8_t> &buf, uint32_t v) {
        buf.push_back(static_cast<uint8_t>(v >> 24));
        buf.push_back(static_cast<uint8_t>(v >> 16));
        buf.push_back(static_cast<uint8_t>(v >> 8));
        buf.push_back(static_cast<uint8_t>(v));
    }
    void pad4(std::vector<uint8_t> &buf) {
        while (buf.size() & 3u)
            buf.push_back(0);
    }
    uint32_t add_string(const char *s) {
        uint32_t off = static_cast<uint32_t>(strings.size());
        while (*s)
            strings.push_back(static_cast<uint8_t>(*s++));
        strings.push_back(0);
        return off;
    }
    void begin_node(const char *name) {
        push_be32(structs, 1u);
        while (*name)
            structs.push_back(static_cast<uint8_t>(*name++));
        structs.push_back(0);
        pad4(structs);
    }
    void end_node() { push_be32(structs, 2u); }
    void prop_bytes(const char *name, const void *data, uint32_t len) {
        push_be32(structs, 3u);
        push_be32(structs, len);
        push_be32(structs, add_string(name));
        const auto *p = static_cast<const uint8_t *>(data);
        structs.insert(structs.end(), p, p + len);
        pad4(structs);
    }
    void prop_str(const char *name, const char *val) {
        prop_bytes(name, val, static_cast<uint32_t>(std::strlen(val) + 1));
    }
    void prop_u32(const char *name, uint32_t v) {
        uint8_t be[4] = {static_cast<uint8_t>(v >> 24), static_cast<uint8_t>(v >> 16),
                         static_cast<uint8_t>(v >> 8), static_cast<uint8_t>(v)};
        prop_bytes(name, be, 4u);
    }
    std::vector<uint8_t> finish() {
        push_be32(structs, 9u); // FDT_END
        const uint32_t hdr_sz = 40u;
        const uint32_t off_struct = hdr_sz;
        const uint32_t off_strings = off_struct + static_cast<uint32_t>(structs.size());
        const uint32_t total = off_strings + static_cast<uint32_t>(strings.size());
        std::vector<uint8_t> out;
        push_be32(out, 0xd00dfeedu);
        push_be32(out, total);
        push_be32(out, off_struct);
        push_be32(out, off_strings);
        push_be32(out, 0u);
        push_be32(out, 17u);
        push_be32(out, 16u);
        push_be32(out, 0u);
        push_be32(out, static_cast<uint32_t>(strings.size()));
        push_be32(out, static_cast<uint32_t>(structs.size()));
        out.insert(out.end(), structs.begin(), structs.end());
        out.insert(out.end(), strings.begin(), strings.end());
        return out;
    }
};

void set_fdt_blob(const std::vector<uint8_t> &blob, void *&aligned_out) {
    if (aligned_out) {
        std::free(aligned_out);
        aligned_out = nullptr;
    }
    int rc = posix_memalign(&aligned_out, 16384, blob.size() + 16);
    assert(rc == 0 && aligned_out != nullptr);
    std::memcpy(aligned_out, blob.data(), blob.size());
    uint64_t pa = reinterpret_cast<uintptr_t>(aligned_out);
    uint64_t sz = blob.size();
    std::memcpy(g_fdt_range, &pa, 8);
    std::memcpy(g_fdt_range + 8, &sz, 8);
    g_have_range = true;
}

void make_gpt_entry(uint8_t entry[128], bool is_apfs, const char *uuid_text) {
    std::memset(entry, 0, 128);
    uint8_t type[16]{};
    uint8_t uniq[16]{};
    assert(parse_rfc4122_uuid(is_apfs ? "7C3457EF-0000-11AA-AA11-00306543ECAC"
                                      : "EBD0A0A2-B9E5-4433-87C0-68B6B72699C7",
                              type) == 0);
    assert(parse_rfc4122_uuid(uuid_text, uniq) == 0);
    static constexpr uint8_t order[16] = {3, 2, 1, 0, 5, 4, 7, 6, 8, 9, 10, 11, 12, 13, 14, 15};
    for (int k = 0; k < 16; ++k) {
        entry[k] = type[order[k]];
        entry[16 + k] = uniq[order[k]];
    }
    const uint64_t first = 40;
    const uint64_t last = 1000;
    std::memcpy(entry + 32, &first, 8);
    std::memcpy(entry + 40, &last, 8);
}

} // namespace

// KPI stubs for boot_device.cpp
extern "C" {

const malum::IORegistryPlane *const kpi_gIOServicePlane = nullptr;

int kpi_PE_parse_boot_argn(const char *arg_string, void *arg_ptr, int max_len) {
    if (std::strcmp(arg_string, "malum_bootdev") == 0 && g_bootdev_arg >= 0 &&
        max_len >= static_cast<int>(sizeof(int))) {
        *static_cast<int *>(arg_ptr) = g_bootdev_arg;
        return true;
    }
    return false;
}

malum::IOService *kpi_IOService_getPlatform(void) {
    return nullptr;
}
bool kpi_IORegistryEntry_setPropU64(void *, const char *, uint64_t, unsigned int) {
    return true;
}
// A volume's parent is its partition: the address of that field stands for the registry entry ID.
malum::IORegistryEntry *kpi_IORegistryEntry_copyParentEntry(const void *self, const malum::IORegistryPlane *) {
    for (Volume &v : g_volumes)
        if (self == &v) return reinterpret_cast<malum::IORegistryEntry *>(&v.partition);
    for (Node *n : g_nodes) {
        if (self != n || !n->parent) continue;
        ++g_media_refs;
        return reinterpret_cast<malum::IORegistryEntry *>(n->parent);
    }
    return nullptr;
}
void *kpi_IOCreateThread(malum::IOThreadFunc run, void *arg) {
    if (!g_threads_work) return nullptr;
    run(arg);
    return &g_threads_work;
}
void kpi_IOExitThread(void) {}
void kpi_IOSleep(unsigned int ms) {
    g_slept_ms += ms;
    if (g_while_sleeping) g_while_sleeping();
}
uint64_t kpi_OSNumber_unsigned64BitValue(const malum::OSObject *self) {
    return reinterpret_cast<const Number *>(self)->value;
}
void malum_darwin_iolog_tramp(const char *, const uint64_t *, size_t) {}

malum::IORegistryEntry *kpi_IOBSDRegistryEntryForDeviceTree(const char *path) {
    return std::strcmp(path, "/chosen") == 0 ? reinterpret_cast<malum::IORegistryEntry *>(&g_chosen)
                                             : nullptr;
}

malum::OSObject *kpi_IORegistryEntry_copyProperty(const void *self, const char *key) {
    if (self == &g_chosen) {
        if (std::strcmp(key, "firmware-fdt") == 0 && g_have_range)
            return reinterpret_cast<malum::OSObject *>(&g_fdt_prop);
        if (std::strcmp(key, "root-matching") == 0 && g_dt_root_matching)
            return reinterpret_cast<malum::OSObject *>(&g_string);
        if (std::strcmp(key, "boot-uuid") == 0 && g_dt_boot_uuid)
            return reinterpret_cast<malum::OSObject *>(&g_string);
    }
    for (const Volume &v : g_volumes) {
        if (self != &v) continue;
        static Text from, group;
        static Number role;
        role.value = v.role;
        group.text = v.group;
        if (std::strcmp(key, "RoleValue") == 0) return reinterpret_cast<malum::OSObject *>(&role);
        if (std::strcmp(key, "VolGroupUUID") == 0) return reinterpret_cast<malum::OSObject *>(&group);
        if (std::strcmp(key, "VolGroupMntFromName") == 0 && v.mounted_from) {
            from.text = v.mounted_from;
            return reinterpret_cast<malum::OSObject *>(&from);
        }
    }
    return nullptr;
}

const malum::OSObject *kpi_OSMetaClassBase_metaCast(const malum::OSObject *self, const char *name) {
    return std::strcmp(reinterpret_cast<const Fixture *>(self)->type, name) == 0 ? self : nullptr;
}

const void *kpi_OSData_getBytesNoCopy(const malum::OSObject *) {
    return g_fdt_range;
}
unsigned int kpi_OSData_getLength(const malum::OSObject *) {
    return 16u;
}
void kpi_OSObject_release(const malum::OSObject *self) {
    for (const Node *n : g_nodes)
        g_media_refs -= reinterpret_cast<const Node *>(self) == n;
}
void kpi_OSObject_retain(const malum::OSObject *self) {
    for (const Node *n : g_nodes)
        g_media_refs += reinterpret_cast<const Node *>(self) == n;
}
uintptr_t kpi_ml_io_map(uint64_t pa, uint64_t) {
    return static_cast<uintptr_t>(pa);
}
void *kpi_IOMallocData(size_t n) {
    return std::calloc(1, n);
}
void kpi_IOFreeData(void *p, size_t) {
    std::free(p);
}
int kpi_uuid_parse(const char *in, uint8_t *uu) {
    return parse_rfc4122_uuid(in, uu);
}

malum::OSData *kpi_OSData_withBytes(const void *bytes, unsigned int numBytes) {
    const char *s = static_cast<const char *>(bytes);
    assert(numBytes > 0 && s[numBytes - 1] == '\0');
    g_installed_root_matching.assign(s, numBytes - 1);
    return reinterpret_cast<malum::OSData *>(&g_fdt_prop);
}

bool kpi_IORegistryEntry_setPropObj(void *self, const char *key, malum::OSObject *) {
    if (self == &g_chosen && std::strcmp(key, "root-matching") == 0) g_set_root_matching_called = true;
    return true;
}

malum::OSDictionary *kpi_IOService_serviceMatching(const char *, malum::OSDictionary *) {
    return reinterpret_cast<malum::OSDictionary *>(&g_dict);
}
malum::OSObject *kpi_OSDictionary_withCapacity(unsigned int) {
    return reinterpret_cast<malum::OSObject *>(&g_dict);
}
malum::OSObject *kpi_OSString_withCString(const char *cstr) {
    g_last_uuid_str = cstr ? cstr : "";
    return reinterpret_cast<malum::OSObject *>(&g_string);
}
bool kpi_OSDictionary_setObject(malum::OSObject *, const char *, const malum::OSObject *) {
    return true;
}
malum::OSDictionary *kpi_IOBSDNameMatching(const char *name, malum::OSDictionary *) {
    g_by_bsd_name = g_bsd_name && std::strcmp(name, g_bsd_name) == 0;
    return g_by_bsd_name ? reinterpret_cast<malum::OSDictionary *>(&g_dict) : nullptr;
}
void *kpi_IOService_getMatchingServices(malum::OSDictionary *) {
    g_next_volume = 0;
    if (g_by_bsd_name) return &g_iterator;
    return g_volumes.empty() ? nullptr : &g_iterator;
}
malum::OSObject *kpi_OSCollectionIterator_getNextObject(void *) {
    if (g_by_bsd_name) {
        g_by_bsd_name = false;
        return reinterpret_cast<malum::OSObject *>(g_nodes[0]);
    }
    return g_next_volume < g_volumes.size()
               ? reinterpret_cast<malum::OSObject *>(&g_volumes[g_next_volume++])
               : nullptr;
}
uint64_t kpi_IORegistryEntry_getRegistryEntryID(void *self) {
    for (const Volume &v : g_volumes)
        if (self == &v.partition) return v.partition;
    for (const Node *n : g_nodes)
        if (self == n) return n->id;
    return 0;
}
const char *kpi_OSString_getCStringNoCopy(const malum::OSObject *self) {
    return self == reinterpret_cast<malum::OSObject *>(&g_string)
               ? ""
               : reinterpret_cast<const Text *>(self)->text.c_str();
}

} // extern "C"

namespace {

void test_bootdev_partuuid() {
    reset_bootdev_env();
    FdtBuilder fdt;
    fdt.begin_node("");
    fdt.begin_node("chosen");
    fdt.prop_str("bootargs", "console=serial0 root=PARTUUID=12345678-9abc-def0-1234-56789abcdef0 rw");
    fdt.begin_node("bootloader");
    fdt.prop_u32("boot-mode", 4u); // USB-MSD
    fdt.prop_u32("partition", 1u);
    fdt.end_node();
    fdt.end_node();
    fdt.end_node();

    void *buf = nullptr;
    set_fdt_blob(fdt.finish(), buf);
    malum::bootdev::init();

    assert(malum::bootdev::is_enabled());
    assert(malum::bootdev::has_recorded_root());
    assert(malum::bootdev::boot_transport() == malum::bootdev::Transport::Usb);
    assert(g_set_root_matching_called);
    assert(g_installed_root_matching ==
           "<dict><key>IOProviderClass</key><string>IOMedia</string>"
           "<key>IOPropertyMatch</key><dict><key>UUID</key>"
           "<string>12345678-9ABC-DEF0-1234-56789ABCDEF0</string></dict></dict>");

    uint8_t match_apfs[128]{};
    uint8_t match_fat[128]{};
    uint8_t other_apfs[128]{};
    make_gpt_entry(match_apfs, true, "12345678-9abc-def0-1234-56789abcdef0");
    make_gpt_entry(match_fat, false, "12345678-9abc-def0-1234-56789abcdef0");
    make_gpt_entry(other_apfs, true, "aaaaaaaa-bbbb-cccc-dddd-eeeeeeeeeeee");

    assert(malum::bootdev::entry_is_recorded_root(match_apfs));
    assert(!malum::bootdev::entry_is_recorded_root(match_fat));
    assert(!malum::bootdev::entry_is_recorded_root(other_apfs));

    using T = malum::bootdev::Transport;
    assert(malum::bootdev::publish_before_root(T::Usb, true, true, "usb-root"));
    assert(!malum::bootdev::publish_before_root(T::Usb, true, false, "usb-other"));
    assert(!malum::bootdev::publish_before_root(T::Sd, true, true, "sd-clone"));
    assert(!malum::bootdev::publish_before_root(T::Nvme, true, true, "nvme-clone"));
    assert(!malum::bootdev::publish_before_root(T::Usb, false, false, "usb-fat"));

    char label[64]{};
    assert(malum::bootdev::copy_root_media_matching(label, sizeof(label)) != nullptr);
    assert(std::strcmp(label, "PARTUUID=12345678-9ABC-DEF0-1234-56789ABCDEF0") == 0);
    assert(g_last_uuid_str == "12345678-9ABC-DEF0-1234-56789ABCDEF0");

    // malum_netdisk=2: only the network disk may become root, whatever the firmware booted from.
    g_network_root = true;
    malum::bootdev::init();
    assert(malum::bootdev::boot_transport() == T::Net);
    assert(malum::bootdev::publish_before_root(T::Net, true, true, "net-root"));
    for (const T other : {T::Sd, T::Usb, T::Nvme})
        assert(!malum::bootdev::publish_before_root(other, true, true, "clone"));
    g_network_root = false;

    std::free(buf);
}

void test_bootdev_last_token_and_malformed() {
    void *buf = nullptr;
    {
        reset_bootdev_env();
        FdtBuilder fdt;
        fdt.begin_node("");
        fdt.begin_node("chosen");
        fdt.prop_str("bootargs", "root=PARTUUID=11111111-1111-1111-1111-111111111111 "
                                 "root=PARTUUID=22222222-2222-2222-2222-222222222222");
        fdt.end_node();
        fdt.end_node();
        set_fdt_blob(fdt.finish(), buf);
        malum::bootdev::init();
        assert(malum::bootdev::has_recorded_root());
        assert(g_installed_root_matching.find("22222222-2222-2222-2222-222222222222") != std::string::npos);
    }
    {
        reset_bootdev_env();
        FdtBuilder fdt;
        fdt.begin_node("");
        fdt.begin_node("chosen");
        fdt.prop_str("bootargs", "root=PARTUUID=00000000-0000-0000-0000-000000000000");
        fdt.end_node();
        fdt.end_node();
        set_fdt_blob(fdt.finish(), buf);
        malum::bootdev::init();
        assert(!malum::bootdev::has_recorded_root());
        assert(!g_set_root_matching_called);
    }
    {
        reset_bootdev_env();
        FdtBuilder fdt;
        fdt.begin_node("");
        fdt.begin_node("chosen");
        fdt.prop_str("bootargs",
                     "root=PARTUUID=22222222-2222-2222-2222-222222222222 root=PARTUUID=not-a-guid");
        fdt.end_node();
        fdt.end_node();
        set_fdt_blob(fdt.finish(), buf);
        malum::bootdev::init();
        assert(!malum::bootdev::has_recorded_root());
    }
    std::free(buf);
}

void test_bootdev_existing_and_fallbacks() {
    void *buf = nullptr;
    {
        reset_bootdev_env();
        g_dt_root_matching = true;
        FdtBuilder fdt;
        fdt.begin_node("");
        fdt.begin_node("chosen");
        fdt.prop_str("bootargs", "root=PARTUUID=12345678-9abc-def0-1234-56789abcdef0");
        fdt.end_node();
        fdt.end_node();
        set_fdt_blob(fdt.finish(), buf);
        malum::bootdev::init();
        assert(!malum::bootdev::has_recorded_root());
        assert(!g_set_root_matching_called);
    }
    {
        // Transport fallback: boot-mode=4 (USB), no PARTUUID
        reset_bootdev_env();
        FdtBuilder fdt;
        fdt.begin_node("");
        fdt.begin_node("chosen");
        fdt.begin_node("bootloader");
        fdt.prop_u32("boot-mode", 4u);
        fdt.end_node();
        fdt.end_node();
        fdt.end_node();
        set_fdt_blob(fdt.finish(), buf);
        malum::bootdev::init();
        using T = malum::bootdev::Transport;
        assert(malum::bootdev::publish_before_root(T::Usb, true, false, "usb"));
        assert(!malum::bootdev::publish_before_root(T::Usb, false, false, "usb-fat"));
        assert(!malum::bootdev::publish_before_root(T::Sd, true, false, "sd"));
        assert(!malum::bootdev::publish_before_root(T::Nvme, true, false, "nvme"));
    }
    {
        // Network/TFTP boot (boot-mode=2 -> Transport::Other): any APFS disk publishes early
        reset_bootdev_env();
        FdtBuilder fdt;
        fdt.begin_node("");
        fdt.begin_node("chosen");
        fdt.begin_node("bootloader");
        fdt.prop_u32("boot-mode", 2u);
        fdt.end_node();
        fdt.end_node();
        fdt.end_node();
        set_fdt_blob(fdt.finish(), buf);
        malum::bootdev::init();
        using T = malum::bootdev::Transport;
        assert(malum::bootdev::publish_before_root(T::Sd, true, false, "sd"));
        assert(malum::bootdev::publish_before_root(T::Usb, true, false, "usb"));
        assert(!malum::bootdev::publish_before_root(T::Usb, false, false, "usb-fat"));
    }
    {
        // Explicit opt-out: malum_bootdev=0
        reset_bootdev_env();
        g_bootdev_arg = 0;
        malum::bootdev::init();
        using T = malum::bootdev::Transport;
        assert(!malum::bootdev::is_enabled());
        assert(!malum::bootdev::has_recorded_root());
        assert(malum::bootdev::publish_before_root(T::Sd, false, false, "sd"));
        assert(malum::bootdev::publish_before_root(T::Usb, false, false, "usb"));
        assert(malum::bootdev::publish_before_root(T::Nvme, false, false, "nvme"));
    }
    std::free(buf);
}

// macOS takes xART, iSCPreboot and Hardware from the disk with an iSC partition that appeared last. With two Malum drives,
// the second one may only appear once the startup disk's Data volume is mounted, which comes after those.
void test_bootdev_other_disks_wait() {
    static constexpr uint64_t kRoot = 0x1001, kOther = 0x2002;
    constexpr const char *kGroup = "D3F24DD7-5B3F-4C02-875C-DFC64081E9E4";
    static int published;
    static std::vector<uint64_t> isc; // the disks with an iSC partition, in the order they appeared
    isc = {kRoot};
    const auto publish = [] {
        ++published;
        isc.push_back(kOther);
    };
    using T = malum::bootdev::Transport;
    reset_bootdev_env();
    malum::bootdev::init();
    assert(malum::bootdev::publish_before_root(T::Usb, true, false, "usb"));
    g_threads_work = true;

    // The System volume is mounted at once and Data after two seconds. Another disk's Data doesn't count.
    g_volumes = {{.partition = kOther, .role = 0x40, .group = kGroup, .mounted_from = "/dev/disk9s2"},
                 {.partition = kRoot, .role = 1, .group = kGroup, .mounted_from = "/dev/disk2s1"},
                 {.partition = kRoot, .role = 0x40, .group = kGroup}};
    g_while_sleeping = [] {
        assert(!published);
        if (g_slept_ms == 1000) assert(isc.back() == kRoot); // macOS mounts xART, iSCPreboot and Hardware
        if (g_slept_ms == 2000) g_volumes[2].mounted_from = "/dev/disk2s2";
    };
    malum::bootdev::publish_other_disks(kRoot, publish);
    assert(published == 1 && g_slept_ms == 2000);
    assert(isc.back() == kOther); // and would take the other disk's from now on

    // A start without a Data volume gets the other disks late, not never.
    isc = {kRoot};
    published = 0;
    g_slept_ms = 0;
    g_volumes.pop_back();
    malum::bootdev::publish_other_disks(kRoot, publish);
    assert(published == 1 && g_slept_ms == 60000);

    // Nothing to wait for: root isn't a disk, the selection is switched off, or there's no thread.
    published = 0;
    g_slept_ms = 0;
    malum::bootdev::publish_other_disks(0, publish);
    g_threads_work = false;
    malum::bootdev::publish_other_disks(kRoot, publish);
    g_threads_work = true;
    g_bootdev_arg = 0;
    malum::bootdev::init();
    malum::bootdev::publish_other_disks(kRoot, publish);
    assert(published == 3 && g_slept_ms == 0);

    // A disk that comes between root and Data waits with the others, even a copy of the startup disk.
    g_bootdev_arg = -1;
    malum::bootdev::init();
    malum::bootdev::root_resolved("disk0s2");
    assert(!malum::bootdev::publish_before_root(T::Usb, true, true, "late copy"));
}

// Two drives that were both published before root, as with malum_bootdev=0 or a start from the network. Only the one
// that root is on is the startup drive.
void test_bootdev_root_is_on() {
    using malum::bootdev::root_is_on;
    Node nvme{"IOBlockStorageDevice", 100, nullptr}, sd{"IOBlockStorageDevice", 200, nullptr};
    Node driver{"IOBlockStorageDriver", 101, &nvme}, disk{"IOMedia", 102, &driver};
    Node scheme{"IOGUIDPartitionScheme", 103, &disk}, partition{"IOMedia", 104, &scheme};
    g_nodes = {&partition, &scheme, &disk, &driver, &nvme, &sd};
    g_bsd_name = "disk0s3";
    for (int arg : {-1, 0}) {
        g_bootdev_arg = arg;
        malum::bootdev::init();
        driver.parent = &nvme;
        assert(root_is_on(nvme.id, "disk0s3") && !root_is_on(sd.id, "disk0s3"));
        driver.parent = &sd;
        assert(!root_is_on(nvme.id, "disk0s3") && root_is_on(sd.id, "disk0s3"));
        assert(!root_is_on(nvme.id, "md0") && !root_is_on(nvme.id, "") && !root_is_on(nvme.id, nullptr));
        assert(!root_is_on(0, "disk0s3")); // no NVMe drive
        assert(malum::bootdev::root_resolved("disk0s3") == (arg ? partition.id : 0u));
    }
    assert(g_media_refs == 0);
}

template <class T> void put_le(uint8_t *p, T v) {
    std::memcpy(p, &v, sizeof(v));
}

void write_gpt_hdr(uint8_t *p, uint64_t location, uint64_t other, uint64_t table) {
    std::memcpy(p, "EFI PART", 8);
    put_le(p + 8, 0x10000u);
    put_le(p + 12, 92u);
    put_le(p + 24, location);
    put_le(p + 32, other);
    put_le(p + 40, uint64_t{34});
    put_le(p + 48, uint64_t{94});
    put_le(p + 72, table);
    put_le(p + 80, 128u);
    put_le(p + 84, 128u);
}

void write_apfs_part(uint8_t *p, bool is_root) {
    static constexpr uint8_t kApfs[16] = {0xef, 0x57, 0x34, 0x7c, 0x00, 0x00, 0xaa, 0x11,
                                          0xaa, 0x11, 0x00, 0x30, 0x65, 0x43, 0xec, 0xac};
    std::memcpy(p, kApfs, 16);
    p[16] = is_root ? 7 : 9;
    put_le(p + 32, uint64_t{40});
    put_le(p + 40, uint64_t{54});
}

void test_gpt_and_block_io() {
    namespace gpt = malum::storage::gpt;
    auto is_root = [](const uint8_t *e) noexcept { return e[16] == 7; };

    // Prefix scan with unaligned base and 136-byte straddling entries
    uint8_t storage[34 * 512 + 1]{};
    auto *disk = storage + 1;
    auto *h = disk + 512;
    write_gpt_hdr(h, 1, 127, 2);
    put_le(h + 84, 136u);
    auto *entry = disk + 1024 + 3 * 136;
    write_apfs_part(entry, true);
    assert(!gpt::prefix(disk, 3, is_root).hasApfs);
    assert(gpt::prefix(disk, 4, is_root).hasRoot);
    put_le(entry + 40, uint64_t{39}); // last < first -> invalid
    assert(!gpt::prefix(disk, 4, is_root).hasRoot);
    put_le(h + 72, UINT64_MAX);
    assert(!gpt::prefix(disk, 34, is_root).hasApfs);

    // Probe scan across 512B and 4096B sectors and fault injection
    auto run_probe = [&](unsigned sector, unsigned batch, unsigned fail) {
        std::vector<uint8_t> image(40 * 4096, 0);
        std::vector<uint8_t> scratch(32 * 4096, 0);
        write_gpt_hdr(image.data() + sector, 1, 127, 2);
        write_apfs_part(image.data() + 2 * sector, false);
        write_apfs_part(image.data() + 2 * sector + 127 * 128, true);
        unsigned calls = 0;
        auto read = [&](uint64_t lba, unsigned blocks) -> uint8_t * {
            assert(lba + blocks <= 40 && blocks && blocks <= batch);
            if (++calls == fail) return nullptr;
            std::memcpy(scratch.data(), image.data() + lba * sector, blocks * sector);
            return scratch.data();
        };
        auto res = gpt::probe(128, sector, batch, read, is_root);
        assert(res.hasApfs == (!fail || fail > 2));
        assert(res.hasRoot == !fail);
        put_le(image.data() + sector + 72, UINT64_MAX);
        calls = 0;
        assert(!gpt::probe(128, sector, batch, read, is_root).hasApfs && calls == 1);
        calls = 0;
        assert(!gpt::probe(128, sector, 0, read, is_root).hasApfs && calls == 0);
    };
    run_probe(512, 1, 0);
    run_probe(4096, 3, 0);
    run_probe(512, 1, 1);
    run_probe(512, 1, 2);
    run_probe(512, 1, 3);

    // block_io::issue and buffered
    uint64_t next = 100;
    auto prog = malum::storage::issue(100, 10, 512, 4, [&](malum::storage::Chunk c) noexcept {
        assert(c.lba == next);
        next += c.blocks;
        return c.lba < 108; // fail on 3rd chunk (lba=108, blocks=2)
    });
    assert(!prog.complete && prog.bytes == 8 * 512);

    std::string order;
    malum::storage::Chunk ch{0, 0, 1, 512};
    assert(malum::storage::buffered(
        ch, true,
        [&](uint64_t, uint64_t) noexcept {
            order += "C";
            return true;
        },
        [&](uint64_t, uint32_t) noexcept {
            order += "D";
            return true;
        }));
    assert(order == "CD");
    order.clear();
    assert(malum::storage::buffered(
        ch, false,
        [&](uint64_t, uint64_t) noexcept {
            order += "C";
            return true;
        },
        [&](uint64_t, uint32_t) noexcept {
            order += "D";
            return true;
        }));
    assert(order == "DC");
}

void test_usb_attachment() {
    using namespace malum::usb_stor;
    static constexpr auto drive = Attachment::ticket(17, 1, 3);
    static constexpr auto next = Attachment::ticket(18, 1, 3);

    auto cancel_unfinished = [](bool publishing, bool deferred) {
        Attachment slot{};
        assert(slot.claim(drive));
        BulkDeviceConfig transport{};
        transport.owner = &slot;
        transport.ticket = drive;
        assert(transport.connected() && !slot.available(17));
        if (deferred) assert(slot.defer(drive));
        if (publishing) assert(slot.begin(drive, deferred));
        assert(!slot.detach(0, 3, [] { assert(false); }));
        assert(!slot.detach(1, 2, [] { assert(false); }));
        assert(slot.detach(1, 3, [] { assert(false); }));
        assert(!slot.detach(1, 3, [] { assert(false); }));
        assert(!slot.claim(next));
        assert(!slot.defer(drive) && !slot.publish(drive));
        assert(!slot.available(17) && !transport.connected());
        slot.abandon(drive);
        assert(slot.claim(next));
        assert(!slot.available(17) && !transport.connected());
        assert(slot.begin(next, false));
        assert(slot.publish(next));
        slot.abandon(drive);
        assert(slot.available(18) && !slot.available(17));
        assert(!transport.connected());
    };
    cancel_unfinished(false, false);
    cancel_unfinished(true, false);
    cancel_unfinished(true, true);

    auto reuse = [](bool deferred) {
        Attachment slot{};
        assert(slot.claim(drive));
        if (deferred) {
            assert(slot.defer(drive));
        } else {
            assert(slot.begin(drive, false));
            assert(slot.publish(drive));
        }
        const auto stale = slot.current();
        assert(slot.available(17));
        int calls = 0;
        assert(slot.detach(1, 3, [&] {
            assert(!slot.available(17));
            assert(!slot.claim(next));
            assert(!slot.detach(1, 3, [] { assert(false); }));
            ++calls;
        }));
        assert(calls == 1 && slot.claim(next));
        assert(slot.defer(next));
        assert(!slot.begin(stale, true));
        assert(slot.available(18));
        assert(slot.begin(next, true));
        slot.abandon(next);
        assert(slot.claim(drive));
        slot.abandon(drive);
        assert(slot.claim(next));
    };
    reuse(true);
    reuse(false);

    for (int n = 0; n < 128; ++n) {
        Attachment slot{};
        assert(slot.claim(drive));
        assert(!slot.begin(drive, true));
        assert(slot.defer(drive));
        assert(!slot.begin(drive, false));
        bool attaching = false;
        bool worker = false;
        std::thread other([&] { worker = slot.begin(slot.current(), true); });
        attaching = slot.begin(drive, true);
        other.join();
        assert(attaching != worker);
        assert(slot.publish(drive));
        assert(!slot.publish(drive));
    }
}

void test_usb_bot() {
    using namespace malum::usb_stor;
    using namespace malum::usb_stor::bot;

    constexpr auto small = blocks(false, false, 0x11223344, 0x100);
    constexpr auto wide = blocks(true, false, 0x1020304050607080ULL, 0x23456789);
    const uint8_t read10[] = {0x28, 0, 0x11, 0x22, 0x33, 0x44, 0, 1, 0, 0};
    const uint8_t write16[] = {0x8a, 0, 16, 32, 48, 64, 80, 96, 112, 128, 0x23, 0x45, 0x67, 0x89, 0, 0};
    assert(small.length == sizeof(read10) && std::memcmp(read10, small.bytes, small.length) == 0);
    assert(wide.length == sizeof(write16) && std::memcmp(write16, wide.bytes, wide.length) == 0);
    static_assert(blocks(true, false, UINT32_MAX, 512).bytes[0] == 0x2a);
    static_assert(blocks(false, false, UINT64_C(1) << 32, 1).bytes[0] == 0x88);
    static_assert(blocks(false, true, 1, 1).length == 16);
    static_assert(capacity16.bytes[13] == 32 && capacity16.bytes[1] == 16);

    struct Disk {
        uint8_t request[31]{};
        uint8_t response[13] = {'U', 'S', 'B', 'S', 4, 3, 2, 1};
        unsigned calls = 0;
        unsigned command_stalls = 0;
        unsigned data_stalls = 0;
        unsigned status_stalls = 0;
        unsigned clears_in = 0;
        unsigned clears_out = 0;
        unsigned data_bytes = 36;
        unsigned status_bytes = 13;
        bool data_in = true;

        static bool transfer(const BulkDeviceConfig &port, bool input, void *p, uint32_t size,
                             uint32_t *done) noexcept {
            auto &d = *static_cast<Disk *>(port.transport_ctx);
            if (++d.calls == 1) {
                assert(!input && size == sizeof(d.request));
                std::memcpy(d.request, p, size);
                *done = size;
                return !d.command_stalls;
            }
            if (d.calls == 2 && d.request[8]) {
                assert(input == d.data_in && size == d.request[8]);
                *done = d.data_bytes;
                return !d.data_stalls;
            }
            assert(input && size == sizeof(d.response));
            if (d.status_stalls) {
                --d.status_stalls;
                return false;
            }
            std::memcpy(p, d.response, d.status_bytes);
            *done = d.status_bytes;
            return true;
        }

        static bool clear(const BulkDeviceConfig &port, bool input) noexcept {
            auto &d = *static_cast<Disk *>(port.transport_ctx);
            ++(input ? d.clears_in : d.clears_out);
            return true;
        }

        Failure run(Command c = inquiry, unsigned bytes = 36) {
            BulkDeviceConfig cfg{};
            cfg.transport_ctx = this;
            cfg.bulk_xfer = transfer;
            cfg.recover_stall = clear;
            uint8_t buf[36]{};
            return Transport(cfg).execute(0x01020304, c, data_in, bytes ? buf : nullptr, bytes).failure;
        }
    };

    Disk d;
    assert(d.run() == Failure::none);
    const uint8_t wanted[31] = {'U', 'S', 'B', 'C', 4, 3, 2, 1, 36, 0, 0, 0, 128, 0, 6, 0x12, 0, 0, 0, 36};
    assert(std::memcmp(wanted, d.request, 31) == 0 && d.calls == 3);
    d = {};
    d.data_in = false;
    assert(d.run(flush, 0) == Failure::none && d.calls == 2 && d.request[12] == 0);
    d = {};
    d.command_stalls = 1;
    assert(d.run() == Failure::command && d.calls == 1 && d.clears_out == 1);
    d = {};
    d.data_stalls = 1;
    d.data_in = false;
    assert(d.run(blocks(true, false, 0, 1)) == Failure::data && d.calls == 3 && d.clears_out == 1);
    d = {};
    d.data_bytes = 12;
    d.response[8] = 24;
    assert(d.run() == Failure::none);
    d = {};
    d.data_bytes = 12;
    assert(d.run(blocks(false, false, 0, 1)) == Failure::short_data && d.calls == 3);
    d = {};
    d.response[8] = 1;
    assert(d.run(blocks(false, true, 1, 1)) == Failure::residue);
    d = {};
    d.status_stalls = 1;
    assert(d.run() == Failure::none && d.calls == 4 && d.clears_in == 1);
    d = {};
    d.status_stalls = 2;
    assert(d.run() == Failure::status && d.calls == 4 && d.clears_in == 1);
    for (unsigned i = 0; i < 8; ++i) {
        d = {};
        d.response[i] ^= 1;
        assert(d.run() == Failure::invalid_status);
    }
    for (unsigned n = 0; n < 13; ++n) {
        d = {};
        d.status_bytes = n;
        assert(d.run() == Failure::invalid_status);
    }
    d = {};
    d.response[12] = 1;
    assert(d.run() == Failure::device);
    d = {};
    assert(d.run(Command{}) == Failure::command && d.calls == 0);
    assert(d.run(Command{17, {}}) == Failure::command && d.calls == 0);
}

// Pectin cd33c44: TEST UNIT READY is polled by the xHCI worker, never slept on.
void test_usb_readiness() {
    using namespace malum::usb_stor::bot;
    using State = Readiness::State;

    Readiness probe{};
    // Fixed-format reply captured from the 152d:0562 bridge during boot (NOT READY, becoming ready).
    uint8_t bytes[18] = {0x70, 0, 2, 0, 0, 0, 0, 10, 0, 0, 0, 0, 4, 1};
    // CHECK CONDITION in a valid CSW. (Designated initializers trip -Wmissing-designated-field-initializers.)
    const auto check_condition = [] {
        Result r{};
        r.failure = Failure::device;
        r.status = 1;
        return r;
    };
    Result check = check_condition();
    Result response{};
    response.transferred = 18;
    unsigned tests = 0, senses = 0;
    auto execute = [&](const Command &cmd, void *data, uint32_t size) {
        if (cmd.bytes[0] == ready.bytes[0]) {
            assert(!data && !size);
            ++tests;
            return check;
        }
        assert(cmd.bytes[0] == sense.bytes[0] && size == sizeof(bytes));
        ++senses;
        std::memcpy(data, bytes, size);
        return response;
    };

    // Becoming ready: retry every 250 ms without blocking, then succeed.
    uint64_t now = 123;
    for (unsigned i = 0; i < 6; ++i) {
        assert(probe.poll(now, execute) == State::pending);
        assert(!probe.due(now + 249999) && probe.due(now + 250000));
        assert(probe.poll(now + 249999, execute) == State::pending);
        now += 250000;
    }
    check = {};
    assert(probe.poll(now, execute) == State::ready && !probe.next_us);
    assert(tests == 7 && senses == 6);
    probe = {};
    assert(probe.poll(now, execute) == State::ready && !probe.next_us);
    assert(tests == 8 && senses == 6);

    // The 30 s budget runs from the first check.
    check = check_condition();
    probe = {};
    assert(probe.poll(now, execute) == State::pending);
    assert(probe.poll(now + Readiness::timeout_us, execute) == State::failed);
    assert(tests == 9 && senses == 7 && !probe.next_us);
    // Interleaving a second LUN must not extend the first one's deadline.
    probe = {};
    Readiness other{};
    assert(probe.poll(now, execute) == State::pending);
    assert(other.poll(now + 1000000, execute) == State::pending);
    assert(probe.poll(now + Readiness::timeout_us - 1, execute) == State::pending);
    assert(probe.next_us == now + Readiness::timeout_us);
    assert(probe.poll(now + Readiness::timeout_us, execute) == State::failed);
    check = {};
    assert(other.poll(now + Readiness::timeout_us, execute) == State::ready);

    // Anything but "becoming ready" or UNIT ATTENTION in valid current sense fails at once.
    check = check_condition();
    auto rejected = [&] {
        probe = {};
        assert(probe.poll(now, execute) == State::failed && !probe.next_us);
    };
    bytes[13] = 2; // An initialization command is required.
    rejected();
    bytes[13] = 1;
    response.failure = Failure::invalid_status;
    rejected();
    response.failure = Failure::none;
    bytes[7] = 5;
    rejected();
    bytes[7] = 10;
    response.transferred = 13;
    rejected();
    response.transferred = 18;
    response.residue = 5;
    rejected();
    response.residue = 0;
    bytes[0] = 0xf0; // VALID refers to the information field in fixed format.
    probe = {};
    assert(probe.poll(now, execute) == State::pending);
    bytes[0] = 0x71; // Deferred error
    rejected();
    bytes[0] = 0x72; // Descriptor format
    bytes[1] = 2;
    bytes[2] = 4;
    bytes[3] = 1;
    response.transferred = 8;
    probe = {};
    assert(probe.poll(now, execute) == State::pending);
    bytes[0] = 0x73;
    rejected();

    // UNIT ATTENTION retries every 50 ms, at most 5 times.
    bytes[0] = 0x72;
    bytes[1] = 6;
    probe = {};
    for (unsigned i = 0; i < 5; ++i) {
        assert(probe.poll(now, execute) == State::pending);
        now += 50000;
    }
    assert(probe.poll(now, execute) == State::failed && !probe.next_us);

    // Without CHECK CONDITION there is no sense to read.
    const auto before = senses;
    check.status = 2;
    rejected();
    check.failure = Failure::invalid_status;
    rejected();
    assert(senses == before);
}

} // namespace

int main(int argc, char **argv) {
    if (argc != 2) {
        std::fprintf(stderr, "usage: %s <case>\n", argv[0]);
        return 2;
    }
    const std::string c = argv[1];
    if (c == "bootdev_partuuid")
        test_bootdev_partuuid();
    else if (c == "bootdev_last_token_and_malformed")
        test_bootdev_last_token_and_malformed();
    else if (c == "bootdev_existing_and_fallbacks")
        test_bootdev_existing_and_fallbacks();
    else if (c == "bootdev_other_disks_wait")
        test_bootdev_other_disks_wait();
    else if (c == "bootdev_root_is_on")
        test_bootdev_root_is_on();
    else if (c == "gpt_and_block_io")
        test_gpt_and_block_io();
    else if (c == "usb_attachment")
        test_usb_attachment();
    else if (c == "usb_bot")
        test_usb_bot();
    else if (c == "usb_readiness")
        test_usb_readiness();
    else {
        std::fprintf(stderr, "unknown case: %s\n", argv[1]);
        return 2;
    }
    return 0;
}
