/* Native Raspberry Pi 5 (BCM2712) VideoCore Property Mailbox (Clock/Thermal/OC)
 * and VideoCore VII (V3D 7.1) Hardware GPU Accelerator Driver for ravynOS / XNU ARM64.
 *
 * Implements:
 *   1. BCM2712 VideoCore Property Mailbox (@ 0x107c013880, DMA buf @ 0x04090000):
 *      - Live ARM CPU (clk 3), Core/HVS (clk 4), V3D GPU (clk 5), EMMC2 (clk 12)
 *        clock telemetry & dynamic frequency control (DVFS / OC path).
 *      - Live BCM2712 die temperature (millidegrees C), max temp, throttle flags,
 *        and automatic thermal protection watchdog (>80 C step-down / <70 C restore).
 *   2. Broadcom VideoCore VII (V3D 7.1, brcm,2712-v3d) Full Kernel GPU Driver:
 *      - PM_GRAFX_2712 (@ 0x107d200304) + V3D_SMS (@ 0x1002030800) power-on & reset.
 *      - HUB (@ 0x1002000000) & CORE0 (@ 0x1002008000) hardware identification.
 *      - 4 MiB flat 1-level V3D 7.1 MMU page table (@ 0x04800000) + scratch page
 *        (@ 0x04091000) mapping arbitrary XNU RAM BOs (4K/64K/1M PTEs) into 4 GiB GPU VA.
 *      - All three V3D 7.1 execution engines:
 *          * TFU (Texture Formatting Unit @ 0x700..0x734): hardware 2D blit / format / fill
 *          * CLE (Binning CT0 + Rendering CT1): hardware 3D command list execution
 *          * CSD (Compute Shader Dispatch @ 0x900..0x97c): 12-QPU SIMD16 compute shaders
 *      - Boot-time hardware TFU 1024x768 BGRA8888 blit self-test & bandwidth check.
 *      - IOKit IOAccelerator service (`MalumV3DAccelerator`) + Sandbox-compatible
 *        `IOAccelV3DUserClient` (selectors 0..7 + zero-copy BO `clientMemoryForType`).
 */

#include <IOKit/IOLib.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <pexpert/pexpert.h>
#include <kern/clock.h>
#include <libkern/OSAtomic.h>
#include "iosurface-software-scanout.h"

namespace {

/* =========================================================================
 * Physical Hardware Map (verified against bcm2712-rpi-5-b.dtb)
 * ========================================================================= */
static constexpr uint64_t kVcMboxPhys      = 0x107c013880ULL; /* size 0x40 */
static constexpr uint64_t kPmBasePhys      = 0x107d200000ULL; /* brcm,bcm2712-pm, size 0x308 */
static constexpr uint64_t kV3dHubPhys      = 0x1002000000ULL; /* size 0x4000 */
static constexpr uint64_t kV3dCore0Phys    = 0x1002008000ULL; /* size 0x6000 */
static constexpr uint64_t kV3dSmsPhys      = 0x1002030800ULL; /* size 0x700 */

/* Dedicated low-RAM uncached DMA arenas (below XNU physBase 0x40000000;
 * clear of ATF <0x80000, SMP tramp 0x04080000, RP1 Eth 0x04100000, xHCI 0x04200000) */
static constexpr uint64_t kMboxDmaPhys     = 0x04090000ULL;   /* 4 KiB mailbox buffer */
static constexpr uint64_t kV3dScratchPhys  = 0x04091000ULL;   /* 4 KiB MMU illegal-addr scratch */
static constexpr uint64_t kV3dPtPhys       = 0x04800000ULL;   /* 4 MiB V3D MMU page table (1M PTEs) */
static constexpr uint32_t kV3dPtBytes      = 4u * 1024u * 1024u;
static constexpr uint32_t kV3dPtEntries    = kV3dPtBytes / 4u; /* 1,048,576 x 4 KiB = 4 GiB VA */

/* VideoCore Property Mailbox tags */
static constexpr uint32_t kTagGetBoardRev      = 0x00010002u;
static constexpr uint32_t kTagGetClockState    = 0x00030001u;
static constexpr uint32_t kTagGetClockRate     = 0x00030002u;
static constexpr uint32_t kTagGetVoltage       = 0x00030003u;
static constexpr uint32_t kTagGetMaxClockRate  = 0x00030004u;
static constexpr uint32_t kTagGetTemperature   = 0x00030006u;
static constexpr uint32_t kTagGetMinClockRate  = 0x00030007u;
static constexpr uint32_t kTagGetMaxTemp       = 0x0003000au;
static constexpr uint32_t kTagGetThrottled     = 0x00030046u;
static constexpr uint32_t kTagGetClockMeasured = 0x00030047u;
static constexpr uint32_t kTagSetClockState    = 0x00038001u;
static constexpr uint32_t kTagSetClockRate     = 0x00038002u;
static constexpr uint32_t kTagSetTurbo         = 0x00038009u;

static constexpr uint32_t kClkArm   = 3u;
static constexpr uint32_t kClkCore  = 4u;
static constexpr uint32_t kClkV3d   = 5u;
static constexpr uint32_t kClkEmmc2 = 12u;

/* BCM2712 PM register */
static constexpr uint32_t kPmPassword   = 0x5a000000u;
static constexpr uint32_t kPmGrafx2712  = 0x304u;
static constexpr uint32_t kPmV3dRstn    = (1u << 6);

/* V3D 7.1 SMS registers (base 0x1002030800) */
static constexpr uint32_t kV3dSmsReeCs          = 0x000u;
static constexpr uint32_t kV3dSmsTeeCs          = 0x400u;
static constexpr uint32_t kV3dSmsClearPowerOff  = (1u << 29);
static constexpr uint32_t kV3dSmsStateMask      = 0xfu;
static constexpr uint32_t kV3dSmsIdle           = 0x0u;
static constexpr uint32_t kV3dSmsIsolatingReset = 0xau;
static constexpr uint32_t kV3dSmsResetting      = 0xbu;

/* V3D 7.1 HUB registers (base 0x1002000000) */
static constexpr uint32_t kV3dHubIdent0         = 0x00008u;
static constexpr uint32_t kV3dHubIdent1         = 0x0000cu;
static constexpr uint32_t kV3dHubIdent2         = 0x00010u;
static constexpr uint32_t kV3dHubIdent3         = 0x00014u;
static constexpr uint32_t kV3dHubIntSts         = 0x00050u;
static constexpr uint32_t kV3dHubIntClr         = 0x00058u;
static constexpr uint32_t kV3dHubIntMskClr      = 0x00064u;
static constexpr uint32_t kV3dHubIntTfuC        = (1u << 1);
static constexpr uint32_t kV3dHubIntMmuWrv      = (1u << 5);
static constexpr uint32_t kV3dHubIntMmuPti      = (1u << 4);
static constexpr uint32_t kV3dHubIntMmuCap      = (1u << 3);

/* V3D 7.1 TFU registers (HUB offsets for ver >= 71) */
static constexpr uint32_t kV3dTfuCs             = 0x00700u;
static constexpr uint32_t kV3dTfuSu             = 0x00704u;
static constexpr uint32_t kV3dTfuIcfg           = 0x00708u;
static constexpr uint32_t kV3dTfuIia            = 0x0070cu;
static constexpr uint32_t kV3dTfuIca            = 0x00710u;
static constexpr uint32_t kV3dTfuIis            = 0x00714u;
static constexpr uint32_t kV3dTfuIua            = 0x00718u;
static constexpr uint32_t kV3dTfuIoc            = 0x0071cu;
static constexpr uint32_t kV3dTfuIoa            = 0x00720u;
static constexpr uint32_t kV3dTfuIos            = 0x00724u;
static constexpr uint32_t kV3dTfuCoef0          = 0x00728u;
static constexpr uint32_t kV3dTfuCoef1          = 0x0072cu;
static constexpr uint32_t kV3dTfuCoef2          = 0x00730u;
static constexpr uint32_t kV3dTfuCoef3          = 0x00734u;
static constexpr uint32_t kV3dTfuIcfgIoc        = (1u << 0);

/* V3D 7.1 MMU registers (HUB offsets) */
static constexpr uint32_t kV3dMmucControl       = 0x01000u;
static constexpr uint32_t kV3dMmucEnable        = (1u << 0);
static constexpr uint32_t kV3dMmucFlush         = (1u << 1);
static constexpr uint32_t kV3dMmucFlushing      = (1u << 2);
static constexpr uint32_t kV3dMmuCtl            = 0x01200u;
static constexpr uint32_t kV3dMmuCtlEnable      = (1u << 0);
static constexpr uint32_t kV3dMmuCtlTlbClear    = (1u << 2);
static constexpr uint32_t kV3dMmuCtlTlbClearing = (1u << 7);
static constexpr uint32_t kV3dMmuCtlWrvInt      = (1u << 10);
static constexpr uint32_t kV3dMmuCtlWrvAbort    = (1u << 11);
static constexpr uint32_t kV3dMmuCtlPtiEnable   = (1u << 16);
static constexpr uint32_t kV3dMmuCtlPtiInt      = (1u << 18);
static constexpr uint32_t kV3dMmuCtlPtiAbort    = (1u << 19);
static constexpr uint32_t kV3dMmuCtlCapInt      = (1u << 25);
static constexpr uint32_t kV3dMmuCtlCapAbort    = (1u << 26);
static constexpr uint32_t kV3dMmuPtPaBase       = 0x01204u;
static constexpr uint32_t kV3dMmuIllegalAddr    = 0x01230u;
static constexpr uint32_t kV3dMmuIllegalEnable  = (1u << 31);
static constexpr uint32_t kV3dMmuVioAddr        = 0x01234u;
static constexpr uint32_t kV3dMmuDebugInfo      = 0x01238u;

static constexpr uint32_t kV3dPteSuperpage      = (1u << 31);
static constexpr uint32_t kV3dPteBigpage        = (1u << 30);
static constexpr uint32_t kV3dPteWriteable      = (1u << 29);
static constexpr uint32_t kV3dPteValid          = (1u << 28);

/* V3D 7.1 CORE0 registers (base 0x1002008000) */
static constexpr uint32_t kV3dCtlIdent0         = 0x00000u;
static constexpr uint32_t kV3dCtlIdent1         = 0x00004u;
static constexpr uint32_t kV3dCtlIdent2         = 0x00008u;
static constexpr uint32_t kV3dCtlSlcaCtl        = 0x00024u;
static constexpr uint32_t kV3dCtlL2tcaCtl       = 0x00030u;
static constexpr uint32_t kV3dCtlL2tFlSta       = 0x00034u;
static constexpr uint32_t kV3dCtlL2tFlEnd       = 0x00038u;
static constexpr uint32_t kV3dCtlIntSts         = 0x00050u;
static constexpr uint32_t kV3dCtlIntClr         = 0x00058u;
static constexpr uint32_t kV3dCtlIntMskClr      = 0x00064u;
static constexpr uint32_t kV3dIntFrDone         = (1u << 0);
static constexpr uint32_t kV3dIntFlDone         = (1u << 1);
static constexpr uint32_t kV3dIntOutOMem        = (1u << 2);
static constexpr uint32_t kV3dIntCsdDoneV7      = (1u << 6);

/* V3D 7.1 CLE registers (CORE0 offsets) */
static constexpr uint32_t kV3dCleCt0Cs          = 0x00100u;
static constexpr uint32_t kV3dCleCt1Cs          = 0x00104u;
static constexpr uint32_t kV3dCleCt0Qts         = 0x0015cu;
static constexpr uint32_t kV3dCleCt0Qba         = 0x00160u;
static constexpr uint32_t kV3dCleCt1Qba         = 0x00164u;
static constexpr uint32_t kV3dCleCt0Qea         = 0x00168u;
static constexpr uint32_t kV3dCleCt1Qea         = 0x0016cu;
static constexpr uint32_t kV3dCleCt0Qma         = 0x00170u;
static constexpr uint32_t kV3dCleCt0Qms         = 0x00174u;
static constexpr uint32_t kV3dPtbBpoa           = 0x00300u;
static constexpr uint32_t kV3dPtbBpos           = 0x00304u;

/* V3D 7.1 CSD registers (CORE0 offsets for ver >= 71) */
static constexpr uint32_t kV3dCsdStatus         = 0x00900u;
static constexpr uint32_t kV3dCsdQueuedCfg0     = 0x00930u;
static constexpr uint32_t kV3dCsdQueuedCfg7     = 0x0094cu;

struct MmioMap {
    IOMemoryDescriptor *desc = nullptr;
    IOMemoryMap *map = nullptr;
    volatile uint8_t *base = nullptr;

