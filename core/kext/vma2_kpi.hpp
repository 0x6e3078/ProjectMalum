#pragma once
/* Clean-room freestanding C++20 Darwin/IOKit KPI layer for macOS 27.2.1 (vma2).
 *
 * All kernel symbol addresses and vtable slot indices are auto-generated from
 * vma2_arm64.img by gen_vma2_kpi.py (zero hardcoded offsets).
 */

#include "hot_memory.hpp"
#include <stddef.h>
#include <stdint.h>

#include "vma2_kpi_slots.hpp"

namespace malum {

using IOReturn = int32_t;
using IOOptionBits = uint32_t;
using IODirection = uint32_t;
using IOByteCount = uint64_t;
using addr64_t = uint64_t;
using task_t = void *;

/* Standard Darwin IOKit return codes */
inline constexpr IOReturn kIOReturnSuccess = 0;
inline constexpr IOReturn kIOReturnError = static_cast<IOReturn>(0xe00002bcU);
inline constexpr IOReturn kIOReturnNoMemory = static_cast<IOReturn>(0xe00002bdU);
inline constexpr IOReturn kIOReturnBadArgument = static_cast<IOReturn>(0xe00002c2U);
inline constexpr IOReturn kIOReturnExclusiveAccess = static_cast<IOReturn>(0xe00002c5U);
inline constexpr IOReturn kIOReturnUnsupported = static_cast<IOReturn>(0xe00002c7U);
inline constexpr IOReturn kIOReturnIOError = static_cast<IOReturn>(0xe00002caU);
inline constexpr IOReturn kIOReturnNotWritable = static_cast<IOReturn>(0xe00002cfU);
inline constexpr IOReturn kIOReturnLockedWrite = static_cast<IOReturn>(0xe00002c4U);
inline constexpr IOReturn kIOReturnNotReady = static_cast<IOReturn>(0xe00002d8U);
inline constexpr IOReturn kIOReturnOffline = static_cast<IOReturn>(0xe00002d9U);
inline constexpr IOReturn kIOReturnNotOpen = static_cast<IOReturn>(0xe00002cdU);
inline constexpr IOReturn kIOReturnBusy = static_cast<IOReturn>(0xe00002d5U);
inline constexpr IOReturn kIOReturnNotFound = static_cast<IOReturn>(0xe00002f0U);
inline constexpr IOReturn kIOReturnNoDevice = static_cast<IOReturn>(0xe00002c0U);
inline constexpr IOReturn kIOReturnNotPrivileged = static_cast<IOReturn>(0xe00002c1U);
inline constexpr IOReturn kIOReturnAborted = static_cast<IOReturn>(0xe00002ebU);

/* IOMemoryDescriptor / IOBufferMemoryDescriptor flags (Darwin IOMemoryDescriptor.h):
 *   kIODirectionIn  = 0x1 (device -> host RAM, i.e. READ)
 *   kIODirectionOut = 0x2 (host RAM -> device, i.e. WRITE) */
inline constexpr IODirection kIODirectionIn = 0x1u;
inline constexpr IODirection kIODirectionOut = 0x2u;
inline constexpr IODirection kIODirectionInOut = 0x3u;
inline constexpr IOOptionBits kIOMemoryKernelUserShared = 0x00010000u; /* IOBufferMemoryDescriptor.h */
/* Cache mode of an allocation or a mapping (IOMapTypes.h). It belongs to the pages: setting it for one
 * mapping changes the others XNU made of the same memory, but not those from ml_io_map. */
inline constexpr IOOptionBits kIOMapInhibitCache = 0x00000100u;
inline constexpr IOOptionBits kIOMapCopybackCache = 0x00000300u;
inline constexpr IOOptionBits kIOMapWriteCombineCache = 0x00000400u;

inline constexpr size_t kHostPageSize = 16384u; /* Apple ARM64 16 KiB pages */

/* Opaque Darwin / IOKit / BSD Networking types */
struct IOLock;
struct IOSimpleLock;
struct IORecursiveLock;
struct IOWorkLoop;
struct IOEventSource;
struct IOTimerEventSource;
struct IOHIDEvent;
struct IORegistryEntry;
struct IOReporter;
struct IOStateReporter;
struct IOReportChannelList;
struct IOAudioDevice;
struct IOAudioEngine;
struct IOAudioStream;
struct IOAudioEngineUserClient;
struct IOAudioControl;
struct _IOAudioSampleRate;
struct _IOAudioStreamFormat;
struct IONetworkMedium;
struct IO80211SkywalkInterface;
struct IO80211CommandGate;
struct IO80211ControllerMonitor;
struct IOSkywalkPacketQueue;
struct IOSkywalkPacketBufferPool;
struct IOSkywalkPacket;
struct IOSkywalkPacketBuffer;
struct IOSkywalkMemorySegment;
struct CCPipe;
struct CCLogStream;
struct CCDataStream;
struct CCFaultReporter;
struct IO80211FaultReporter;
struct ifnet;
struct mbuf;

inline constexpr uint32_t kThreadUnint = 0u;
inline constexpr uint32_t kThreadInterruptible = 1u;
inline constexpr uint32_t kThreadAbortsafe = 2u;
inline constexpr int32_t kThreadWaiting = -1;
inline constexpr int32_t kThreadAwakened = 0;
inline constexpr int32_t kThreadTimedOut = 1;
inline constexpr int32_t kThreadInterrupted = 2;
using ifnet_t = ifnet *;
using mbuf_t = mbuf *;
using errno_t = int;
using protocol_family_t = uint32_t;
using ifnet_family_t = uint32_t;
using ifnet_offload_t = uint32_t;
using mbuf_how_t = uint32_t;
using mbuf_csum_performed_flags_t = uint32_t;

struct sockaddr;
struct sockaddr_dl {
    uint8_t sdl_len;
    uint8_t sdl_family;
    uint16_t sdl_index;
    uint8_t sdl_type;
    uint8_t sdl_nlen;
    uint8_t sdl_alen;
    uint8_t sdl_slen;
    char sdl_data[12];
};

struct ifnet_stat_increment_param {
    uint32_t packets_in;
    uint32_t bytes_in;
    uint32_t errors_in;
    uint32_t packets_out;
    uint32_t bytes_out;
    uint32_t errors_out;
    uint32_t collisions;
    uint32_t dropped;
};

struct ifnet_init_params {
    const void *uniqueid;
    uint32_t uniqueid_len;
    const char *name;
    uint32_t unit;
    ifnet_family_t family;
    uint32_t type;
    errno_t (*output)(ifnet_t, mbuf_t);
    errno_t (*demux)(ifnet_t, mbuf_t, char *, protocol_family_t *);
    errno_t (*add_proto)(ifnet_t, protocol_family_t, const void *, uint32_t);
    errno_t (*del_proto)(ifnet_t, protocol_family_t);
    errno_t (*check_multi)(ifnet_t, const sockaddr *);
    errno_t (*framer)(ifnet_t, mbuf_t *, const sockaddr *, const char *, const char *, uint32_t *,
                      uint32_t *);
    void *softc;
    errno_t (*ioctl)(ifnet_t, unsigned long, void *);
    errno_t (*set_bpf_tap)(ifnet_t, uint32_t, void *);
    void (*detach)(ifnet_t);
    void (*event)(ifnet_t, const void *);
    const void *broadcast_addr;
    uint32_t broadcast_len;
};
struct OSObject;
struct OSMetaClass;
struct OSDictionary;
struct IORegistryPlane;
struct IOService;
using IOInterruptHandlerFn = void (*)(OSObject *, void *, IOService *, int);
struct IOUserClient;
struct IOMemoryDescriptor;
struct IOMemoryMap;
struct IOBufferMemoryDescriptor;
struct OSData;
struct IOSurface;
struct IOSurfaceRoot;

struct IOStorageAttributes {
    uint32_t options;
    uint32_t reserved0;
    uint64_t reserved[4];
};

using IOStorageCompletionAction = void (*)(void *target, void *parameter, IOReturn status,
                                           uint64_t actualByteCount);

struct IOStorageCompletion {
    void *target;
    IOStorageCompletionAction action;
    void *parameter;
};

/* Verified macOS 27 ARM64 IOExternalMethodArguments layout */
struct IOExternalMethodArguments {
    uint32_t version;
    uint32_t selector;
    uint32_t asyncWakePort;
    uint32_t _pad0;
    uint64_t *asyncReference;
    uint32_t asyncReferenceCount;
    uint32_t _pad1;
    const uint64_t *scalarInput;
    uint32_t scalarInputCount;
    uint32_t _pad2;
    const void *structureInput;
    uint32_t structureInputSize;
    uint32_t _pad3;
    IOMemoryDescriptor *structureInputDescriptor;
    uint64_t *scalarOutput;
    uint32_t scalarOutputCount;
    uint32_t _pad4;
    void *structureOutput;
    uint32_t structureOutputSize;
    uint32_t _pad5;
    IOMemoryDescriptor *structureOutputDescriptor;
    uint32_t structureOutputMaximumSize;
    uint32_t _pad6;
};

struct IOExternalMethodDispatch;

using IOThreadFunc = void (*)(void *arg);

} // namespace malum

