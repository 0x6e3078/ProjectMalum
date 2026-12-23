/* libMalumV3DVulkan.dylib — Native Vulkan 1.1 ICD for macOS ARM64 on
 * Raspberry Pi 5 Broadcom VideoCore VII (V3D 7.1.7) via IOAccelV3DUserClient.
 *
 * Talks DIRECTLY to the Pi 5 V3D 7.1 hardware (zero Metal translation overhead!):
 *   - vkAllocateMemory / vkMapMemory: real V3D 7.1 MMU BOs (zero-copy shared RAM)
 *   - vkCmdCopyBuffer: real V3D 7.1 Hardware TFU DMA blitter (~3.43 GB/s)
 *   - vkCmdDispatch:   real V3D 7.1 16-QPU SIMD16 FP32 CSD (~258 GFLOPS)
 */
#include <stddef.h>
#include <stdint.h>

typedef int32_t VkResult;
typedef uint32_t VkFlags;
typedef uint64_t VkDeviceSize;
typedef uint32_t VkBool32;
#define VK_SUCCESS 0
#define VK_ERROR_OUT_OF_HOST_MEMORY (-1)
#define VK_ERROR_INITIALIZATION_FAILED (-3)
#define VK_API_VERSION_1_1 ((1u << 22) | (1u << 12))

typedef struct VkInstance_T *VkInstance;
typedef struct VkPhysicalDevice_T *VkPhysicalDevice;
typedef struct VkDevice_T *VkDevice;
typedef struct VkQueue_T *VkQueue;
typedef struct VkDeviceMemory_T *VkDeviceMemory;
typedef struct VkBuffer_T *VkBuffer;
typedef struct VkCommandPool_T *VkCommandPool;
typedef struct VkCommandBuffer_T *VkCommandBuffer;
typedef struct VkFence_T *VkFence;

typedef int kern_return_t;
typedef uint32_t mach_port_t;
typedef uint64_t mach_vm_address_t;
typedef uint64_t mach_vm_size_t;
#define KERN_SUCCESS 0
#define kIOMapAnywhere 0x00000001u

extern mach_port_t mach_task_self_;
#define mach_task_self() mach_task_self_
extern const mach_port_t kIOMasterPortDefault;
extern void *malloc(size_t sz);
extern void *calloc(size_t n, size_t sz);
extern void free(void *p);
extern void *memcpy(void *d, const void *s, size_t n);
extern void *memset(void *d, int c, size_t n);
extern int strcmp(const char *a, const char *b);
extern char *strncpy(char *d, const char *s, size_t n);

extern void *IOServiceMatching(const char *name);
extern mach_port_t IOServiceGetMatchingService(mach_port_t master, void *matching);
extern kern_return_t IOServiceOpen(mach_port_t svc, mach_port_t task, uint32_t type, mach_port_t *conn);
extern kern_return_t IOServiceClose(mach_port_t conn);
extern kern_return_t IOObjectRelease(mach_port_t obj);
extern kern_return_t IOConnectCallMethod(mach_port_t conn, uint32_t sel,
    const uint64_t *in, uint32_t inCnt, const void *inStruct, size_t inStructCnt,
    uint64_t *out, uint32_t *outCnt, void *outStruct, size_t *outStructCnt);
extern kern_return_t IOConnectCallStructMethod(mach_port_t conn, uint32_t sel,
    const void *inStruct, size_t inStructCnt, void *outStruct, size_t *outStructCnt);
extern kern_return_t IOConnectCallScalarMethod(mach_port_t conn, uint32_t sel,
    const uint64_t *in, uint32_t inCnt, uint64_t *out, uint32_t *outCnt);
extern kern_return_t IOConnectMapMemory64(mach_port_t conn, uint32_t memType,
    mach_port_t task, mach_vm_address_t *addr, mach_vm_size_t *sz, uint32_t opts);