    bool init(uint64_t phys, size_t len, bool uncached = true) {
        const uint64_t pageBase = phys & ~0x3fffULL;
        const uint64_t off      = phys & 0x3fffULL;
        const size_t   mapLen   = ((off + len) + 0x3fffULL) & ~0x3fffULL;
        desc = IOMemoryDescriptor::withPhysicalAddress(pageBase, mapLen, kIODirectionInOut);
        if (!desc) return false;
        IOOptionBits opts = uncached ? kIOMapInhibitCache : 0;
        map = desc->map(opts);
        if (!map || !map->getVirtualAddress()) {
            OSSafeReleaseNULL(map);
            OSSafeReleaseNULL(desc);
            return false;
        }
        base = reinterpret_cast<volatile uint8_t *>(map->getVirtualAddress()) + off;
        return true;
    }
    uint32_t rd32(uint32_t off) const {
        uint32_t v = *reinterpret_cast<const volatile uint32_t *>(base + off);
        __asm__ volatile("dmb ld" ::: "memory");
        return v;
    }
    void wr32(uint32_t off, uint32_t v) const {
        __asm__ volatile("dmb st" ::: "memory");
        *reinterpret_cast<volatile uint32_t *>(base + off) = v;
        __asm__ volatile("dsb sy" ::: "memory");
    }
};

static uint64_t nowUsec() {
    uint64_t abstime = 0, ns = 0;
    clock_get_uptime(&abstime);
    absolutetime_to_nanoseconds(abstime, &ns);
    return ns / 1000ULL;
}

/* =========================================================================
 * 1. BCM2712 VideoCore Property Mailbox (Clocks, Thermal, Dynamic OC)
 * ========================================================================= */
struct Pi5MboxState {
    bool ready = false;
    IOLock *lock = nullptr;
    MmioMap reg;
    MmioMap buf;
    uint32_t boardRev = 0;
    uint32_t armMinHz = 0, armMaxHz = 0, armTargetHz = 0;
    uint32_t v3dMinHz = 0, v3dMaxHz = 0, v3dTargetHz = 0;
    uint32_t coreMaxHz = 0;
    bool thermalThrottled = false;
};

static Pi5MboxState gMbox;

static bool mboxCall(uint32_t *words, uint32_t wordCount) {
    if (!gMbox.ready || wordCount < 4 || wordCount > 256) return false;
    IOLockLock(gMbox.lock);

    volatile uint32_t *dst = reinterpret_cast<volatile uint32_t *>(gMbox.buf.base);
    for (uint32_t i = 0; i < wordCount; ++i)
        dst[i] = words[i];
    __asm__ volatile("dsb sy" ::: "memory");

    /* Wait until TX not full (bit 31) */
    bool ok = false;
    for (int i = 0; i < 100000; ++i) {
        if ((gMbox.reg.rd32(0x18) & 0x80000000u) == 0) { ok = true; break; }
    }
    if (!ok) { IOLockUnlock(gMbox.lock); return false; }

    /* Write channel 8 request with physical address of uncached DMA buffer */
    gMbox.reg.wr32(0x20, (static_cast<uint32_t>(kMboxDmaPhys) & ~0xfu) | 8u);

    /* Wait for channel 8 response */
    ok = false;
    for (int i = 0; i < 500000; ++i) {
        if (gMbox.reg.rd32(0x18) & 0x40000000u) continue;
        uint32_t resp = gMbox.reg.rd32(0x00);
        if ((resp & 0xfu) == 8u) { ok = true; break; }
    }
    __asm__ volatile("dsb sy" ::: "memory");
    if (ok) {
        for (uint32_t i = 0; i < wordCount; ++i)
            words[i] = dst[i];
        ok = (words[1] == 0x80000000u);
    }
    IOLockUnlock(gMbox.lock);
    return ok;
}

static bool mboxQueryU32(uint32_t tag, uint32_t id, uint32_t *outVal) {
    uint32_t req[8] = {
        32u, 0u,
        tag, 8u, 4u, id, 0u,
        0u
    };
    if (!mboxCall(req, 8)) return false;
    if (outVal) *outVal = req[6];
    return true;
}

static bool mboxQueryNoId(uint32_t tag, uint32_t *outVal) {
    uint32_t req[7] = {
        28u, 0u,
        tag, 4u, 0u, 0u,
        0u
    };
    if (!mboxCall(req, 7)) return false;
    if (outVal) *outVal = req[5];
    return true;
}

static bool mboxSetClockState(uint32_t clkId, uint32_t state) {
    uint32_t req[8] = {
        32u, 0u,
        kTagSetClockState, 8u, 8u, clkId, state,
        0u
    };
    return mboxCall(req, 8);
}

static bool mboxSetClockRate(uint32_t clkId, uint32_t rateHz, uint32_t skipTurbo, uint32_t *outActualHz = nullptr) {
    uint32_t req[9] = {
        36u, 0u,
        kTagSetClockRate, 12u, 12u, clkId, rateHz, skipTurbo,
        0u
    };
    if (!mboxCall(req, 9)) return false;
    if (outActualHz) *outActualHz = req[6];
    return true;
}

static bool mboxSetTurbo(uint32_t level) {
    uint32_t req[8] = {
        32u, 0u,
        kTagSetTurbo, 8u, 8u, 0u, level,
        0u
    };
    return mboxCall(req, 8);
}

static void pi5ApplyTargetClocksLocked(bool logBoost) {
    /* NOTE: Never overclock kClkCore (BCM2712 fabric clock trips PMIC >950 MHz);
     * only set ARM (kClkArm) and VideoCore VII (kClkV3d) clocks. */
    uint32_t armActual = 0;
    if (gMbox.armTargetHz)
        mboxSetClockRate(kClkArm, gMbox.armTargetHz, 0, &armActual);
    if (gMbox.v3dTargetHz)
        mboxSetClockRate(kClkV3d, gMbox.v3dTargetHz, 0);
    IODelay(2000);
    if (logBoost && gMbox.armTargetHz) {
        uint32_t meas2 = 0;
        mboxQueryU32(kTagGetClockMeasured, kClkArm, &meas2);
        IOLog("MALUM PI5 OC: ARM clock set target=%u MHz -> actual=%u MHz (measured=%u MHz)\n",
              gMbox.armTargetHz / 1000000, armActual / 1000000, meas2 / 1000000);
    }
}

static void pi5ThermalWatchdogThread(void *) {
    static constexpr uint32_t kThrottleHighMilliC = 82000u; /* 82.0 C */
    static constexpr uint32_t kThrottleLowMilliC  = 72000u; /* 72.0 C */
    for (;;) {
        IOSleep(5000);
        uint32_t temp = 0;
        if (!mboxQueryU32(kTagGetTemperature, 0, &temp)) continue;
        if (!gMbox.thermalThrottled && temp >= kThrottleHighMilliC) {
            gMbox.thermalThrottled = true;
            uint32_t safeArm = (gMbox.armTargetHz > 2400000000u) ? 2400000000u : gMbox.armTargetHz;
            uint32_t safeV3d = (gMbox.v3dTargetHz > 800000000u)  ? 800000000u  : gMbox.v3dTargetHz;
            if (safeArm) mboxSetClockRate(kClkArm, safeArm, 0);
            if (safeV3d) mboxSetClockRate(kClkV3d, safeV3d, 0);
            IOLog("MALUM PI5 THERMAL: die=%u.%u C >= 82.0 C -> stepped clocks to safe stock (%u/%u MHz)\n",
                  temp / 1000, (temp % 1000) / 100, safeArm / 1000000, safeV3d / 1000000);
        } else if (gMbox.thermalThrottled && temp <= kThrottleLowMilliC) {
            gMbox.thermalThrottled = false;
            pi5ApplyTargetClocksLocked(false);
            IOLog("MALUM PI5 THERMAL: die=%u.%u C <= 72.0 C -> restored target clocks (%u/%u MHz)\n",
                  temp / 1000, (temp % 1000) / 100, gMbox.armTargetHz / 1000000, gMbox.v3dTargetHz / 1000000);
        }
    }
}

static bool pi5MboxInit() {
    if (gMbox.ready) return true;
    gMbox.lock = IOLockAlloc();
    if (!gMbox.lock) return false;
    if (!gMbox.reg.init(kVcMboxPhys, 0x1000, true)) {
        IOLog("MALUM PI5 MBOX: failed to map 0x%llx\n", kVcMboxPhys);
        return false;
    }
    if (!gMbox.buf.init(kMboxDmaPhys, 0x1000, true)) {
        IOLog("MALUM PI5 MBOX: failed to map DMA buf 0x%llx\n", kMboxDmaPhys);
        return false;
    }
    gMbox.ready = true;

    uint32_t armCur = 0, armMeas = 0, v3dCur = 0, coreCur = 0, emmcCur = 0;
    uint32_t temp = 0, maxTemp = 0, throttled = 0;
    mboxQueryNoId(kTagGetBoardRev, &gMbox.boardRev);
    mboxQueryU32(kTagGetClockRate,     kClkArm, &armCur);
    mboxQueryU32(kTagGetClockMeasured, kClkArm, &armMeas);
    mboxQueryU32(kTagGetMinClockRate,  kClkArm, &gMbox.armMinHz);
    mboxQueryU32(kTagGetMaxClockRate,  kClkArm, &gMbox.armMaxHz);
    mboxQueryU32(kTagGetClockRate,     kClkV3d, &v3dCur);
    mboxQueryU32(kTagGetMinClockRate,  kClkV3d, &gMbox.v3dMinHz);
    mboxQueryU32(kTagGetMaxClockRate,  kClkV3d, &gMbox.v3dMaxHz);
    mboxQueryU32(kTagGetClockRate,     kClkCore, &coreCur);
    mboxQueryU32(kTagGetMaxClockRate,  kClkCore, &gMbox.coreMaxHz);
    mboxQueryU32(kTagGetClockRate,     kClkEmmc2, &emmcCur);
    mboxQueryU32(kTagGetTemperature,   0, &temp);
    mboxQueryU32(kTagGetMaxTemp,       0, &maxTemp);
    mboxQueryU32(kTagGetThrottled,     0, &throttled);

    IOLog("MALUM PI5 POWER: rev=0x%x temp=%u.%u C (max=%u.%u C) throttled=0x%x\n",
          gMbox.boardRev, temp / 1000, (temp % 1000) / 100,
          maxTemp / 1000, (maxTemp % 1000) / 100, throttled);
    IOLog("MALUM PI5 CLOCKS: ARM=%u MHz (meas=%u min=%u max=%u) V3D=%u MHz (min=%u max=%u) CORE=%u/%u MHz EMMC2=%u MHz\n",
          armCur / 1000000, armMeas / 1000000, gMbox.armMinHz / 1000000, gMbox.armMaxHz / 1000000,
          v3dCur / 1000000, gMbox.v3dMinHz / 1000000, gMbox.v3dMaxHz / 1000000,
          coreCur / 1000000, gMbox.coreMaxHz / 1000000, emmcCur / 1000000);

    /* Apply full configured turbo/OC ceiling immediately (firmware limits to config.txt arm_freq/gpu_freq) */
    uint32_t reqArmMhz = 0, reqV3dMhz = 0;
    PE_parse_boot_argn("pi5_arm_mhz", &reqArmMhz, sizeof(reqArmMhz));
    PE_parse_boot_argn("pi5_v3d_mhz", &reqV3dMhz, sizeof(reqV3dMhz));

    gMbox.armTargetHz = reqArmMhz ? (reqArmMhz * 1000000u) : gMbox.armMaxHz;
    if (gMbox.armMaxHz && gMbox.armTargetHz > gMbox.armMaxHz)
        gMbox.armTargetHz = gMbox.armMaxHz;

    gMbox.v3dTargetHz = reqV3dMhz ? (reqV3dMhz * 1000000u) : gMbox.v3dMaxHz;
    if (gMbox.v3dMaxHz && gMbox.v3dTargetHz > gMbox.v3dMaxHz)
        gMbox.v3dTargetHz = gMbox.v3dMaxHz;

    pi5ApplyTargetClocksLocked(true);

    IOCreateThread(pi5ThermalWatchdogThread, nullptr);
    return true;
}

/* =========================================================================
 * 2. Broadcom VideoCore VII (V3D 7.1) Hardware Driver + MMU + Job Engines
 * ========================================================================= */
static constexpr uint32_t kMaxBos = 256u;

struct V3dBo {
    bool used = false;
    bool isImportedSurface = false;
    uint32_t handle = 0;
    uint32_t gpuVa = 0;       /* 4 KiB-aligned GPU virtual address */
    uint32_t numPages4k = 0;  /* number of 4 KiB V3D MMU pages */
    size_t sizeBytes = 0;
    IOBufferMemoryDescriptor *mem = nullptr;
    IOMemoryDescriptor *extMem = nullptr;
    MalumSoftwareSurface importedSurf{};
    void *kvaddr = nullptr;
};

struct V3dState {
    bool online = false;
    IOLock *lock = nullptr;
    MmioMap pm;
    MmioMap sms;
    MmioMap hub;
    MmioMap core0;
    MmioMap ptMap;
    MmioMap scratchMap;
    volatile uint32_t *pt = nullptr;