/* Kernel KPI symbols provided by vma2_kpi_addrs.ld */
extern "C" {

void kpi_IOLog(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void kpi_IODelay(unsigned int microseconds);
void kpi_IOSleep(unsigned int milliseconds);
uintptr_t kpi_ml_io_map(uint64_t phys_addr, uint64_t size);
uintptr_t kpi_io_map(uint64_t phys_addr, uint64_t size, uint32_t flags, uint32_t prot, uint32_t unmappable);
uintptr_t kpi_ml_static_ptovirt(uint64_t paddr);
void *kpi_IOMallocData(size_t size);
void kpi_IOFreeData(void *address, size_t size);
malum::IOLock *kpi_IOLockAlloc(void);
void kpi_IOLockLock(malum::IOLock *lock);
void kpi_IOLockUnlock(malum::IOLock *lock);
void kpi_IOLockFree(malum::IOLock *lock);
int kpi_IOLockSleep(malum::IOLock *lock, void *event, uint32_t interType);
int kpi_IOLockSleepDeadline(malum::IOLock *lock, void *event, uint64_t deadline, uint32_t interType);
void kpi_IOLockWakeup(malum::IOLock *lock, void *event, bool oneThread);
malum::IOSimpleLock *kpi_IOSimpleLockAlloc(void);
void kpi_IOSimpleLockFree(malum::IOSimpleLock *lock);
void kpi_IOSimpleLockLock(malum::IOSimpleLock *lock);
void kpi_IOSimpleLockUnlock(malum::IOSimpleLock *lock);
void kpi_IORecursiveLockLock(malum::IORecursiveLock *lock);
void kpi_IORecursiveLockUnlock(malum::IORecursiveLock *lock);
extern malum::IORecursiveLock *kpi_OSKext_sKextLock;
bool kpi_ml_set_interrupts_enabled(bool enable);
int kpi_assert_wait_deadline(void *event, uint32_t interruptible, uint64_t deadline);
int kpi_thread_block(void (*continuation)(void *, int));
int kpi_thread_wakeup_prim(void *event, bool one_thread, int result);
malum::IOReturn kpi_IOService_registerInterrupt(malum::IOService *self, int source, malum::OSObject *target,
                                                void (*handler)(malum::OSObject *, void *, malum::IOService *,
                                                                int),
                                                void *refCon);
malum::IOReturn kpi_IOService_enableInterrupt(malum::IOService *self, int source);
malum::IOReturn kpi_IOService_disableInterrupt(malum::IOService *self, int source);
malum::IOReturn kpi_IOService_unregisterInterrupt(malum::IOService *self, int source);
char *kpi_PE_boot_args(void);
int kpi_PE_parse_boot_argn(const char *arg_string, void *arg_ptr, int max_len);
void kpi_clock_get_uptime(uint64_t *result);
void kpi_clock_get_calendar_microtime(unsigned long *secs, uint32_t *microsecs);
void kpi_read_random(void *buffer, uint32_t bytes);
void kpi_absolutetime_to_nanoseconds(uint64_t abstime, uint64_t *result);
uint64_t kpi_mach_absolute_time(void);
void *kpi_IOCreateThread(malum::IOThreadFunc fn, void *arg);
void kpi_IOExitThread(void);
void *kpi_current_thread(void);
/* A text without arguments only: XNU wants those on the stack, which klog() takes care of and this doesn't. */
[[noreturn]] void kpi_panic(const char *text, ...) __attribute__((format(printf, 1, 2)));
/* Not 0 from the start of reboot(2) on, before the file systems are unmounted. */
int kpi_get_system_inshutdown(void);
int kpi_thread_policy_set(void *thread, uint32_t flavor, const uint32_t *policy_info, uint32_t count);
void kpi_nanoseconds_to_absolutetime(uint64_t nanoseconds, uint64_t *result);
int kpi_processor_info(void *processor, int flavor, void *host, int *info, uint32_t *count);
void *kpi_cpu_to_processor(int cpu);
int kpi_ml_get_cpu_count(void);
extern int kpi_hz;
extern const uint64_t kpi_max_mem; /* bytes of RAM that the kernel uses */
int kpi_IOFindBSDRoot(char *rootName, unsigned int rootNameSize, uint32_t *rootDev, uint32_t *flags);
int kpi_OSKextLoadKextWithIdentifier(const char *kext_id);

/* OSMetaClass / OSObject (raw preModLoad/postModLoad wrapped in osmetaclass_lock.cpp with
 * OSKext::sKextLock around OSMetaClass::sStalledClassesLock to match XNU's lock order) */
void *kpi_OSMetaClass_preModLoad_raw(const char *kmodName);
int kpi_OSMetaClass_postModLoad_raw(void *loadHandle);
void *kpi_OSMetaClass_preModLoad(const char *kmodName);
int kpi_OSMetaClass_postModLoad(void *loadHandle);
void kpi_OSMetaClass_ctor(malum::OSMetaClass *self, const char *className,
                          const malum::OSMetaClass *superClass, unsigned int classSize);
void kpi_OSMetaClass_instanceConstructed(const malum::OSMetaClass *self);
uint32_t kpi_OSMetaClass_getClassSize(const malum::OSMetaClass *self);
const malum::OSObject *kpi_OSMetaClassBase_metaCast(const malum::OSObject *self, const char *className);
malum::OSObject *kpi_OSCollectionIterator_getNextObject(void *iterator);
void kpi_OSObject_retain(const malum::OSObject *self);
void kpi_OSObject_release(const malum::OSObject *self);
int kpi_OSObject_getRetainCount(const malum::OSObject *self);
malum::OSData *kpi_OSData_withBytes(const void *bytes, unsigned int numBytes);

/* IORegistryEntry / IOService / Display */
struct PE_Video {
    unsigned long v_baseAddr;
    unsigned long v_rowBytes;
    unsigned long v_width;
    unsigned long v_height;
    unsigned long v_depth;
    unsigned long v_display;
    char v_pixelFormat[64];
    unsigned long v_offset;
    unsigned long v_length;
    unsigned char v_rotate;
    unsigned char v_scale;
    char reserved1[2];
    long reserved2;
};

malum::IOService *kpi_IOService_getResourceService(void);
malum::IOService *kpi_IOService_getPlatform(void);
malum::IOService *kpi_IOService_getPMRootDomain(void);
void kpi_IOPMrootDomain_publishFeature(malum::IOService *root, const char *feature, uint32_t where,
                                       uint32_t *id);
malum::OSDictionary *kpi_IOService_serviceMatching(const char *name, malum::OSDictionary *table);
malum::IOService *kpi_IOService_copyMatchingService(malum::OSDictionary *matching);
void *kpi_IOService_getMatchingServices(malum::OSDictionary *matching);
malum::IOReturn kpi_IOPlatformExpert_getConsoleInfo(malum::IOService *platform, PE_Video *displayInfo);
malum::IOReturn kpi_IOPlatformExpert_setConsoleInfo(malum::IOService *platform, PE_Video *displayInfo,
                                                    unsigned int op);
malum::IOService *kpi_IOBootFramebuffer_alloc(const malum::OSMetaClass *mc);
malum::IOService *kpi_IOBootFramebuffer_probe(malum::IOService *self, malum::IOService *provider,
                                              int32_t *score);
malum::IOService *kpi_IOService_alloc(const malum::OSMetaClass *mc);
void kpi_IOService_ctor(malum::IOService *self, const malum::OSMetaClass *mc);
bool kpi_IOService_init(malum::IOService *self, malum::OSDictionary *props);
bool kpi_IOService_attach(malum::IOService *self, malum::IOService *provider);
void kpi_IOService_detach(malum::IOService *self, malum::IOService *provider);
bool kpi_IOService_start(malum::IOService *self, malum::IOService *provider);
void kpi_IOService_registerService(malum::IOService *self, malum::IOOptionBits options);
void kpi_IOService_publishResource(const char *key, malum::OSObject *value);
malum::IOStateReporter *kpi_IOStateReporter_with(malum::IOService *driver, uint16_t categories, int nstates,
                                                 uint64_t unit);
malum::IOReturn kpi_IOStateReporter_setChannelState(malum::IOStateReporter *self, uint64_t channel_id,
                                                    uint64_t new_state_id);
malum::IOReturn kpi_IOReporter_addChannel(malum::IOReporter *self, uint64_t channel_id,
                                          const char *channel_name);
malum::IOReturn kpi_IOReporter_configureReport(malum::IOReporter *self, malum::IOReportChannelList *channels,
                                               uint32_t action, void *result, void *destination);
malum::IOReturn kpi_IOReporter_updateReport(malum::IOReporter *self, malum::IOReportChannelList *channels,
                                            uint32_t action, void *result, void *destination);
malum::IOReturn kpi_IOReportLegend_addReporterLegend(malum::IOService *reportingService,
                                                     malum::IOReporter *reporter, const char *groupName,
                                                     const char *subGroupName);
void kpi_IORTC_ctor(malum::IOService *self, const malum::OSMetaClass *mc);
void kpi_IONVRAMController_ctor(malum::IOService *self, const malum::OSMetaClass *mc);
void kpi_IONVRAMController_registerService(malum::IOService *self, malum::IOOptionBits options);
bool kpi_IOService_terminate(malum::IOService *self, malum::IOOptionBits options);
void kpi_clock_initialize_calendar(void);
malum::IORegistryEntry *kpi_IORegistryEntry_alloc(const malum::OSMetaClass *mc);
bool kpi_IORegistryEntry_init(void *self, malum::OSDictionary *props);
void kpi_IORegistryEntry_setName(void *self, const char *name, const malum::IORegistryPlane *plane);
void kpi_IORegistryEntry_setLocation(void *self, const char *location, const malum::IORegistryPlane *plane);
bool kpi_IORegistryEntry_setPropStr(void *self, const char *key, const char *val);
bool kpi_IORegistryEntry_setPropU64(void *self, const char *key, uint64_t val, unsigned int bits);
bool kpi_IORegistryEntry_setPropBool(void *self, const char *key, bool val);
bool kpi_IORegistryEntry_setPropObj(void *self, const char *key, malum::OSObject *val);
uint64_t kpi_IORegistryEntry_getRegistryEntryID(void *self);
malum::IORegistryEntry *kpi_IORegistryEntry_getRegistryRoot(void);
const malum::IORegistryPlane *kpi_IORegistryEntry_getPlane(const char *name);
const malum::IORegistryPlane *kpi_IORegistryEntry_makePlane(const char *name);
bool kpi_IORegistryEntry_attachToParent(void *self, malum::IORegistryEntry *parent,
                                        const malum::IORegistryPlane *plane);
void kpi_IORegistryEntry_detachFromParent(void *self, malum::IORegistryEntry *parent,
                                          const malum::IORegistryPlane *plane);
malum::IORegistryEntry *kpi_IORegistryEntry_copyParentEntry(const void *self,
                                                            const malum::IORegistryPlane *plane);
bool kpi_IORegistryEntry_isParent(const void *self, malum::IORegistryEntry *parent,
                                  const malum::IORegistryPlane *plane, bool onlyParent);
malum::OSObject *kpi_IORegistryEntry_copyProperty(const void *self, const char *key);
malum::IORegistryEntry *kpi_IORegistryEntry_fromPath(const char *path, const malum::IORegistryPlane *plane,
                                                     char *residualPath, int *residualLength,
                                                     malum::IORegistryEntry *fromEntry);
extern const malum::OSMetaClass kpi_gMetaClass_IORegistryEntry;
extern const malum::IORegistryPlane *const kpi_gIODTPlane;
extern const malum::IORegistryPlane *const kpi_gIOServicePlane;
malum::OSDictionary *kpi_IOBSDNameMatching(const char *name, malum::OSDictionary *table);
malum::IORegistryEntry *kpi_IOBSDRegistryEntryForDeviceTree(const char *path);
int kpi_uuid_parse(const char *in, uint8_t *uu);

/* IOBlockStorageDevice */
void kpi_IOBlockStorageDevice_ctor(void *self, const malum::OSMetaClass *mc);
bool kpi_IOBlockStorageDevice_init(void *self, malum::OSDictionary *props);

/* IOBlockStorageDriver of the startup disk (apple_block_raw.cpp) */
malum::IOReturn kpi_IOStorage_read(void *self, void *client, uint64_t byteStart,
                                   malum::IOMemoryDescriptor *buffer, malum::IOStorageAttributes *attributes,
                                   uint64_t *actualByteCount);
malum::IOReturn kpi_IOStorage_write(void *self, void *client, uint64_t byteStart,
                                    malum::IOMemoryDescriptor *buffer, malum::IOStorageAttributes *attributes,
                                    uint64_t *actualByteCount);
malum::IOReturn kpi_IOBlockStorageDriver_synchronize(void *self, void *client, uint64_t byteStart,
                                                     uint64_t byteCount, uint32_t options);
bool kpi_IOService_isInactive(const void *self);
uint64_t kpi_OSNumber_unsigned64BitValue(const malum::OSObject *self);

/* IOUserClient, IOAccelerator, IOGPU, IOMobileFramebuffer, IOEthernetInterface */
void kpi_IOUserClient_ctor(void *self, const malum::OSMetaClass *mc);
malum::IOReturn kpi_IOUserClient_clientHasPrivilege(void *securityToken, const char *privilegeName);
malum::OSObject *kpi_IOUserClient_copyClientEntitlement(malum::task_t task, const char *entitlement);
void kpi_IOUserClient_setAsyncReference64(uint64_t *asyncRef, void *wakePort, uint64_t callback,
                                          uint64_t refcon, malum::task_t task);
void kpi_ipc_port_release_send(void *port);
int kpi_copyout(const void *kaddr, uint64_t uaddr, size_t nbytes);
malum::task_t kpi_current_task(void);
void *kpi_get_task_map(malum::task_t task);
/* flavor and info: mach/vm_region.h; the region at or after *address. A kern_return_t, 0 for success. */
int kpi_mach_vm_region(void *map, uint64_t *address, uint64_t *size, int flavor, void *info, uint32_t *count,
                       void **object_name);
int32_t kpi_proc_selfpid(void);
void *kpi_proc_find(int32_t pid); /* with a reference, which kpi_proc_rele() gives back */
int32_t kpi_proc_rele(void *proc);
/* Whether the program is one of Apple's own (bsd/sys/codesign.h) */
int kpi_csproc_get_platform_binary(void *proc);
uint32_t kpi_kauth_getuid(void);
void *kpi_kauth_cred_get(void);
uint32_t kpi_kauth_cred_getuid(void *cred);
bool kpi_IOUserClient_initWithTask4(void *self, malum::task_t task, void *securityID, uint32_t type,
                                    malum::OSDictionary *properties);
void kpi_IOAccelerator_ctor(void *self, const malum::OSMetaClass *mc);
void kpi_IOGPU_ctor(void *self, const malum::OSMetaClass *mc);
void kpi_IOMobileFramebuffer_ctor(void *self, const malum::OSMetaClass *mc);
void kpi_IOMobileFramebufferLegacy_ctor(void *self, const malum::OSMetaClass *mc);
void kpi_IOEthernetInterface_ctor(void *self, const malum::OSMetaClass *mc);

/* IOMobileFramebufferLegacy display driver (iomfb_pi5.cpp) */
bool kpi_IOMobileFramebufferLegacy_init(void *self, malum::OSDictionary *props);
void kpi_IOMFBLegacy_update_swap_info_state_gated(void *self, void *swap_request, uint32_t state);
void kpi_IOMFBLegacy_swap_info_notify_dispatch_gated(void *self, void *swap_info_blob);
malum::IOReturn kpi_IOUserClient_sendAsyncResult64WithOptions(uint64_t *reference, malum::IOReturn result,
                                                              uint64_t *args, uint32_t num_args,
                                                              uint32_t options);
malum::OSObject *kpi_IOAVVideoTimingElement_withData(const void *timing_data, uint32_t standard_type,
                                                     uint32_t timing_standard);
void kpi_IOAVVideoTimingElement_setIsPreferred(malum::OSObject *elem, bool preferred);
void kpi_IOAVVideoTimingElement_setColorElements(malum::OSObject *elem, malum::OSObject *array);
malum::OSObject *kpi_IOAVVideoColorElement_withCapabilities(uint32_t standard_type, uint32_t depth,
                                                            uint32_t pixel_encoding, uint32_t dynamic_range,
                                                            uint32_t eotf, uint32_t colorimetry, bool dsc,
                                                            const malum::OSDictionary *a,
                                                            const malum::OSDictionary *b,
                                                            const malum::OSDictionary *c, const void *set);
extern const malum::OSMetaClass kpi_gMetaClass_IOAVVideoTimingElement;
extern const malum::OSMetaClass kpi_gMetaClass_IOAVVideoColorElement;
malum::OSObject *kpi_OSArray_withCapacity(unsigned int capacity);
bool kpi_OSArray_setObject(malum::OSObject *array, const malum::OSObject *object);
malum::OSObject *kpi_OSDictionary_withCapacity(unsigned int capacity);
bool kpi_OSDictionary_setObject(malum::OSObject *dict, const char *key, const malum::OSObject *object);
malum::OSObject *kpi_OSDictionary_getObject(const malum::OSObject *dict, const char *key);
malum::OSObject *kpi_OSBoolean_withBoolean(bool value);
/* XNU declares these as `OSBoolean * const &`: the symbol holds the address of the singleton pointer. */
extern malum::OSObject *const *const kpi_kOSBooleanTrue;
extern malum::OSObject *const *const kpi_kOSBooleanFalse;
uint32_t kpi_IOSurface_getLockSeed(const malum::IOSurface *surf);
/* IOSurface::getImageOriginAndExtents() returns this 24-byte struct indirectly (x8), in surface pixels. */
struct IOSurfaceImageExtents {
    uint32_t origin_x, origin_y;
    uint32_t width, height;
    uint32_t hotspot_x, hotspot_y;
};
IOSurfaceImageExtents kpi_IOSurface_getImageOriginAndExtents(malum::IOSurface *surf);
/* Records a vertical blank: frame counter, VBL timestamp and interval (the swap-done notification carries it). */
void kpi_IOMFBLegacy_note_vbl_ISR(void *self, uint32_t nominal_period_ns);
void *kpi_memcpy(void *dst, const void *src, size_t len);
void kpi_bzero(void *dst, size_t len);

/* IOSurface */
malum::IOSurface *kpi_IOSurfaceRoot_lookupSurface(malum::IOSurfaceRoot *root, uint32_t surfaceID,
                                                  malum::task_t task);
malum::IOMemoryDescriptor *kpi_IOSurface_getMemoryDescriptor(const malum::IOSurface *surf);
uint32_t kpi_IOSurface_getWidth(const malum::IOSurface *surf);
uint32_t kpi_IOSurface_getHeight(const malum::IOSurface *surf);
uint32_t kpi_IOSurface_getBytesPerRow(const malum::IOSurface *surf);
uint32_t kpi_IOSurface_getBytesPerElement(const malum::IOSurface *surf);
uint32_t kpi_IOSurface_getPixelFormat(const malum::IOSurface *surf);
/* Returns a retained object (caller releases) or null. */
malum::OSObject *kpi_IOSurface_copyValue(const malum::IOSurface *surf, const char *key, uint32_t *err);
/* Fills an IOSurfaceColorAndSpatialKeysStruct (private layout); *size is in/out. */
int32_t kpi_IOSurface_getBulkAttachments(const malum::IOSurface *surf, void *out, unsigned long *size);
const char *kpi_OSMetaClass_getClassName(const malum::OSMetaClass *meta);
const char *kpi_OSString_getCStringNoCopy(const malum::OSObject *str);
const void *kpi_OSData_getBytesNoCopy(const malum::OSObject *data);
unsigned int kpi_OSData_getLength(const malum::OSObject *data);

/* IOMemoryDescriptor / IOBufferMemoryDescriptor / IOMemoryMap */
malum::IOMemoryDescriptor *kpi_IOMemoryDescriptor_withPhysicalAddress(malum::addr64_t address,
                                                                      malum::IOByteCount withLength,
                                                                      malum::IODirection withDirection);
malum::IOMemoryMap *kpi_IOMemoryDescriptor_map(malum::IOMemoryDescriptor *self, malum::IOOptionBits options);
uintptr_t kpi_IOMemoryMap_getVirtualAddress(malum::IOMemoryMap *self);
malum::IOBufferMemoryDescriptor *kpi_IOBufferMemoryDescriptor_withOptions(malum::IOOptionBits options,
                                                                          size_t capacity, size_t alignment);
void *kpi_IOBufferMemoryDescriptor_getBytesNoCopy(malum::IOBufferMemoryDescriptor *self);
malum::IODirection kpi_IOMemoryDescriptor_getDirection(const malum::IOMemoryDescriptor *self);
malum::IOByteCount kpi_IOMemoryDescriptor_getLength(const malum::IOMemoryDescriptor *self);
malum::IOByteCount kpi_IOMemoryDescriptor_readBytes(malum::IOMemoryDescriptor *self,
                                                    malum::IOByteCount offset, void *bytes,
                                                    malum::IOByteCount withLength);
malum::IOByteCount kpi_IOMemoryDescriptor_writeBytes(malum::IOMemoryDescriptor *self,
                                                     malum::IOByteCount offset, const void *bytes,
                                                     malum::IOByteCount withLength);
malum::IOReturn kpi_IOGeneralMemoryDescriptor_prepare(malum::IOMemoryDescriptor *self,
                                                      malum::IODirection forDirection);
malum::IOReturn kpi_IOGeneralMemoryDescriptor_complete(malum::IOMemoryDescriptor *self,
                                                       malum::IODirection forDirection);
malum::addr64_t kpi_IOGeneralMemoryDescriptor_getPhysicalSegment(malum::IOMemoryDescriptor *self,
                                                                 malum::IOByteCount offset,
                                                                 malum::IOByteCount *length,
                                                                 malum::IOOptionBits options);

/* BSD Networking KPI (ifnet, ether, mbuf, bpf) */
malum::errno_t kpi_ifnet_allocate(const malum::ifnet_init_params *init, malum::ifnet_t *interface);
malum::errno_t kpi_ifnet_attach(malum::ifnet_t interface, const malum::sockaddr_dl *ll_addr);
malum::errno_t kpi_ifnet_release(malum::ifnet_t interface);
malum::errno_t kpi_ifnet_event(malum::ifnet_t interface, void *ev_msg);
malum::errno_t kpi_ifnet_input_extended(malum::ifnet_t interface, malum::mbuf_t first_packet,
                                        malum::mbuf_t last_packet,
                                        const malum::ifnet_stat_increment_param *stats);
void *kpi_ifnet_softc(malum::ifnet_t interface);
uint16_t kpi_ifnet_flags(malum::ifnet_t interface);
malum::errno_t kpi_ifnet_set_flags(malum::ifnet_t interface, uint16_t new_flags, uint16_t mask);
malum::errno_t kpi_ifnet_set_eflags(malum::ifnet_t interface, uint32_t new_flags, uint32_t mask);
malum::errno_t kpi_ifnet_set_offload(malum::ifnet_t interface, malum::ifnet_offload_t offload);
malum::errno_t kpi_ifnet_set_mtu(malum::ifnet_t interface, uint32_t mtu);
malum::errno_t kpi_ifnet_set_tso_mtu(malum::ifnet_t interface, uint32_t family, uint32_t mtu);
malum::errno_t kpi_ifnet_set_addrlen(malum::ifnet_t interface, uint8_t addrlen);
malum::errno_t kpi_ifnet_set_hdrlen(malum::ifnet_t interface, uint8_t hdrlen);
malum::errno_t kpi_ifnet_set_baudrate(malum::ifnet_t interface, uint64_t baudrate);
malum::errno_t kpi_ifnet_set_lladdr(malum::ifnet_t interface, const void *lladdr, size_t lladdr_len);
malum::errno_t kpi_ifnet_stat_increment(malum::ifnet_t interface,
                                        const malum::ifnet_stat_increment_param *counts);
malum::errno_t kpi_ifnet_stat_increment_out(malum::ifnet_t interface, uint64_t packets_out,
                                            uint64_t bytes_out, uint64_t errors_out);
malum::errno_t kpi_ifnet_link_status_report(malum::ifnet_t interface, const void *buffer, size_t buffer_len);
malum::errno_t kpi_ether_demux(malum::ifnet_t interface, malum::mbuf_t packet, char *header,
                               malum::protocol_family_t *protocol_family);
malum::errno_t kpi_ether_frameout(malum::ifnet_t interface, malum::mbuf_t *packet,
                                  const malum::sockaddr *dest, const char *dest_lladdr,
                                  const char *frame_type, uint32_t *prepend_len, uint32_t *postpend_len);
malum::errno_t kpi_ether_add_proto(malum::ifnet_t interface, malum::protocol_family_t protocol_family,
                                   const void *demux_list, uint32_t demux_count);
malum::errno_t kpi_ether_del_proto(malum::ifnet_t interface, malum::protocol_family_t protocol_family);
malum::errno_t kpi_ether_check_multi(malum::ifnet_t interface, const malum::sockaddr *multicast);
malum::errno_t kpi_ether_ioctl(malum::ifnet_t interface, uint32_t command, void *data);
malum::errno_t kpi_mbuf_allocpacket(malum::mbuf_how_t how, size_t packetlen, unsigned int *maxchunks,
                                    malum::mbuf_t *mbuf);
void kpi_mbuf_freem(malum::mbuf_t mbuf);
void *kpi_mbuf_data(malum::mbuf_t mbuf);
size_t kpi_mbuf_len(const malum::mbuf_t mbuf);
void kpi_mbuf_setlen(malum::mbuf_t mbuf, size_t len);
malum::errno_t kpi_mbuf_setdata(malum::mbuf_t mbuf, void *data, size_t len);
malum::addr64_t kpi_mbuf_data_to_physical(void *ptr);
malum::mbuf_t kpi_mbuf_next(const malum::mbuf_t mbuf);
malum::errno_t kpi_mbuf_setnextpkt(malum::mbuf_t mbuf, malum::mbuf_t next);
size_t kpi_mbuf_pkthdr_len(const malum::mbuf_t mbuf);
void kpi_mbuf_pkthdr_setlen(malum::mbuf_t mbuf, size_t len);
malum::errno_t kpi_mbuf_pkthdr_setrcvif(malum::mbuf_t mbuf, malum::ifnet_t ifp);
void kpi_mbuf_pkthdr_setheader(malum::mbuf_t mbuf, void *header);
malum::errno_t kpi_mbuf_set_csum_performed(malum::mbuf_t mbuf, malum::mbuf_csum_performed_flags_t flags,
                                           uint32_t value);
malum::errno_t kpi_mbuf_get_tso_requested(malum::mbuf_t mbuf, uint32_t *request, uint32_t *value);
malum::errno_t kpi_mbuf_copydata(const malum::mbuf_t mbuf, size_t offset, size_t length, void *out_data);
void kpi_bpfattach(malum::ifnet_t ifp, uint32_t dlt, uint32_t hdrlen);
void kpi_bpf_tap_in(malum::ifnet_t ifp, uint32_t dlt, malum::mbuf_t packet, void *header, size_t header_len);
void kpi_bpf_tap_out(malum::ifnet_t ifp, uint32_t dlt, malum::mbuf_t packet, void *header, size_t header_len);

/* IOHIDDevice & OSString/OSNumber KPIs (RP1 USB 3.0 xHCI HID) */
malum::OSObject *kpi_OSString_withCString(const char *cstr);
malum::OSObject *kpi_OSNumber_withNumber(uint64_t value, uint32_t num_bits);
void kpi_IOHIDDevice_ctor(void *self, const malum::OSMetaClass *meta);
bool kpi_IOHIDDevice_init(void *self, malum::OSDictionary *dict);
bool kpi_IOHIDDevice_start(void *self, malum::IOService *provider);
malum::IOReturn kpi_IOHIDDevice_handleReport(void *self, malum::IOMemoryDescriptor *report,
                                             uint32_t report_type, uint32_t options);

/* AppleSMC & IOHIDEventService (thermal sensors, power button, IOWorkLoop) */
extern const malum::OSMetaClass kpi_gMetaClass_AppleSMC;
extern const uint64_t kpi_vtable_AppleSMC[];
extern const uint64_t kpi_vtable_IOHIDEventService[];
extern const malum::OSMetaClass kpi_gMetaClass_IOHIDEventService;
void kpi_IOHIDEventService_ctor(void *self, const malum::OSMetaClass *meta);
bool kpi_IOHIDEventService_init(void *self, malum::OSDictionary *dict);
bool kpi_IOHIDEventService_start(void *self, malum::IOService *provider);
bool kpi_IOHIDEventService_handleStart(void *self, malum::IOService *provider);
void kpi_IOHIDEventService_dispatchEvent(void *self, malum::IOHIDEvent *event, uint32_t options);
malum::IOHIDEvent *kpi_IOHIDEvent_keyboardEvent(uint64_t timestamp, uint32_t usagePage, uint32_t usage,
                                                bool down, uint32_t options);
malum::IOHIDEvent *kpi_IOHIDEvent_temperatureEvent(uint64_t timestamp, int32_t level_fixed16_16,
                                                   uint32_t options);
int32_t kpi_IOHIDEvent_getIntegerValue(malum::IOHIDEvent *event, uint32_t field, uint32_t options);
malum::IOWorkLoop *kpi_IOWorkLoop_workLoop(void);

/* Serial (IORS232SerialStreamSync) & sysctl/proc helpers */
int kpi_sysctl_handle_int(void *oidp, void *arg1, int arg2, void *req);
void kpi_proc_selfname(char *buf, int size);
bool kpi_PE_get_default(const char *property_name, void *property_ptr, unsigned int max_property);
void kpi_IORS232SerialStreamSync_ctor(void *self, const malum::OSMetaClass *meta);
extern const uint64_t kpi_vtable_IORS232SerialStreamSync[];
extern const malum::OSMetaClass kpi_gMetaClass_IORS232SerialStreamSync;

/* IOAudioFamily & IOTimerEventSource */
extern const uint64_t kpi_vtable_IOAudioDevice[];
extern const uint64_t kpi_vtable_IOAudioEngine[];
extern const malum::OSMetaClass kpi_gMetaClass_IOAudioDevice;
extern const malum::OSMetaClass kpi_gMetaClass_IOAudioEngine;
extern const malum::OSMetaClass kpi_gMetaClass_IOAudioStream;
void kpi_IOAudioDevice_ctor(void *self, const malum::OSMetaClass *meta);
void kpi_IOAudioDevice_dtor(void *self);
bool kpi_IOAudioDevice_start(void *self, malum::IOService *provider);
bool kpi_IOAudioDevice_init(void *self, malum::OSDictionary *props);
bool kpi_IOAudioDevice_initHardware(void *self, malum::IOService *provider);
uint32_t kpi_IOAudioDevice_getPowerState(void *self);
uint32_t kpi_IOAudioDevice_getPendingPowerState(void *self);
void kpi_IOAudioDevice_setDeviceName(void *self, const char *name);
void kpi_IOAudioDevice_setManufacturerName(void *self, const char *name);
void kpi_IOAudioDevice_setDeviceModelName(void *self, const char *name);
void kpi_IOAudioDevice_setDeviceTransportType(void *self, uint32_t transportType);
malum::IOReturn kpi_IOAudioDevice_activateAudioEngine(void *self, malum::IOAudioEngine *engine);
malum::IOTimerEventSource *kpi_IOTimerEventSource_create(uint32_t options, malum::OSObject *owner,
                                                         void (*action)(malum::OSObject *,
                                                                        malum::IOTimerEventSource *));
malum::IOReturn kpi_IOTimerEventSource_setTimeoutMS(malum::IOTimerEventSource *timer, uint32_t ms);
void kpi_IOTimerEventSource_cancelTimeout(malum::IOTimerEventSource *timer);
malum::IOReturn kpi_IOWorkLoop_addEventSource(malum::IOWorkLoop *wl, malum::IOEventSource *es);
malum::IOReturn kpi_IOWorkLoop_removeEventSource(malum::IOWorkLoop *wl, malum::IOEventSource *es);
void kpi_IOAudioEngine_ctor(void *self, const malum::OSMetaClass *meta);
void kpi_IOAudioEngine_dtor(void *self);
void kpi_IOAudioEngine_free(void *self);
bool kpi_IOAudioEngine_init(void *self, malum::OSDictionary *props);
bool kpi_IOAudioEngine_initHardware(void *self, malum::IOService *provider);
uint32_t kpi_IOAudioEngine_getState(void *self);
malum::IOWorkLoop *kpi_IOAudioEngine_getWorkLoop(const void *self);
void kpi_IOAudioEngine_stop(void *self, malum::IOService *provider);
malum::IOReturn kpi_IOAudioEngine_startAudioEngine(void *self);
malum::IOReturn kpi_IOAudioEngine_stopAudioEngine(void *self);
malum::IOReturn kpi_IOAudioEngine_incrementActiveUserClients(void *self);
malum::IOReturn kpi_IOAudioEngine_decrementActiveUserClients(void *self);
malum::IOReturn kpi_IOAudioEngine_startClient(void *self, malum::IOAudioEngineUserClient *client);
void kpi_IOAudioEngine_setSampleRate(void *self, const malum::_IOAudioSampleRate *rate);
malum::IOReturn kpi_IOAudioEngine_addAudioStream(void *self, malum::IOAudioStream *stream);
malum::IOReturn kpi_IOAudioEngine_hardwareSampleRateChanged(void *self,
                                                            const malum::_IOAudioSampleRate *rate);
malum::IOReturn kpi_IOAudioEngine_pauseAudioEngine(void *self);
malum::IOReturn kpi_IOAudioEngine_resumeAudioEngine(void *self);
void kpi_IOAudioEngine_beginConfigurationChange(void *self);
void kpi_IOAudioEngine_completeConfigurationChange(void *self);
void kpi_IOAudioEngine_setDescription(void *self, const char *description);
void kpi_IOAudioEngine_setSampleOffset(void *self, uint32_t numSamples);
void kpi_IOAudioEngine_setNumSampleFramesPerBuffer(void *self, uint32_t numFrames);
void kpi_IOAudioEngine_takeTimeStamp(void *self, bool incrementLoopCount, uint64_t *timestamp);
malum::IOReturn kpi_IOAudioEngine_eraseOutputSamples(void *self, const void *mixBuf, void *sampleBuf,
                                                     uint32_t firstSampleFrame, uint32_t numSampleFrames,
                                                     const malum::_IOAudioStreamFormat *format,
                                                     malum::IOAudioStream *stream);
malum::IOAudioStream *kpi_IOAudioStream_alloc(const malum::OSMetaClass *meta);
bool kpi_IOAudioStream_initWithAudioEngine(malum::IOAudioStream *self, malum::IOAudioEngine *engine,
                                           uint32_t direction, uint32_t startingChannelID, const char *desc,
                                           malum::OSDictionary *props);
void kpi_IOAudioStream_setSampleBuffer(malum::IOAudioStream *self, void *buffer, uint32_t size);
void kpi_IOAudioStream_addAvailableFormat(malum::IOAudioStream *self,
                                          const malum::_IOAudioStreamFormat *format,
                                          const malum::_IOAudioSampleRate *minRate,
                                          const malum::_IOAudioSampleRate *maxRate, const void *driverExt,
                                          uint32_t driverExtSize);
void kpi_IOAudioStream_clearAvailableFormats(malum::IOAudioStream *self);
malum::IOReturn kpi_IOAudioStream_hardwareFormatChanged(malum::IOAudioStream *self,
                                                        const malum::_IOAudioStreamFormat *format);
malum::IOReturn kpi_IOAudioStream_setFormat(malum::IOAudioStream *self,
                                            const malum::_IOAudioStreamFormat *format, bool callDriver);
/* IOAudioFamily controls (IOAudioLevelControl / IOAudioToggleControl / IOAudioControl).
 * createVolumeControl(initialValue, minValue, maxValue, minDB, maxDB, channelID, channelName, cntrlID, usage):
 * minDB/maxDB are IOFixed (16.16) decibels. createMuteControl(initialValue, channelID, channelName, cntrlID,
 * usage). Both return a new control holding one reference (nullptr on failure). The int value-change handler
 * runs on the owning engine's work loop when a client changes the value; its return value is the IOReturn
 * of the change. addDefaultAudioControl attaches the control to the engine and retains it. */
malum::IOAudioControl *kpi_IOAudioLevelControl_createVolumeControl(int32_t initialValue, int32_t minValue,
                                                                   int32_t maxValue, int32_t minDB,
                                                                   int32_t maxDB, uint32_t channelID,
                                                                   const char *channelName, uint32_t cntrlID,
                                                                   uint32_t usage);
malum::IOAudioControl *kpi_IOAudioToggleControl_createMuteControl(bool initialValue, uint32_t channelID,
                                                                  const char *channelName, uint32_t cntrlID,
                                                                  uint32_t usage);
void kpi_IOAudioControl_setValueChangeHandler(malum::IOAudioControl *control,
                                              malum::IOReturn (*handler)(malum::OSObject *target,
                                                                         malum::IOAudioControl *control,
                                                                         int32_t oldValue, int32_t newValue),
                                              malum::OSObject *target);
int32_t kpi_IOAudioControl_getIntValue(malum::IOAudioControl *control);
malum::IOReturn kpi_IOAudioEngine_addDefaultAudioControl(void *self, malum::IOAudioControl *control);

/* IO80211 / IOSkywalk / CoreCapture (native macOS Wi-Fi) */
void kpi_IO80211Controller_ctor(void *self, const malum::OSMetaClass *meta);
void *kpi_IO80211Controller_alloc(size_t size);
bool kpi_IO80211Controller_init(void *self, malum::OSDictionary *props);
bool kpi_IO80211Controller_start(void *self, malum::IOService *provider);
void kpi_IO80211Controller_stop(void *self, malum::IOService *provider);
bool kpi_IONetworkController_publishMediumDictionary(void *self, const malum::OSDictionary *dict);
bool kpi_IONetworkController_setSelectedMedium(void *self, const malum::IONetworkMedium *medium);
malum::IONetworkMedium *kpi_IONetworkMedium_medium(uint32_t type, uint64_t speed, uint32_t flags,
                                                   uint32_t index, const char *name);
bool kpi_IONetworkMedium_addMedium(malum::OSDictionary *dict, const malum::IONetworkMedium *medium);
malum::IOReturn kpi_IO80211Controller_postMessage(void *self, malum::IO80211SkywalkInterface *iface,
                                                  uint32_t msg, void *data, size_t dataLen, bool sync);
malum::IOReturn kpi_IO80211Controller_postMessageSync(void *self, malum::IO80211SkywalkInterface *iface,
                                                      uint32_t msg, void *data, size_t dataLen, bool sync);
malum::IO80211ControllerMonitor *kpi_IO80211Controller_getControllerMonitor(void *self);
bool kpi_IO80211ControllerMonitor_getDriverAvailable(malum::IO80211ControllerMonitor *mon);
malum::IO80211CommandGate *kpi_IO80211Controller_getCommandGate(const void *self);
malum::IOReturn kpi_IO80211CommandGate_runAction(malum::IO80211CommandGate *gate,
                                                 malum::IOReturn (*action)(malum::OSObject *, void *, void *,
                                                                           void *, void *),
                                                 void *arg0, void *arg1, void *arg2, void *arg3);
bool kpi_IO80211Controller_attachInterface(void *self, malum::OSObject *iface, malum::IOService *provider);
void kpi_IO80211Controller_detachInterface(void *self, malum::OSObject *iface, bool sync);
extern const malum::OSMetaClass kpi_gMetaClass_IO80211Controller;
extern const uint64_t kpi_vtable_IO80211Controller[];
void kpi_IO80211InfraProtocol_ctor(void *self, const malum::OSMetaClass *meta);
void *kpi_IO80211InfraProtocol_alloc(size_t size);
bool kpi_IO80211InfraInterface_init(void *self);
bool kpi_IO80211SkywalkInterface_init(void *self, malum::IOService *provider, const void *etherAddr);
bool kpi_IO80211InfraInterface_start(void *self, malum::IOService *provider);
void kpi_IO80211InfraInterface_stop(void *self, malum::IOService *provider);
void kpi_IO80211SkywalkInterface_setInterfaceRole(void *self, uint32_t role);
malum::IOReturn kpi_IO80211InfraInterface_registerInfraEthernetInterface(
    void *self, void *regInfo, malum::IOSkywalkPacketQueue **queues, uint32_t numQueues,
    malum::IOSkywalkPacketBufferPool *txPool, malum::IOSkywalkPacketBufferPool *rxPool);
extern const malum::OSMetaClass kpi_gMetaClass_IO80211InfraProtocol;
extern const uint64_t kpi_vtable_IO80211InfraProtocol[];
void *kpi_IO80211WorkQueue_workQueue(void);
malum::CCPipe *kpi_CCPipe_withOwnerNameCapacity(malum::IOService *owner, const char *name, const char *dir,
                                                const void *options);
bool kpi_CCLogPipe_start(malum::CCPipe *pipe, malum::IOService *provider);
bool kpi_CCDataPipe_start(malum::CCPipe *pipe, malum::IOService *provider);
malum::CCLogStream *kpi_CCLogStream_withPipeAndName(malum::CCPipe *pipe, const char *name,
                                                    const void *options);
malum::CCDataStream *kpi_CCDataStream_withPipeAndName(malum::CCPipe *pipe, const char *name,
                                                      const void *options);
malum::CCFaultReporter *kpi_CCFaultReporter_withStreamWorkloop(malum::CCDataStream *stream,
                                                               malum::IOWorkLoop *wl);
malum::IO80211FaultReporter *kpi_IO80211FaultReporter_allocWithParams(malum::CCFaultReporter *reporter);
bool kpi_IOSkywalkEthernetInterface_initRegistrationInfo(void *self, void *regInfo, uint32_t version,
                                                         size_t size);
malum::IOReturn kpi_IOSkywalkNetworkInterface_deferBSDAttach(void *self, bool defer);
malum::IOSkywalkPacketBufferPool *kpi_IOSkywalkPacketBufferPool_withName(const char *name,
                                                                         malum::OSObject *owner,
                                                                         uint32_t flags,
                                                                         const void *poolOptions);
malum::IOSkywalkPacketQueue *kpi_IOSkywalkRxCompletionQueue_withPool(malum::IOSkywalkPacketBufferPool *pool,
                                                                     uint32_t capacity, uint32_t queueId,
                                                                     malum::OSObject *target, void *action,
                                                                     void *refCon, uint32_t flags);
malum::IOSkywalkPacketQueue *kpi_IOSkywalkTxCompletionQueue_withPool(malum::IOSkywalkPacketBufferPool *pool,
                                                                     uint32_t capacity, uint32_t queueId,
                                                                     malum::OSObject *target, void *action,
                                                                     void *refCon, uint32_t flags);
malum::IOSkywalkPacketQueue *kpi_IOSkywalkTxSubmissionQueue_withPool(malum::IOSkywalkPacketBufferPool *pool,
                                                                     uint32_t capacity, uint32_t queueId,
                                                                     malum::OSObject *target, void *action,
                                                                     void *refCon, uint32_t flags);
malum::IOReturn kpi_SkywalkPool_allocatePacket(malum::IOSkywalkPacketBufferPool *pool,
                                               malum::IOSkywalkPacket **pkt, uint32_t options);
void kpi_SkywalkPool_deallocatePacket(malum::IOSkywalkPacketBufferPool *pool, malum::IOSkywalkPacket *pkt);
malum::IOReturn kpi_SkywalkPacket_prepare(malum::IOSkywalkPacket *pkt, malum::IOSkywalkPacketQueue *queue,
                                          uint64_t flags, uint32_t options);
uint32_t kpi_SkywalkPacket_getPacketBuffers(const malum::IOSkywalkPacket *pkt,
                                            malum::IOSkywalkPacketBuffer **bufs, uint32_t maxBufs);
uint32_t kpi_SkywalkPacket_getPacketBufferCount(const malum::IOSkywalkPacket *pkt);
malum::IOReturn kpi_SkywalkPacket_setDataOffsetAndLength(malum::IOSkywalkPacket *pkt, uint16_t offset,
                                                         uint32_t length);
malum::IOReturn kpi_SkywalkNetworkPacket_setLinkHeaderLength(malum::IOSkywalkPacket *pkt, uint8_t len);
uint32_t kpi_SkywalkBuffer_getBufferSize(const malum::IOSkywalkPacketBuffer *buf);
uint32_t kpi_SkywalkBuffer_getDataLength(const malum::IOSkywalkPacketBuffer *buf);
uint32_t kpi_SkywalkBuffer_getDataOffset(const malum::IOSkywalkPacketBuffer *buf);
malum::IOSkywalkMemorySegment *kpi_SkywalkBuffer_getMemorySegment(const malum::IOSkywalkPacketBuffer *buf);
uint64_t kpi_SkywalkBuffer_getMemorySegmentOffset(const malum::IOSkywalkPacketBuffer *buf);
uintptr_t kpi_SkywalkMemorySegment_getVirtualAddress(const malum::IOSkywalkMemorySegment *seg);
uint32_t kpi_SkywalkRxQueue_enqueuePackets(malum::IOSkywalkPacketQueue *queue,
                                           malum::IOSkywalkPacket *const *pkts, uint32_t count,
                                           uint32_t flags);
uint32_t kpi_SkywalkTxQueue_enqueuePackets(malum::IOSkywalkPacketQueue *queue,
                                           malum::IOSkywalkPacket *const *pkts, uint32_t count,
                                           uint32_t flags);
uint32_t kpi_SkywalkTxQueue_completePackets(malum::IOSkywalkPacketQueue *queue, malum::IOSkywalkPacket **pkts,
                                            uint32_t count);

/* Base vtable symbols & gMetaClass singletons */
extern const uint64_t kpi_vtable_OSMetaClass[];
extern const uint64_t kpi_vtable_IOService[];
extern const uint64_t kpi_vtable_IOBlockStorageDevice[];
extern const uint64_t kpi_vtable_IOUserClient[];
extern const uint64_t kpi_vtable_IOAccelerator[];
extern const uint64_t kpi_vtable_IOGPU[];
extern const uint64_t kpi_vtable_IOMobileFramebuffer[];
extern const uint64_t kpi_vtable_IOMobileFramebufferLegacy[];
extern const uint64_t kpi_vtable_IOEthernetInterface[];
extern const uint64_t kpi_vtable_IOHIDDevice[];
extern const uint64_t kpi_vtable_IORTC[];
extern const uint64_t kpi_vtable_IONVRAMController[];
extern const malum::OSMetaClass kpi_gMetaClass_IOService;
extern const malum::OSMetaClass kpi_gMetaClass_IOBlockStorageDevice;
extern const malum::OSMetaClass kpi_gMetaClass_IOUserClient;
extern const malum::OSMetaClass kpi_gMetaClass_IOAccelerator;
extern const malum::OSMetaClass kpi_gMetaClass_IOGPU;
extern const malum::OSMetaClass kpi_gMetaClass_IOBootFramebuffer;
extern const malum::OSMetaClass kpi_gMetaClass_IOMobileFramebuffer;
extern const malum::OSMetaClass kpi_gMetaClass_IOMobileFramebufferLegacy;
extern const malum::OSMetaClass kpi_gMetaClass_IOEthernetInterface;
extern const malum::OSMetaClass kpi_gMetaClass_IOHIDDevice;
extern const malum::OSMetaClass kpi_gMetaClass_IORTC;
extern const malum::OSMetaClass kpi_gMetaClass_IONVRAMController;
extern const malum::OSMetaClass kpi_gMetaClass_AppleARMIODevice;
extern const malum::OSMetaClass kpi_gMetaClass_AppleUSBHostController;
extern const malum::OSMetaClass kpi_gMetaClass_IOUSBHostDevice;
extern const malum::OSMetaClass kpi_gMetaClass_AppleSDXC;
extern const malum::OSMetaClass kpi_gMetaClass_AppleSDXCSlot;
extern const malum::OSMetaClass kpi_gMetaClass_IOPCIDevice;

} // extern "C"

namespace malum {

/* Put the calling kernel thread on the time-constraint (real-time) policy: every `period_us` it needs up to
 * `computation_us` of CPU. Real-time threads run ahead of every timeshare thread and their timers are not
 * coalesced, so a saturated userspace can no longer delay a polling driver thread by seconds. XNU demotes a
 * thread that overruns its computation budget, so a runaway loop cannot monopolise a core.
 * Returns the kern_return_t of thread_policy_set (0 = success). */
inline int make_current_thread_realtime(uint32_t period_us, uint32_t computation_us) noexcept {
    constexpr uint32_t kThreadTimeConstraintPolicy = 2u; /* THREAD_TIME_CONSTRAINT_POLICY */
    uint64_t period = 0u, computation = 0u;
    kpi_nanoseconds_to_absolutetime(static_cast<uint64_t>(period_us) * 1000u, &period);
    kpi_nanoseconds_to_absolutetime(static_cast<uint64_t>(computation_us) * 1000u, &computation);
    /* struct thread_time_constraint_policy { period, computation, constraint; boolean_t preemptible; } */
    const uint32_t policy[4] = {static_cast<uint32_t>(period), static_cast<uint32_t>(computation),
                                static_cast<uint32_t>(period), 1u};
    return kpi_thread_policy_set(kpi_current_thread(), kThreadTimeConstraintPolicy, policy, 4u);
}

} // namespace malum

namespace malum {

extern "C" void malum_darwin_iolog_tramp(const char *fmt, const uint64_t *args, size_t count);

/* Own pointer trait: `__is_pointer` is a builtin in some clangs but a libstdc++ template name in
 * hosted test builds (clang 18 + libstdc++ treats it as an identifier and fails). */
template <typename T> struct is_ptr_type {
    static constexpr bool value = false;
};
template <typename T> struct is_ptr_type<T *> {
    static constexpr bool value = true;
};

template <typename T> inline uint64_t to_darwin_vararg(T v) noexcept {
    if constexpr (is_ptr_type<T>::value) {
        return reinterpret_cast<uint64_t>(v);
    } else {
        return static_cast<uint64_t>(v);
    }
}

/* Darwin ARM64 PCS passes variadic arguments on the stack (unlike ELF AAPCS64 x1..x7).
 * klog() marshals all arguments cleanly onto [sp + 0..] before calling XNU's _IOLog. */
template <typename... Args> inline void klog(const char *fmt, Args... args) noexcept {
    if constexpr (sizeof...(Args) == 0) {
        malum_darwin_iolog_tramp(fmt, nullptr, 0u);
    } else {
        const uint64_t packed[sizeof...(Args)] = {to_darwin_vararg(args)...};
        malum_darwin_iolog_tramp(fmt, packed, sizeof...(Args));
    }
}

inline uint64_t now_usec() noexcept {
    uint64_t abstime = 0;
    uint64_t ns = 0;
    kpi_clock_get_uptime(&abstime);
    kpi_absolutetime_to_nanoseconds(abstime, &ns);
    return ns / 1000ULL;
}

/* Sub-millisecond hardware timer spin via ARM Generic Timer (CNTVCT_EL0 / CNTFRQ_EL0).
 * Deterministic across all cores without triggering a sleeping timer callout. */
inline void udelay(uint32_t us) noexcept {
    if (us == 0u) return;
#if defined(__aarch64__)
    uint64_t freq = 0;
    uint64_t start = 0;
    __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(freq));
    if (freq == 0u) freq = 54000000ULL;
    __asm__ volatile("isb\nmrs %0, cntvct_el0" : "=r"(start));
    const uint64_t ticks = (static_cast<uint64_t>(us) * freq + 999999ULL) / 1000000ULL;
    for (;;) {
        uint64_t cur = 0;
        __asm__ volatile("mrs %0, cntvct_el0" : "=r"(cur));
        if ((cur - start) >= ticks) break;
    }
#endif
}

inline void cpu_cache_clean(void *vaddr, size_t len) noexcept {
    if (len == 0u) return;
#if defined(__aarch64__)
    uintptr_t p = reinterpret_cast<uintptr_t>(vaddr) & ~63ULL;
    const uintptr_t end = reinterpret_cast<uintptr_t>(vaddr) + len;
    for (; p < end; p += 64) {
        __asm__ volatile("dc cvac, %0" ::"r"(p) : "memory");
    }
    __asm__ volatile("dsb sy" ::: "memory");
#else
    (void)vaddr;
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
#endif
}

inline void cpu_cache_clean_inv(void *vaddr, size_t len) noexcept {
    if (len == 0u) return;
#if defined(__aarch64__)
    uintptr_t p = reinterpret_cast<uintptr_t>(vaddr) & ~63ULL;
    const uintptr_t end = reinterpret_cast<uintptr_t>(vaddr) + len;
    for (; p < end; p += 64) {
        __asm__ volatile("dc civac, %0" ::"r"(p) : "memory");
    }
    __asm__ volatile("dsb sy" ::: "memory");
#else
    (void)vaddr;
    (void)len;
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
#endif
}

/* The memory attribute of a kernel address as the CPU translates it, in MAIR encoding: 0xff cached, 0x44
 * Normal uncached, 0x0? Device, ~0 not mapped. Interrupts stay off so that nothing else uses PAR_EL1. */
inline uint32_t memory_attribute(const void *vaddr) noexcept {
#if defined(__aarch64__)
    uint64_t daif = 0, par = 0;
    __asm__ volatile("mrs %0, daif\n"
                     "msr daifset, #3\n"
                     "at s1e1r, %2\n"
                     "isb\n"
                     "mrs %1, par_el1\n"
                     "msr daif, %0\n"
                     : "=&r"(daif), "=&r"(par)
                     : "r"(vaddr)
                     : "memory");
    return (par & 1u) ? ~0u : static_cast<uint32_t>(par >> 56);
#else
    (void)vaddr;
    return 0xffu;
#endif
}

inline void complete_storage(IOStorageCompletion *completion, IOReturn status,
                             uint64_t actualBytes) noexcept {
    if (completion && completion->action) {
        completion->action(completion->target, completion->parameter, status, actualBytes);
    }
}

inline constexpr uint32_t kVmWimgIo = 0x07u;     /* ARM64 MAIR AttrIndx 3 = 0x00 (Device-nGnRnE) */
inline constexpr uint32_t kVmWimgPosted = 0x27u; /* ARM64 MAIR AttrIndx 5 = 0x04 (Device-nGnRE) */
inline constexpr uint32_t kVmProtReadWrite = 0x03u;

/* Device-nGnRnE (map) or Device-nGnRE (map_posted) MMIO region backed by XNU ml_io_map/io_map. */
class MmioRegion {
  public:
    bool map(uint64_t phys, size_t size) noexcept {
        const uint64_t page_base = phys & ~(static_cast<uint64_t>(kHostPageSize) - 1ULL);
        const uint64_t offset = phys - page_base;
        const size_t map_len = (offset + size + kHostPageSize - 1u) & ~(kHostPageSize - 1u);
        const uintptr_t va = kpi_ml_io_map(page_base, map_len);
        if (va == 0) return false;
        base_ = reinterpret_cast<volatile uint8_t *>(va + offset);
        size_ = size;
        return true;
    }

    /* Map as ARM64 Device-nGnRE (VM_WIMG_POSTED = 0x27, Early Write Ack) via XNU io_map(). */
    bool map_posted(uint64_t phys, size_t size) noexcept {
        const uint64_t page_base = phys & ~(static_cast<uint64_t>(kHostPageSize) - 1ULL);
        const uint64_t offset = phys - page_base;
        const size_t map_len = (offset + size + kHostPageSize - 1u) & ~(kHostPageSize - 1u);
        const uintptr_t va = kpi_io_map(page_base, map_len, kVmWimgPosted, kVmProtReadWrite, 0u);
        if (va == 0) return false;
        base_ = reinterpret_cast<volatile uint8_t *>(va + offset);
        size_ = size;
        return true;
    }

    bool valid() const noexcept { return base_ != nullptr; }
    volatile uint8_t *raw() const noexcept { return base_; }

    uint16_t rd16(uint32_t off) const noexcept {
        const uint16_t v = *reinterpret_cast<const volatile uint16_t *>(base_ + off);
#if defined(__aarch64__)
        __asm__ volatile("dmb ld" ::: "memory");
#else
        __atomic_thread_fence(__ATOMIC_ACQUIRE);
#endif
        return v;
    }

    void wr16(uint32_t off, uint16_t val) const noexcept {
#if defined(__aarch64__)
        __asm__ volatile("dmb st" ::: "memory");
        *reinterpret_cast<volatile uint16_t *>(base_ + off) = val;
        __asm__ volatile("dsb sy" ::: "memory");
#else
        __atomic_thread_fence(__ATOMIC_RELEASE);
        *reinterpret_cast<volatile uint16_t *>(base_ + off) = val;
        __atomic_thread_fence(__ATOMIC_SEQ_CST);
#endif
    }

    uint32_t rd32(uint32_t off) const noexcept {
        const uint32_t v = *reinterpret_cast<const volatile uint32_t *>(base_ + off);
#if defined(__aarch64__)
        __asm__ volatile("dmb ld" ::: "memory");
#else
        __atomic_thread_fence(__ATOMIC_ACQUIRE);
#endif
        return v;
    }

    void wr32(uint32_t off, uint32_t val) const noexcept {
#if defined(__aarch64__)
        __asm__ volatile("dmb st" ::: "memory");
        *reinterpret_cast<volatile uint32_t *>(base_ + off) = val;
        __asm__ volatile("dsb sy" ::: "memory");
#else
        __atomic_thread_fence(__ATOMIC_RELEASE);
        *reinterpret_cast<volatile uint32_t *>(base_ + off) = val;
        __atomic_thread_fence(__ATOMIC_SEQ_CST);
#endif
    }

    /* Relaxed 32-bit MMIO write for non-triggering register setup within a single Device region.
     * Relies on ARMv8 in-region Device write ordering; caller must terminate the batch with wr32()
     * (or an explicit barrier) on the triggering/doorbell register. */
    void wr32_relaxed(uint32_t off, uint32_t val) const noexcept {
        *reinterpret_cast<volatile uint32_t *>(base_ + off) = val;
    }

    /* Posted Device-nGnRE 32-bit write for NVMe SQ/CQ doorbells where the caller has already
     * emitted the required ordering barrier (dsb oshst before SQ/CQ DB). Avoids stalling the CPU
     * core on a trailing dsb sy waiting for AXI BVALID while holding the queue lock. */
    void wr32_posted(uint32_t off, uint32_t val) const noexcept {
        *reinterpret_cast<volatile uint32_t *>(base_ + off) = val;
    }

  private:
    volatile uint8_t *base_ = nullptr;
    size_t size_ = 0;
};

/* Clone a kernel C++ vtable into IOMallocData() storage and return its vptr (&table[2]). */
inline uint64_t *clone_vtable(const uint64_t *src_ztv, uint32_t num_slots) noexcept {
    const size_t words = static_cast<size_t>(num_slots) + 2u;
    auto *copy = static_cast<uint64_t *>(kpi_IOMallocData(words * sizeof(uint64_t)));
    if (!copy) return nullptr;
    for (size_t i = 0; i < words; ++i)
        copy[i] = src_ztv[i];
    return copy + 2;
}

template <typename Fn> inline void set_vslot(uint64_t *vptr, uint32_t slot, Fn fn) noexcept {
    vptr[slot] = reinterpret_cast<uint64_t>(fn);
}

inline void install_vptr(void *obj, const uint64_t *vptr) noexcept {
    *reinterpret_cast<const uint64_t **>(obj) = vptr;
}

/* Custom runtime OSMetaClass storage (sizeof(OSMetaClass) == 40B; we reserve 64B). */
struct alignas(8) CustomMetaClass {
    uint8_t storage[64];
    uint64_t *vptr;

    OSMetaClass *as_meta() noexcept { return reinterpret_cast<OSMetaClass *>(storage); }
    const OSMetaClass *as_meta() const noexcept { return reinterpret_cast<const OSMetaClass *>(storage); }

    bool init(const char *name, const OSMetaClass *super_mc, uint32_t instance_size,
              OSObject *(*alloc_fn)(const OSMetaClass *)) noexcept {
        mem_zero(storage, sizeof(storage));
        vptr = clone_vtable(kpi_vtable_OSMetaClass, kpi::kVtableSlotsOSMetaClass);
        if (!vptr) return false;
        kpi_OSMetaClass_ctor(as_meta(), name, super_mc, instance_size);
        set_vslot(vptr, kpi::kSlotMetaClassAlloc, alloc_fn);
        install_vptr(storage, vptr);
        return true;
    }
};

} // namespace malum

/* Forward bridge for the Malum -> Malum rename (chore/rename-malum-2): the clean-room HDMI audio sources
 * (hdmi_audio_*) are already written against malum::. Drop this block when the rename lands. */
namespace malum {
using namespace malum;
} // namespace malum
