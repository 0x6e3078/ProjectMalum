/* Exercise the inspector against a padded BGRA allocation and a mode change at map time. */
#define main inspect
#define dlopen test_open
#define dlsym test_symbol
#include "../../drivers/v3d71/fb_inspect.c"
#undef main
#undef dlopen
#undef dlsym
#include <assert.h>

enum { width = 1920, stride = width * 4 + 128 };
static uint8_t pixels[2 * stride];
static uint64_t info[5] = {1, width, 2, stride, sizeof pixels};
static size_t available = sizeof pixels;
static int hotplug;

void *test_open(const char *path, int mode) {
    return pixels;
}
static void *match(const char *name) {
    return pixels;
}
static io_object_t service(mach_port_t master, void *dict) {
    return 1;
}
static int connect(io_object_t service, mach_port_t task, uint32_t type, io_object_t *conn) {
    *conn = 2;
    return 0;
}
static int release(io_object_t obj) {
    return 0;
}
static int query(io_object_t conn, uint32_t selector, const uint64_t *in, uint32_t count,
                 uint64_t *out, uint32_t *n) {
    assert(selector == MALUM_FRAMEBUFFER_INFO && *n == 5);
    for (unsigned i = 0; i < 5; i++) out[i] = info[i];
    return 0;
}
static int map(io_object_t conn, uint32_t type, mach_port_t task, mach_vm_address_t *addr,
               mach_vm_size_t *size, uint32_t flags) {
    assert(type == MALUM_FB_PRIMARY);
    *addr = (uintptr_t)pixels;
    *size = available;
    if (hotplug) ++info[0];
    return 0;
}
void *test_symbol(void *handle, const char *name) {
    if (!strcmp(name, "IOServiceMatching")) return match;
    if (!strcmp(name, "IOServiceGetMatchingService")) return service;
    if (!strcmp(name, "IOServiceOpen")) return connect;
    if (!strcmp(name, "IOConnectCallScalarMethod")) return query;
    if (!strcmp(name, "IOConnectMapMemory64")) return map;
    if (!strcmp(name, "IOObjectRelease") || !strcmp(name, "IOServiceClose")) return release;
    return NULL;
}
int main(void) {
    char *args[] = {"fb_inspect", "ppm", "out/test/wide.ppm"};
    unsigned last = stride + 4 * (width - 1);
    pixels[last] = 3;
    pixels[last + 1] = 2;
    pixels[last + 2] = 1;
    assert(inspect(3, args) == 0);
    available--;
    assert(inspect(1, args) == 5);
    available++;
    hotplug = 1;
    assert(inspect(1, args) == 5);
    info[3] = 4 * width - 1;
    assert(inspect(1, args) == 4);
    info[3] = stride;
    info[1] = UINT64_MAX;
    assert(inspect(1, args) == 4);
}