    uint32_t hubIdent0 = 0, hubIdent1 = 0, hubIdent2 = 0, hubIdent3 = 0;
    uint32_t coreIdent0 = 0, coreIdent1 = 0, coreIdent2 = 0;
    uint32_t mmuDebug = 0;
    uint32_t ver = 0;       /* e.g. 71 for V3D 7.1 */
    uint32_t iprev = 0;     /* V3D_HUB_IDENT3 IPREV (e.g. 7 or 10 on BCM2712) */
    uint32_t ncores = 0, nslc = 0, qups = 0, totalQpus = 0;
    uint32_t vaWidth = 0, paWidth = 0;

    /* Dedicated scanout VA windows (below user BO arena at 0x00900000):
     *   0x00020000 .. 0x0041ffff (4 MiB): Framebuffer physical scanout window
     *   0x00420000 .. 0x0081ffff (4 MiB): Active WindowServer IOSurface window */
    static constexpr uint32_t kFbVaPage   = 0x00020000u >> 12;
    static constexpr uint32_t kSurfVaPage = 0x00420000u >> 12;
    uint64_t mappedFbPhys = 0;
    uint32_t mappedFbPages = 0;
    uint32_t cachedSurfId = 0;
    IOMemoryDescriptor *cachedSurfMem = nullptr;
    uint32_t cachedSurfPages = 0;

    uint32_t nextVaPage = 0x00900000u >> 12; /* user BO arena starts at 9 MiB GPU VA */
    uint32_t nextHandle = 1u;
    V3dBo bos[kMaxBos];