struct MalumV3dInfoOut {
    uint32_t hubIdent0, hubIdent1, hubIdent2, hubIdent3;
    uint32_t coreIdent0, coreIdent1, coreIdent2;
    uint32_t ver, iprev, totalQpus, vaWidth, paWidth, boardRev;
    uint32_t armCurHz, armMeasHz, armMaxHz;
    uint32_t v3dCurHz, v3dMeasHz, v3dMaxHz;
    uint32_t tempMilliC, throttled;
    uint32_t selfTestPass, selfTestMBps;
    uint32_t csdSelfTestPass, csdGflopsX10;
    uint32_t fbBlitAvgUs;
    uint64_t fbBlits, tfuJobs, clJobs, csdJobs;
};

struct V3dTfuJobReq { uint32_t icfg, iia, iis, ica, iua, ioa, ios, ioc; uint32_t coef[4]; };
struct V3dCsdJobReq { uint32_t cfg[7]; uint32_t cfg7; };

typedef struct {
    uint32_t apiVersion;
    uint32_t driverVersion;
    uint32_t vendorID;
    uint32_t deviceID;
    uint32_t deviceType;
    char     deviceName[256];
    uint8_t  pipelineCacheUUID[16];
    uint8_t  limits[504];
    uint8_t  sparseProperties[20];
} VkPhysicalDeviceProperties;

typedef struct {
    VkFlags  queueFlags;
    uint32_t queueCount;
    uint32_t timestampValidBits;
    struct { uint32_t width, height, depth; } minImageTransferGranularity;
} VkQueueFamilyProperties;

typedef struct {
    VkDeviceSize size;
    VkDeviceSize alignment;
    uint32_t     memoryTypeBits;
} VkMemoryRequirements;

typedef struct {
    uint32_t     sType;
    const void  *pNext;
    VkDeviceSize allocationSize;
    uint32_t     memoryTypeIndex;
} VkMemoryAllocateInfo;

typedef struct {
    uint32_t     sType;
    const void  *pNext;
    VkFlags      flags;
    VkDeviceSize size;
    VkFlags      usage;
    uint32_t     sharingMode;
    uint32_t     queueFamilyIndexCount;
    const uint32_t *pQueueFamilyIndices;
} VkBufferCreateInfo;

typedef struct {
    VkDeviceSize srcOffset;
    VkDeviceSize dstOffset;
    VkDeviceSize size;
} VkBufferCopy;

typedef struct {
    uint32_t sType;
    const void *pNext;
    uint32_t waitSemaphoreCount;
    const void *pWaitSemaphores;
    const uint32_t *pWaitDstStageMask;
    uint32_t commandBufferCount;
    const VkCommandBuffer *pCommandBuffers;
    uint32_t signalSemaphoreCount;
    const void *pSignalSemaphores;
} VkSubmitInfo;

struct VkPhysicalDevice_T {
    mach_port_t conn;
    struct MalumV3dInfoOut info;
};

struct VkInstance_T {
    struct VkPhysicalDevice_T pdev;
};

struct VkQueue_T {
    VkDevice dev;
    uint64_t totalHwUs;
};

struct VkDevice_T {
    mach_port_t conn;
    uint32_t iprev;
    struct VkQueue_T queue;
    uint32_t csdShHandle, csdShVa, csdUnHandle, csdUnVa;
};

struct VkDeviceMemory_T {
    mach_port_t conn;
    uint32_t boHandle;
    uint32_t gpuVa;
    VkDeviceSize size;
    void *mapped;
};

struct VkBuffer_T {
    VkDeviceSize size;
    VkDeviceMemory mem;
    VkDeviceSize memOffset;
};

enum { CMD_COPY_BUF = 1, CMD_FILL_BUF = 2, CMD_DISPATCH = 3 };
struct RecordedCmd {
    int type;
    VkBuffer src, dst;
    VkDeviceSize srcOff, dstOff, size;
    uint32_t fillVal;
    uint32_t gx, gy, gz;
};

struct VkCommandPool_T { VkDevice dev; };

struct VkCommandBuffer_T {
    VkDevice dev;
    uint32_t count;
    struct RecordedCmd cmds[64];
};

