/* doomgeneric_macos.m — Native macOS Big Sur ARM64 Cocoa + CoreGraphics +
 * VideoCore VII V3D Telemetry backend for real id Software DOOM (doomgeneric)
 * running on Raspberry Pi 5 (BCM2712).
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/time.h>

typedef struct { uint32_t numer; uint32_t denom; } mach_timebase_info_data_t;
extern uint64_t mach_absolute_time(void);
extern int mach_timebase_info(mach_timebase_info_data_t *info);

#include "doomgeneric.h"
#include "doomkeys.h"

typedef signed char BOOL;
#define YES ((BOOL)1)
#define NO  ((BOOL)0)
#ifndef nil
#define nil ((id)0)
#endif
typedef unsigned long NSUInteger;
typedef long NSInteger;
typedef double CGFloat;
typedef struct { CGFloat x, y; } NSPoint;
typedef struct { CGFloat width, height; } NSSize;
typedef struct { NSPoint origin; NSSize size; } NSRect;
typedef struct { CGFloat x, y; } CGPoint;
typedef struct { CGFloat width, height; } CGSize;
typedef struct { CGPoint origin; CGSize size; } CGRect;

typedef void *CGContextRef;
typedef void *CGColorSpaceRef;
typedef void *CGDataProviderRef;
typedef void *CGImageRef;

/* CoreGraphics */
extern CGColorSpaceRef CGColorSpaceCreateDeviceRGB(void);
extern void CGColorSpaceRelease(CGColorSpaceRef cs);
extern CGDataProviderRef CGDataProviderCreateWithData(void *info, const void *data, size_t size, void *releaseData);
extern void CGDataProviderRelease(CGDataProviderRef provider);
extern CGImageRef CGImageCreate(size_t w, size_t h, size_t bpc, size_t bpp, size_t bpr,
    CGColorSpaceRef cs, uint32_t bitmapInfo, CGDataProviderRef provider,
    const CGFloat *decode, BOOL shouldInterpolate, int intent);
extern void CGImageRelease(CGImageRef img);
extern void CGContextDrawImage(CGContextRef ctx, CGRect rect, CGImageRef img);
extern void CGContextSetInterpolationQuality(CGContextRef ctx, int quality);

/* IOKit telemetry for Pi 5 live clocks/temp in window title */
typedef uint32_t mach_port_t;
typedef int kern_return_t;
extern mach_port_t mach_task_self_;
extern const mach_port_t kIOMasterPortDefault;
extern void *IOServiceMatching(const char *name);
extern mach_port_t IOServiceGetMatchingService(mach_port_t master, void *matching);
extern kern_return_t IOServiceOpen(mach_port_t svc, mach_port_t task, uint32_t type, mach_port_t *conn);
extern kern_return_t IOObjectRelease(mach_port_t obj);
extern kern_return_t IOConnectCallStructMethod(mach_port_t conn, uint32_t sel,
    const void *inStruct, size_t inStructCnt, void *outStruct, size_t *outStructCnt);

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

/* Minimal AppKit/Foundation Obj-C declarations (NSObject has Class isa!) */
@interface NSObject { Class isa; }
+ (id)alloc;
- (id)init;
- (void)release;
@end

@interface NSString : NSObject
+ (id)stringWithUTF8String:(const char *)s;
@end

@interface NSDate : NSObject
+ (id)distantPast;
@end

@interface NSGraphicsContext : NSObject
+ (id)currentContext;
- (CGContextRef)CGContext;
@end

@interface NSEvent : NSObject
- (NSUInteger)type;
- (unsigned short)keyCode;
- (id)charactersIgnoringModifiers;
- (BOOL)isARepeat;
@end

@interface NSView : NSObject
- (id)initWithFrame:(NSRect)frame;
- (NSRect)bounds;
- (void)setNeedsDisplay:(BOOL)flag;
- (void)displayIfNeeded;
@end

@interface NSWindow : NSObject
- (id)initWithContentRect:(NSRect)rect styleMask:(NSUInteger)mask backing:(NSUInteger)backing defer:(BOOL)flag;
- (void)setTitle:(id)title;
- (void)setContentView:(id)view;
- (void)setOpaque:(BOOL)flag;
- (void)display;
- (void)center;
- (void)makeKeyAndOrderFront:(id)sender;
- (void)orderFrontRegardless;
@end

@interface NSApplication : NSObject
+ (id)sharedApplication;
- (BOOL)setActivationPolicy:(NSInteger)policy;
- (void)activateIgnoringOtherApps:(BOOL)flag;
- (void)finishLaunching;
- (id)nextEventMatchingMask:(NSUInteger)mask untilDate:(id)date inMode:(id)mode dequeue:(BOOL)flag;
- (void)sendEvent:(id)ev;
- (void)updateWindows;
@end

extern id NSDefaultRunLoopMode;