    uint64_t tfuJobs = 0, clJobs = 0, csdJobs = 0;
    uint64_t fbBlits = 0, fbBlitTotalUs = 0;
    uint64_t lastJobUsec = 0;
    uint32_t selfTestPass = 0;
    uint32_t selfTestMBps = 0;
    uint32_t csdSelfTestPass = 0;
    uint32_t csdGflopsX10 = 0;
};

static V3dState gV3d;

static bool v3dWaitHubClear(uint32_t reg, uint32_t mask, int timeoutUs) {
    for (int i = 0; i < timeoutUs; ++i) {
        if ((gV3d.hub.rd32(reg) & mask) == 0) return true;
        IODelay(1);
    }
    return false;
}

static bool v3dWaitCoreClear(uint32_t reg, uint32_t mask, int timeoutUs) {
    for (int i = 0; i < timeoutUs; ++i) {
        if ((gV3d.core0.rd32(reg) & mask) == 0) return true;
        IODelay(1);
    }
    return false;
}

static bool v3dMmuFlushAll() {
    gV3d.hub.wr32(kV3dMmucControl, kV3dMmucFlush | kV3dMmucEnable);
    if (!v3dWaitHubClear(kV3dMmucControl, kV3dMmucFlushing, 50000)) {
        IOLog("MALUM V3D: MMUC flush timeout (ctrl=0x%08x)\n", gV3d.hub.rd32(kV3dMmucControl));
        return false;
    }
    uint32_t ctl = gV3d.hub.rd32(kV3dMmuCtl);
    gV3d.hub.wr32(kV3dMmuCtl, ctl | kV3dMmuCtlTlbClear);
    if (!v3dWaitHubClear(kV3dMmuCtl, kV3dMmuCtlTlbClearing, 50000)) {
        IOLog("MALUM V3D: MMU TLB clear timeout (ctl=0x%08x)\n", gV3d.hub.rd32(kV3dMmuCtl));
        return false;
    }
    return true;
}

static void v3dInvalidateCaches() {
    /* Flush L2T (mode 0 = flush) and invalidate slice caches (TVCCS/TDCCS/UCC/ICC) */
    gV3d.core0.wr32(kV3dCtlL2tcaCtl, (1u << 0) | (0u << 1));
    gV3d.core0.wr32(kV3dCtlSlcaCtl, (0xfu << 24) | (0xfu << 16) | (0xfu << 8) | 0xfu);
}

static void v3dCleanCaches() {
    /* Flush TMU write combiner */
    gV3d.core0.wr32(kV3dCtlL2tcaCtl, (1u << 8));
    v3dWaitCoreClear(kV3dCtlL2tcaCtl, (1u << 8), 50000);
    /* Clean L2T (mode 2 = writeback dirty lines to RAM) */
    gV3d.core0.wr32(kV3dCtlL2tcaCtl, (1u << 0) | (2u << 1));
    v3dWaitCoreClear(kV3dCtlL2tcaCtl, (1u << 0), 50000);
}

static void v3dCpuCacheCleanInv(void *vaddr, size_t len) {
    uintptr_t p = reinterpret_cast<uintptr_t>(vaddr) & ~63ULL;
    uintptr_t end = reinterpret_cast<uintptr_t>(vaddr) + len;
    for (; p < end; p += 64)
        __asm__ volatile("dc civac, %0" :: "r"(p) : "memory");
    __asm__ volatile("dsb sy" ::: "memory");
}

static void v3dCpuCacheCleanOnly(const void *vaddr, size_t len) {
    uintptr_t p = reinterpret_cast<uintptr_t>(vaddr) & ~63ULL;
    uintptr_t end = reinterpret_cast<uintptr_t>(vaddr) + len;
    for (; p < end; p += 64)
        __asm__ volatile("dc cvac, %0" :: "r"(p) : "memory");
    __asm__ volatile("dsb sy" ::: "memory");
}

static V3dBo *v3dFindBoLocked(uint32_t handle) {
    if (!handle) return nullptr;
    for (uint32_t i = 0; i < kMaxBos; ++i) {
        if (gV3d.bos[i].used && gV3d.bos[i].handle == handle)
            return &gV3d.bos[i];
    }
    return nullptr;
}

static V3dBo *v3dCreateBoLocked(size_t reqSize) {
    if (!gV3d.online || reqSize == 0 || reqSize > (256u * 1024u * 1024u))
        return nullptr;
    size_t size = (reqSize + 0x3fffULL) & ~0x3fffULL; /* align to 16 KiB host page */
    uint32_t pages4k = static_cast<uint32_t>(size >> 12);

    int slot = -1;
    for (uint32_t i = 0; i < kMaxBos; ++i) {
        if (!gV3d.bos[i].used) { slot = static_cast<int>(i); break; }
    }
    if (slot < 0) return nullptr;

    /* Align GPU VA to 64 KiB (16 x 4K pages) for clean alignment & bigpage eligibility */
    uint32_t startPage = (gV3d.nextVaPage + 15u) & ~15u;
    if (startPage + pages4k >= kV3dPtEntries - 16u) {
        /* Wrap-around compaction not yet hit unless >3.9 GiB allocated */
        return nullptr;
    }

    auto *mem = IOBufferMemoryDescriptor::withOptions(
        kIOMemoryKernelUserShared | kIODirectionInOut, size, PAGE_SIZE);
    if (!mem) return nullptr;
    if (mem->prepare(kIODirectionInOut) != kIOReturnSuccess) {
        mem->release();
        return nullptr;
    }
    void *kv = mem->getBytesNoCopy();
    if (!kv) {
        mem->complete();
        mem->release();
        return nullptr;
    }
    bzero(kv, size);
    v3dCpuCacheCleanInv(kv, size);

    /* Walk physical segments and populate V3D 7.1 MMU 4 KiB PTEs (up to 40-bit PA!) */
    uint32_t curPage = startPage;
    IOByteCount offset = 0;
    while (offset < size) {
        IOByteCount segLen = 0;
        addr64_t pa = mem->getPhysicalSegment(offset, &segLen, 0);
        if (!pa || !segLen) {
            /* Roll back PTEs */
            for (uint32_t p = startPage; p < curPage; ++p) gV3d.pt[p] = 0;
            mem->complete();
            mem->release();
            return nullptr;
        }
        uint32_t segPages = static_cast<uint32_t>(segLen >> 12);
        uint32_t pfn = static_cast<uint32_t>(pa >> 12);
        for (uint32_t k = 0; k < segPages && curPage < startPage + pages4k; ++k) {
            gV3d.pt[curPage++] = kV3dPteValid | kV3dPteWriteable | (pfn + k);
        }
        offset += segLen;
    }
    __asm__ volatile("dsb sy" ::: "memory");
    v3dMmuFlushAll();

    gV3d.nextVaPage = startPage + pages4k + 4u; /* 16 KiB guard gap */
    V3dBo &bo = gV3d.bos[slot];
    bo.used = true;
    bo.handle = gV3d.nextHandle++;
    bo.gpuVa = startPage << 12;
    bo.numPages4k = pages4k;
    bo.sizeBytes = size;
    bo.mem = mem;
    bo.kvaddr = kv;
    return &bo;
}

static bool v3dDestroyBoLocked(uint32_t handle) {
    V3dBo *bo = v3dFindBoLocked(handle);
    if (!bo) return false;
    uint32_t startPage = bo->gpuVa >> 12;
    for (uint32_t i = 0; i < bo->numPages4k; ++i)
        gV3d.pt[startPage + i] = 0;
    __asm__ volatile("dsb sy" ::: "memory");
    v3dMmuFlushAll();
    if (bo->isImportedSurface) {
        if (bo->extMem) bo->extMem->complete(kIODirectionInOut);
        ravyn_surface_release(bo->importedSurf);
    } else if (bo->mem) {
        bo->mem->complete();
        bo->mem->release();
    }
    *bo = V3dBo{};
    return true;
}

static V3dBo *v3dImportSurfaceLocked(task_t task, uint32_t surfaceId,
                                     uint32_t *outW, uint32_t *outH, uint32_t *outPitch) {
    if (!gV3d.online || !surfaceId) return nullptr;
    MalumSoftwareSurface view{};
    if (!ravyn_surface_copy_for_task(task, surfaceId, view) || !view.memory || !view.bytes) {
        ravyn_surface_release(view);
        return nullptr;
    }
    size_t size = (view.length + 0x3fffULL) & ~0x3fffULL;
    uint32_t pages4k = static_cast<uint32_t>(size >> 12);
    int slot = -1;
    for (uint32_t i = 0; i < kMaxBos; ++i) {
        if (!gV3d.bos[i].used) { slot = static_cast<int>(i); break; }
    }
    uint32_t startPage = (gV3d.nextVaPage + 15u) & ~15u;
    if (slot < 0 || startPage + pages4k >= kV3dPtEntries - 16u ||
        view.memory->prepare(kIODirectionInOut) != kIOReturnSuccess) {
        ravyn_surface_release(view);
        return nullptr;
    }
    uint32_t curPage = startPage;
    IOByteCount offset = 0;
    while (offset < view.length && curPage < startPage + pages4k) {
        IOByteCount segLen = 0;
        addr64_t pa = view.memory->getPhysicalSegment(offset, &segLen, 0);
        if (!pa || !segLen) {
            for (uint32_t p = startPage; p < curPage; ++p) gV3d.pt[p] = 0;
            view.memory->complete(kIODirectionInOut);
            ravyn_surface_release(view);
            return nullptr;
        }
        uint32_t segPages = static_cast<uint32_t>((segLen + 0xfffu) >> 12);
        uint32_t pfn = static_cast<uint32_t>(pa >> 12);
        for (uint32_t k = 0; k < segPages && curPage < startPage + pages4k; ++k)
            gV3d.pt[curPage++] = kV3dPteValid | kV3dPteWriteable | (pfn + k);
        offset += segLen;
    }
    __asm__ volatile("dsb sy" ::: "memory");
    v3dMmuFlushAll();

    gV3d.nextVaPage = startPage + pages4k + 4u;
    V3dBo &bo = gV3d.bos[slot];
    bo.used = true;
    bo.isImportedSurface = true;
    bo.handle = gV3d.nextHandle++;
    bo.gpuVa = startPage << 12;
    bo.numPages4k = pages4k;
    bo.sizeBytes = size;
    bo.extMem = view.memory;
    bo.importedSurf = view;
    bo.kvaddr = const_cast<uint8_t *>(view.bytes);
    if (outW) *outW = view.width;
    if (outH) *outH = view.height;
    if (outPitch) *outPitch = view.pitch;
    return &bo;
}

struct V3dTfuJobReq {
    uint32_t icfg;
    uint32_t iia;
    uint32_t iis;
    uint32_t ica;
    uint32_t iua;
    uint32_t ioa;
    uint32_t ios;
    uint32_t ioc;
    uint32_t coef[4];
};

static bool v3dSubmitTfuLocked(const V3dTfuJobReq &req, uint64_t *outElapsedUs) {
    if (!gV3d.online) return false;

    /* Clear any stale HUB TFU/MMU status */
    gV3d.hub.wr32(kV3dHubIntClr, kV3dHubIntTfuC | kV3dHubIntMmuWrv | kV3dHubIntMmuPti | kV3dHubIntMmuCap);

    uint64_t t0 = nowUsec();
    gV3d.hub.wr32(kV3dTfuIia,   req.iia);
    gV3d.hub.wr32(kV3dTfuIis,   req.iis);
    gV3d.hub.wr32(kV3dTfuIca,   req.ica);
    gV3d.hub.wr32(kV3dTfuIua,   req.iua);
    gV3d.hub.wr32(kV3dTfuIoa,   req.ioa);
    gV3d.hub.wr32(kV3dTfuIoc,   req.ioc);
    gV3d.hub.wr32(kV3dTfuIos,   req.ios);
    gV3d.hub.wr32(kV3dTfuCoef0, req.coef[0]);
    gV3d.hub.wr32(kV3dTfuCoef1, req.coef[1]);
    gV3d.hub.wr32(kV3dTfuCoef2, req.coef[2]);
    gV3d.hub.wr32(kV3dTfuCoef3, req.coef[3]);
    /* ICFG write kicks off the TFU hardware job */
    gV3d.hub.wr32(kV3dTfuIcfg,  req.icfg | kV3dTfuIcfgIoc);

    bool done = false;
    uint32_t sts = 0;
    for (int i = 0; i < 200000; ++i) {
        sts = gV3d.hub.rd32(kV3dHubIntSts);
        if (sts & (kV3dHubIntTfuC | kV3dHubIntMmuWrv | kV3dHubIntMmuPti | kV3dHubIntMmuCap)) {
            done = true;
            break;
        }
        IODelay(1);
    }
    uint64_t dt = nowUsec() - t0;
    gV3d.hub.wr32(kV3dHubIntClr, sts);

    if (!done || (sts & (kV3dHubIntMmuWrv | kV3dHubIntMmuPti | kV3dHubIntMmuCap))) {
        IOLog("MALUM V3D TFU FAIL: done=%d sts=0x%08x vio=0x%08x tfu_cs=0x%08x\n",
              done ? 1 : 0, sts, gV3d.hub.rd32(kV3dMmuVioAddr), gV3d.hub.rd32(kV3dTfuCs));
        return false;
    }
    gV3d.tfuJobs++;
    gV3d.lastJobUsec = dt;
    if (outElapsedUs) *outElapsedUs = dt;
    return true;
}

struct V3dCsdJobReq {
    uint32_t cfg[7];
    uint32_t cfg7;
};

static bool v3dSubmitCsdLocked(const V3dCsdJobReq &req, uint64_t *outElapsedUs) {
    if (!gV3d.online) return false;

    v3dInvalidateCaches();
    gV3d.core0.wr32(kV3dCtlIntClr, kV3dIntCsdDoneV7);
    gV3d.hub.wr32(kV3dHubIntClr, kV3dHubIntMmuWrv | kV3dHubIntMmuPti | kV3dHubIntMmuCap);

    uint64_t t0 = nowUsec();
    for (uint32_t i = 1; i <= 6; ++i)
        gV3d.core0.wr32(kV3dCsdQueuedCfg0 + 4u * i, req.cfg[i]);
    gV3d.core0.wr32(kV3dCsdQueuedCfg7, req.cfg7);
    /* CFG0 write kicks off CSD on all 12 QPU cores */
    gV3d.core0.wr32(kV3dCsdQueuedCfg0, req.cfg[0]);

    bool done = false;
    uint32_t csts = 0, hsts = 0;
    for (int i = 0; i < 500000; ++i) {
        csts = gV3d.core0.rd32(kV3dCtlIntSts);
        hsts = gV3d.hub.rd32(kV3dHubIntSts);
        if ((csts & kV3dIntCsdDoneV7) ||
            (hsts & (kV3dHubIntMmuWrv | kV3dHubIntMmuPti | kV3dHubIntMmuCap))) {
            done = true;
            break;
        }
        IODelay(1);
    }
    v3dCleanCaches();
    uint64_t dt = nowUsec() - t0;
    gV3d.core0.wr32(kV3dCtlIntClr, csts);
    gV3d.hub.wr32(kV3dHubIntClr, hsts);

    if (!done || !(csts & kV3dIntCsdDoneV7) ||
        (hsts & (kV3dHubIntMmuWrv | kV3dHubIntMmuPti | kV3dHubIntMmuCap))) {
        IOLog("MALUM V3D CSD FAIL: done=%d csts=0x%08x hsts=0x%08x vio=0x%08x csd_sts=0x%08x\n",
              done ? 1 : 0, csts, hsts, gV3d.hub.rd32(kV3dMmuVioAddr), gV3d.core0.rd32(kV3dCsdStatus));
        return false;
    }
    gV3d.csdJobs++;
    gV3d.lastJobUsec = dt;
    if (outElapsedUs) *outElapsedUs = dt;
    return true;
}

struct V3dClJobReq {
    uint32_t bclStart;
    uint32_t bclEnd;
    uint32_t rclStart;
    uint32_t rclEnd;
    uint32_t qma;
    uint32_t qms;
    uint32_t qts;
};

static bool v3dSubmitClLocked(const V3dClJobReq &req, uint64_t *outElapsedUs) {
    if (!gV3d.online) return false;
    uint64_t t0 = nowUsec();

    /* 1. Optional Binning Command List (CT0) */
    if (req.bclStart && req.bclEnd > req.bclStart) {
        gV3d.core0.wr32(kV3dPtbBpos, 0);
        v3dInvalidateCaches();
        gV3d.core0.wr32(kV3dCtlIntClr, kV3dIntFlDone | kV3dIntOutOMem);
        if (req.qma) {
            gV3d.core0.wr32(kV3dCleCt0Qma, req.qma);
            gV3d.core0.wr32(kV3dCleCt0Qms, req.qms);
        }
        if (req.qts) {
            gV3d.core0.wr32(kV3dCleCt0Qts, (1u << 1) | req.qts);
        }
        gV3d.core0.wr32(kV3dCleCt0Qba, req.bclStart);
        gV3d.core0.wr32(kV3dCleCt0Qea, req.bclEnd);

        /* Dynamic binner OOM overflow pool (up to 4 x 256 KiB = 1 MiB overflow per 3D frame) */
        uint32_t oomHandles[4] = {0, 0, 0, 0};
        uint32_t oomCount = 0;
        bool bdone = false;
        for (int i = 0; i < 500000; ++i) {
            uint32_t csts = gV3d.core0.rd32(kV3dCtlIntSts);
            if (csts & kV3dIntOutOMem) {
                gV3d.core0.wr32(kV3dCtlIntClr, kV3dIntOutOMem);
                if (oomCount < 4) {
                    V3dBo *oomBo = v3dCreateBoLocked(256u * 1024u);
                    if (oomBo) {
                        oomHandles[oomCount++] = oomBo->handle;
                        gV3d.core0.wr32(kV3dPtbBpoa, oomBo->gpuVa);
                        gV3d.core0.wr32(kV3dPtbBpos, static_cast<uint32_t>(oomBo->sizeBytes));
                    }
                }
            }
            if (csts & kV3dIntFlDone) {
                gV3d.core0.wr32(kV3dCtlIntClr, kV3dIntFlDone);
                bdone = true;
                break;
            }
            IODelay(1);
        }
        /* Keep overflow BOs alive until RCL finishes if RCL is present */
        if (!bdone) {
            for (uint32_t k = 0; k < oomCount; ++k) v3dDestroyBoLocked(oomHandles[k]);
            IOLog("MALUM V3D BCL TIMEOUT: ct0cs=0x%08x sts=0x%08x\n",
                  gV3d.core0.rd32(kV3dCleCt0Cs), gV3d.core0.rd32(kV3dCtlIntSts));
            return false;
        }
        if (!(req.rclStart && req.rclEnd > req.rclStart)) {
            for (uint32_t k = 0; k < oomCount; ++k) v3dDestroyBoLocked(oomHandles[k]);
        }
        /* Note: if RCL runs below, overflow BOs are cleaned up right after RCL completes */
        if (oomCount > 0 && req.rclStart && req.rclEnd > req.rclStart) {
            v3dInvalidateCaches();
            gV3d.core0.wr32(kV3dCtlIntClr, kV3dIntFrDone);
            gV3d.core0.wr32(kV3dCleCt1Qba, req.rclStart);
            gV3d.core0.wr32(kV3dCleCt1Qea, req.rclEnd);
            bool rdone = false;
            for (int i = 0; i < 500000; ++i) {
                uint32_t csts = gV3d.core0.rd32(kV3dCtlIntSts);
                if (csts & kV3dIntFrDone) {
                    gV3d.core0.wr32(kV3dCtlIntClr, kV3dIntFrDone);
                    rdone = true;
                    break;
                }
                IODelay(1);
            }
            v3dCleanCaches();
            for (uint32_t k = 0; k < oomCount; ++k) v3dDestroyBoLocked(oomHandles[k]);
            if (!rdone) return false;
            uint64_t dt = nowUsec() - t0;
            gV3d.clJobs++;
            gV3d.lastJobUsec = dt;
            if (outElapsedUs) *outElapsedUs = dt;
            return true;
        }
    }

    /* 2. Rendering Command List (CT1) */
    if (req.rclStart && req.rclEnd > req.rclStart) {
        v3dInvalidateCaches();
        gV3d.core0.wr32(kV3dCtlIntClr, kV3dIntFrDone);
        gV3d.core0.wr32(kV3dCleCt1Qba, req.rclStart);
        gV3d.core0.wr32(kV3dCleCt1Qea, req.rclEnd);

        bool rdone = false;
        for (int i = 0; i < 500000; ++i) {
            uint32_t csts = gV3d.core0.rd32(kV3dCtlIntSts);
            if (csts & kV3dIntFrDone) {
                gV3d.core0.wr32(kV3dCtlIntClr, kV3dIntFrDone);
                rdone = true;
                break;
            }
            IODelay(1);
        }
        v3dCleanCaches();
        if (!rdone) {
            IOLog("MALUM V3D RCL TIMEOUT: ct1cs=0x%08x sts=0x%08x\n",
                  gV3d.core0.rd32(kV3dCleCt1Cs), gV3d.core0.rd32(kV3dCtlIntSts));
            return false;
        }
    }

    uint64_t dt = nowUsec() - t0;
    gV3d.clJobs++;
    gV3d.lastJobUsec = dt;
    if (outElapsedUs) *outElapsedUs = dt;
    return true;
}

static void v3dRunBootSelfTestLocked() {
    /* Hardware TFU 1024x768 BGRA8888 (3 MiB) RASTER->RASTER blit self-test through V3D 7.1 MMU! */
    static constexpr uint32_t kW = 1024u;
    static constexpr uint32_t kH = 768u;
    static constexpr uint32_t kBytes = kW * kH * 4u; /* 3,145,728 bytes */

    V3dBo *src = v3dCreateBoLocked(kBytes);
    V3dBo *dst = v3dCreateBoLocked(kBytes);
    if (!src || !dst) {
        IOLog("MALUM V3D SELFTEST: BO alloc failed\n");
        if (src) v3dDestroyBoLocked(src->handle);
        if (dst) v3dDestroyBoLocked(dst->handle);
        return;
    }

    uint32_t *sp = reinterpret_cast<uint32_t *>(src->kvaddr);
    uint32_t *dp = reinterpret_cast<uint32_t *>(dst->kvaddr);
    for (uint32_t i = 0; i < kW * kH; ++i) {
        sp[i] = 0xFF000000u ^ (i * 2654435761u);
        dp[i] = 0xDEADBEEFu;
    }
    v3dCpuCacheCleanInv(sp, kBytes);
    v3dCpuCacheCleanInv(dp, kBytes);

    /* V3D 7.1 TFU RASTER -> RASTER RGBA8UI (otype = 101) */
    V3dTfuJobReq job{};
    job.iia  = src->gpuVa;
    job.iis  = kW;
    job.ioa  = dst->gpuVa;
    job.ios  = (kH << 16) | kW;
    job.ioc  = (0u << 12) | (kW << 16);        /* RASTER + stride=kW pixels */
    job.icfg = (0u << 23) | (101u << 16);      /* RASTER input + RGBA8UI (101) */

    uint64_t dtUs = 0;
    bool ok = v3dSubmitTfuLocked(job, &dtUs);
    if (ok) {
        /* Run 8 back-to-back hardware 3 MiB frames for steady-state bandwidth measurement */
        uint64_t tBench0 = nowUsec();
        for (int r = 0; r < 8; ++r)
            ok = ok && v3dSubmitTfuLocked(job, nullptr);
        uint64_t dtBench = nowUsec() - tBench0;

        v3dCpuCacheCleanInv(dp, kBytes);
        uint32_t mismatches = 0;
        for (uint32_t i = 0; i < kW * kH; ++i) {
            if (dp[i] != sp[i]) {
                if (mismatches < 3)
                    IOLog("MALUM V3D SELFTEST MISMATCH idx=%u got=0x%08x exp=0x%08x\n", i, dp[i], sp[i]);
                mismatches++;
            }
        }
        /* Total bytes moved = 8 frames * 3 MiB * 2 (read + write) = 48 MiB */
        uint32_t mbps = (dtBench > 0) ? static_cast<uint32_t>((8ULL * kBytes * 2ULL) / dtBench) : 0;
        gV3d.selfTestPass = (ok && mismatches == 0) ? 1u : 0u;
        gV3d.selfTestMBps = mbps;
        IOLog("MALUM V3D SELFTEST: 1024x768 BGRA8 TFU HW BLIT %s! mismatches=%u 1frame=%llu us 8frames=%llu us (~%u MB/s R+W)\n",
              gV3d.selfTestPass ? "PASS" : "FAIL", mismatches, dtUs, dtBench, mbps);
    }
    v3dDestroyBoLocked(src->handle);
    v3dDestroyBoLocked(dst->handle);
}

static void v3dRunCsdGflopsTestLocked() {
    /* Real VideoCore VII (V3D 7.1) 16-QPU SIMD16 FP32 Compute Shader (CSD) Benchmark!
     * Emits 512 unrolled dual-issue FP32 (fadd + fmul) V3D 7.1 QPU instructions across
     * 4 rotating register pairs (zero RAW stalls), dispatched across 16,384 workgroups
     * x 16 SIMD lanes = 262,144 threads -> 268,435,456 FP32 FLOPs on real GPU silicon! */
    /* Dispatch 1,024 workgroups x 256 invocations (16 SIMD16 batches/WG) = 16,384 batches
     * across all 16 QPUs x 4 threads (64 concurrent SIMD16 waves, max_sg_id=15, overlap=1)
     * -> 262,144 threads x 512 dual-issue FP32 insns x 2 FLOPs = 268.4M FLOPs/dispatch! */
    static constexpr uint32_t kFmaInsns = 512u;
    static constexpr uint32_t kNumWgs   = 1024u;
    static constexpr uint32_t kBatchesPerWg = 16u; /* wg_size = 256 (encoded as 0) */
    static constexpr uint32_t kTotalBatches = kNumWgs * kBatchesPerWg; /* 16,384 */

    V3dBo *shBo = v3dCreateBoLocked(16384u);
    V3dBo *unBo = v3dCreateBoLocked(4096u);
    if (!shBo || !unBo) {
        if (shBo) v3dDestroyBoLocked(shBo->handle);
        if (unBo) v3dDestroyBoLocked(unBo->handle);
        return;
    }

    uint64_t *code = reinterpret_cast<uint64_t *>(shBo->kvaddr);
    uint32_t n = 0;
    /* V3D 7.1 dual-issue FP32: fadd rfA, rfA, rfB ; fmul rfC, rfC, rfD
     * OP_MUL = 21 (FMUL, pack=NONE, unpack=NONE), OP_ADD = 5 (FADD, pack=NONE, unpack=NONE) */
    for (uint32_t i = 0; i < kFmaInsns; ++i) {
        uint64_t baseReg = (i & 3u) * 4u; /* rotate rf0/2, rf4/6, rf8/10, rf12/14 */
        uint64_t ra = baseReg + 0u, rb = baseReg + 1u;
        uint64_t rc = baseReg + 2u, rd = baseReg + 3u;
        code[n++] = (21ULL << 58) | (rc << 38) | (ra << 32) | (5ULL << 24) |
                    (rc << 18) | (rd << 12) | (ra << 6) | rb;
    }
    /* V3D 7.1 thread-end epilogue: thrsw ; nop ... A second thrsw would reach the next thread on the QPU */
    static constexpr uint64_t kQpuNop   = 0x38000000bb03f000ULL;
    static constexpr uint64_t kQpuThrsw = 0x38200000bb03f000ULL;
    code[n++] = kQpuThrsw;
    code[n++] = kQpuNop;
    code[n++] = kQpuNop;
    code[n++] = kQpuNop;
    code[n++] = kQpuNop;
    code[n++] = kQpuNop;
    v3dCpuCacheCleanInv(code, n * sizeof(uint64_t));

    V3dCsdJobReq csd{};
    csd.cfg[0] = (kNumWgs << 16) | 0u; /* num_wgs_x = 1024 */
    csd.cfg[1] = (1u << 16) | 0u;      /* num_wgs_y = 1 */
    csd.cfg[2] = (1u << 16) | 0u;      /* num_wgs_z = 1 */
    /* overlap=1 (bit 26), max_sg_id=15 (bits 25:20), batches_per_sg_m1=15 (bits 19:12),
     * wgs_per_sg=1 (bits 11:8), wg_size=0 (256 invocations, bits 7:0) */
    csd.cfg[3] = (1u << 26) | (15u << 20) | ((kBatchesPerWg - 1u) << 12) | (1u << 8) | 0u;
    /* V3D 7.1.6+ takes exact num_batches; older takes num_batches - 1 */
    csd.cfg[4] = (gV3d.iprev >= 6u) ? kTotalBatches : (kTotalBatches - 1u);
    /* Shader VA + SINGLE_SEG (bit 1) + PROPAGATE_NANS (bit 2) */
    csd.cfg[5] = shBo->gpuVa | 0x6u;
    csd.cfg[6] = unBo->gpuVa;
    csd.cfg7   = 0u;

    uint64_t dtUs = 0;
    bool ok = v3dSubmitCsdLocked(csd, &dtUs);
    if (ok && dtUs > 0) {
        /* Run 8x more dispatches for steady-state GFLOPS (2.147 GFLOPs) */
        uint64_t t0 = nowUsec();
        for (int r = 0; r < 8; ++r)
            ok = ok && v3dSubmitCsdLocked(csd, nullptr);
        uint64_t dt8 = nowUsec() - t0;
        uint64_t totalFlops = 8ULL * kTotalBatches * 16ULL * kFmaInsns * 2ULL;
        uint32_t gflopsX10 = (dt8 > 0) ? static_cast<uint32_t>(totalFlops / (dt8 * 100ULL)) : 0;
        gV3d.csdSelfTestPass = ok ? 1u : 0u;
        gV3d.csdGflopsX10    = gflopsX10;
        IOLog("MALUM V3D CSD SELFTEST: 16-QPU SIMD16 FP32 COMPUTE %s! 1disp=%llu us 8disp=%llu us (2.15 GFLOP -> %u.%u GFLOPS REAL SILICON!)\n",
              gV3d.csdSelfTestPass ? "PASS" : "FAIL", dtUs, dt8, gflopsX10 / 10, gflopsX10 % 10);
    }
    v3dDestroyBoLocked(shBo->handle);
    v3dDestroyBoLocked(unBo->handle);
}

static bool pi5V3dHardwareInit() {
    gV3d.lock = IOLockAlloc();
    if (!gV3d.lock) return false;

    /* 1. Enable V3D firmware clock (id=5) and set target/OC frequency */
    mboxSetClockState(kClkV3d, 1);
    uint32_t v3dActual = 0;
    if (gMbox.v3dTargetHz)
        mboxSetClockRate(kClkV3d, gMbox.v3dTargetHz, 0, &v3dActual);
    IODelay(2000);
    uint32_t v3dMeas = 0;
    mboxQueryU32(kTagGetClockMeasured, kClkV3d, &v3dMeas);
    IOLog("MALUM V3D: clock enabled target=%u MHz actual=%u MHz measured=%u MHz\n",
          gMbox.v3dTargetHz / 1000000, v3dActual / 1000000, v3dMeas / 1000000);

    /* 2. Deassert PM_V3DRSTN in BCM2712 PM_GRAFX_2712 (0x107d200000 + 0x304) */
    if (gV3d.pm.init(kPmBasePhys, 0x1000, true)) {
        uint32_t pmOld = gV3d.pm.rd32(kPmGrafx2712);
        if ((pmOld & kPmV3dRstn) == 0) {
            IODelay(5);
            gV3d.pm.wr32(kPmGrafx2712, kPmPassword | (pmOld | kPmV3dRstn));
            IODelay(10);
        }
        IOLog("MALUM V3D: PM_GRAFX_2712 0x%08x -> 0x%08x\n", pmOld, gV3d.pm.rd32(kPmGrafx2712));
    }

    /* 3. Power up & reset V3D 7.1 SMS (@ 0x1002030800) */
    if (!gV3d.sms.init(kV3dSmsPhys, 0x1000, true)) {
        IOLog("MALUM V3D: failed to map SMS 0x%llx\n", kV3dSmsPhys);
        return false;
    }
    uint32_t teeBefore = gV3d.sms.rd32(kV3dSmsTeeCs);
    gV3d.sms.wr32(kV3dSmsTeeCs, kV3dSmsClearPowerOff);
    bool smsUp = false;
    for (int i = 0; i < 100000; ++i) {
        if ((gV3d.sms.rd32(kV3dSmsTeeCs) & kV3dSmsStateMask) == kV3dSmsIdle) { smsUp = true; break; }
        IODelay(1);
    }
    /* Trigger clean SMS REE reset (state = 0x4) */
    gV3d.sms.wr32(kV3dSmsReeCs, 0x4u);
    for (int i = 0; i < 100000; ++i) {
        uint32_t st = gV3d.sms.rd32(kV3dSmsReeCs) & kV3dSmsStateMask;
        if (st != kV3dSmsIsolatingReset && st != kV3dSmsResetting) break;
        IODelay(1);
    }
    IOLog("MALUM V3D: SMS power-on %s (tee 0x%08x -> 0x%08x, ree=0x%08x)\n",
          smsUp ? "OK" : "TIMEOUT", teeBefore, gV3d.sms.rd32(kV3dSmsTeeCs), gV3d.sms.rd32(kV3dSmsReeCs));
    if (!smsUp) return false;

    /* 4. Map HUB (@ 0x1002000000) and CORE0 (@ 0x1002008000) and read hardware IDs */
    if (!gV3d.hub.init(kV3dHubPhys, 0x4000, true) ||
        !gV3d.core0.init(kV3dCore0Phys, 0x6000, true)) {
        IOLog("MALUM V3D: failed to map HUB/CORE0\n");
        return false;
    }

    gV3d.hubIdent0  = gV3d.hub.rd32(kV3dHubIdent0);
    gV3d.hubIdent1  = gV3d.hub.rd32(kV3dHubIdent1);
    gV3d.hubIdent2  = gV3d.hub.rd32(kV3dHubIdent2);
    gV3d.hubIdent3  = gV3d.hub.rd32(kV3dHubIdent3);
    gV3d.coreIdent0 = gV3d.core0.rd32(kV3dCtlIdent0);
    gV3d.coreIdent1 = gV3d.core0.rd32(kV3dCtlIdent1);
    gV3d.coreIdent2 = gV3d.core0.rd32(kV3dCtlIdent2);
    gV3d.mmuDebug   = gV3d.hub.rd32(kV3dMmuDebugInfo);

    uint32_t tver = gV3d.hubIdent1 & 0xfu;
    uint32_t rev  = (gV3d.hubIdent1 >> 4) & 0xfu;
    gV3d.ver      = tver * 10u + rev;
    gV3d.iprev    = (gV3d.hubIdent3 >> 8) & 0xffu;
    gV3d.ncores   = (gV3d.hubIdent1 >> 8) & 0xfu;
    gV3d.nslc     = (gV3d.coreIdent1 >> 4) & 0xfu;
    gV3d.qups     = (gV3d.coreIdent1 >> 8) & 0xfu;
    gV3d.totalQpus = gV3d.nslc * gV3d.qups;
    gV3d.vaWidth  = 30u + ((gV3d.mmuDebug >> 4) & 0xfu);
    gV3d.paWidth  = 30u + ((gV3d.mmuDebug >> 8) & 0xfu);

    IOLog("MALUM V3D: SILICON ONLINE! HUB_ID0=0x%08x (V3D %u.%u.%u) cores=%u slices=%u qpus/slice=%u TOTAL_QPU=%u (SIMD16=%u lanes) VA=%ub PA=%ub MMU=%u\n",
          gV3d.hubIdent0, tver, rev, gV3d.iprev, gV3d.ncores, gV3d.nslc, gV3d.qups, gV3d.totalQpus,
          gV3d.totalQpus * 16u, gV3d.vaWidth, gV3d.paWidth,
          (gV3d.hubIdent2 >> 8) & 1u);

    if (gV3d.hubIdent0 != 0x33443356u && gV3d.ver < 41u) {
        IOLog("MALUM V3D: unexpected HUB_IDENT0=0x%08x, aborting init\n", gV3d.hubIdent0);
        return false;
    }

    /* 5. Map 4 MiB contiguous V3D MMU page table (@ 0x04800000) & 4 KiB scratch page */
    if (!gV3d.ptMap.init(kV3dPtPhys, kV3dPtBytes, true) ||
        !gV3d.scratchMap.init(kV3dScratchPhys, 0x1000, true)) {
        IOLog("MALUM V3D: failed to map MMU page table / scratch\n");
        return false;
    }
    gV3d.pt = reinterpret_cast<volatile uint32_t *>(gV3d.ptMap.base);
    for (uint32_t i = 0; i < kV3dPtEntries; ++i)
        gV3d.pt[i] = 0;
    __asm__ volatile("dsb sy" ::: "memory");

    /* Program core0 L2T flush range & mask hardware IRQs (we poll status cleanly) */
    gV3d.core0.wr32(kV3dCtlL2tFlSta, 0u);
    gV3d.core0.wr32(kV3dCtlL2tFlEnd, 0xffffffffu);
    gV3d.hub.wr32(kV3dHubIntMskClr, 0xffffffffu);
    gV3d.core0.wr32(kV3dCtlIntMskClr, 0xffffffffu);
    gV3d.hub.wr32(kV3dHubIntClr, 0xffffffffu);
    gV3d.core0.wr32(kV3dCtlIntClr, 0xffffffffu);

    /* Enable V3D 7.1 MMU */
    gV3d.hub.wr32(kV3dMmuPtPaBase, static_cast<uint32_t>(kV3dPtPhys >> 12));
    gV3d.hub.wr32(kV3dMmuCtl,
                  kV3dMmuCtlEnable |
                  kV3dMmuCtlPtiEnable | kV3dMmuCtlPtiAbort | kV3dMmuCtlPtiInt |
                  kV3dMmuCtlWrvAbort  | kV3dMmuCtlWrvInt |
                  kV3dMmuCtlCapAbort  | kV3dMmuCtlCapInt);
    gV3d.hub.wr32(kV3dMmuIllegalAddr,
                  static_cast<uint32_t>(kV3dScratchPhys >> 12) | kV3dMmuIllegalEnable);
    gV3d.hub.wr32(kV3dMmucControl, kV3dMmucEnable);
    if (!v3dMmuFlushAll()) return false;

    gV3d.online = true;
    IOLog("MALUM V3D: 4 MiB MMU active (pt_pa=0x%llx scratch=0x%llx)\n", kV3dPtPhys, kV3dScratchPhys);

    /* 6. Run real hardware TFU 1024x768 BGRA8888 blit + 16-QPU SIMD16 CSD GFLOPS self-tests */
    IOLockLock(gV3d.lock);
    v3dRunBootSelfTestLocked();
    v3dRunCsdGflopsTestLocked();
    IOLockUnlock(gV3d.lock);
    return true;
}

} // namespace