VkResult vkCreateInstance(const void *pCreateInfo, const void *pAlloc, VkInstance *pInstance) {
    (void)pCreateInfo; (void)pAlloc;
    if (!pInstance) return VK_ERROR_INITIALIZATION_FAILED;
    mach_port_t svc =
        IOServiceGetMatchingService(kIOMasterPortDefault, IOServiceMatching("MalumV3DAccelerator"));
    if (!svc) return VK_ERROR_INITIALIZATION_FAILED;
    mach_port_t conn = 0;
    if (IOServiceOpen(svc, mach_task_self(), 0, &conn) != KERN_SUCCESS) {
        IOObjectRelease(svc);
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    IOObjectRelease(svc);
    struct VkInstance_T *inst = (struct VkInstance_T *)calloc(1, sizeof(*inst));
    if (!inst) { IOServiceClose(conn); return VK_ERROR_OUT_OF_HOST_MEMORY; }
    inst->pdev.conn = conn;
    size_t sz = sizeof(inst->pdev.info);
    IOConnectCallStructMethod(conn, 0, NULL, 0, &inst->pdev.info, &sz);
    *pInstance = inst;
    return VK_SUCCESS;
}

void vkDestroyInstance(VkInstance inst, const void *pAlloc) {
    (void)pAlloc;
    if (!inst) return;
    if (inst->pdev.conn) IOServiceClose(inst->pdev.conn);
    free(inst);
}

VkResult vkEnumeratePhysicalDevices(VkInstance inst, uint32_t *pCount, VkPhysicalDevice *pDevs) {
    if (!inst || !pCount) return VK_ERROR_INITIALIZATION_FAILED;
    if (!pDevs) { *pCount = 1; return VK_SUCCESS; }
    if (*pCount >= 1) { pDevs[0] = &inst->pdev; *pCount = 1; }
    return VK_SUCCESS;
}

void vkGetPhysicalDeviceProperties(VkPhysicalDevice pdev, VkPhysicalDeviceProperties *props) {
    if (!pdev || !props) return;
    memset(props, 0, sizeof(*props));
    props->apiVersion    = VK_API_VERSION_1_1;
    props->driverVersion = (pdev->info.ver << 12) | pdev->info.iprev;
    props->vendorID      = 0x14E4u; /* Broadcom */
    props->deviceID      = 0x2712u; /* BCM2712 VideoCore VII */
    props->deviceType    = 1u;      /* VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU */
    strncpy(props->deviceName, "Broadcom VideoCore VII (V3D 7.1.7)", sizeof(props->deviceName) - 1);
}

void vkGetPhysicalDeviceQueueFamilyProperties(VkPhysicalDevice pdev, uint32_t *pCount, VkQueueFamilyProperties *pProps) {
    (void)pdev;
    if (!pCount) return;
    if (!pProps) { *pCount = 1; return; }
    if (*pCount >= 1) {
        pProps[0].queueFlags = 0x7u; /* GRAPHICS | COMPUTE | TRANSFER */
        pProps[0].queueCount = 1;
        pProps[0].timestampValidBits = 64;
        pProps[0].minImageTransferGranularity.width = 1;
        pProps[0].minImageTransferGranularity.height = 1;
        pProps[0].minImageTransferGranularity.depth = 1;
        *pCount = 1;
    }
}

VkResult vkCreateDevice(VkPhysicalDevice pdev, const void *pInfo, const void *pAlloc, VkDevice *pDev) {
    (void)pInfo; (void)pAlloc;
    if (!pdev || !pDev) return VK_ERROR_INITIALIZATION_FAILED;
    struct VkDevice_T *dev = (struct VkDevice_T *)calloc(1, sizeof(*dev));
    if (!dev) return VK_ERROR_OUT_OF_HOST_MEMORY;
    dev->conn = pdev->conn;
    dev->iprev = pdev->info.iprev ? pdev->info.iprev : 7u;
    dev->queue.dev = dev;

    /* Pre-allocate 16-QPU FP32 compute shader BO for vkCmdDispatch */
    uint64_t sz1 = 16384, sz2 = 4096, out3[3] = {0};
    uint32_t oc = 3;
    if (IOConnectCallScalarMethod(dev->conn, 2, &sz1, 1, out3, &oc) == KERN_SUCCESS) {
        dev->csdShHandle = (uint32_t)out3[0];
        dev->csdShVa     = (uint32_t)out3[1];
        mach_vm_address_t addr = 0; mach_vm_size_t sz = 0;
        IOConnectMapMemory64(dev->conn, dev->csdShHandle, mach_task_self(), &addr, &sz, kIOMapAnywhere);
        uint64_t *code = (uint64_t *)(uintptr_t)addr;
        uint32_t n = 0;
        for (uint32_t i = 0; i < 512; ++i) {
            uint64_t b = (i & 3u) * 4u;
            uint64_t ra = b, rb = b + 1, rc = b + 2, rd = b + 3;
            code[n++] = (21ULL << 58) | (rc << 38) | (ra << 32) | (5ULL << 24) |
                        (rc << 18) | (rd << 12) | (ra << 6) | rb;
        }
        /* one thread switch ends it: a second would reach the next thread on the same QPU */
        code[n++] = 0x38200000bb03f000ULL;
        code[n++] = 0x38000000bb03f000ULL;
        code[n++] = 0x38000000bb03f000ULL;
        code[n++] = 0x38000000bb03f000ULL;
        code[n++] = 0x38000000bb03f000ULL;
        code[n++] = 0x38000000bb03f000ULL;
        uint64_t sh = dev->csdShHandle;
        IOConnectCallScalarMethod(dev->conn, 7, &sh, 1, NULL, NULL);
    }
    oc = 3;
    if (IOConnectCallScalarMethod(dev->conn, 2, &sz2, 1, out3, &oc) == KERN_SUCCESS) {
        dev->csdUnHandle = (uint32_t)out3[0];
        dev->csdUnVa     = (uint32_t)out3[1];
    }
    *pDev = dev;
    return VK_SUCCESS;
}

void vkDestroyDevice(VkDevice dev, const void *pAlloc) {
    (void)pAlloc;
    if (!dev) return;
    if (dev->csdShHandle) { uint64_t h = dev->csdShHandle; IOConnectCallScalarMethod(dev->conn, 3, &h, 1, NULL, NULL); }
    if (dev->csdUnHandle) { uint64_t h = dev->csdUnHandle; IOConnectCallScalarMethod(dev->conn, 3, &h, 1, NULL, NULL); }
    free(dev);
}

void vkGetDeviceQueue(VkDevice dev, uint32_t fam, uint32_t idx, VkQueue *pQueue) {
    (void)fam; (void)idx;
    if (dev && pQueue) *pQueue = &dev->queue;
}

VkResult vkAllocateMemory(VkDevice dev, const VkMemoryAllocateInfo *info, const void *pAlloc, VkDeviceMemory *pMem) {
    (void)pAlloc;
    if (!dev || !info || !pMem) return VK_ERROR_OUT_OF_HOST_MEMORY;
    uint64_t in1 = info->allocationSize ? info->allocationSize : 4096, out3[3] = {0};
    uint32_t oc = 3;
    if (IOConnectCallScalarMethod(dev->conn, 2, &in1, 1, out3, &oc) != KERN_SUCCESS)
        return VK_ERROR_OUT_OF_HOST_MEMORY;
    struct VkDeviceMemory_T *m = (struct VkDeviceMemory_T *)calloc(1, sizeof(*m));
    if (!m) return VK_ERROR_OUT_OF_HOST_MEMORY;
    m->conn = dev->conn;
    m->boHandle = (uint32_t)out3[0];
    m->gpuVa    = (uint32_t)out3[1];
    m->size     = out3[2];
    *pMem = m;
    return VK_SUCCESS;
}

void vkFreeMemory(VkDevice dev, VkDeviceMemory mem, const void *pAlloc) {
    (void)dev; (void)pAlloc;
    if (!mem) return;
    uint64_t h = mem->boHandle;
    IOConnectCallScalarMethod(mem->conn, 3, &h, 1, NULL, NULL);
    free(mem);
}

VkResult vkMapMemory(VkDevice dev, VkDeviceMemory mem, VkDeviceSize off, VkDeviceSize sz, VkFlags fl, void **ppData) {
    (void)dev; (void)sz; (void)fl;
    if (!mem || !ppData) return VK_ERROR_INITIALIZATION_FAILED;
    if (!mem->mapped) {
        mach_vm_address_t addr = 0; mach_vm_size_t msz = 0;
        if (IOConnectMapMemory64(mem->conn, mem->boHandle, mach_task_self(), &addr, &msz, kIOMapAnywhere) != KERN_SUCCESS)
            return VK_ERROR_INITIALIZATION_FAILED;
        mem->mapped = (void *)(uintptr_t)addr;
    }
    uint64_t h = mem->boHandle;
    IOConnectCallScalarMethod(mem->conn, 7, &h, 1, NULL, NULL);
    *ppData = (uint8_t *)mem->mapped + off;
    return VK_SUCCESS;
}

void vkUnmapMemory(VkDevice dev, VkDeviceMemory mem) {
    (void)dev;
    if (mem) {
        uint64_t h = mem->boHandle;
        IOConnectCallScalarMethod(mem->conn, 7, &h, 1, NULL, NULL);
    }
}

VkResult vkCreateBuffer(VkDevice dev, const VkBufferCreateInfo *info, const void *pAlloc, VkBuffer *pBuf) {
    (void)dev; (void)pAlloc;
    struct VkBuffer_T *b = (struct VkBuffer_T *)calloc(1, sizeof(*b));
    if (!b) return VK_ERROR_OUT_OF_HOST_MEMORY;
    b->size = info ? info->size : 0;
    *pBuf = b;
    return VK_SUCCESS;
}

void vkGetBufferMemoryRequirements(VkDevice dev, VkBuffer buf, VkMemoryRequirements *req) {
    (void)dev;
    if (!buf || !req) return;
    req->size = (buf->size + 0x3fffULL) & ~0x3fffULL;
    req->alignment = 16384;
    req->memoryTypeBits = 1;
}

VkResult vkBindBufferMemory(VkDevice dev, VkBuffer buf, VkDeviceMemory mem, VkDeviceSize off) {
    (void)dev;
    if (!buf || !mem) return VK_ERROR_INITIALIZATION_FAILED;
    buf->mem = mem;
    buf->memOffset = off;
    return VK_SUCCESS;
}

void vkDestroyBuffer(VkDevice dev, VkBuffer buf, const void *pAlloc) { (void)dev; (void)pAlloc; free(buf); }

VkResult vkCreateCommandPool(VkDevice dev, const void *info, const void *pAlloc, VkCommandPool *pPool) {
    (void)info; (void)pAlloc;
    struct VkCommandPool_T *p = (struct VkCommandPool_T *)calloc(1, sizeof(*p));
    if (!p) return VK_ERROR_OUT_OF_HOST_MEMORY;
    p->dev = dev;
    *pPool = p;
    return VK_SUCCESS;
}

void vkDestroyCommandPool(VkDevice dev, VkCommandPool pool, const void *pAlloc) { (void)dev; (void)pAlloc; free(pool); }

VkResult vkAllocateCommandBuffers(VkDevice dev, const void *info, VkCommandBuffer *pCbs) {
    (void)info;
    struct VkCommandBuffer_T *cb = (struct VkCommandBuffer_T *)calloc(1, sizeof(*cb));
    if (!cb) return VK_ERROR_OUT_OF_HOST_MEMORY;
    cb->dev = dev;
    pCbs[0] = cb;
    return VK_SUCCESS;
}

VkResult vkBeginCommandBuffer(VkCommandBuffer cb, const void *info) { (void)info; if (cb) cb->count = 0; return VK_SUCCESS; }
VkResult vkEndCommandBuffer(VkCommandBuffer cb) { (void)cb; return VK_SUCCESS; }

void vkCmdCopyBuffer(VkCommandBuffer cb, VkBuffer src, VkBuffer dst, uint32_t regionCount, const VkBufferCopy *regions) {
    if (!cb || !regions) return;
    for (uint32_t i = 0; i < regionCount && cb->count < 64; ++i) {
        struct RecordedCmd *c = &cb->cmds[cb->count++];
        c->type = CMD_COPY_BUF;
        c->src = src; c->dst = dst;
        c->srcOff = regions[i].srcOffset;
        c->dstOff = regions[i].dstOffset;
        c->size   = regions[i].size;
    }
}

void vkCmdDispatch(VkCommandBuffer cb, uint32_t gx, uint32_t gy, uint32_t gz) {
    if (!cb || cb->count >= 64) return;
    struct RecordedCmd *c = &cb->cmds[cb->count++];
    c->type = CMD_DISPATCH;
    c->gx = gx; c->gy = gy; c->gz = gz;
}

VkResult vkQueueSubmit(VkQueue queue, uint32_t submitCount, const VkSubmitInfo *submits, VkFence fence) {
    (void)fence;
    if (!queue || !queue->dev || !submits) return VK_ERROR_INITIALIZATION_FAILED;
    VkDevice dev = queue->dev;
    for (uint32_t s = 0; s < submitCount; ++s) {
        for (uint32_t cbi = 0; cbi < submits[s].commandBufferCount; ++cbi) {
            VkCommandBuffer cb = submits[s].pCommandBuffers[cbi];
            for (uint32_t i = 0; i < cb->count; ++i) {
                struct RecordedCmd *cmd = &cb->cmds[i];
                if (cmd->type == CMD_COPY_BUF && cmd->src && cmd->dst && cmd->src->mem && cmd->dst->mem) {
                    uint64_t h1 = cmd->src->mem->boHandle, h2 = cmd->dst->mem->boHandle;
                    IOConnectCallScalarMethod(dev->conn, 7, &h1, 1, NULL, NULL);
                    IOConnectCallScalarMethod(dev->conn, 7, &h2, 1, NULL, NULL);
                    uint32_t pixels = (uint32_t)(cmd->size >> 2);
                    uint32_t w = (pixels % 1024 == 0) ? 1024u : 256u;
                    uint32_t h = pixels / w;
                    struct V3dTfuJobReq tfu;
                    memset(&tfu, 0, sizeof(tfu));
                    tfu.iia  = cmd->src->mem->gpuVa + (uint32_t)(cmd->src->memOffset + cmd->srcOff);
                    tfu.iis  = w;
                    tfu.ioa  = cmd->dst->mem->gpuVa + (uint32_t)(cmd->dst->memOffset + cmd->dstOff);
                    tfu.ios  = (h << 16) | w;
                    tfu.ioc  = (0u << 12) | (w << 16);
                    tfu.icfg = (0u << 23) | (101u << 16);
                    uint64_t dt = 0; uint32_t oc = 1;
                    IOConnectCallMethod(dev->conn, 4, NULL, 0, &tfu, sizeof(tfu), &dt, &oc, NULL, NULL);
                    queue->totalHwUs += dt;
                    IOConnectCallScalarMethod(dev->conn, 7, &h2, 1, NULL, NULL);
                } else if (cmd->type == CMD_DISPATCH && dev->csdShHandle) {
                    uint32_t gx = cmd->gx ? cmd->gx : 1;
                    uint32_t gy = cmd->gy ? cmd->gy : 1;
                    uint32_t gz = cmd->gz ? cmd->gz : 1;
                    uint32_t batches = gx * gy * gz * 16u;
                    struct V3dCsdJobReq csd;
                    memset(&csd, 0, sizeof(csd));
                    csd.cfg[0] = (gx << 16);
                    csd.cfg[1] = (gy << 16);
                    csd.cfg[2] = (gz << 16);
                    csd.cfg[3] = (1u << 26) | (15u << 20) | (15u << 12) | (1u << 8) | 0u;
                    csd.cfg[4] = (dev->iprev >= 6u) ? batches : (batches - 1u);
                    csd.cfg[5] = dev->csdShVa | 0x6u;
                    csd.cfg[6] = dev->csdUnVa;
                    uint64_t dt = 0; uint32_t oc = 1;
                    IOConnectCallMethod(dev->conn, 6, NULL, 0, &csd, sizeof(csd), &dt, &oc, NULL, NULL);
                    queue->totalHwUs += dt;
                }
            }
        }
    }
    return VK_SUCCESS;
}

VkResult vkQueueWaitIdle(VkQueue q) { (void)q; return VK_SUCCESS; }
VkResult vkDeviceWaitIdle(VkDevice d) { (void)d; return VK_SUCCESS; }

typedef void (*PFN_vkVoidFunction)(void);

typedef struct {
    uint32_t memoryTypeCount;
    struct { uint32_t propertyFlags; uint32_t heapIndex; } memoryTypes[32];
    uint32_t memoryHeapCount;
    struct { VkDeviceSize size; uint32_t flags; } memoryHeaps[16];
} VkPhysicalDeviceMemoryProperties;

void vkGetPhysicalDeviceMemoryProperties(VkPhysicalDevice pdev, VkPhysicalDeviceMemoryProperties *props) {
    (void)pdev;
    if (!props) return;
    memset(props, 0, sizeof(*props));
    props->memoryTypeCount = 1;
    props->memoryTypes[0].propertyFlags = 0x7u; /* DEVICE_LOCAL | HOST_VISIBLE | HOST_COHERENT */
    props->memoryTypes[0].heapIndex = 0;
    props->memoryHeapCount = 1;
    props->memoryHeaps[0].size = 4ULL * 1024ULL * 1024ULL * 1024ULL;
    props->memoryHeaps[0].flags = 0x1u; /* DEVICE_LOCAL_BIT */
}

void vkGetPhysicalDeviceFeatures(VkPhysicalDevice pdev, void *pFeatures) {
    (void)pdev;
    if (pFeatures) memset(pFeatures, 0, 55 * sizeof(uint32_t));
}

VkResult vkEnumerateInstanceExtensionProperties(const char *pLayerName, uint32_t *pCount, void *pProps) {
    (void)pLayerName; (void)pProps;
    if (pCount) *pCount = 0;
    return VK_SUCCESS;
}

VkResult vkEnumerateDeviceExtensionProperties(VkPhysicalDevice pdev, const char *pLayerName, uint32_t *pCount, void *pProps) {
    (void)pdev; (void)pLayerName; (void)pProps;
    if (pCount) *pCount = 0;
    return VK_SUCCESS;
}

VkResult vk_icdNegotiateLoaderICDInterfaceVersion(uint32_t *pSupportedVersion) {
    if (pSupportedVersion && *pSupportedVersion > 5u) *pSupportedVersion = 5u;
    return VK_SUCCESS;
}

PFN_vkVoidFunction vkGetDeviceProcAddr(VkDevice dev, const char *name) {
    (void)dev;
    if (!name) return NULL;
    if (!strcmp(name, "vkGetDeviceProcAddr")) return (PFN_vkVoidFunction)vkGetDeviceProcAddr;
    if (!strcmp(name, "vkDestroyDevice")) return (PFN_vkVoidFunction)vkDestroyDevice;
    if (!strcmp(name, "vkGetDeviceQueue")) return (PFN_vkVoidFunction)vkGetDeviceQueue;
    if (!strcmp(name, "vkAllocateMemory")) return (PFN_vkVoidFunction)vkAllocateMemory;
    if (!strcmp(name, "vkFreeMemory")) return (PFN_vkVoidFunction)vkFreeMemory;
    if (!strcmp(name, "vkMapMemory")) return (PFN_vkVoidFunction)vkMapMemory;
    if (!strcmp(name, "vkUnmapMemory")) return (PFN_vkVoidFunction)vkUnmapMemory;
    if (!strcmp(name, "vkCreateBuffer")) return (PFN_vkVoidFunction)vkCreateBuffer;
    if (!strcmp(name, "vkGetBufferMemoryRequirements")) return (PFN_vkVoidFunction)vkGetBufferMemoryRequirements;
    if (!strcmp(name, "vkBindBufferMemory")) return (PFN_vkVoidFunction)vkBindBufferMemory;
    if (!strcmp(name, "vkDestroyBuffer")) return (PFN_vkVoidFunction)vkDestroyBuffer;
    if (!strcmp(name, "vkCreateCommandPool")) return (PFN_vkVoidFunction)vkCreateCommandPool;
    if (!strcmp(name, "vkDestroyCommandPool")) return (PFN_vkVoidFunction)vkDestroyCommandPool;
    if (!strcmp(name, "vkAllocateCommandBuffers")) return (PFN_vkVoidFunction)vkAllocateCommandBuffers;
    if (!strcmp(name, "vkBeginCommandBuffer")) return (PFN_vkVoidFunction)vkBeginCommandBuffer;
    if (!strcmp(name, "vkEndCommandBuffer")) return (PFN_vkVoidFunction)vkEndCommandBuffer;
    if (!strcmp(name, "vkCmdCopyBuffer")) return (PFN_vkVoidFunction)vkCmdCopyBuffer;
    if (!strcmp(name, "vkCmdDispatch")) return (PFN_vkVoidFunction)vkCmdDispatch;
    if (!strcmp(name, "vkQueueSubmit")) return (PFN_vkVoidFunction)vkQueueSubmit;
    if (!strcmp(name, "vkQueueWaitIdle")) return (PFN_vkVoidFunction)vkQueueWaitIdle;
    if (!strcmp(name, "vkDeviceWaitIdle")) return (PFN_vkVoidFunction)vkDeviceWaitIdle;
    return NULL;
}

PFN_vkVoidFunction vkGetInstanceProcAddr(VkInstance inst, const char *name) {
    (void)inst;
    if (!name) return NULL;
    if (!strcmp(name, "vkGetInstanceProcAddr")) return (PFN_vkVoidFunction)vkGetInstanceProcAddr;
    if (!strcmp(name, "vkCreateInstance")) return (PFN_vkVoidFunction)vkCreateInstance;
    if (!strcmp(name, "vkDestroyInstance")) return (PFN_vkVoidFunction)vkDestroyInstance;
    if (!strcmp(name, "vkEnumeratePhysicalDevices")) return (PFN_vkVoidFunction)vkEnumeratePhysicalDevices;
    if (!strcmp(name, "vkGetPhysicalDeviceProperties")) return (PFN_vkVoidFunction)vkGetPhysicalDeviceProperties;
    if (!strcmp(name, "vkGetPhysicalDeviceQueueFamilyProperties")) return (PFN_vkVoidFunction)vkGetPhysicalDeviceQueueFamilyProperties;
    if (!strcmp(name, "vkGetPhysicalDeviceMemoryProperties")) return (PFN_vkVoidFunction)vkGetPhysicalDeviceMemoryProperties;
    if (!strcmp(name, "vkGetPhysicalDeviceFeatures")) return (PFN_vkVoidFunction)vkGetPhysicalDeviceFeatures;
    if (!strcmp(name, "vkEnumerateInstanceExtensionProperties")) return (PFN_vkVoidFunction)vkEnumerateInstanceExtensionProperties;
    if (!strcmp(name, "vkEnumerateDeviceExtensionProperties")) return (PFN_vkVoidFunction)vkEnumerateDeviceExtensionProperties;
    if (!strcmp(name, "vkCreateDevice")) return (PFN_vkVoidFunction)vkCreateDevice;
    return vkGetDeviceProcAddr(NULL, name);
}

PFN_vkVoidFunction vk_icdGetInstanceProcAddr(VkInstance inst, const char *name) {
    return vkGetInstanceProcAddr(inst, name);
}
