// SPDX-License-Identifier: MIT
/* Host test: verify MalumPi5NVMe publishes IOStorageFeatures ("Force Unit Access" = true, "Barrier",
 * "Unmap"), IOMaximum* transfer geometry keys, and Device Characteristics ("Logical Block Size",
 * "Physical Block Size" = 4096). Compiles the real storage_props.hpp and the block-property
 * publishing snippet extracted from malum-kext/nvme_bcm2712.cpp against mock IOKit registry KPIs. */

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <map>
#include <string>

namespace malum {

struct OSObject {
    enum class Kind { kDict, kStr, kNum, kBool };
    Kind kind;
    int refcount = 1;
    bool singleton = false;
    std::string str_val;
    uint64_t num_val = 0;
    uint32_t num_bits = 0;
    bool bool_val = false;
    std::map<std::string, OSObject *> dict;
};

} // namespace malum

using malum::OSObject;

namespace {

int g_failures = 0;
int g_live_allocs = 0;
OSObject g_bool_true{OSObject::Kind::kBool, 1, true, "", 0, 0, true, {}};
OSObject g_bool_false{OSObject::Kind::kBool, 1, true, "", 0, 0, false, {}};

struct FakeBlockDevice {
    std::string name;
    std::map<std::string, OSObject *> obj_props;
    std::map<std::string, std::pair<uint64_t, unsigned int>> u64_props;
};

#define CHECK(cond)                                                                                          \
    do {                                                                                                     \
        if (!(cond)) {                                                                                       \
            std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                             \
            ++g_failures;                                                                                    \
        }                                                                                                    \
    } while (0)

void retain_obj(OSObject *o) {
    if (o && !o->singleton) ++o->refcount;
}

void release_obj(OSObject *o) {
    if (!o || o->singleton) return;
    if (--o->refcount == 0) {
        for (auto &kv : o->dict)
            release_obj(kv.second);
        --g_live_allocs;
        delete o;
    }
}

void clear_device(FakeBlockDevice &dev) {
    for (auto &kv : dev.obj_props)
        release_obj(kv.second);
    dev.obj_props.clear();
    dev.u64_props.clear();
}

} // namespace

void kpi_IORegistryEntry_setName(void *self, const char *name, void *) noexcept {
    if (auto *dev = static_cast<FakeBlockDevice *>(self); dev && name) dev->name = name;
}

OSObject *kpi_OSDictionary_withCapacity(uint32_t) noexcept {
    ++g_live_allocs;
    return new OSObject{OSObject::Kind::kDict, 1, false, "", 0, 0, false, {}};
}

bool kpi_OSDictionary_setObject(OSObject *dict, const char *key, OSObject *val) noexcept {
    if (!dict || dict->kind != OSObject::Kind::kDict || !key || !val) return false;
    auto it = dict->dict.find(key);
    if (it != dict->dict.end()) release_obj(it->second);
    retain_obj(val);
    dict->dict[key] = val;
    return true;
}

OSObject *kpi_OSString_withCString(const char *s) noexcept {
    ++g_live_allocs;
    return new OSObject{OSObject::Kind::kStr, 1, false, s ? s : "", 0, 0, false, {}};
}

OSObject *kpi_OSNumber_withNumber(uint64_t val, uint32_t bits) noexcept {
    ++g_live_allocs;
    return new OSObject{OSObject::Kind::kNum, 1, false, "", val, bits, false, {}};
}

OSObject *kpi_OSBoolean_withBoolean(bool val) noexcept {
    return val ? &g_bool_true : &g_bool_false;
}

void kpi_OSObject_release(OSObject *o) noexcept {
    release_obj(o);
}

bool kpi_IORegistryEntry_setPropObj(void *self, const char *key, OSObject *val) noexcept {
    auto *dev = static_cast<FakeBlockDevice *>(self);
    if (!dev || !key || !val) return false;
    auto it = dev->obj_props.find(key);
    if (it != dev->obj_props.end()) release_obj(it->second);
    retain_obj(val);
    dev->obj_props[key] = val;
    return true;
}