/* =========================================================================
 * 3. IOKit IOAccelerator Service (`MalumV3DAccelerator`) & Sandbox-Allowed
 *    User Client (`IOAccelV3DUserClient` — matches Sandbox prefix "IOAccel")
 *
 *    externalMethod Selectors:
 *      0: GET_INFO   -> structOut (MalumV3dInfoOut, 96 bytes)
 *      1: SET_CLOCKS -> scalarIn[0]=armMHz (0=keep), scalarIn[1]=v3dMHz (0=keep)
 *                       scalarOut[0]=actualArmMHz, scalarOut[1]=actualV3dMHz
 *      2: CREATE_BO  -> scalarIn[0]=sizeBytes -> scalarOut[0]=handle, scalarOut[1]=gpuVa, scalarOut[2]=alignedSize
 *      3: FREE_BO    -> scalarIn[0]=handle
 *      4: SUBMIT_TFU -> structIn (V3dTfuJobReq, 48B) -> scalarOut[0]=elapsedUs
 *      5: SUBMIT_CL  -> structIn (V3dClJobReq, 28B)  -> scalarOut[0]=elapsedUs
 *      6: SUBMIT_CSD -> structIn (V3dCsdJobReq, 32B) -> scalarOut[0]=elapsedUs
 *      7: CACHE_SYNC -> scalarIn[0]=boHandle (CPU cache clean+invalidate for BO)
 *    clientMemoryForType(type = boHandle): maps BO directly into caller VM!
 * ========================================================================= */
