/* Ported from Pectin (github.com/Cosmo/pectin, 60541f9) by Cosmo; used with permission.
 *
 * Startup drive selection for Raspberry Pi 5. See boot_device.hpp for the design.
 */

#include "boot_device.hpp"
#include "firmware_fdt.hpp"
#include "netdisk.hpp"
#include "partition_map.hpp"
#include "rp1_interrupts.hpp"
#include "vma2_kpi.hpp"

namespace malum::bootdev {

namespace {

inline constexpr uint32_t kFdtMagic = 0xd00dfeedu;
inline constexpr uint32_t kFdtHeaderSize = firmware::kFirmwareFdtHeader;
inline constexpr uint32_t kFdtBeginNode = 1u;
inline constexpr uint32_t kFdtEndNode = 2u;
inline constexpr uint32_t kFdtProp = 3u;
inline constexpr uint32_t kFdtNop = 4u;
inline constexpr uint32_t kFdtEnd = 9u;
inline constexpr uint32_t kMaxDepth = 16u;

/* Raspberry Pi BOOT_ORDER / /chosen/bootloader boot-mode codes. */
inline constexpr uint32_t kBootModeSd = 1u;
inline constexpr uint32_t kBootModeNetwork = 2u;
inline constexpr uint32_t kBootModeRpiboot = 3u;
inline constexpr uint32_t kBootModeUsbMsd = 4u;
inline constexpr uint32_t kBootModeNvme = 6u;
inline constexpr uint32_t kBootModeHttp = 7u;

/* GPT stores the first three GUID fields little-endian. */
inline constexpr uint8_t kGptByteOrder[16] = {3, 2, 1, 0, 5, 4, 7, 6, 8, 9, 10, 11, 12, 13, 14, 15};
inline constexpr char kPartUuidToken[] = "root=PARTUUID=";

enum NodeKind : uint8_t {
    kOther = 0,
    kRoot,
    kChosen,
    kBootloader,
    kBootloaderUsb,
    kPower,
    kAxi,
    kPcie1,
    kEth
};

/* max-link-speed is one big-endian cell. Out-of-range values mean "not given". */
inline constexpr uint8_t kGenCells[][4] = {
    {0, 0, 0, 1}, {0, 0, 0, 3}, {0, 0, 0, 0}, {0, 0, 0, 4}, {1, 0, 0, 3}};
static_assert(pcie_link_speed_cell(kGenCells[0], 4u) == 1u && pcie_link_speed_cell(kGenCells[1], 4u) == 3u);
static_assert(pcie_link_speed_cell(kGenCells[2], 4u) == 0u && pcie_link_speed_cell(kGenCells[3], 4u) == 0u);
static_assert(pcie_link_speed_cell(kGenCells[4], 4u) == 0u && pcie_link_speed_cell(kGenCells[1], 8u) == 0u);
static_assert(pcie_link_speed_cell(nullptr, 0u) == 0u);

/* The Data volume is mounted a few seconds after root. This limit is for starts without one (single-user mode,
 * a recovery system), which get the other disks late instead of never. */
inline constexpr uint32_t kOtherDisksWaitMs = 60000u;

struct State {
    bool enabled;
    bool root_known; /* IOFindBSDRoot is done */
    void (*publish_others)();
    bool fdt_ok;
    bool have_boot_mode;
    bool have_partition;
    bool have_rsts;
    bool have_power_reset;
    uint32_t rsts;
    uint32_t power_reset;
    bool have_usb;
    uint32_t boot_mode;
    uint32_t partition;
    uint32_t usb_version;
    uint32_t usb_port;
    uint32_t usb_route;
    uint32_t usb_lun;
    Transport transport;
    bool recorded;         /* cmdline.txt named the startup partition */
    bool record_malformed; /* a root=PARTUUID= token was present but not a GPT GUID */
    bool matching_installed;
    uint8_t canonical[16]; /* RFC 4122 byte order (uuid_parse) */
    uint8_t gpt[16];       /* GPT on-disk byte order */
    char text[37];         /* upper-case, as IOGUIDPartitionScheme publishes "UUID" */
    uint32_t record_hits;  /* disks published pre-root because they hold the partition */
    uint32_t pcie1_speed;  /* max-link-speed on /axi/pcie@1000110000, 0 = not given */
    bool have_eth_mac;     /* ethernet@100000 carried local-mac-address / mac-address */
    uint8_t eth_mac[6];
    char *cmdline; /* /chosen bootargs, NUL-terminated; on the heap, the kext's RW segment is small */
};
State g{};

inline uint32_t be32(const uint8_t *p) noexcept {
    return firmware::load_be32(p);
}

inline uint64_t le64(const uint8_t *p) noexcept {
    uint64_t v = 0;
    for (uint32_t i = 0; i < 8u; ++i)
        v |= static_cast<uint64_t>(p[i]) << (8u * i);
    return v;
}

bool str_eq(const char *a, const char *b) noexcept {
    while (*a && *a == *b) {
        ++a;
        ++b;
    }
    return *a == *b;
}

bool bytes_eq(const uint8_t *a, const uint8_t *b, size_t n) noexcept {
    for (size_t i = 0; i < n; ++i) {
        if (a[i] != b[i]) return false;
    }
    return true;
}

void copy_str(char *dst, size_t dst_len, const char *src) noexcept {
    if (!dst || dst_len == 0u) return;
    size_t i = 0;
    for (; src[i] && i + 1u < dst_len; ++i)
        dst[i] = src[i];
    dst[i] = '\0';
}

void format_uuid(const uint8_t (&c)[16], char (&out)[37]) noexcept {
    static constexpr char kHex[] = "0123456789ABCDEF";
    size_t o = 0;
    for (uint32_t i = 0; i < 16u; ++i) {
        if (i == 4u || i == 6u || i == 8u || i == 10u) out[o++] = '-';
        out[o++] = kHex[c[i] >> 4];
        out[o++] = kHex[c[i] & 0xFu];
    }
    out[o] = '\0';
}

const char *boot_mode_name(uint32_t mode) noexcept {
    switch (mode) {
    case kBootModeSd:
        return "SD card";
    case kBootModeNetwork:
        return "network";
    case kBootModeRpiboot:
        return "RPIBOOT";
    case kBootModeUsbMsd:
        return "USB mass storage";
    case kBootModeNvme:
        return "NVMe";
    case kBootModeHttp:
        return "HTTP";
    default:
        return "unknown";
    }
}

const char *transport_name(Transport t) noexcept {
    switch (t) {
    case Transport::Sd:
        return "SD";
    case Transport::Usb:
        return "USB";
    case Transport::Nvme:
        return "NVMe";
    case Transport::Net:
        return "network";
    case Transport::Other:
        return "other";
    default:
        return "unknown";
    }
}

/* cmdline.txt reaches /chosen "bootargs" (the firmware may prepend its own arguments).
 * The last root=PARTUUID= token wins. */
void parse_bootargs(const uint8_t *s, uint32_t len) noexcept {
    constexpr uint32_t kTokLen = sizeof(kPartUuidToken) - 1u;
    if (!g.cmdline && len < 4096u && (g.cmdline = static_cast<char *>(kpi_IOMallocData(len + 1u)))) {
        mem_copy(g.cmdline, s, len);
        g.cmdline[len] = '\0';
    }
    uint32_t i = 0;
    while (i < len && s[i]) {
        while (i < len && (s[i] == ' ' || s[i] == '\t' || s[i] == '\n' || s[i] == '\r'))
            ++i;
        const uint32_t start = i;
        while (i < len && s[i] && s[i] != ' ' && s[i] != '\t' && s[i] != '\n' && s[i] != '\r')
            ++i;
        const uint32_t tok_len = i - start;
        if (tok_len < kTokLen ||
            !bytes_eq(s + start, reinterpret_cast<const uint8_t *>(kPartUuidToken), kTokLen)) {
            continue;
        }
        char value[40]{};
        const uint32_t vlen = tok_len - kTokLen;
        uint8_t canonical[16]{};
        bool ok = (vlen == 36u);
        if (ok) {
            mem_copy(value, s + start + kTokLen, vlen);
            ok = kpi_uuid_parse(value, canonical) == 0;
        }
        if (ok) {
            bool zero = true;
            for (uint8_t b : canonical)
                zero = zero && b == 0u;
            ok = !zero;
        }
        if (!ok) {
            g.recorded = false;
            g.record_malformed = true;
            continue;
        }
        g.recorded = true;
        g.record_malformed = false;
        mem_copy(g.canonical, canonical, sizeof(canonical));
    }
    if (g.recorded) {
        for (uint32_t k = 0; k < 16u; ++k)
            g.gpt[k] = g.canonical[kGptByteOrder[k]];
        format_uuid(g.canonical, g.text);
    }
}

void take_prop(NodeKind kind, const char *name, const uint8_t *val, uint32_t len) noexcept {
    const bool u32 = (len == 4u);
    if (kind == kChosen && str_eq(name, "bootargs")) {
        parse_bootargs(val, len);
    } else if (kind == kBootloader && u32 && str_eq(name, "boot-mode")) {
        g.boot_mode = be32(val);
        g.have_boot_mode = true;
    } else if (kind == kBootloader && u32 && str_eq(name, "partition")) {
        g.partition = be32(val);
        g.have_partition = true;
    } else if (kind == kBootloader && u32 && (str_eq(name, "rsts") || str_eq(name, "pm_rsts"))) {
        g.rsts = be32(val);
        g.have_rsts = true;
    } else if (kind == kPower && u32 && str_eq(name, "power_reset")) {
        g.power_reset = be32(val);
        g.have_power_reset = true;
    } else if (kind == kBootloaderUsb && u32) {
        g.have_usb = true;
        if (str_eq(name, "usb-version"))
            g.usb_version = be32(val);
        else if (str_eq(name, "root-hub-port-number"))
            g.usb_port = be32(val);
        else if (str_eq(name, "route-string"))
            g.usb_route = be32(val);
        else if (str_eq(name, "lun"))
            g.usb_lun = be32(val);
    } else if (kind == kPcie1 && str_eq(name, "max-link-speed")) {
        g.pcie1_speed = pcie_link_speed_cell(val, len);
    } else if (kind == kEth && len == 6u &&
               (str_eq(name, "local-mac-address") || str_eq(name, "mac-address"))) {
        /* The firmware patches the board MAC in here on every Pi 5 / CM5 EEPROM, including
         * releases without the GET_BOARD_MAC_ADDRESS mailbox tag. First one found wins. */
        if (!g.have_eth_mac) {
            mem_copy(g.eth_mac, val, sizeof(g.eth_mac));
            g.have_eth_mac = true;
        }
    }
}

/* Bounds-checked walk of a flattened device tree (devicetree.org spec v17). */
const char *walk_fdt(const uint8_t *b, uint32_t size) noexcept {
    if (size < kFdtHeaderSize || be32(b) != kFdtMagic) return "bad FDT magic";
    const uint32_t total = be32(b + 4);
    const uint32_t off_struct = be32(b + 8);
    const uint32_t off_strings = be32(b + 12);
    const uint32_t version = be32(b + 20);
    const uint32_t size_strings = be32(b + 32);
    const uint32_t size_struct = be32(b + 36);
    if (total > size || version < 17u) return "unsupported FDT header";
    if (off_struct > total || size_struct > total - off_struct || off_strings > total ||
        size_strings > total - off_strings || (off_struct & 3u) != 0u) {
        return "FDT blocks out of range";
    }
    const uint8_t *strings = b + off_strings;
    const uint8_t *p = b + off_struct;
    const uint8_t *end = p + size_struct;
    NodeKind kinds[kMaxDepth]{};
    uint32_t depth = 0;
    while (p + 4 <= end) {
        const uint32_t tok = be32(p);
        p += 4;
        if (tok == kFdtBeginNode) {
            const uint8_t *name = p;
            while (p < end && *p)
                ++p;
            if (p >= end) return "unterminated FDT node name";
            const uint32_t name_len = static_cast<uint32_t>(p - name);
            p = name + ((name_len + 1u + 3u) & ~3u);
            if (depth >= kMaxDepth) return "FDT nesting too deep";
            const NodeKind parent = depth ? kinds[depth - 1u] : kOther;
            NodeKind kind = kOther;
            const char *n = reinterpret_cast<const char *>(name);
            if (depth == 0u)
                kind = kRoot;
            else if (parent == kRoot && str_eq(n, "chosen"))
                kind = kChosen;
            else if (parent == kChosen && str_eq(n, "bootloader"))
                kind = kBootloader;
            else if (parent == kBootloader && str_eq(n, "usb"))
                kind = kBootloaderUsb;
            else if (parent == kChosen && str_eq(n, "power"))
                kind = kPower;
            else if (parent == kRoot && str_eq(n, "axi"))
                kind = kAxi;
            else if (parent == kAxi && str_eq(n, "pcie@1000110000"))
                kind = kPcie1;
            else if (str_eq(n, "ethernet@100000")) /* /axi/pcie@1000120000/rp1/ethernet@100000 */
                kind = kEth;
            kinds[depth++] = kind;
        } else if (tok == kFdtEndNode) {
            if (depth == 0u) return "unbalanced FDT node end";
            --depth;
        } else if (tok == kFdtProp) {
            if (p + 8 > end) return "truncated FDT property";
            const uint32_t len = be32(p);
            const uint32_t nameoff = be32(p + 4);
            p += 8;
            if (len > static_cast<uint32_t>(end - p)) return "FDT property runs past the block";
            if (nameoff >= size_strings) return "FDT property name out of range";
            const uint8_t *nm = strings + nameoff;
            const uint8_t *nm_end = strings + size_strings;
            const uint8_t *q = nm;
            while (q < nm_end && *q)
                ++q;
            if (q >= nm_end) return "unterminated FDT property name";
            const auto *key = reinterpret_cast<const char *>(nm);
            if (depth) take_prop(kinds[depth - 1u], key, p, len);
            p += (len + 3u) & ~3u;
        } else if (tok == kFdtNop) {
            continue;
        } else if (tok == kFdtEnd) {
            return depth == 0u ? nullptr : "FDT ends inside a node";
        } else {
            return "unknown FDT token";
        }
    }
    return "FDT has no end token";
}

/* Copies the firmware FDT (recorded by Stage-1) into kernel memory. The FDT lies
 * below the EL2 stub in DRAM that XNU never manages (Stage-1 checks this), so nothing has
 * overwritten it; it is read through an uncached mapping with aligned 32-bit loads.
 * Free the copy with release_firmware_fdt(). */
const char *copy_firmware_fdt(uint8_t *&copy, uint32_t &length) noexcept {
    IORegistryEntry *chosen = kpi_IOBSDRegistryEntryForDeviceTree(const_cast<char *>("/chosen"));
    if (!chosen) return "IODeviceTree:/chosen not found";
    OSObject *prop = kpi_IORegistryEntry_copyProperty(chosen, "firmware-fdt");
    kpi_OSObject_release(reinterpret_cast<const OSObject *>(chosen));
    if (!prop) return "no /chosen firmware-fdt (kernel image packed without Stage-1 FDT handover)";
    const char *why = nullptr;
    uint64_t pa = 0;
    uint64_t size = 0;
    if (!kpi_OSMetaClassBase_metaCast(prop, "OSData")) {
        why = "/chosen firmware-fdt is not data";
    } else {
        const auto *bytes = static_cast<const uint8_t *>(kpi_OSData_getBytesNoCopy(prop));
        if (!bytes || kpi_OSData_getLength(prop) != 16u) {
            why = "/chosen firmware-fdt has the wrong size";
        } else {
            pa = le64(bytes);
            size = le64(bytes + 8);
        }
    }
    kpi_OSObject_release(prop);
    if (why) return why;
    if (pa == 0u) return "the firmware handed over no valid FDT in x0 (Stage-1 left firmware-fdt empty)";
    if (!firmware::range_valid(pa, size)) return "firmware-fdt range is invalid";

    const uint64_t page_base = pa & ~(static_cast<uint64_t>(kHostPageSize) - 1u);
    const uint64_t offset = pa - page_base;
    const uint64_t map_len =
        (offset + size + kHostPageSize - 1u) & ~(static_cast<uint64_t>(kHostPageSize) - 1u);
    const uintptr_t va = kpi_ml_io_map(page_base, map_len);
    if (!va) return "could not map the firmware FDT";
    const uint32_t words = static_cast<uint32_t>((size + 3u) / 4u);
    copy = static_cast<uint8_t *>(kpi_IOMallocData(static_cast<size_t>(words) * 4u));
    if (!copy) return "out of memory copying the firmware FDT";
    const auto *src = reinterpret_cast<const volatile uint32_t *>(va + offset);
    for (uint32_t i = 0; i < words; ++i) {
        const uint32_t w = src[i];
        mem_copy(copy + 4u * i, &w, 4u);
    }
#if defined(__aarch64__)
    __asm__ volatile("dmb ld" ::: "memory");
#else
    __atomic_thread_fence(__ATOMIC_ACQUIRE);
#endif
    length = static_cast<uint32_t>(size);
    return nullptr;
}

void release_firmware_fdt(uint8_t *copy, uint32_t length) noexcept {
    kpi_IOFreeData(copy, (static_cast<size_t>(length) + 3u) & ~static_cast<size_t>(3u));
}

/* Copies the firmware FDT and parses it. */
const char *read_firmware_fdt() noexcept {
    uint8_t *copy = nullptr;
    uint32_t size = 0;
    const char *why = copy_firmware_fdt(copy, size);
    if (why) return why;
    why = walk_fdt(copy, size);
    release_firmware_fdt(copy, size);
    if (!why) g.fdt_ok = true;
    return why;
}

bool install_root_matching() noexcept {
    IORegistryEntry *chosen = kpi_IOBSDRegistryEntryForDeviceTree(const_cast<char *>("/chosen"));
    if (!chosen) return false;
    OSObject *existing = kpi_IORegistryEntry_copyProperty(chosen, "root-matching");
    OSObject *boot_uuid = kpi_IORegistryEntry_copyProperty(chosen, "boot-uuid");
    bool ok = false;
    if (existing || boot_uuid) {
        klog("[MALUM-BOOT] /chosen already selects root (%s); the recorded partition is not installed\n",
             existing ? "root-matching" : "boot-uuid");
    } else {
        /* XNU IOFindBSDRoot: OSUnserializeXML(/chosen "root-matching") before rd= / boot-uuid. */
        char xml[256];
        size_t n = 0;
        auto put = [&](const char *s) noexcept {
            while (*s && n + 1u < sizeof(xml))
                xml[n++] = *s++;
        };
        put("<dict><key>IOProviderClass</key><string>IOMedia</string>"
            "<key>IOPropertyMatch</key><dict><key>UUID</key><string>");
        put(g.text);
        put("</string></dict></dict>");
        xml[n] = '\0';
        if (OSData *data = kpi_OSData_withBytes(xml, static_cast<unsigned int>(n + 1u))) {
            ok = kpi_IORegistryEntry_setPropObj(chosen, "root-matching", reinterpret_cast<OSObject *>(data));
            kpi_OSObject_release(reinterpret_cast<const OSObject *>(data));
        }
    }
    if (existing) kpi_OSObject_release(existing);
    if (boot_uuid) kpi_OSObject_release(boot_uuid);
    kpi_OSObject_release(reinterpret_cast<const OSObject *>(chosen));
    return ok;
}

/* Copies an OSString property; false if absent or too long. */
bool string_property(const IORegistryEntry *entry, const char *key, char *out, size_t cap) noexcept {
    OSObject *prop = kpi_IORegistryEntry_copyProperty(entry, key);
    if (!prop) return false;
    bool ok = false;
    if (const OSObject *str = kpi_OSMetaClassBase_metaCast(prop, "OSString")) {
        if (const char *text = kpi_OSString_getCStringNoCopy(str)) {
            size_t n = 0;
            while (n + 1u < cap && text[n]) {
                out[n] = text[n];
                ++n;
            }
            out[n] = '\0';
            ok = n != 0u && !text[n];
        }
    }
    kpi_OSObject_release(prop);
    return ok;
}

/* True if the volume lies below the IOMedia that became root (volume, container, APFS media,
 * container scheme, partition). */
bool below_root(const IORegistryEntry *volume, uint64_t root_id) noexcept {
    IORegistryEntry *entry = kpi_IORegistryEntry_copyParentEntry(volume, kpi_gIOServicePlane);
    for (unsigned int depth = 0; entry && depth < 8u; ++depth) {
        if (kpi_IORegistryEntry_getRegistryEntryID(entry) == root_id) {
            kpi_OSObject_release(reinterpret_cast<const OSObject *>(entry));
            return true;
        }
        IORegistryEntry *parent = kpi_IORegistryEntry_copyParentEntry(entry, kpi_gIOServicePlane);
        kpi_OSObject_release(reinterpret_cast<const OSObject *>(entry));
        entry = parent;
    }
    if (entry) kpi_OSObject_release(reinterpret_cast<const OSObject *>(entry));
    return false;
}

/* Volume roles as APFS stores them ("RoleValue"). */
inline constexpr uint64_t kRoleData = 0x40u;

bool has_role(const IORegistryEntry *volume, uint64_t role) noexcept {
    OSObject *prop = kpi_IORegistryEntry_copyProperty(volume, "RoleValue");
    if (!prop) return false;
    const OSObject *number = kpi_OSMetaClassBase_metaCast(prop, "OSNumber");
    const bool same = number && kpi_OSNumber_unsigned64BitValue(number) == role;
    kpi_OSObject_release(prop);
    return same;
}

/* The volume group of the first volume on the root partition that APFS has mounted, or of the first one with
 * `role` if that isn't 0: "VolGroupMntFromName" appears on a volume ("/dev/disk5s1") when it is mounted. */
bool mounted_group(uint64_t root_id, char (&out)[37], uint64_t role = 0u) noexcept {
    OSDictionary *matching = kpi_IOService_serviceMatching("AppleAPFSVolume", nullptr);
    if (!matching) return false;
    bool found = false;
    if (void *iterator = kpi_IOService_getMatchingServices(matching)) {
        auto *iter_obj = static_cast<OSObject *>(iterator);
        if (const OSObject *collection = kpi_OSMetaClassBase_metaCast(iter_obj, "OSCollectionIterator")) {
            auto *iter = const_cast<OSObject *>(collection);
            while (OSObject *entry = found ? nullptr : kpi_OSCollectionIterator_getNextObject(iter)) {
                const auto *volume = reinterpret_cast<const IORegistryEntry *>(entry);
                char from[40];
                char text[40];
                uint8_t id[16]{};
                uint8_t any = 0;
                if (!string_property(volume, "VolGroupMntFromName", from, sizeof(from)) ||
                    !string_property(volume, "VolGroupUUID", text, sizeof(text)) ||
                    (role && !has_role(volume, role)) || !below_root(volume, root_id) ||
                    kpi_uuid_parse(text, id) != 0) {
                    continue;
                }
                for (uint8_t b : id)
                    any |= b;
                if (!any) continue;
                format_uuid(id, out);
                found = true;
            }
        }
        kpi_OSObject_release(iter_obj);
    }
    kpi_OSObject_release(reinterpret_cast<const OSObject *>(matching));
    return found;
}

void boot_uuid_thread(void *arg) noexcept {
    const uint64_t root_id = reinterpret_cast<uintptr_t>(arg);
    char text[37]{};
    bool ok = false;
    unsigned int tries = 0;
    while (tries < 600u && !(ok = mounted_group(root_id, text))) {
        ++tries;
        kpi_IOSleep(100u);
    }
    IORegistryEntry *chosen =
        ok ? kpi_IOBSDRegistryEntryForDeviceTree(const_cast<char *>("/chosen")) : nullptr;
    if (chosen) {
        if (OSObject *existing = kpi_IORegistryEntry_copyProperty(chosen, "boot-uuid")) {
            kpi_OSObject_release(existing);
            klog("[MALUM-BOOT] /chosen boot-uuid already set; kept\n");
        } else if (OSData *data = kpi_OSData_withBytes(text, sizeof(text))) {
            const bool set =
                kpi_IORegistryEntry_setPropObj(chosen, "boot-uuid", reinterpret_cast<OSObject *>(data));
            kpi_OSObject_release(reinterpret_cast<const OSObject *>(data));
            klog("[MALUM-BOOT] /chosen boot-uuid=%s (startup volume group) %s\n", text,
                 set ? "set" : "NOT set");
        }
        kpi_OSObject_release(reinterpret_cast<const OSObject *>(chosen));
    } else {
        klog("[MALUM-BOOT] no mounted volume group after %u ms; kern.bootuuid stays empty\n", tries * 100u);
    }
    kpi_IOExitThread();
}

void other_disks_thread(void *arg) noexcept {
    const uint64_t root_id = reinterpret_cast<uintptr_t>(arg);
    char text[37]{};
    bool mounted = false;
    uint32_t waited = 0u;
    while (!(mounted = mounted_group(root_id, text, kRoleData)) && waited < kOtherDisksWaitMs) {
        kpi_IOSleep(100u);
        waited += 100u;
    }
    klog("[MALUM-BOOT] startup Data volume %s after %u ms -> publishing the other disks\n",
         mounted ? "mounted" : "NOT mounted", waited);
    g.publish_others();
    kpi_IOExitThread();
}

} // namespace

// PCI matching can precede bootdev::init. Read a bounded copy of the firmware FDT without touching the
// root selection state.
unsigned usb_interrupts() noexcept {
    uint8_t *copy = nullptr;
    uint32_t size = 0;
    if (copy_firmware_fdt(copy, size)) return 0;
    const unsigned mask = rp1::usbInterrupts(firmware::Tree{copy, size});
    release_firmware_fdt(copy, size);
    return mask;
}

bool pcie1_msi() noexcept {
    uint8_t *copy = nullptr;
    uint32_t size = 0;
    if (copy_firmware_fdt(copy, size)) return false;
    const bool wired = rp1::pcie1Msi(firmware::Tree{copy, size});
    release_firmware_fdt(copy, size);
    return wired;
}

void init() noexcept {
    mem_zero(&g, sizeof(g));
    int enabled_arg = 1;
    if (kpi_PE_parse_boot_argn("malum_bootdev", &enabled_arg, sizeof(enabled_arg)) && enabled_arg == 0) {
        g.enabled = false;
        klog("[MALUM-BOOT] deterministic root selection disabled (malum_bootdev=0)\n");
        return;
    }
    g.enabled = true;

    const char *why = read_firmware_fdt();
    if (why) {
        klog("[MALUM-BOOT] firmware device tree unavailable: %s\n", why);
    }
    if (auto *pe = kpi_IOService_getPlatform()) {
        if (g.have_rsts) kpi_IORegistryEntry_setPropU64(pe, "Pi5ResetStatus", g.rsts, 32u);
        if (g.have_power_reset) kpi_IORegistryEntry_setPropU64(pe, "Pi5PowerReset", g.power_reset, 32u);
    }
    klog("[MALUM-BOOT] last reset: PM_RSTS=0x%x (%s) power_reset=0x%x (%s)\n", g.rsts,
         g.have_rsts ? "from firmware" : "not given", g.power_reset,
         g.have_power_reset ? "from firmware" : "not given");
    if (g.have_boot_mode) {
        switch (g.boot_mode) {
        case kBootModeSd:
            g.transport = Transport::Sd;
            break;
        case kBootModeUsbMsd:
            g.transport = Transport::Usb;
            break;
        case kBootModeNvme:
            g.transport = Transport::Nvme;
            break;
        default:
            g.transport = Transport::Other;
            break;
        }
        klog("[MALUM-BOOT] firmware booted from %s (boot-mode %u), boot partition %u\n",
             boot_mode_name(g.boot_mode), g.boot_mode, g.have_partition ? g.partition : 0u);
    } else if (g.fdt_ok) {
        klog("[MALUM-BOOT] firmware device tree has no /chosen/bootloader boot-mode\n");
    }
    if (netdisk::is_root()) g.transport = Transport::Net;
    if (g.have_usb) {
        klog("[MALUM-BOOT] firmware USB boot device: usb-version %u, root-hub-port %u, route 0x%x, "
             "lun %u\n",
             g.usb_version, g.usb_port, g.usb_route, g.usb_lun);
    }
    if (g.record_malformed) {
        klog("[MALUM-BOOT] cmdline.txt root=PARTUUID= is not a GPT partition GUID; ignored\n");
    }
    if (g.recorded) {
        g.matching_installed = install_root_matching();
        klog("[MALUM-BOOT] startup partition recorded on the boot partition: PARTUUID=%s -> %s\n", g.text,
             g.matching_installed ? "root-matching installed (rd= is not used)" : "NOT installed");
        if (!g.matching_installed) g.recorded = false;
    } else {
        klog("[MALUM-BOOT] no startup partition recorded (cmdline.txt root=PARTUUID=); using rd= "
             "with %s disks published first\n",
             transport_name(g.transport));
    }
}

bool is_enabled() noexcept {
    return g.enabled;
}

bool has_recorded_root() noexcept {
    return g.recorded;
}

Transport boot_transport() noexcept {
    return g.transport;
}

uint32_t pcie1_link_speed() noexcept {
    return g.pcie1_speed;
}

bool ethernet_mac(uint8_t out_mac[6]) noexcept {
    if (!out_mac || !g.fdt_ok || !g.have_eth_mac) return false;
    mem_copy(out_mac, g.eth_mac, sizeof(g.eth_mac));
    return true;
}

const char *firmware_cmdline() noexcept {
    return g.fdt_ok && g.cmdline ? g.cmdline : "";
}

bool entry_is_recorded_root(const uint8_t *e) noexcept {
    return g.recorded && storage::gpt::apfs(e) && bytes_eq(e + 16, g.gpt, 16u);
}

bool publish_before_root(Transport transport, bool has_apfs, bool holds_recorded_root,
                         const char *who) noexcept {
    if (!g.enabled) return true;
    bool early = false;
    const char *why = nullptr;
    if (__atomic_load_n(&g.root_known, __ATOMIC_ACQUIRE)) {
        klog("[MALUM-BOOT] %s disk %s came after root -> published with the other disks\n",
             transport_name(transport), who ? who : "");
        return false;
    }
    const bool known = g.transport != Transport::Unknown && g.transport != Transport::Other;
    if (g.recorded) {
        if (!holds_recorded_root) {
            why = "does not hold the recorded startup partition";
        } else if (known && transport != g.transport) {
            why = "holds a copy of the startup partition but the firmware booted from another transport";
        } else {
            early = true;
            why = "holds the recorded startup partition";
            if (__atomic_add_fetch(&g.record_hits, 1u, __ATOMIC_ACQ_REL) > 1u) {
                klog("[MALUM-BOOT] WARNING: PARTUUID=%s is on more than one %s disk; root follows "
                     "the first one published\n",
                     g.text, transport_name(transport));
            }
        }
    } else if (!has_apfs) {
        why = "has no Apple APFS partition";
    } else if (known && transport != g.transport) {
        why = "is not on the firmware boot transport";
    } else {
        early = true;
        why = known ? "has an Apple APFS partition on the firmware boot transport"
                    : "has an Apple APFS partition (boot transport unknown)";
    }
    klog("[MALUM-BOOT] %s disk %s %s -> %s\n", transport_name(transport), who ? who : "", why,
         early ? "startup disk, published now" : "published after root");
    return early;
}

OSDictionary *copy_root_media_matching(char *label, size_t label_len) noexcept {
    if (!g.recorded) return nullptr;
    OSDictionary *matching = kpi_IOService_serviceMatching("IOMedia", nullptr);
    OSObject *props = kpi_OSDictionary_withCapacity(1u);
    OSObject *uuid = kpi_OSString_withCString(g.text);
    const bool ok =
        matching && props && uuid && kpi_OSDictionary_setObject(props, "UUID", uuid) &&
        kpi_OSDictionary_setObject(reinterpret_cast<OSObject *>(matching), "IOPropertyMatch", props);
    if (uuid) kpi_OSObject_release(uuid);
    if (props) kpi_OSObject_release(props);
    if (!ok) {
        if (matching) kpi_OSObject_release(reinterpret_cast<const OSObject *>(matching));
        return nullptr;
    }
    if (label && label_len) {
        copy_str(label, label_len, "PARTUUID=");
        size_t used = 0;
        while (used < label_len && label[used])
            ++used;
        if (used < label_len) copy_str(label + used, label_len - used, g.text);
    }
    return matching;
}

/* The IOMedia with this BSD name (the caller releases it), or nullptr. */
static IORegistryEntry *copy_media(const char *root_name) noexcept {
    OSDictionary *matching = kpi_IOBSDNameMatching(root_name, nullptr);
    if (!matching) return nullptr;
    IORegistryEntry *media = nullptr;
    if (void *iterator = kpi_IOService_getMatchingServices(matching)) {
        auto *iter_obj = static_cast<OSObject *>(iterator);
        if (const OSObject *collection = kpi_OSMetaClassBase_metaCast(iter_obj, "OSCollectionIterator")) {
            auto *iter = const_cast<OSObject *>(collection);
            if (OSObject *entry = kpi_OSCollectionIterator_getNextObject(iter)) {
                kpi_OSObject_retain(entry);
                media = reinterpret_cast<IORegistryEntry *>(entry);
            }
        }
        kpi_OSObject_release(iter_obj);
    }
    kpi_OSObject_release(reinterpret_cast<const OSObject *>(matching));
    return media;
}

bool root_is_on(uint64_t drive_id, const char *root_name) noexcept {
    IORegistryEntry *media = drive_id && root_name && root_name[0] ? copy_media(root_name) : nullptr;
    if (!media) return false;
    const bool below = below_root(media, drive_id);
    kpi_OSObject_release(reinterpret_cast<const OSObject *>(media));
    return below;
}

uint64_t root_resolved(const char *root_name) noexcept {
    __atomic_store_n(&g.root_known, true, __ATOMIC_RELEASE);
    if (!g.enabled || !root_name || !root_name[0]) return 0u;
    IORegistryEntry *media = copy_media(root_name);
    if (!media) {
        klog("[MALUM-BOOT] BSD root %s: no IOMedia found\n", root_name);
        return 0u;
    }
    const uint64_t id = kpi_IORegistryEntry_getRegistryEntryID(media);
    uint8_t canonical[16]{};
    bool have_uuid = false;
    if (OSObject *prop = kpi_IORegistryEntry_copyProperty(media, "UUID")) {
        if (const OSObject *str = kpi_OSMetaClassBase_metaCast(prop, "OSString")) {
            const char *text = kpi_OSString_getCStringNoCopy(str);
            have_uuid = text && kpi_uuid_parse(text, canonical) == 0;
        }
        kpi_OSObject_release(prop);
    }
    kpi_OSObject_release(reinterpret_cast<const OSObject *>(media));
    char text[37] = "none";
    if (have_uuid) format_uuid(canonical, text);
    if (!g.recorded) {
        klog("[MALUM-BOOT] BSD root %s (PARTUUID=%s) selected by rd=\n", root_name, text);
    } else if (have_uuid && bytes_eq(canonical, g.canonical, 16u)) {
        klog("[MALUM-BOOT] BSD root %s is the recorded startup partition PARTUUID=%s\n", root_name, text);
    } else {
        klog("[MALUM-BOOT] ERROR: BSD root %s (PARTUUID=%s) is not the recorded startup partition "
             "%s\n",
             root_name, text, g.text);
    }
    return id;
}

void publish_boot_uuid(uint64_t root_id) noexcept {
    if (!g.enabled || !root_id) return;
    if (!kpi_IOCreateThread(boot_uuid_thread, reinterpret_cast<void *>(static_cast<uintptr_t>(root_id)))) {
        klog("[MALUM-BOOT] boot-uuid thread NOT started\n");
    }
}

void publish_other_disks(uint64_t root_id, void (*publish)()) noexcept {
    g.publish_others = publish;
    if (g.enabled && root_id &&
        kpi_IOCreateThread(other_disks_thread, reinterpret_cast<void *>(static_cast<uintptr_t>(root_id)))) {
        return;
    }
    publish();
}

} // namespace malum::bootdev
