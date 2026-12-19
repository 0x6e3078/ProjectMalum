#pragma once
/* Clean-room freestanding C++20 Darwin/IOKit KPI layer for macOS 27.2.1 (vma2).
 *
 * All kernel symbol addresses and vtable slot indices are auto-generated from
 * vma2_arm64.img by gen_vma2_kpi.py (zero hardcoded offsets).
 */

#include <stddef.h>
#include <stdint.h>

#include "vma2_kpi_slots.hpp"

namespace ravyn {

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
inline constexpr IOReturn kIOReturnLockedWrite = static_cast<IOReturn>(0xe00002d3U);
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
inline constexpr IOOptionBits kIOMemoryKernelUserShared = 0x00000100u;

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

} // namespace ravyn

/* Kernel KPI symbols provided by vma2_kpi_addrs.ld */
extern "C" {

void kpi_IOLog(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void kpi_IODelay(unsigned int microseconds);
void kpi_IOSleep(unsigned int milliseconds);
uintptr_t kpi_ml_io_map(uint64_t phys_addr, uint64_t size);
void *kpi_IOMallocData(size_t size);
void kpi_IOFreeData(void *address, size_t size);
ravyn::IOLock *kpi_IOLockAlloc(void);
void kpi_IOLockLock(ravyn::IOLock *lock);
void kpi_IOLockUnlock(ravyn::IOLock *lock);
void kpi_IOLockFree(ravyn::IOLock *lock);
int kpi_IOLockSleep(ravyn::IOLock *lock, void *event, uint32_t interType);
int kpi_IOLockSleepDeadline(ravyn::IOLock *lock, void *event, uint64_t deadline, uint32_t interType);
void kpi_IOLockWakeup(ravyn::IOLock *lock, void *event, bool oneThread);
ravyn::IOSimpleLock *kpi_IOSimpleLockAlloc(void);
void kpi_IOSimpleLockFree(ravyn::IOSimpleLock *lock);
void kpi_IOSimpleLockLock(ravyn::IOSimpleLock *lock);
void kpi_IOSimpleLockUnlock(ravyn::IOSimpleLock *lock);
void kpi_IORecursiveLockLock(ravyn::IORecursiveLock *lock);
void kpi_IORecursiveLockUnlock(ravyn::IORecursiveLock *lock);
extern ravyn::IORecursiveLock *kpi_OSKext_sKextLock;
bool kpi_ml_set_interrupts_enabled(bool enable);
int kpi_assert_wait_deadline(void *event, uint32_t interruptible, uint64_t deadline);
int kpi_thread_block(void (*continuation)(void *, int));
int kpi_thread_wakeup_prim(void *event, bool one_thread, int result);
ravyn::IOReturn kpi_IOService_registerInterrupt(ravyn::IOService *self, int source, ravyn::OSObject *target,
                                                void (*handler)(ravyn::OSObject *, void *, ravyn::IOService *,
                                                                int),
                                                void *refCon);
ravyn::IOReturn kpi_IOService_enableInterrupt(ravyn::IOService *self, int source);
ravyn::IOReturn kpi_IOService_disableInterrupt(ravyn::IOService *self, int source);
ravyn::IOReturn kpi_IOService_unregisterInterrupt(ravyn::IOService *self, int source);
char *kpi_PE_boot_args(void);
int kpi_PE_parse_boot_argn(const char *arg_string, void *arg_ptr, int max_len);
void kpi_clock_get_uptime(uint64_t *result);
void kpi_absolutetime_to_nanoseconds(uint64_t abstime, uint64_t *result);
uint64_t kpi_mach_absolute_time(void);
void *kpi_IOCreateThread(ravyn::IOThreadFunc fn, void *arg);
void kpi_IOExitThread(void);
void *kpi_current_thread(void);
int kpi_thread_policy_set(void *thread, uint32_t flavor, const uint32_t *policy_info, uint32_t count);
void kpi_nanoseconds_to_absolutetime(uint64_t nanoseconds, uint64_t *result);
int kpi_processor_info(void *processor, int flavor, void *host, int *info, uint32_t *count);
void *kpi_cpu_to_processor(int cpu);
int kpi_ml_get_cpu_count(void);
extern int kpi_hz;
int kpi_IOFindBSDRoot(char *rootName, unsigned int rootNameSize, uint32_t *rootDev, uint32_t *flags);
int kpi_OSKextLoadKextWithIdentifier(const char *kext_id);

/* OSMetaClass / OSObject (raw preModLoad/postModLoad wrapped in osmetaclass_lock.cpp with
 * OSKext::sKextLock around OSMetaClass::sStalledClassesLock to match XNU's lock order) */
void *kpi_OSMetaClass_preModLoad_raw(const char *kmodName);
int kpi_OSMetaClass_postModLoad_raw(void *loadHandle);
void *kpi_OSMetaClass_preModLoad(const char *kmodName);
int kpi_OSMetaClass_postModLoad(void *loadHandle);
void kpi_OSMetaClass_ctor(ravyn::OSMetaClass *self, const char *className,
                          const ravyn::OSMetaClass *superClass, unsigned int classSize);
void kpi_OSMetaClass_instanceConstructed(const ravyn::OSMetaClass *self);
uint32_t kpi_OSMetaClass_getClassSize(const ravyn::OSMetaClass *self);
const ravyn::OSObject *kpi_OSMetaClassBase_metaCast(const ravyn::OSObject *self, const char *className);
ravyn::OSObject *kpi_OSCollectionIterator_getNextObject(void *iterator);
void kpi_OSObject_retain(const ravyn::OSObject *self);
void kpi_OSObject_release(const ravyn::OSObject *self);
ravyn::OSData *kpi_OSData_withBytes(const void *bytes, unsigned int numBytes);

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

ravyn::IOService *kpi_IOService_getResourceService(void);
ravyn::IOService *kpi_IOService_getPlatform(void);
ravyn::OSDictionary *kpi_IOService_serviceMatching(const char *name, ravyn::OSDictionary *table);
ravyn::IOService *kpi_IOService_copyMatchingService(ravyn::OSDictionary *matching);
void *kpi_IOService_getMatchingServices(ravyn::OSDictionary *matching);
ravyn::IOReturn kpi_IOPlatformExpert_getConsoleInfo(ravyn::IOService *platform, PE_Video *displayInfo);
ravyn::IOReturn kpi_IOPlatformExpert_setConsoleInfo(ravyn::IOService *platform, PE_Video *displayInfo,
                                                    unsigned int op);
ravyn::IOService *kpi_IOBootFramebuffer_alloc(const ravyn::OSMetaClass *mc);
ravyn::IOService *kpi_IOBootFramebuffer_probe(ravyn::IOService *self, ravyn::IOService *provider,
                                              int32_t *score);
ravyn::IOService *kpi_IOService_alloc(const ravyn::OSMetaClass *mc);
void kpi_IOService_ctor(ravyn::IOService *self, const ravyn::OSMetaClass *mc);
bool kpi_IOService_init(ravyn::IOService *self, ravyn::OSDictionary *props);
bool kpi_IOService_attach(ravyn::IOService *self, ravyn::IOService *provider);
void kpi_IOService_detach(ravyn::IOService *self, ravyn::IOService *provider);
bool kpi_IOService_start(ravyn::IOService *self, ravyn::IOService *provider);
void kpi_IOService_registerService(ravyn::IOService *self, ravyn::IOOptionBits options);
void kpi_IOService_publishResource(const char *key, ravyn::OSObject *value);
ravyn::IOStateReporter *kpi_IOStateReporter_with(ravyn::IOService *driver, uint16_t categories, int nstates,
                                                 uint64_t unit);
ravyn::IOReturn kpi_IOStateReporter_setChannelState(ravyn::IOStateReporter *self, uint64_t channel_id,
                                                    uint64_t new_state_id);
ravyn::IOReturn kpi_IOReporter_addChannel(ravyn::IOReporter *self, uint64_t channel_id,
                                          const char *channel_name);
ravyn::IOReturn kpi_IOReporter_configureReport(ravyn::IOReporter *self, ravyn::IOReportChannelList *channels,
                                               uint32_t action, void *result, void *destination);
ravyn::IOReturn kpi_IOReporter_updateReport(ravyn::IOReporter *self, ravyn::IOReportChannelList *channels,
                                            uint32_t action, void *result, void *destination);
ravyn::IOReturn kpi_IOReportLegend_addReporterLegend(ravyn::IOService *reportingService,
                                                     ravyn::IOReporter *reporter, const char *groupName,
                                                     const char *subGroupName);
void kpi_IORTC_ctor(ravyn::IOService *self, const ravyn::OSMetaClass *mc);
bool kpi_IOService_terminate(ravyn::IOService *self, ravyn::IOOptionBits options);
void kpi_clock_initialize_calendar(void);
ravyn::IORegistryEntry *kpi_IORegistryEntry_alloc(const ravyn::OSMetaClass *mc);
bool kpi_IORegistryEntry_init(void *self, ravyn::OSDictionary *props);
void kpi_IORegistryEntry_setName(void *self, const char *name, const ravyn::IORegistryPlane *plane);
bool kpi_IORegistryEntry_setPropStr(void *self, const char *key, const char *val);
bool kpi_IORegistryEntry_setPropU64(void *self, const char *key, uint64_t val, unsigned int bits);
bool kpi_IORegistryEntry_setPropBool(void *self, const char *key, bool val);
bool kpi_IORegistryEntry_setPropObj(void *self, const char *key, ravyn::OSObject *val);
uint64_t kpi_IORegistryEntry_getRegistryEntryID(void *self);
ravyn::IORegistryEntry *kpi_IORegistryEntry_getRegistryRoot(void);
const ravyn::IORegistryPlane *kpi_IORegistryEntry_getPlane(const char *name);
const ravyn::IORegistryPlane *kpi_IORegistryEntry_makePlane(const char *name);
bool kpi_IORegistryEntry_attachToParent(void *self, ravyn::IORegistryEntry *parent,
                                        const ravyn::IORegistryPlane *plane);
void kpi_IORegistryEntry_detachFromParent(void *self, ravyn::IORegistryEntry *parent,
                                          const ravyn::IORegistryPlane *plane);
ravyn::IORegistryEntry *kpi_IORegistryEntry_copyParentEntry(const void *self,
                                                            const ravyn::IORegistryPlane *plane);
bool kpi_IORegistryEntry_isParent(const void *self, ravyn::IORegistryEntry *parent,
                                  const ravyn::IORegistryPlane *plane, bool onlyParent);
ravyn::OSObject *kpi_IORegistryEntry_copyProperty(const void *self, const char *key);
ravyn::IORegistryEntry *kpi_IORegistryEntry_fromPath(const char *path, const ravyn::IORegistryPlane *plane,
                                                     char *residualPath, int *residualLength,
                                                     ravyn::IORegistryEntry *fromEntry);
extern const ravyn::OSMetaClass kpi_gMetaClass_IORegistryEntry;
extern const ravyn::IORegistryPlane *const kpi_gIODTPlane;
extern const ravyn::IORegistryPlane *const kpi_gIOServicePlane;
ravyn::OSDictionary *kpi_IOBSDNameMatching(const char *name, ravyn::OSDictionary *table);
ravyn::IORegistryEntry *kpi_IOBSDRegistryEntryForDeviceTree(const char *path);
int kpi_uuid_parse(const char *in, uint8_t *uu);

/* IOBlockStorageDevice */
void kpi_IOBlockStorageDevice_ctor(void *self, const ravyn::OSMetaClass *mc);
bool kpi_IOBlockStorageDevice_init(void *self, ravyn::OSDictionary *props);

/* IOUserClient, IOAccelerator, IOGPU, IOMobileFramebuffer, IOEthernetInterface */
void kpi_IOUserClient_ctor(void *self, const ravyn::OSMetaClass *mc);
ravyn::IOReturn kpi_IOUserClient_clientHasPrivilege(void *securityToken, const char *privilegeName);
ravyn::OSObject *kpi_IOUserClient_copyClientEntitlement(ravyn::task_t task, const char *entitlement);
void kpi_IOUserClient_setAsyncReference64(uint64_t *asyncRef, void *wakePort, uint64_t callback,
                                          uint64_t refcon, ravyn::task_t task);
void kpi_ipc_port_release_send(void *port);
int kpi_copyout(const void *kaddr, uint64_t uaddr, size_t nbytes);
uint32_t kpi_kauth_getuid(void);
void *kpi_kauth_cred_get(void);
uint32_t kpi_kauth_cred_getuid(void *cred);
bool kpi_IOUserClient_initWithTask4(void *self, ravyn::task_t task, void *securityID, uint32_t type,
                                    ravyn::OSDictionary *properties);
void kpi_IOAccelerator_ctor(void *self, const ravyn::OSMetaClass *mc);
void kpi_IOGPU_ctor(void *self, const ravyn::OSMetaClass *mc);
void kpi_IOMobileFramebuffer_ctor(void *self, const ravyn::OSMetaClass *mc);
void kpi_IOMobileFramebufferLegacy_ctor(void *self, const ravyn::OSMetaClass *mc);
void kpi_IOEthernetInterface_ctor(void *self, const ravyn::OSMetaClass *mc);

/* IOMobileFramebufferLegacy display driver (iomfb_pi5.cpp) */
bool kpi_IOMobileFramebufferLegacy_init(void *self, ravyn::OSDictionary *props);
void kpi_IOMFBLegacy_update_swap_info_state_gated(void *self, void *swap_request, uint32_t state);
void kpi_IOMFBLegacy_swap_info_notify_dispatch_gated(void *self, void *swap_info_blob);
ravyn::IOReturn kpi_IOUserClient_sendAsyncResult64WithOptions(uint64_t *reference, ravyn::IOReturn result,
                                                              uint64_t *args, uint32_t num_args,
                                                              uint32_t options);
ravyn::OSObject *kpi_IOAVVideoTimingElement_withData(const void *timing_data, uint32_t standard_type,
                                                     uint32_t timing_standard);
void kpi_IOAVVideoTimingElement_setIsPreferred(ravyn::OSObject *elem, bool preferred);
void kpi_IOAVVideoTimingElement_setColorElements(ravyn::OSObject *elem, ravyn::OSObject *array);
ravyn::OSObject *kpi_IOAVVideoColorElement_withCapabilities(uint32_t standard_type, uint32_t depth,
                                                            uint32_t pixel_encoding, uint32_t dynamic_range,
                                                            uint32_t eotf, uint32_t colorimetry, bool dsc,
                                                            const ravyn::OSDictionary *a,
                                                            const ravyn::OSDictionary *b,
                                                            const ravyn::OSDictionary *c, const void *set);
extern const ravyn::OSMetaClass kpi_gMetaClass_IOAVVideoTimingElement;
extern const ravyn::OSMetaClass kpi_gMetaClass_IOAVVideoColorElement;
ravyn::OSObject *kpi_OSArray_withCapacity(unsigned int capacity);
bool kpi_OSArray_setObject(ravyn::OSObject *array, const ravyn::OSObject *object);
ravyn::OSObject *kpi_OSDictionary_withCapacity(unsigned int capacity);
bool kpi_OSDictionary_setObject(ravyn::OSObject *dict, const char *key, const ravyn::OSObject *object);
ravyn::OSObject *kpi_OSDictionary_getObject(const ravyn::OSObject *dict, const char *key);
ravyn::OSObject *kpi_OSBoolean_withBoolean(bool value);
/* XNU declares these as `OSBoolean * const &`: the symbol holds the address of the singleton pointer. */
extern ravyn::OSObject *const *const kpi_kOSBooleanTrue;
extern ravyn::OSObject *const *const kpi_kOSBooleanFalse;
uint32_t kpi_IOSurface_getLockSeed(const ravyn::IOSurface *surf);
/* IOSurface::getImageOriginAndExtents() returns this 24-byte struct indirectly (x8), in surface pixels. */
struct IOSurfaceImageExtents {
    uint32_t origin_x, origin_y;
    uint32_t width, height;
    uint32_t hotspot_x, hotspot_y;
};
IOSurfaceImageExtents kpi_IOSurface_getImageOriginAndExtents(ravyn::IOSurface *surf);
/* Records a vertical blank: frame counter, VBL timestamp and interval (the swap-done notification carries it). */
void kpi_IOMFBLegacy_note_vbl_ISR(void *self, uint32_t nominal_period_ns);
void *kpi_memcpy(void *dst, const void *src, size_t len);
void kpi_bzero(void *dst, size_t len);

/* IOSurface */
ravyn::IOSurface *kpi_IOSurfaceRoot_lookupSurface(ravyn::IOSurfaceRoot *root, uint32_t surfaceID,
                                                  ravyn::task_t task);
ravyn::IOMemoryDescriptor *kpi_IOSurface_getMemoryDescriptor(const ravyn::IOSurface *surf);
uint32_t kpi_IOSurface_getWidth(const ravyn::IOSurface *surf);
uint32_t kpi_IOSurface_getHeight(const ravyn::IOSurface *surf);
uint32_t kpi_IOSurface_getBytesPerRow(const ravyn::IOSurface *surf);
uint32_t kpi_IOSurface_getBytesPerElement(const ravyn::IOSurface *surf);
uint32_t kpi_IOSurface_getPixelFormat(const ravyn::IOSurface *surf);
/* Returns a retained object (caller releases) or null. */
ravyn::OSObject *kpi_IOSurface_copyValue(const ravyn::IOSurface *surf, const char *key, uint32_t *err);
/* Fills an IOSurfaceColorAndSpatialKeysStruct (private layout); *size is in/out. */
int32_t kpi_IOSurface_getBulkAttachments(const ravyn::IOSurface *surf, void *out, unsigned long *size);
const char *kpi_OSMetaClass_getClassName(const ravyn::OSMetaClass *meta);
const char *kpi_OSString_getCStringNoCopy(const ravyn::OSObject *str);
const void *kpi_OSData_getBytesNoCopy(const ravyn::OSObject *data);
unsigned int kpi_OSData_getLength(const ravyn::OSObject *data);

/* IOMemoryDescriptor / IOBufferMemoryDescriptor / IOMemoryMap */
ravyn::IOMemoryDescriptor *kpi_IOMemoryDescriptor_withPhysicalAddress(ravyn::addr64_t address,
                                                                      ravyn::IOByteCount withLength,
                                                                      ravyn::IODirection withDirection);
ravyn::IOMemoryMap *kpi_IOMemoryDescriptor_map(ravyn::IOMemoryDescriptor *self, ravyn::IOOptionBits options);
uintptr_t kpi_IOMemoryMap_getVirtualAddress(ravyn::IOMemoryMap *self);
ravyn::IOBufferMemoryDescriptor *kpi_IOBufferMemoryDescriptor_withOptions(ravyn::IOOptionBits options,
                                                                          size_t capacity, size_t alignment);
void *kpi_IOBufferMemoryDescriptor_getBytesNoCopy(ravyn::IOBufferMemoryDescriptor *self);
ravyn::IODirection kpi_IOMemoryDescriptor_getDirection(const ravyn::IOMemoryDescriptor *self);
ravyn::IOByteCount kpi_IOMemoryDescriptor_getLength(const ravyn::IOMemoryDescriptor *self);
ravyn::IOByteCount kpi_IOMemoryDescriptor_readBytes(ravyn::IOMemoryDescriptor *self,
                                                    ravyn::IOByteCount offset, void *bytes,
                                                    ravyn::IOByteCount withLength);
ravyn::IOByteCount kpi_IOMemoryDescriptor_writeBytes(ravyn::IOMemoryDescriptor *self,
                                                     ravyn::IOByteCount offset, const void *bytes,
                                                     ravyn::IOByteCount withLength);
ravyn::IOReturn kpi_IOGeneralMemoryDescriptor_prepare(ravyn::IOMemoryDescriptor *self,
                                                      ravyn::IODirection forDirection);
ravyn::IOReturn kpi_IOGeneralMemoryDescriptor_complete(ravyn::IOMemoryDescriptor *self,
                                                       ravyn::IODirection forDirection);
ravyn::addr64_t kpi_IOGeneralMemoryDescriptor_getPhysicalSegment(ravyn::IOMemoryDescriptor *self,
                                                                 ravyn::IOByteCount offset,
                                                                 ravyn::IOByteCount *length,
                                                                 ravyn::IOOptionBits options);

/* BSD Networking KPI (ifnet, ether, mbuf, bpf) */
ravyn::errno_t kpi_ifnet_allocate(const ravyn::ifnet_init_params *init, ravyn::ifnet_t *interface);
ravyn::errno_t kpi_ifnet_attach(ravyn::ifnet_t interface, const ravyn::sockaddr_dl *ll_addr);
ravyn::errno_t kpi_ifnet_release(ravyn::ifnet_t interface);
ravyn::errno_t kpi_ifnet_event(ravyn::ifnet_t interface, void *ev_msg);
ravyn::errno_t kpi_ifnet_input_extended(ravyn::ifnet_t interface, ravyn::mbuf_t first_packet,
                                        ravyn::mbuf_t last_packet,
                                        const ravyn::ifnet_stat_increment_param *stats);
void *kpi_ifnet_softc(ravyn::ifnet_t interface);
uint16_t kpi_ifnet_flags(ravyn::ifnet_t interface);
ravyn::errno_t kpi_ifnet_set_flags(ravyn::ifnet_t interface, uint16_t new_flags, uint16_t mask);
ravyn::errno_t kpi_ifnet_set_eflags(ravyn::ifnet_t interface, uint32_t new_flags, uint32_t mask);
ravyn::errno_t kpi_ifnet_set_offload(ravyn::ifnet_t interface, ravyn::ifnet_offload_t offload);
ravyn::errno_t kpi_ifnet_set_mtu(ravyn::ifnet_t interface, uint32_t mtu);
ravyn::errno_t kpi_ifnet_set_addrlen(ravyn::ifnet_t interface, uint8_t addrlen);
ravyn::errno_t kpi_ifnet_set_hdrlen(ravyn::ifnet_t interface, uint8_t hdrlen);
ravyn::errno_t kpi_ifnet_set_baudrate(ravyn::ifnet_t interface, uint64_t baudrate);
ravyn::errno_t kpi_ifnet_set_lladdr(ravyn::ifnet_t interface, const void *lladdr, size_t lladdr_len);
ravyn::errno_t kpi_ifnet_stat_increment_out(ravyn::ifnet_t interface, uint64_t packets_out,
                                            uint64_t bytes_out, uint64_t errors_out);
ravyn::errno_t kpi_ifnet_link_status_report(ravyn::ifnet_t interface, const void *buffer, size_t buffer_len);
ravyn::errno_t kpi_ether_demux(ravyn::ifnet_t interface, ravyn::mbuf_t packet, char *header,
                               ravyn::protocol_family_t *protocol_family);
ravyn::errno_t kpi_ether_frameout(ravyn::ifnet_t interface, ravyn::mbuf_t *packet,
                                  const ravyn::sockaddr *dest, const char *dest_lladdr,
                                  const char *frame_type, uint32_t *prepend_len, uint32_t *postpend_len);
ravyn::errno_t kpi_ether_add_proto(ravyn::ifnet_t interface, ravyn::protocol_family_t protocol_family,
                                   const void *demux_list, uint32_t demux_count);
ravyn::errno_t kpi_ether_del_proto(ravyn::ifnet_t interface, ravyn::protocol_family_t protocol_family);
ravyn::errno_t kpi_ether_check_multi(ravyn::ifnet_t interface, const ravyn::sockaddr *multicast);
ravyn::errno_t kpi_ether_ioctl(ravyn::ifnet_t interface, uint32_t command, void *data);
ravyn::errno_t kpi_mbuf_allocpacket(ravyn::mbuf_how_t how, size_t packetlen, unsigned int *maxchunks,
                                    ravyn::mbuf_t *mbuf);
void kpi_mbuf_freem(ravyn::mbuf_t mbuf);
void *kpi_mbuf_data(ravyn::mbuf_t mbuf);
size_t kpi_mbuf_len(const ravyn::mbuf_t mbuf);
void kpi_mbuf_setlen(ravyn::mbuf_t mbuf, size_t len);
ravyn::errno_t kpi_mbuf_setdata(ravyn::mbuf_t mbuf, void *data, size_t len);
ravyn::addr64_t kpi_mbuf_data_to_physical(void *ptr);
ravyn::mbuf_t kpi_mbuf_next(const ravyn::mbuf_t mbuf);
ravyn::errno_t kpi_mbuf_setnextpkt(ravyn::mbuf_t mbuf, ravyn::mbuf_t next);
size_t kpi_mbuf_pkthdr_len(const ravyn::mbuf_t mbuf);
void kpi_mbuf_pkthdr_setlen(ravyn::mbuf_t mbuf, size_t len);
ravyn::errno_t kpi_mbuf_pkthdr_setrcvif(ravyn::mbuf_t mbuf, ravyn::ifnet_t ifp);
void kpi_mbuf_pkthdr_setheader(ravyn::mbuf_t mbuf, void *header);
ravyn::errno_t kpi_mbuf_set_csum_performed(ravyn::mbuf_t mbuf, ravyn::mbuf_csum_performed_flags_t flags,
                                           uint32_t value);
ravyn::errno_t kpi_mbuf_copydata(const ravyn::mbuf_t mbuf, size_t offset, size_t length, void *out_data);
void kpi_bpfattach(ravyn::ifnet_t ifp, uint32_t dlt, uint32_t hdrlen);
void kpi_bpf_tap_in(ravyn::ifnet_t ifp, uint32_t dlt, ravyn::mbuf_t packet, void *header, size_t header_len);
void kpi_bpf_tap_out(ravyn::ifnet_t ifp, uint32_t dlt, ravyn::mbuf_t packet, void *header, size_t header_len);

/* IOHIDDevice & OSString/OSNumber KPIs (RP1 USB 3.0 xHCI HID) */
ravyn::OSObject *kpi_OSString_withCString(const char *cstr);
ravyn::OSObject *kpi_OSNumber_withNumber(uint64_t value, uint32_t num_bits);
void kpi_IOHIDDevice_ctor(void *self, const ravyn::OSMetaClass *meta);
bool kpi_IOHIDDevice_init(void *self, ravyn::OSDictionary *dict);
bool kpi_IOHIDDevice_start(void *self, ravyn::IOService *provider);
ravyn::IOReturn kpi_IOHIDDevice_handleReport(void *self, ravyn::IOMemoryDescriptor *report,
                                             uint32_t report_type, uint32_t options);

/* AppleSMC & IOHIDEventService (thermal sensors, power button, IOWorkLoop) */
extern const ravyn::OSMetaClass kpi_gMetaClass_AppleSMC;
extern const uint64_t kpi_vtable_AppleSMC[];
extern const uint64_t kpi_vtable_IOHIDEventService[];
extern const ravyn::OSMetaClass kpi_gMetaClass_IOHIDEventService;
void kpi_IOHIDEventService_ctor(void *self, const ravyn::OSMetaClass *meta);
bool kpi_IOHIDEventService_init(void *self, ravyn::OSDictionary *dict);
bool kpi_IOHIDEventService_start(void *self, ravyn::IOService *provider);
bool kpi_IOHIDEventService_handleStart(void *self, ravyn::IOService *provider);
void kpi_IOHIDEventService_dispatchEvent(void *self, ravyn::IOHIDEvent *event, uint32_t options);
ravyn::IOHIDEvent *kpi_IOHIDEvent_keyboardEvent(uint64_t timestamp, uint32_t usagePage, uint32_t usage,
                                                bool down, uint32_t options);
ravyn::IOHIDEvent *kpi_IOHIDEvent_temperatureEvent(uint64_t timestamp, int32_t level_fixed16_16,
                                                   uint32_t options);
int32_t kpi_IOHIDEvent_getIntegerValue(ravyn::IOHIDEvent *event, uint32_t field, uint32_t options);
ravyn::IOWorkLoop *kpi_IOWorkLoop_workLoop(void);

/* Serial (IORS232SerialStreamSync) & sysctl/proc helpers */
int kpi_sysctl_handle_int(void *oidp, void *arg1, int arg2, void *req);
void kpi_proc_selfname(char *buf, int size);
bool kpi_PE_get_default(const char *property_name, void *property_ptr, unsigned int max_property);
void kpi_IORS232SerialStreamSync_ctor(void *self, const ravyn::OSMetaClass *meta);
extern const uint64_t kpi_vtable_IORS232SerialStreamSync[];
extern const ravyn::OSMetaClass kpi_gMetaClass_IORS232SerialStreamSync;

/* IOAudioFamily & IOTimerEventSource */
extern const uint64_t kpi_vtable_IOAudioDevice[];
extern const uint64_t kpi_vtable_IOAudioEngine[];
extern const ravyn::OSMetaClass kpi_gMetaClass_IOAudioDevice;
extern const ravyn::OSMetaClass kpi_gMetaClass_IOAudioEngine;
extern const ravyn::OSMetaClass kpi_gMetaClass_IOAudioStream;
void kpi_IOAudioDevice_ctor(void *self, const ravyn::OSMetaClass *meta);
void kpi_IOAudioDevice_dtor(void *self);
bool kpi_IOAudioDevice_start(void *self, ravyn::IOService *provider);
bool kpi_IOAudioDevice_init(void *self, ravyn::OSDictionary *props);
bool kpi_IOAudioDevice_initHardware(void *self, ravyn::IOService *provider);
uint32_t kpi_IOAudioDevice_getPowerState(void *self);
uint32_t kpi_IOAudioDevice_getPendingPowerState(void *self);
void kpi_IOAudioDevice_setDeviceName(void *self, const char *name);
void kpi_IOAudioDevice_setManufacturerName(void *self, const char *name);
void kpi_IOAudioDevice_setDeviceModelName(void *self, const char *name);
void kpi_IOAudioDevice_setDeviceTransportType(void *self, uint32_t transportType);
ravyn::IOReturn kpi_IOAudioDevice_activateAudioEngine(void *self, ravyn::IOAudioEngine *engine);
ravyn::IOTimerEventSource *kpi_IOTimerEventSource_create(uint32_t options, ravyn::OSObject *owner,
                                                         void (*action)(ravyn::OSObject *,
                                                                        ravyn::IOTimerEventSource *));
ravyn::IOReturn kpi_IOTimerEventSource_setTimeoutMS(ravyn::IOTimerEventSource *timer, uint32_t ms);
void kpi_IOTimerEventSource_cancelTimeout(ravyn::IOTimerEventSource *timer);
ravyn::IOReturn kpi_IOWorkLoop_addEventSource(ravyn::IOWorkLoop *wl, ravyn::IOEventSource *es);
ravyn::IOReturn kpi_IOWorkLoop_removeEventSource(ravyn::IOWorkLoop *wl, ravyn::IOEventSource *es);
void kpi_IOAudioEngine_ctor(void *self, const ravyn::OSMetaClass *meta);
void kpi_IOAudioEngine_dtor(void *self);
void kpi_IOAudioEngine_free(void *self);
bool kpi_IOAudioEngine_init(void *self, ravyn::OSDictionary *props);
bool kpi_IOAudioEngine_initHardware(void *self, ravyn::IOService *provider);
uint32_t kpi_IOAudioEngine_getState(void *self);
ravyn::IOWorkLoop *kpi_IOAudioEngine_getWorkLoop(const void *self);
void kpi_IOAudioEngine_stop(void *self, ravyn::IOService *provider);
ravyn::IOReturn kpi_IOAudioEngine_startAudioEngine(void *self);
ravyn::IOReturn kpi_IOAudioEngine_stopAudioEngine(void *self);
ravyn::IOReturn kpi_IOAudioEngine_incrementActiveUserClients(void *self);
ravyn::IOReturn kpi_IOAudioEngine_decrementActiveUserClients(void *self);
ravyn::IOReturn kpi_IOAudioEngine_startClient(void *self, ravyn::IOAudioEngineUserClient *client);
void kpi_IOAudioEngine_setSampleRate(void *self, const ravyn::_IOAudioSampleRate *rate);
ravyn::IOReturn kpi_IOAudioEngine_addAudioStream(void *self, ravyn::IOAudioStream *stream);
void kpi_IOAudioEngine_setDescription(void *self, const char *description);
void kpi_IOAudioEngine_setSampleOffset(void *self, uint32_t numSamples);
void kpi_IOAudioEngine_setNumSampleFramesPerBuffer(void *self, uint32_t numFrames);
void kpi_IOAudioEngine_takeTimeStamp(void *self, bool incrementLoopCount, uint64_t *timestamp);
ravyn::IOReturn kpi_IOAudioEngine_eraseOutputSamples(void *self, const void *mixBuf, void *sampleBuf,
                                                     uint32_t firstSampleFrame, uint32_t numSampleFrames,
                                                     const ravyn::_IOAudioStreamFormat *format,
                                                     ravyn::IOAudioStream *stream);
ravyn::IOAudioStream *kpi_IOAudioStream_alloc(const ravyn::OSMetaClass *meta);
bool kpi_IOAudioStream_initWithAudioEngine(ravyn::IOAudioStream *self, ravyn::IOAudioEngine *engine,
                                           uint32_t direction, uint32_t startingChannelID, const char *desc,
                                           ravyn::OSDictionary *props);
void kpi_IOAudioStream_setSampleBuffer(ravyn::IOAudioStream *self, void *buffer, uint32_t size);
void kpi_IOAudioStream_addAvailableFormat(ravyn::IOAudioStream *self,
                                          const ravyn::_IOAudioStreamFormat *format,
                                          const ravyn::_IOAudioSampleRate *minRate,
                                          const ravyn::_IOAudioSampleRate *maxRate, const void *driverExt,
                                          uint32_t driverExtSize);
ravyn::IOReturn kpi_IOAudioStream_setFormat(ravyn::IOAudioStream *self,
                                            const ravyn::_IOAudioStreamFormat *format, bool callDriver);

/* IO80211 / IOSkywalk / CoreCapture (native macOS Wi-Fi) */
void kpi_IO80211Controller_ctor(void *self, const ravyn::OSMetaClass *meta);
void *kpi_IO80211Controller_alloc(size_t size);
bool kpi_IO80211Controller_init(void *self, ravyn::OSDictionary *props);
bool kpi_IO80211Controller_start(void *self, ravyn::IOService *provider);
void kpi_IO80211Controller_stop(void *self, ravyn::IOService *provider);
bool kpi_IONetworkController_publishMediumDictionary(void *self, const ravyn::OSDictionary *dict);
bool kpi_IONetworkController_setSelectedMedium(void *self, const ravyn::IONetworkMedium *medium);
ravyn::IONetworkMedium *kpi_IONetworkMedium_medium(uint32_t type, uint64_t speed, uint32_t flags,
                                                   uint32_t index, const char *name);
bool kpi_IONetworkMedium_addMedium(ravyn::OSDictionary *dict, const ravyn::IONetworkMedium *medium);
ravyn::IOReturn kpi_IO80211Controller_postMessage(void *self, ravyn::IO80211SkywalkInterface *iface,
                                                  uint32_t msg, void *data, size_t dataLen, bool sync);
ravyn::IOReturn kpi_IO80211Controller_postMessageSync(void *self, ravyn::IO80211SkywalkInterface *iface,
                                                      uint32_t msg, void *data, size_t dataLen, bool sync);
ravyn::IO80211ControllerMonitor *kpi_IO80211Controller_getControllerMonitor(void *self);
bool kpi_IO80211ControllerMonitor_getDriverAvailable(ravyn::IO80211ControllerMonitor *mon);
ravyn::IO80211CommandGate *kpi_IO80211Controller_getCommandGate(const void *self);
ravyn::IOReturn kpi_IO80211CommandGate_runAction(ravyn::IO80211CommandGate *gate,
                                                 ravyn::IOReturn (*action)(ravyn::OSObject *, void *, void *,
                                                                           void *, void *),
                                                 void *arg0, void *arg1, void *arg2, void *arg3);
bool kpi_IO80211Controller_attachInterface(void *self, ravyn::OSObject *iface, ravyn::IOService *provider);
void kpi_IO80211Controller_detachInterface(void *self, ravyn::OSObject *iface, bool sync);
extern const ravyn::OSMetaClass kpi_gMetaClass_IO80211Controller;
extern const uint64_t kpi_vtable_IO80211Controller[];
void kpi_IO80211InfraProtocol_ctor(void *self, const ravyn::OSMetaClass *meta);
void *kpi_IO80211InfraProtocol_alloc(size_t size);
bool kpi_IO80211InfraInterface_init(void *self);
bool kpi_IO80211SkywalkInterface_init(void *self, ravyn::IOService *provider, const void *etherAddr);
bool kpi_IO80211InfraInterface_start(void *self, ravyn::IOService *provider);
void kpi_IO80211InfraInterface_stop(void *self, ravyn::IOService *provider);
void kpi_IO80211SkywalkInterface_setInterfaceRole(void *self, uint32_t role);
ravyn::IOReturn kpi_IO80211InfraInterface_registerInfraEthernetInterface(
    void *self, void *regInfo, ravyn::IOSkywalkPacketQueue **queues, uint32_t numQueues,
    ravyn::IOSkywalkPacketBufferPool *txPool, ravyn::IOSkywalkPacketBufferPool *rxPool);
extern const ravyn::OSMetaClass kpi_gMetaClass_IO80211InfraProtocol;
extern const uint64_t kpi_vtable_IO80211InfraProtocol[];
void *kpi_IO80211WorkQueue_workQueue(void);
ravyn::CCPipe *kpi_CCPipe_withOwnerNameCapacity(ravyn::IOService *owner, const char *name, const char *dir,
                                                const void *options);
bool kpi_CCLogPipe_start(ravyn::CCPipe *pipe, ravyn::IOService *provider);
bool kpi_CCDataPipe_start(ravyn::CCPipe *pipe, ravyn::IOService *provider);
ravyn::CCLogStream *kpi_CCLogStream_withPipeAndName(ravyn::CCPipe *pipe, const char *name,
                                                    const void *options);
ravyn::CCDataStream *kpi_CCDataStream_withPipeAndName(ravyn::CCPipe *pipe, const char *name,
                                                      const void *options);
ravyn::CCFaultReporter *kpi_CCFaultReporter_withStreamWorkloop(ravyn::CCDataStream *stream,
                                                               ravyn::IOWorkLoop *wl);
ravyn::IO80211FaultReporter *kpi_IO80211FaultReporter_allocWithParams(ravyn::CCFaultReporter *reporter);
bool kpi_IOSkywalkEthernetInterface_initRegistrationInfo(void *self, void *regInfo, uint32_t version,
                                                         size_t size);
ravyn::IOReturn kpi_IOSkywalkNetworkInterface_deferBSDAttach(void *self, bool defer);
ravyn::IOSkywalkPacketBufferPool *kpi_IOSkywalkPacketBufferPool_withName(const char *name,
                                                                         ravyn::OSObject *owner,
                                                                         uint32_t flags,
                                                                         const void *poolOptions);
ravyn::IOSkywalkPacketQueue *kpi_IOSkywalkRxCompletionQueue_withPool(ravyn::IOSkywalkPacketBufferPool *pool,
                                                                     uint32_t capacity, uint32_t queueId,
                                                                     ravyn::OSObject *target, void *action,
                                                                     void *refCon, uint32_t flags);
ravyn::IOSkywalkPacketQueue *kpi_IOSkywalkTxCompletionQueue_withPool(ravyn::IOSkywalkPacketBufferPool *pool,
                                                                     uint32_t capacity, uint32_t queueId,
                                                                     ravyn::OSObject *target, void *action,
                                                                     void *refCon, uint32_t flags);
ravyn::IOSkywalkPacketQueue *kpi_IOSkywalkTxSubmissionQueue_withPool(ravyn::IOSkywalkPacketBufferPool *pool,
                                                                     uint32_t capacity, uint32_t queueId,
                                                                     ravyn::OSObject *target, void *action,
                                                                     void *refCon, uint32_t flags);
ravyn::IOReturn kpi_SkywalkPool_allocatePacket(ravyn::IOSkywalkPacketBufferPool *pool,
                                               ravyn::IOSkywalkPacket **pkt, uint32_t options);
void kpi_SkywalkPool_deallocatePacket(ravyn::IOSkywalkPacketBufferPool *pool, ravyn::IOSkywalkPacket *pkt);
ravyn::IOReturn kpi_SkywalkPacket_prepare(ravyn::IOSkywalkPacket *pkt, ravyn::IOSkywalkPacketQueue *queue,
                                          uint64_t flags, uint32_t options);
uint32_t kpi_SkywalkPacket_getPacketBuffers(const ravyn::IOSkywalkPacket *pkt,
                                            ravyn::IOSkywalkPacketBuffer **bufs, uint32_t maxBufs);
uint32_t kpi_SkywalkPacket_getPacketBufferCount(const ravyn::IOSkywalkPacket *pkt);
ravyn::IOReturn kpi_SkywalkPacket_setDataOffsetAndLength(ravyn::IOSkywalkPacket *pkt, uint16_t offset,
                                                         uint32_t length);
ravyn::IOReturn kpi_SkywalkNetworkPacket_setLinkHeaderLength(ravyn::IOSkywalkPacket *pkt, uint8_t len);
uint32_t kpi_SkywalkBuffer_getBufferSize(const ravyn::IOSkywalkPacketBuffer *buf);
uint32_t kpi_SkywalkBuffer_getDataLength(const ravyn::IOSkywalkPacketBuffer *buf);
uint32_t kpi_SkywalkBuffer_getDataOffset(const ravyn::IOSkywalkPacketBuffer *buf);
ravyn::IOSkywalkMemorySegment *kpi_SkywalkBuffer_getMemorySegment(const ravyn::IOSkywalkPacketBuffer *buf);
uint64_t kpi_SkywalkBuffer_getMemorySegmentOffset(const ravyn::IOSkywalkPacketBuffer *buf);
uintptr_t kpi_SkywalkMemorySegment_getVirtualAddress(const ravyn::IOSkywalkMemorySegment *seg);
uint32_t kpi_SkywalkRxQueue_enqueuePackets(ravyn::IOSkywalkPacketQueue *queue,
                                           ravyn::IOSkywalkPacket *const *pkts, uint32_t count,
                                           uint32_t flags);
uint32_t kpi_SkywalkTxQueue_enqueuePackets(ravyn::IOSkywalkPacketQueue *queue,
                                           ravyn::IOSkywalkPacket *const *pkts, uint32_t count,
                                           uint32_t flags);
uint32_t kpi_SkywalkTxQueue_completePackets(ravyn::IOSkywalkPacketQueue *queue, ravyn::IOSkywalkPacket **pkts,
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
extern const ravyn::OSMetaClass kpi_gMetaClass_IOService;
extern const ravyn::OSMetaClass kpi_gMetaClass_IOBlockStorageDevice;
extern const ravyn::OSMetaClass kpi_gMetaClass_IOUserClient;
extern const ravyn::OSMetaClass kpi_gMetaClass_IOAccelerator;
extern const ravyn::OSMetaClass kpi_gMetaClass_IOGPU;
extern const ravyn::OSMetaClass kpi_gMetaClass_IOBootFramebuffer;
extern const ravyn::OSMetaClass kpi_gMetaClass_IOMobileFramebuffer;
extern const ravyn::OSMetaClass kpi_gMetaClass_IOMobileFramebufferLegacy;
extern const ravyn::OSMetaClass kpi_gMetaClass_IOEthernetInterface;
extern const ravyn::OSMetaClass kpi_gMetaClass_IOHIDDevice;
extern const ravyn::OSMetaClass kpi_gMetaClass_IORTC;
extern const ravyn::OSMetaClass kpi_gMetaClass_AppleARMIODevice;
extern const ravyn::OSMetaClass kpi_gMetaClass_AppleUSBHostController;
extern const ravyn::OSMetaClass kpi_gMetaClass_IOUSBHostDevice;
extern const ravyn::OSMetaClass kpi_gMetaClass_AppleSDXC;
extern const ravyn::OSMetaClass kpi_gMetaClass_AppleSDXCSlot;
extern const ravyn::OSMetaClass kpi_gMetaClass_IOPCIDevice;

} // extern "C"

namespace ravyn {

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

} // namespace ravyn

namespace ravyn {

/* Minimal freestanding memory helpers (avoids compiler calls to libc memcpy/memset) */
extern "C" void ravyn_darwin_iolog_tramp(const char *fmt, const uint64_t *args, size_t count);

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
        ravyn_darwin_iolog_tramp(fmt, nullptr, 0u);
    } else {
        const uint64_t packed[sizeof...(Args)] = {to_darwin_vararg(args)...};
        ravyn_darwin_iolog_tramp(fmt, packed, sizeof...(Args));
    }
}

inline void mem_zero(void *dst, size_t len) noexcept {
    auto *p = static_cast<uint8_t *>(dst);
    for (size_t i = 0; i < len; ++i)
        p[i] = 0;
}

inline void mem_copy(void *dst, const void *src, size_t len) noexcept {
    auto *d = static_cast<uint8_t *>(dst);
    const auto *s = static_cast<const uint8_t *>(src);
    for (size_t i = 0; i < len; ++i)
        d[i] = s[i];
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

inline void cpu_cache_clean_inv(void *vaddr, size_t len) noexcept {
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

inline void complete_storage(IOStorageCompletion *completion, IOReturn status,
                             uint64_t actualBytes) noexcept {
    if (completion && completion->action) {
        completion->action(completion->target, completion->parameter, status, actualBytes);
    }
}

/* Device-nGnRnE MMIO region backed by XNU ml_io_map() */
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

} // namespace ravyn