struct MalumV3dInfoOut {
    uint32_t hubIdent0;
    uint32_t hubIdent1;
    uint32_t hubIdent2;
    uint32_t hubIdent3;
    uint32_t coreIdent0;
    uint32_t coreIdent1;
    uint32_t coreIdent2;
    uint32_t ver;
    uint32_t iprev;
    uint32_t totalQpus;
    uint32_t vaWidth;
    uint32_t paWidth;
    uint32_t boardRev;
    uint32_t armCurHz;
    uint32_t armMeasHz;
    uint32_t armMaxHz;
    uint32_t v3dCurHz;
    uint32_t v3dMeasHz;
    uint32_t v3dMaxHz;
    uint32_t tempMilliC;
    uint32_t throttled;
    uint32_t selfTestPass;
    uint32_t selfTestMBps;
    uint32_t csdSelfTestPass;
    uint32_t csdGflopsX10;
    uint32_t fbBlitAvgUs;
    uint64_t fbBlits;
    uint64_t tfuJobs;
    uint64_t clJobs;
    uint64_t csdJobs;
};

class IOAccelV3DUserClient final : public IOUserClient {
    OSDeclareDefaultStructors(IOAccelV3DUserClient)
private:
    task_t ownerTask = nullptr;
public:
    bool initWithTask(task_t task, void *security, UInt32 type, OSDictionary *properties) override {
        if (!IOUserClient::initWithTask(task, security, type, properties))
            return false;
        ownerTask = task;
        return true;
    }
    bool start(IOService *provider) override {
        return IOUserClient::start(provider);
    }
    IOReturn clientClose() override {
        terminate();
        return kIOReturnSuccess;
    }
    IOReturn clientMemoryForType(UInt32 type, IOOptionBits *options, IOMemoryDescriptor **memory) override {
        if (!memory || !gV3d.online) return kIOReturnBadArgument;
        IOLockLock(gV3d.lock);
        V3dBo *bo = v3dFindBoLocked(type);
        IOMemoryDescriptor *md = bo ? (bo->isImportedSurface ? bo->extMem : static_cast<IOMemoryDescriptor *>(bo->mem)) : nullptr;
        if (!md) {
            IOLockUnlock(gV3d.lock);
            return kIOReturnNotFound;
        }
        md->retain();
        *memory = md;
        if (options) *options = 0;
        IOLockUnlock(gV3d.lock);
        return kIOReturnSuccess;
    }
    IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *args,
                            IOExternalMethodDispatch *, OSObject *, void *) override {
        if (!gV3d.online || !args) return kIOReturnNotReady;

        switch (selector) {
        case 0: { /* GET_INFO */
            if (!args->structureOutput || args->structureOutputSize < sizeof(MalumV3dInfoOut))
                return kIOReturnBadArgument;
            MalumV3dInfoOut info{};
            info.hubIdent0    = gV3d.hubIdent0;
            info.hubIdent1    = gV3d.hubIdent1;
            info.hubIdent2    = gV3d.hubIdent2;
            info.hubIdent3    = gV3d.hubIdent3;
            info.coreIdent0   = gV3d.coreIdent0;
            info.coreIdent1   = gV3d.coreIdent1;
            info.coreIdent2   = gV3d.coreIdent2;
            info.ver          = gV3d.ver;
            info.iprev        = gV3d.iprev;
            info.totalQpus    = gV3d.totalQpus;
            info.vaWidth      = gV3d.vaWidth;
            info.paWidth      = gV3d.paWidth;
            info.boardRev     = gMbox.boardRev;
            info.armMaxHz     = gMbox.armMaxHz;
            info.v3dMaxHz     = gMbox.v3dMaxHz;
            info.selfTestPass = gV3d.selfTestPass;
            info.selfTestMBps = gV3d.selfTestMBps;
            info.csdSelfTestPass = gV3d.csdSelfTestPass;
            info.csdGflopsX10 = gV3d.csdGflopsX10;
            info.fbBlits      = gV3d.fbBlits;
            info.fbBlitAvgUs  = gV3d.fbBlits ? static_cast<uint32_t>(gV3d.fbBlitTotalUs / gV3d.fbBlits) : 0;
            info.tfuJobs      = gV3d.tfuJobs;
            info.clJobs       = gV3d.clJobs;
            info.csdJobs      = gV3d.csdJobs;
            mboxQueryU32(kTagGetClockRate,     kClkArm, &info.armCurHz);
            mboxQueryU32(kTagGetClockMeasured, kClkArm, &info.armMeasHz);
            mboxQueryU32(kTagGetClockRate,     kClkV3d, &info.v3dCurHz);
            mboxQueryU32(kTagGetClockMeasured, kClkV3d, &info.v3dMeasHz);
            mboxQueryU32(kTagGetTemperature,   0,       &info.tempMilliC);
            mboxQueryU32(kTagGetThrottled,     0,       &info.throttled);
            bcopy(&info, args->structureOutput, sizeof(info));
            args->structureOutputSize = sizeof(info);
            return kIOReturnSuccess;
        }
        case 1: { /* SET_CLOCKS */
            if (args->scalarInputCount < 2) return kIOReturnBadArgument;
            uint32_t armMhz = static_cast<uint32_t>(args->scalarInput[0]);
            uint32_t v3dMhz = static_cast<uint32_t>(args->scalarInput[1]);
            uint32_t actArm = 0, actV3d = 0;
            if (armMhz >= 600u && armMhz <= 3200u) {
                uint32_t hz = armMhz * 1000000u;
                if (gMbox.armMaxHz && hz > gMbox.armMaxHz) hz = gMbox.armMaxHz;
                gMbox.armTargetHz = hz;
                mboxSetClockRate(kClkArm, hz, 0, &actArm);
            } else {
                mboxQueryU32(kTagGetClockRate, kClkArm, &actArm);
            }
            if (v3dMhz >= 250u && v3dMhz <= 1150u) {
                uint32_t hz = v3dMhz * 1000000u;
                if (gMbox.v3dMaxHz && hz > gMbox.v3dMaxHz) hz = gMbox.v3dMaxHz;
                gMbox.v3dTargetHz = hz;
                mboxSetClockRate(kClkV3d, hz, 0, &actV3d);
            } else {
                mboxQueryU32(kTagGetClockRate, kClkV3d, &actV3d);
            }
            if (args->scalarOutputCount >= 2) {
                args->scalarOutput[0] = actArm / 1000000u;
                args->scalarOutput[1] = actV3d / 1000000u;
            }
            return kIOReturnSuccess;
        }
        case 2: { /* CREATE_BO */
            if (args->scalarInputCount < 1 || args->scalarOutputCount < 3)
                return kIOReturnBadArgument;
            IOLockLock(gV3d.lock);
            V3dBo *bo = v3dCreateBoLocked(static_cast<size_t>(args->scalarInput[0]));
            if (!bo) {
                IOLockUnlock(gV3d.lock);
                return kIOReturnNoMemory;
            }
            args->scalarOutput[0] = bo->handle;
            args->scalarOutput[1] = bo->gpuVa;
            args->scalarOutput[2] = bo->sizeBytes;
            IOLockUnlock(gV3d.lock);
            return kIOReturnSuccess;
        }
        case 3: { /* FREE_BO */
            if (args->scalarInputCount < 1) return kIOReturnBadArgument;
            IOLockLock(gV3d.lock);
            bool ok = v3dDestroyBoLocked(static_cast<uint32_t>(args->scalarInput[0]));
            IOLockUnlock(gV3d.lock);
            return ok ? kIOReturnSuccess : kIOReturnNotFound;
        }
        case 4: { /* SUBMIT_TFU */
            if (!args->structureInput || args->structureInputSize < sizeof(V3dTfuJobReq))
                return kIOReturnBadArgument;
            V3dTfuJobReq req{};
            bcopy(args->structureInput, &req, sizeof(req));
            uint64_t dt = 0;
            IOLockLock(gV3d.lock);
            bool ok = v3dSubmitTfuLocked(req, &dt);
            IOLockUnlock(gV3d.lock);
            if (args->scalarOutputCount >= 1) args->scalarOutput[0] = dt;
            return ok ? kIOReturnSuccess : kIOReturnError;
        }
        case 5: { /* SUBMIT_CL */
            if (!args->structureInput || args->structureInputSize < sizeof(V3dClJobReq))
                return kIOReturnBadArgument;
            V3dClJobReq req{};
            bcopy(args->structureInput, &req, sizeof(req));
            uint64_t dt = 0;
            IOLockLock(gV3d.lock);
            bool ok = v3dSubmitClLocked(req, &dt);
            IOLockUnlock(gV3d.lock);
            if (args->scalarOutputCount >= 1) args->scalarOutput[0] = dt;
            return ok ? kIOReturnSuccess : kIOReturnError;
        }
        case 6: { /* SUBMIT_CSD */
            if (!args->structureInput || args->structureInputSize < sizeof(V3dCsdJobReq))
                return kIOReturnBadArgument;
            V3dCsdJobReq req{};
            bcopy(args->structureInput, &req, sizeof(req));
            uint64_t dt = 0;
            IOLockLock(gV3d.lock);
            bool ok = v3dSubmitCsdLocked(req, &dt);
            IOLockUnlock(gV3d.lock);
            if (args->scalarOutputCount >= 1) args->scalarOutput[0] = dt;
            return ok ? kIOReturnSuccess : kIOReturnError;
        }
        case 7: { /* CACHE_SYNC */
            if (args->scalarInputCount < 1) return kIOReturnBadArgument;
            IOLockLock(gV3d.lock);
            V3dBo *bo = v3dFindBoLocked(static_cast<uint32_t>(args->scalarInput[0]));
            if (bo && bo->kvaddr)
                v3dCpuCacheCleanInv(bo->kvaddr, bo->sizeBytes);
            IOLockUnlock(gV3d.lock);
            return bo ? kIOReturnSuccess : kIOReturnNotFound;
        }
        case 8: { /* IMPORT_IOSURFACE: in[0]=surfaceId -> out[0..5]=(handle, gpuVa, size, w, h, pitch) */
            if (args->scalarInputCount < 1 || args->scalarOutputCount < 6)
                return kIOReturnBadArgument;
            uint32_t w = 0, h = 0, pitch = 0;
            IOLockLock(gV3d.lock);
            V3dBo *bo = v3dImportSurfaceLocked(ownerTask ? ownerTask : current_task(),
                                               static_cast<uint32_t>(args->scalarInput[0]),
                                               &w, &h, &pitch);
            if (!bo) {
                IOLockUnlock(gV3d.lock);
                return kIOReturnNotFound;
            }
            args->scalarOutput[0] = bo->handle;
            args->scalarOutput[1] = bo->gpuVa;
            args->scalarOutput[2] = bo->sizeBytes;
            args->scalarOutput[3] = w;
            args->scalarOutput[4] = h;
            args->scalarOutput[5] = pitch;
            IOLockUnlock(gV3d.lock);
            return kIOReturnSuccess;
        }
        default:
            return kIOReturnUnsupported;
        }
    }
};
OSDefineMetaClassAndStructors(IOAccelV3DUserClient, IOUserClient)

