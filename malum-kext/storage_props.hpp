#pragma once
/* Ported from Pectin (github.com/Cosmo/pectin, 60541f9) by Cosmo; used with permission.
 *
 * IOBlockStorageDevice "Device Characteristics" / "Protocol Characteristics".
 *
 * Apple's storage drivers publish these two dictionaries on the block storage device so
 * DiskArbitration, DiskManagement, and System Information see vendor, product, revision,
 * serial, medium type, physical interconnect, and internal/external location.
 */

#include "vma2_kpi.hpp"

namespace malum::storage_props {

struct Characteristics {
    const char *vendor;               /* "Vendor Name" (Device Characteristics) */
    const char *product;              /* "Product Name" */
    const char *revision;             /* "Product Revision Level" */
    const char *serial;               /* "Serial Number" */
    const char *medium_type;          /* "Medium Type": "Solid State" only when known */
    const char *interconnect;         /* "Physical Interconnect": "USB", "Secure Digital", "PCI-Express" */
    const char *location;             /* "Physical Interconnect Location": "Internal" / "External" */
    uint32_t logical_block_size = 0;  /* "Logical Block Size" (Device Characteristics, optional) */
    uint32_t physical_block_size = 0; /* "Physical Block Size" (Device Characteristics, optional) */
};

inline void dict_set_str(OSObject *d, const char *key, const char *val) noexcept {
    if (!d || !val || !val[0]) return;
    if (OSObject *s = kpi_OSString_withCString(val)) {
        kpi_OSDictionary_setObject(d, key, s);
        kpi_OSObject_release(s);
    }
}

inline void dict_set_u64(OSObject *d, const char *key, uint64_t val, uint32_t bits = 64u) noexcept {
    if (!d || !val) return;
    if (OSObject *n = kpi_OSNumber_withNumber(val, bits)) {
        kpi_OSDictionary_setObject(d, key, n);
        kpi_OSObject_release(n);
    }
}

/* Call before registerService(), so the IOMedia DiskArbitration sees already carries them. */
inline void publish(void *blk, const Characteristics &c) noexcept {
    if (!blk) return;
    if (OSObject *dev = kpi_OSDictionary_withCapacity(7u)) {
        dict_set_str(dev, "Vendor Name", c.vendor);
        dict_set_str(dev, "Product Name", c.product);
        dict_set_str(dev, "Product Revision Level", c.revision);
        dict_set_str(dev, "Serial Number", c.serial);
        dict_set_str(dev, "Medium Type", c.medium_type);
        dict_set_u64(dev, "Logical Block Size", c.logical_block_size);
        dict_set_u64(dev, "Physical Block Size", c.physical_block_size);
        kpi_IORegistryEntry_setPropObj(blk, "Device Characteristics", dev);
        kpi_OSObject_release(dev);
    }
    if (OSObject *proto = kpi_OSDictionary_withCapacity(2u)) {
        dict_set_str(proto, "Physical Interconnect", c.interconnect);
        dict_set_str(proto, "Physical Interconnect Location", c.location);
        kpi_IORegistryEntry_setPropObj(blk, "Protocol Characteristics", proto);
        kpi_OSObject_release(proto);
    }
}

} // namespace malum::storage_props
