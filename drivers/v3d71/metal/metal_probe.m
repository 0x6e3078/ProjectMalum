/* Clean-room macOS 27 Metal + IOBootFramebuffer + V3D 7.1.7 verification probe. */
#include <stddef.h>
#include <stdint.h>

extern void *dlopen(const char *path, int mode);
extern void *dlsym(void *handle, const char *symbol);
extern int printf(const char *fmt, ...);

#define RTLD_NOW 2

typedef void *(*fn_id0_t)(void);
typedef void *(*fn_sel_t)(const char *);
typedef const char *(*fn_utf8_t)(void *, void *);
typedef void *(*fn_msg0_t)(void *, void *);
typedef unsigned long (*fn_ul0_t)(void *, void *);
typedef void *(*fn_msg_ul_t)(void *, void *, unsigned long);
typedef void *(*fn_msg_ul2_t)(void *, void *, unsigned long, unsigned long);

int main(void) {
    printf("[metal_probe] Probing macOS 27 Metal.framework + Broadcom V3D 7.1.7...\n");
    void *o = dlopen("/usr/lib/libobjc.A.dylib", RTLD_NOW);
    fn_sel_t pSel = (fn_sel_t)dlsym(o, "sel_registerName");
    void *pMsg = dlsym(o, "objc_msgSend");
#define MSG(T) ((T)pMsg)
    void *h = dlopen("/System/Library/Frameworks/Metal.framework/Metal", RTLD_NOW);
    if (!h) { printf("[metal_probe] dlopen Metal.framework FAILED\n"); return 1; }

    fn_id0_t pCreate = (fn_id0_t)dlsym(h, "MTLCreateSystemDefaultDevice");
    fn_id0_t pCopyAll = (fn_id0_t)dlsym(h, "MTLCopyAllDevices");
    printf("[metal_probe] MTLCreateSystemDefaultDevice=%p MTLCopyAllDevices=%p\n",
           (void *)pCreate, (void *)pCopyAll);

    void *sName = pSel("name");
    void *sUTF8 = pSel("UTF8String");
    void *sCount = pSel("count");
    void *sObjAt = pSel("objectAtIndex:");
    void *sRegID = pSel("registryID");
    void *sNewBuf = pSel("newBufferWithLength:options:");

    if (pCopyAll) {
        void *arr = pCopyAll();
        unsigned long cnt = arr ? MSG(fn_ul0_t)(arr, sCount) : 0;
        printf("[metal_probe] MTLCopyAllDevices count=%lu\n", cnt);
        for (unsigned long i = 0; i < cnt; ++i) {
            void *dev = MSG(fn_msg_ul_t)(arr, sObjAt, i);
            void *ns = dev ? MSG(fn_msg0_t)(dev, sName) : (void *)0;
            const char *cstr = ns ? MSG(fn_utf8_t)(ns, sUTF8) : "(null)";
            unsigned long rid = dev ? MSG(fn_ul0_t)(dev, sRegID) : 0;
            printf("[metal_probe]   [%lu] %s (registryID=0x%lx)\n", i, cstr, rid);
        }
    }

    void *dev = pCreate ? pCreate() : (void *)0;
    if (!dev) {
        printf("[metal_probe] MTLCreateSystemDefaultDevice() returned NULL\n");
        return 2;
    }
    void *ns = MSG(fn_msg0_t)(dev, sName);
    const char *cstr = ns ? MSG(fn_utf8_t)(ns, sUTF8) : "(null)";
    printf("[metal_probe] DEFAULT METAL DEVICE: %s\n", cstr);

    void *buf = MSG(fn_msg_ul2_t)(dev, sNewBuf, 65536UL, 0UL);
    printf("[metal_probe] newBufferWithLength:65536 -> %p\n", buf);
    return buf ? 0 : 3;
}