/* Base IOAccelerator class (implemented in IOGraphics/libiographics_kernel.a) so Apple
 * Metal.framework (+[MTLIOAccelDevice registerDevices] -> IOServiceMatching("IOAccelerator"))
 * natively discovers Broadcom VideoCore VII! */
class IOAccelerator : public IOService {
    OSDeclareDefaultStructors(IOAccelerator)
};

class MalumV3DAccelerator final : public IOAccelerator {
    OSDeclareDefaultStructors(MalumV3DAccelerator)
public:
    bool start(IOService *provider) override {
        if (!IOAccelerator::start(provider))
            return false;
        setName("MalumV3DAccelerator");
        setProperty("IOMatchCategory", "IOAccelerator");
        setProperty("MetalPluginName", "MalumV3DMetal");
        setProperty("MetalPluginClassName", "MalumV3DMTLDevice");
        setProperty("IOGLBundleName", "AppleMetalOpenGLRenderer");
        setProperty("IOGLESBundleName", "AppleMetalGLRenderer");
        setProperty("IOAcceleratorTypes", 1ULL, 32);
        setProperty("model", "Broadcom VideoCore VII (V3D 7.1)");
        setProperty("V3DVersion", static_cast<uint64_t>(gV3d.ver), 32);
        setProperty("V3DSubRev", static_cast<uint64_t>(gV3d.iprev), 32);
        setProperty("V3DQPUCount", static_cast<uint64_t>(gV3d.totalQpus), 32);
        setProperty("V3DMaxClockHz", static_cast<uint64_t>(gMbox.v3dMaxHz), 32);
        setProperty("ARMMaxClockHz", static_cast<uint64_t>(gMbox.armMaxHz), 32);
        setProperty("V3DSelfTestPass", static_cast<uint64_t>(gV3d.selfTestPass), 32);
        setProperty("V3DSelfTestMBps", static_cast<uint64_t>(gV3d.selfTestMBps), 32);
        setProperty("V3DCSDSelfTestPass", static_cast<uint64_t>(gV3d.csdSelfTestPass), 32);
        setProperty("V3DCSDGflopsX10", static_cast<uint64_t>(gV3d.csdGflopsX10), 32);
        registerService();
        return true;
    }
    IOReturn newUserClient(task_t task, void *security, UInt32 type,
                           OSDictionary *properties, IOUserClient **handler) override {
        auto *client = OSTypeAlloc(IOAccelV3DUserClient);
        if (!client)
            return kIOReturnNoMemory;
        if (!client->initWithTask(task, security, type, properties) || !client->attach(this)) {
            client->release();
            return kIOReturnNoMemory;
        }
        if (!client->start(this)) {
            client->detach(this);
            client->release();
            return kIOReturnNotReady;
        }
        *handler = client;
        return kIOReturnSuccess;
    }
};
OSDefineMetaClassAndStructors(MalumV3DAccelerator, IOAccelerator)

