/* From Pectin PR #22 (github.com/Cosmo/pectin/pull/22) by Jeff Geerling, MIT.
 *
 * Raw sector access for the NVRAM store. Every startup disk has an IOBlockStorageDriver above its block
 * device, whether that is Malum's microSD, NVMe or USB driver or Apple's IOUSBMassStorageDriver
 * (malum_usb=apple), so this one path serves them all. Requests go through IOStorage's synchronous read
 * and write, below IOMedia, so they need no open of the boot partition and leave the mounted volumes
 * alone. Data moves through a wired IOBufferMemoryDescriptor bounce buffer; the disk's own driver does the
 * DMA cache maintenance. */

#include "apple_block_raw.hpp"

namespace malum::apple_block {

namespace {

/* Bounce buffer per request. */
inline constexpr uint64_t kChunkBytes = 256u * 1024u;

bool number(const IORegistryEntry *entry, const char *key, uint64_t &out) noexcept {
    OSObject *property = kpi_IORegistryEntry_copyProperty(entry, key);
    const OSObject *value = property ? kpi_OSMetaClassBase_metaCast(property, "OSNumber") : nullptr;
    if (value) out = kpi_OSNumber_unsigned64BitValue(value);
    if (property) kpi_OSObject_release(property);
    return value != nullptr;
}

bool transfer(const Disk &disk, uint64_t lba, uint32_t nblks, uint8_t *in, const uint8_t *out) noexcept {
    if (!nblks || !disk.driver || kpi_IOService_isInactive(disk.driver) || lba >= disk.total_blocks ||
        nblks > disk.total_blocks - lba)
        return false;
    const uint64_t bs = disk.block_size;
    const uint64_t total = nblks * bs;
    const IODirection direction = in ? kIODirectionIn : kIODirectionOut;
    for (uint64_t done = 0; done < total;) {
        const uint64_t bytes = total - done < kChunkBytes ? total - done : kChunkBytes;
        IOBufferMemoryDescriptor *buffer = kpi_IOBufferMemoryDescriptor_withOptions(direction, bytes, 4096u);
        if (!buffer) return false;
        auto *memory = reinterpret_cast<IOMemoryDescriptor *>(buffer);
        auto *bytes_va = static_cast<uint8_t *>(kpi_IOBufferMemoryDescriptor_getBytesNoCopy(buffer));
        bool ok = bytes_va && kpi_IOGeneralMemoryDescriptor_prepare(memory, direction) == kIOReturnSuccess;
        if (ok) {
            if (out) mem_copy(bytes_va, out + done, bytes);
            uint64_t actual = 0;
            const uint64_t offset = lba * bs + done;
            const IOReturn status =
                in ? kpi_IOStorage_read(disk.driver, disk.driver, offset, memory, nullptr, &actual)
                   : kpi_IOStorage_write(disk.driver, disk.driver, offset, memory, nullptr, &actual);
            ok = status == kIOReturnSuccess && actual == bytes;
            if (ok && in) mem_copy(in + done, bytes_va, bytes);
            kpi_IOGeneralMemoryDescriptor_complete(memory, direction);
        }
        kpi_OSObject_release(reinterpret_cast<const OSObject *>(buffer));
        if (!ok) return false;
        done += bytes;
    }
    return true;
}

} // namespace

bool open(IORegistryEntry *driver, const IORegistryEntry *whole, Disk &disk) noexcept {
    uint64_t block_size = 0, size = 0;
    if (!number(whole, "Preferred Block Size", block_size) || !number(whole, "Size", size) ||
        (block_size != 512u && block_size != 4096u) || size < 3u * block_size) {
        return false;
    }
    kpi_OSObject_retain(reinterpret_cast<const OSObject *>(driver));
    disk = {driver, static_cast<uint32_t>(block_size), size / block_size};
    return true;
}

bool read(const Disk &disk, uint64_t lba, uint32_t nblks, void *buf) noexcept {
    return transfer(disk, lba, nblks, static_cast<uint8_t *>(buf), nullptr);
}

bool write(const Disk &disk, uint64_t lba, uint32_t nblks, const void *buf) noexcept {
    return transfer(disk, lba, nblks, nullptr, static_cast<const uint8_t *>(buf));
}

bool sync_cache(const Disk &disk) noexcept {
    return !kpi_IOService_isInactive(disk.driver) &&
           kpi_IOBlockStorageDriver_synchronize(disk.driver, disk.driver, 0u, 0u, 0u) == kIOReturnSuccess;
}

} // namespace malum::apple_block