bool kpi_IORegistryEntry_setPropU64(void *self, const char *key, uint64_t val, unsigned int bits) noexcept {
    auto *dev = static_cast<FakeBlockDevice *>(self);
    if (!dev || !key) return false;
    dev->u64_props[key] = {val, bits};
    return true;
}

#include "storage_props.hpp"

namespace {

inline constexpr uint32_t kMaxPrpListEntries = 512u;

struct NvmeInfo {
    char model[41];
    char firmware[9];
    char serial[21];
    uint32_t sector_bytes;
    uint32_t max_transfer_bytes;
    bool supports_trim;
};

struct NvmeDriver {
    NvmeInfo info;
    bool unmap_enabled;
};

using namespace malum;

void run_nvme_block_publish(void *blk, NvmeDriver *drv) noexcept {
#include "nvme_publish_block_props.inc"
}

void check_u64_prop(const FakeBlockDevice &dev, const char *key, uint64_t expected, unsigned int bits = 64u) {
    auto it = dev.u64_props.find(key);
    CHECK(it != dev.u64_props.end());
    if (it != dev.u64_props.end()) {
        CHECK(it->second.first == expected);
        CHECK(it->second.second == bits);
    }
}

void check_dict_str(const OSObject *dict, const char *key, const char *expected) {
    CHECK(dict && dict->kind == OSObject::Kind::kDict);
    if (!dict) return;
    auto it = dict->dict.find(key);
    CHECK(it != dict->dict.end());
    if (it != dict->dict.end()) {
        CHECK(it->second->kind == OSObject::Kind::kStr);
        CHECK(it->second->str_val == expected);
    }
}

void check_dict_u64(const OSObject *dict, const char *key, uint64_t expected, uint32_t bits = 64u) {
    CHECK(dict && dict->kind == OSObject::Kind::kDict);
    if (!dict) return;
    auto it = dict->dict.find(key);
    CHECK(it != dict->dict.end());
    if (it != dict->dict.end()) {
        CHECK(it->second->kind == OSObject::Kind::kNum);
        CHECK(it->second->num_val == expected);
        CHECK(it->second->num_bits == bits);
    }
}

void check_dict_bool(const OSObject *dict, const char *key, bool expected) {
    CHECK(dict && dict->kind == OSObject::Kind::kDict);
    if (!dict) return;
    auto it = dict->dict.find(key);
    CHECK(it != dict->dict.end());
    if (it != dict->dict.end()) {
        CHECK(it->second->kind == OSObject::Kind::kBool);
        CHECK(it->second->bool_val == expected);
    }
}

void test_nvme_512b_sector_props() {
    FakeBlockDevice blk;
    NvmeDriver drv{};
    std::strcpy(drv.info.model, "Samsung SSD 990 PRO");
    std::strcpy(drv.info.firmware, "4B2QJXD7");
    std::strcpy(drv.info.serial, "S73WNJ0W123456");
    drv.info.sector_bytes = 512u;
    drv.info.max_transfer_bytes = 1024u * 1024u;
    drv.info.supports_trim = true;
    drv.unmap_enabled = true;

    run_nvme_block_publish(&blk, &drv);
    CHECK(blk.name == "MalumPi5NVMe");

    auto dev_it = blk.obj_props.find("Device Characteristics");
    CHECK(dev_it != blk.obj_props.end());
    if (dev_it != blk.obj_props.end()) {
        const OSObject *dev = dev_it->second;
        check_dict_str(dev, "Product Name", "Samsung SSD 990 PRO");
        check_dict_str(dev, "Product Revision Level", "4B2QJXD7");
        check_dict_str(dev, "Serial Number", "S73WNJ0W123456");
        check_dict_str(dev, "Medium Type", "Solid State");
        check_dict_u64(dev, "Logical Block Size", 512ULL, 64u);
        check_dict_u64(dev, "Physical Block Size", 4096ULL, 64u);
    }

    auto proto_it = blk.obj_props.find("Protocol Characteristics");
    CHECK(proto_it != blk.obj_props.end());
    if (proto_it != blk.obj_props.end()) {
        const OSObject *proto = proto_it->second;
        check_dict_str(proto, "Physical Interconnect", "PCI-Express");
        check_dict_str(proto, "Physical Interconnect Location", "Internal");
    }

    auto feat_it = blk.obj_props.find("IOStorageFeatures");
    CHECK(feat_it != blk.obj_props.end());
    if (feat_it != blk.obj_props.end()) {
        const OSObject *feat = feat_it->second;
        check_dict_bool(feat, "Force Unit Access", true);
        check_dict_bool(feat, "Barrier", true);
        check_dict_bool(feat, "Unmap", true);
    }

    check_u64_prop(blk, "IOMaximumByteCountRead", 1048576ULL);
    check_u64_prop(blk, "IOMaximumByteCountWrite", 1048576ULL);
    check_u64_prop(blk, "IOMaximumBlockCountRead", 2048ULL);
    check_u64_prop(blk, "IOMaximumBlockCountWrite", 2048ULL);
    check_u64_prop(blk, "IOMaximumSegmentCountRead", 512ULL);
    check_u64_prop(blk, "IOMaximumSegmentCountWrite", 512ULL);
    check_u64_prop(blk, "IOMaximumSegmentByteCountRead", 1048576ULL);
    check_u64_prop(blk, "IOMaximumSegmentByteCountWrite", 1048576ULL);
    check_u64_prop(blk, "IOMaximumSegmentAddressableBitCount", 64ULL);

    clear_device(blk);
    CHECK(g_live_allocs == 0);
}

void test_nvme_4kn_and_unmap_disabled() {
    FakeBlockDevice blk;
    NvmeDriver drv{};
    std::strcpy(drv.info.model, "Pi5 NVMe 4Kn");
    std::strcpy(drv.info.firmware, "1.0");
    std::strcpy(drv.info.serial, "SN4KN");
    drv.info.sector_bytes = 4096u;
    drv.info.max_transfer_bytes = 256u * 1024u;
    drv.info.supports_trim = true;
    drv.unmap_enabled = false;

    run_nvme_block_publish(&blk, &drv);

    const OSObject *dev = blk.obj_props["Device Characteristics"];
    check_dict_u64(dev, "Logical Block Size", 4096ULL, 64u);
    check_dict_u64(dev, "Physical Block Size", 4096ULL, 64u);

    const OSObject *feat = blk.obj_props["IOStorageFeatures"];
    check_dict_bool(feat, "Force Unit Access", true);
    check_dict_bool(feat, "Barrier", true);
    check_dict_bool(feat, "Unmap", false);

    check_u64_prop(blk, "IOMaximumByteCountRead", 262144ULL);
    check_u64_prop(blk, "IOMaximumBlockCountRead", 64ULL);

    clear_device(blk);
    CHECK(g_live_allocs == 0);
}

void test_legacy_7field_storage_props_omits_block_sizes() {
    FakeBlockDevice blk;
    storage_props::publish(&blk, {"Malum", "USB Disk", "1.0", nullptr, nullptr, "USB", "External"});
    const OSObject *dev = blk.obj_props["Device Characteristics"];
    CHECK(dev && dev->dict.find("Logical Block Size") == dev->dict.end());
    CHECK(dev && dev->dict.find("Physical Block Size") == dev->dict.end());
    clear_device(blk);
    CHECK(g_live_allocs == 0);
}

} // namespace

int main() {
    test_nvme_512b_sector_props();
    test_nvme_4kn_and_unmap_disabled();
    test_legacy_7field_storage_props_omits_block_sizes();
    if (g_failures) {
        std::fprintf(stderr, "nvme_storage_props_driver: %d failures\n", g_failures);
        return 1;
    }
    return 0;
}