extern "C" bool ravyn_v3d_blit_surface_to_fb(
    IOMemoryDescriptor *srcMem, const void *srcBytes, uint32_t surfaceId,
    uint64_t fbPhys, uint32_t width, uint32_t height,
    uint32_t srcPitch, uint32_t dstPitch)
{
    if (!gV3d.online || !srcMem || !srcBytes || !fbPhys || !width || !height)
        return false;
    if ((srcPitch & 3u) || (dstPitch & 3u))
        return false;
    const size_t srcBytesTotal = static_cast<size_t>(srcPitch) * height;
    const size_t dstBytesTotal = static_cast<size_t>(dstPitch) * height;
    if (srcBytesTotal > (4u * 1024u * 1024u) || dstBytesTotal > (4u * 1024u * 1024u))
        return false;

    /* Clean CPU D-cache for the WindowServer IOSurface so V3D reads fresh pixels */
    v3dCpuCacheCleanOnly(srcBytes, srcBytesTotal);

    /* Ensure the IOSurface IOMemoryDescriptor is wired for physical-segment queries & DMA */
    if (srcMem->prepare(kIODirectionOut) != kIOReturnSuccess)
        return false;

    IOLockLock(gV3d.lock);
    bool needFlush = false;

    /* 1. Map physical framebuffer once into permanent GPU VA window kFbVaPage (4 MiB) */
    uint32_t fbPages = static_cast<uint32_t>((dstBytesTotal + 0xfffu) >> 12);
    if (gV3d.mappedFbPhys != fbPhys || gV3d.mappedFbPages < fbPages) {
        uint32_t pfn = static_cast<uint32_t>(fbPhys >> 12);
        for (uint32_t i = 0; i < fbPages; ++i)
            gV3d.pt[V3dState::kFbVaPage + i] = kV3dPteValid | kV3dPteWriteable | (pfn + i);
        gV3d.mappedFbPhys  = fbPhys;
        gV3d.mappedFbPages = fbPages;
        needFlush = true;
    }

    /* 2. Map WindowServer IOSurface physical segments into kSurfVaPage (cached per surfaceId+mem!) */
    uint32_t surfPages = static_cast<uint32_t>((srcBytesTotal + 0xfffu) >> 12);
    if (gV3d.cachedSurfId != surfaceId || gV3d.cachedSurfMem != srcMem || gV3d.cachedSurfPages < surfPages) {
        uint32_t curPage = V3dState::kSurfVaPage;
        IOByteCount off = 0;
        while (off < srcBytesTotal && curPage < V3dState::kSurfVaPage + 1024u) {
            IOByteCount segLen = 0;
            addr64_t pa = srcMem->getPhysicalSegment(off, &segLen, 0);
            if (!pa || !segLen) {
                IOLockUnlock(gV3d.lock);
                srcMem->complete(kIODirectionOut);
                return false;
            }
            uint32_t n4k = static_cast<uint32_t>((segLen + 0xfffu) >> 12);
            uint32_t pfn = static_cast<uint32_t>(pa >> 12);
            for (uint32_t k = 0; k < n4k && curPage < V3dState::kSurfVaPage + surfPages; ++k)
                gV3d.pt[curPage++] = kV3dPteValid | kV3dPteWriteable | (pfn + k);
            off += segLen;
        }
        gV3d.cachedSurfId    = surfaceId;
        gV3d.cachedSurfMem   = srcMem;
        gV3d.cachedSurfPages = surfPages;
        needFlush = true;
    }

    if (needFlush) {
        __asm__ volatile("dsb sy" ::: "memory");
        v3dMmuFlushAll();
    }

    /* 3. Dispatch real VideoCore VII V3D 7.1 Hardware TFU RASTER -> RASTER BGRA8888 Blit! */
    V3dTfuJobReq req{};
    req.iia  = V3dState::kSurfVaPage << 12;
    req.iis  = srcPitch >> 2; /* pixels */
    req.ioa  = V3dState::kFbVaPage << 12;
    req.ios  = (height << 16) | width;
    req.ioc  = (0u << 12) | ((dstPitch >> 2) << 16);
    req.icfg = (0u << 23) | (101u << 16); /* RASTER + RGBA8UI (101) */

    uint64_t dtUs = 0;
    bool ok = v3dSubmitTfuLocked(req, &dtUs);
    if (ok) {
        gV3d.fbBlits++;
        gV3d.fbBlitTotalUs += dtUs;
        if (gV3d.fbBlits <= 4) {
            IOLog("MALUM V3D HW-SCANOUT: blit #%llu surf=%u %ux%u -> fb=0x%llx in %llu us!\n",
                  gV3d.fbBlits, surfaceId, width, height, fbPhys, dtUs);
        }
    }
    IOLockUnlock(gV3d.lock);
    srcMem->complete(kIODirectionOut);
    return ok;
}

extern "C" void ravyn_pi5_v3d_start(void) {
    static bool started = false;
    if (started) return;
    started = true;

    pi5MboxInit();
    if (!pi5V3dHardwareInit()) {
        IOLog("MALUM V3D: hardware init did not complete\n");
        return;
    }
    if (IOService *res = IOService::getResourceService()) {
        auto *acc = OSTypeAlloc(MalumV3DAccelerator);
        if (acc) {
            bool attached = acc->init() && acc->attach(res);
            bool ok = attached && acc->start(res);
            if (attached && !ok) acc->detach(res);
            acc->release();
            if (ok)
                IOLog("MALUM V3D: registered IOService:/IOResources/MalumV3DAccelerator (IOAccelV3DUserClient ready!)\n");
        }
    }
}