/* Key ring buffer */
#define KEYQ_SIZE 128
static unsigned short s_keyq[KEYQ_SIZE];
static unsigned int s_kq_r = 0, s_kq_w = 0;

static void push_key(int pressed, unsigned char doomKey) {
    if (!doomKey) return;
    unsigned int nxt = (s_kq_w + 1) % KEYQ_SIZE;
    if (nxt == s_kq_r) return;
    s_keyq[s_kq_w] = (unsigned short)((pressed ? 0x100 : 0) | doomKey);
    s_kq_w = nxt;
}

static unsigned char adb_to_doom_key(unsigned short kc) {
    switch (kc) {
        case 0x24: return KEY_ENTER;       /* Return */
        case 0x35: return KEY_ESCAPE;      /* Esc */
        case 0x7b: case 0x00: return KEY_LEFTARROW;   /* Left / A */
        case 0x7c: case 0x02: return KEY_RIGHTARROW;  /* Right / D */
        case 0x7e: case 0x0d: return KEY_UPARROW;     /* Up / W */
        case 0x7d: case 0x01: return KEY_DOWNARROW;   /* Down / S */
        case 0x31: case 0x0e: return KEY_USE;         /* Space / E */
        case 0x3b: case 0x03: case 0x0c: return KEY_FIRE; /* Ctrl / F / Q */
        case 0x38: return KEY_RSHIFT;      /* Shift (run) */
        case 0x30: return KEY_TAB;         /* Tab (map) */
        case 0x10: return 'y';             /* Y */
        case 0x2d: return 'n';             /* N */
        case 0x12: return '1';
        case 0x13: return '2';
        case 0x14: return '3';
        case 0x15: return '4';
        case 0x17: return '5';
        case 0x16: return '6';
        case 0x1a: return '7';
        default: return 0;
    }
}

static CGColorSpaceRef s_cs = NULL;
static uint32_t *s_rgba = NULL;
static NSWindow *s_win = NULL;
static NSView *s_view = NULL;
static NSApplication *s_app = NULL;
static mach_port_t s_v3dConn = 0;
static uint64_t s_t0_ms = 0;
static uint64_t s_fps_t0 = 0;
static uint32_t s_fps_frames = 0;
static double s_last_fps = 0.0;

static uint64_t now_ms(void) {
    static mach_timebase_info_data_t tb = {0, 0};
    if (!tb.denom) mach_timebase_info(&tb);
    return (mach_absolute_time() * tb.numer) / (tb.denom * 1000000ULL);
}

@interface MalumDoomView : NSView
- (void)drawRect:(NSRect)dirtyRect;
- (BOOL)isOpaque;
- (BOOL)acceptsFirstResponder;
@end

@implementation MalumDoomView
- (BOOL)isOpaque { return YES; }
- (BOOL)acceptsFirstResponder { return YES; }
- (void)drawRect:(NSRect)dirtyRect {
    (void)dirtyRect;
    if (!s_rgba || !s_cs) return;
    id gctx = [NSGraphicsContext currentContext];
    if (!gctx) return;
    CGContextRef ctx = [gctx CGContext];
    if (!ctx) return;

    size_t w = DOOMGENERIC_RESX;
    size_t h = DOOMGENERIC_RESY;
    size_t bytes = w * h * 4;
    CGDataProviderRef prov = CGDataProviderCreateWithData(NULL, s_rgba, bytes, NULL);
    if (!prov) return;
    /* kCGImageAlphaNoneSkipFirst (6) | kCGBitmapByteOrder32Little (8192) = BGRX (0x00RRGGBB LE!) */
    CGImageRef img = CGImageCreate(w, h, 8, 32, w * 4, s_cs, 6u | 8192u, prov, NULL, NO, 0);
    CGDataProviderRelease(prov);
    if (!img) return;
    NSRect b = [self bounds];
    CGRect r = {{b.origin.x, b.origin.y}, {b.size.width, b.size.height}};
    CGContextSetInterpolationQuality(ctx, 1 /* kCGInterpolationNone: crisp retro pixels */);
    CGContextDrawImage(ctx, r, img);
    CGImageRelease(img);
}
@end

void DG_Init(void) {
    fprintf(stderr, "[PI5DOOM] DG_Init begin\n"); fflush(stderr);
    @autoreleasepool {
    s_t0_ms = now_ms();
    s_fps_t0 = s_t0_ms;
    s_cs = CGColorSpaceCreateDeviceRGB();
    s_rgba = (uint32_t *)calloc(DOOMGENERIC_RESX * DOOMGENERIC_RESY, sizeof(uint32_t));

    /* Open VideoCore VII telemetry for live clock/temp overlay */
    mach_port_t svc =
        IOServiceGetMatchingService(kIOMasterPortDefault, IOServiceMatching("MalumV3DAccelerator"));
    if (svc) {
        IOServiceOpen(svc, mach_task_self_, 0, &s_v3dConn);
        IOObjectRelease(svc);
    }

    s_app = [NSApplication sharedApplication];
    [s_app setActivationPolicy:0 /* NSApplicationActivationPolicyRegular */];
    [s_app finishLaunching];

    NSRect frame = {{112.0, 120.0}, {800.0, 500.0}};
    s_win = [[NSWindow alloc] initWithContentRect:frame styleMask:(1 | 2 | 4 | 8) backing:2 defer:NO];
    [s_win setTitle:[NSString stringWithUTF8String:"DOOM on Raspberry Pi 5 macOS Big Sur (BCM2712 + V3D 7.1.7)"]];

    NSRect vr = {{0.0, 0.0}, {800.0, 500.0}};
    s_view = [[MalumDoomView alloc] initWithFrame:vr];
    [s_win setOpaque:YES];
    [s_win setContentView:s_view];
    [s_win center];
    [s_win makeKeyAndOrderFront:nil];
    [s_win orderFrontRegardless];
    [s_app activateIgnoringOtherApps:YES];
    fprintf(stderr, "[PI5DOOM] DG_Init OK win=%p view=%p\n", s_win, s_view); fflush(stderr);
    }
}

void DG_DrawFrame(void) {
    @autoreleasepool {
    /* Copy DOOM's 0x00RRGGBB framebuffer */
    if (DG_ScreenBuffer && s_rgba) {
        memcpy(s_rgba, DG_ScreenBuffer, DOOMGENERIC_RESX * DOOMGENERIC_RESY * 4);
    }

    /* Pump Cocoa events (keyboard & mouse) */
    for (;;) {
        id ev = [s_app nextEventMatchingMask:0xFFFFFFFFFFFFFFFFULL
                                   untilDate:[NSDate distantPast]
                                      inMode:NSDefaultRunLoopMode
                                     dequeue:YES];
        if (!ev) break;
        NSUInteger t = [ev type];
        if (t == 10 /* NSKeyDown */) {
            unsigned char dk = adb_to_doom_key([ev keyCode]);
            if (dk) push_key(1, dk);
            continue;
        } else if (t == 11 /* NSKeyUp */) {
            unsigned char dk = adb_to_doom_key([ev keyCode]);
            if (dk) push_key(0, dk);
            continue;
        } else if (t == 12 /* NSFlagsChanged */) {
            unsigned short kc = [ev keyCode];
            if (kc == 0x3b) push_key(1, KEY_FIRE);
            else if (kc == 0x38) push_key(1, KEY_RSHIFT);
        }
        [s_app sendEvent:ev];
    }

    [s_view setNeedsDisplay:YES];
    [s_win display];
    [s_app updateWindows];

    s_fps_frames++;
    uint64_t now = now_ms();
    if (now - s_fps_t0 >= 1000) {
        s_last_fps = (double)s_fps_frames * 1000.0 / (double)(now - s_fps_t0);
        s_fps_frames = 0;
        s_fps_t0 = now;
        char title[160];
        if (s_v3dConn) {
            struct MalumV3dInfoOut info;
            size_t sz = sizeof(info);
            memset(&info, 0, sz);
            if (IOConnectCallStructMethod(s_v3dConn, 0, NULL, 0, &info, &sz) == 0) {
                snprintf(title, sizeof(title),
                         "DOOM on Pi 5 macOS | %.1f FPS | ARM %u MHz | V3D %u MHz | %u.%u C",
                         s_last_fps, info.armMeasHz / 1000000, info.v3dMeasHz / 1000000,
                         info.tempMilliC / 1000, (info.tempMilliC % 1000) / 100);
                [s_win setTitle:[NSString stringWithUTF8String:title]];
                printf("[PI5DOOM] %s\n", title);
                fflush(stdout);
                return;
            }
        }
        snprintf(title, sizeof(title), "DOOM on Pi 5 macOS | %.1f FPS", s_last_fps);
        [s_win setTitle:[NSString stringWithUTF8String:title]];
        printf("[PI5DOOM] %s\n", title);
        fflush(stdout);
    }
    }
}

void DG_SleepMs(uint32_t ms) {
    if (ms) usleep(ms * 1000u);
}

uint32_t DG_GetTicksMs(void) {
    return (uint32_t)(now_ms() - s_t0_ms);
}

int DG_GetKey(int *pressed, unsigned char *doomKey) {
    if (s_kq_r == s_kq_w) return 0;
    unsigned short v = s_keyq[s_kq_r];
    s_kq_r = (s_kq_r + 1) % KEYQ_SIZE;
    *pressed = (v >> 8) & 1;
    *doomKey = (unsigned char)(v & 0xFF);
    return 1;
}

void DG_SetWindowTitle(const char *title) {
    (void)title;
}

int main(int argc, char **argv) {
    doomgeneric_Create(argc, argv);
    for (;;) {
        doomgeneric_Tick();
    }
    return 0;
}
