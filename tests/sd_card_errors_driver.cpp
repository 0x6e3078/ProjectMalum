// SPDX-License-Identifier: MIT
/* Host test: what an SD card reports about a request must reach macOS. It compiles the SD driver's own command,
 * transfer and request code (cut out of sdhci_bcm2712.cpp by test_sd_card_errors.py) against a controller and a card
 * that follow the two simplified specifications: error bits clear when read, the controller's own stop answers in
 * the upper response word, an illegal command gets no answer. */

#include "fake_descriptors.hpp"
#include "request_memory.hpp"
#include "sd_retune.hpp"
#if __has_include("sd_card_status.hpp")
#include "sd_card_status.hpp"
#endif

namespace malum::sdhci {

/* These hide the driver's real helpers from vma2_kpi.hpp. */
uint64_t g_now; /* microseconds; only the driver's own waiting moves it */
void udelay(uint32_t us) {
    g_now += us;
}
uint64_t now_usec() {
    return g_now;
}
template <typename... A> void klog(const char *, A...) {}
void cpu_cache_clean_inv(void *, size_t) {}

#include "sd_types.inc"

constexpr uint64_t kBlocks = 2048u, kNever = ~0ULL;
constexpr uint32_t kProtected = 1u << 26, kRange = 1u << 31, kFailedCell = 1u << 19, kEcc = 1u << 21;
constexpr uint32_t kIllegal = 1u << 22;
constexpr uint32_t kTran = 4u, kData = 5u, kRcv = 6u, kPrg = 7u;
uint8_t g_disk[kBlocks * 512u], g_bounce[kDmaBufBytes];

/* When the card notices: in the answer to the data command, during the data, or while it programs. */
enum class When { Never, Answer, Data, Program };
struct Fault {
    When when = When::Never;
    uint32_t bits = 0u;
    int times = 0;          /* this many data commands */
    bool stalls = false;    /* the card stops the transfer, so the controller times out */
    uint64_t busy_us = 0u;  /* after a write; kNever = for good */
    bool holds_line = true; /* busy on the data line, or only in the CMD13 answer */
    bool crc = false;       /* a real bus error: the controller reports a data CRC error */
    bool deaf = false;      /* the card misses the data command */
    int deaf_stops = 0;     /* and this many CMD12 */
    bool line_only = false; /* the data line stays low, but CMD13 says ready */
    bool flips = false; /* a wrong bit that no CRC shows */
    bool waits = false; /* the controller reports the end of a write only when the card is no longer busy */
};

struct Fake {
    Fault fault;
    uint32_t status, resp[4], arg, count, port, port_shadow, desc_lo, desc_hi;
    uint16_t block_count;
    uint32_t latched, previous; /* error bits; the ones about the previous command */
    uint32_t state;
    uint64_t busy_until;
    bool line_busy;
    uint32_t stop_answer; /* the auto stop's answer: only stored when the next command starts */
    bool stop_pending;
    int cmd13, cmd12, data_cmds, illegal, open_block;
    uint64_t lba;
    bool pio, reading;

    static uint8_t *raw() { return reinterpret_cast<uint8_t *>(&port_base[0]); }
    static uint32_t port_base[64];

    void settle() {
        if (state == kPrg && g_now >= busy_until) state = kTran;
        if (state != kPrg && !fault.line_only) line_busy = false;
    }
    /* Command answer: the card status, as section 4.10.1 has it. */
    uint32_t answer() {
        /* Section 4.3.4: a card may be ready for more data while it still programs. */
        const bool ready = state != kPrg || !fault.holds_line;
        const uint32_t r = latched | previous | (state << 9) | (ready ? 1u << 8 : 0u);
        latched = previous = 0u;
        return r;
    }
    void no_answer() {
        ++illegal;
        previous = kIllegal;
        status |= 0x8000u | retune::kErrCmdTimeout;
    }
    void end_of_data(bool auto12) {
        if (reading) {
            if (auto12) {
                stop_answer = answer();
                stop_pending = true;
            }
            state = kTran;
        } else {
            if (auto12) {
                stop_answer = answer();
                stop_pending = true;
            }
            if (active(When::Program)) latched |= fault.bits;
            state = kPrg;
            busy_until = fault.busy_us == kNever ? kNever : g_now + 20u + (armed ? fault.busy_us : 0u);
            line_busy = fault.holds_line || fault.line_only;
        }
        const bool open_end = armed && fault.waits;
        armed = false;
        if (!open_end) status |= 0x2u;
    }
    bool armed;
    bool active(When w) const { return armed && fault.when == w; }

    void command(uint32_t word) {
        settle();
        if (stop_pending) resp[3] = stop_answer;
        stop_pending = false;
        const uint32_t cmd = (word >> 24) & 0x3Fu;
        if (cmd == 13u) {
            ++cmd13;
            CHECK(arg == 0x12340000u);
            resp[0] = answer();
            status |= 0x1u;
            return;
        }
        if (cmd == 12u) {
            ++cmd12;
            if (fault.deaf_stops > 0) {
                --fault.deaf_stops;
                status |= 0x8000u | retune::kErrCmdTimeout;
                return;
            }
            if (state != kData && state != kRcv) return no_answer();
            resp[0] = answer();
            state = state == kRcv ? kPrg : kTran;
            busy_until = g_now;
            settle();
            status |= 0x3u;
            return;
        }
        CHECK(cmd == 17u || cmd == 18u || cmd == 24u || cmd == 25u);
        ++data_cmds;
        if (state != kTran) return no_answer();
        armed = fault.times > 0;
        if (armed) --fault.times;
        if (armed && fault.deaf) {
            status |= 0x8000u | retune::kErrCmdTimeout;
            return;
        }
        const bool auto12 = (word & 0x4u) != 0u, auto23 = (word & 0x8u) != 0u, dma = (word & 0x1u) != 0u;
        CHECK(!(auto12 && auto23));
        if (auto23) resp[3] = answer();
        reading = cmd < 20u;
        lba = arg;
        count = block_count;
        if (active(When::Answer)) latched |= fault.bits;
        resp[0] = answer();
        status |= 0x1u;
        state = reading ? kData : kRcv;
        if (active(When::Data)) latched |= fault.bits;
        if (armed && fault.crc) {
            status |= 0x8000u | retune::kErrDataCrc;
            return;
        }
        if (armed && fault.stalls) {
            status |= 0x8000u | retune::kErrDataTimeout;
            return;
        }
        CHECK(lba + count <= kBlocks);
        stop_after = auto12;
        if (dma) {
            uint8_t *medium = g_disk + lba * 512u;
            const auto *d = reinterpret_cast<const Adma2Desc64 *>(fake::at(desc_lo));
            for (bool last = false; !last; ++d) {
                const uint32_t n = d->len ? d->len : 65536u;
                uint8_t *ram = fake::at(d->addr_lo);
                std::memcpy(reading ? ram : medium, reading ? medium : ram, n);
                medium += n;
                last = (d->cmd & 2u) != 0u;
            }
            end_of_data(stop_after);
        } else {
            open_block = 0;
            pio = true;
            offer();
        }
    }
    bool stop_after;
    void offer() {
        if (open_block == static_cast<int>(count)) {
            pio = false;
            end_of_data(stop_after);
            return;
        }
        if (reading) std::memcpy(raw() + 0x20, g_disk + (lba + static_cast<uint32_t>(open_block)) * 512u, 4u);
        if (reading && armed && fault.flips) raw()[0x20] ^= 1u;
        status |= reading ? 0x20u : 0x10u;
    }

    uint32_t rd32(uint32_t reg) {
        settle();
        if (pio && reg == 0x30u && !(status & 0x30u) && taken) {
            /* One word stands for the whole block: the port is plain memory here. */
            if (!reading)
                for (uint32_t i = 0; i < 128u; ++i)
                    std::memcpy(g_disk + (lba + static_cast<uint32_t>(open_block)) * 512u + i * 4u,
                                raw() + 0x20, 4u);
            taken = false;
            ++open_block;
            offer();
        }
        if (reg == 0x30u) return status;
        if (reg == 0x24u) return line_busy ? 0x2u : 0u;
        if (reg >= 0x10u && reg < 0x20u) return resp[(reg - 0x10u) / 4u];
        return 0u;
    }
    bool taken;
    void wr32(uint32_t reg, uint32_t v) {
        if (reg == 0x30u) {
            if (pio && (status & v & 0x30u)) taken = true;
            status &= ~v;
        } else if (reg == 0x08u) {
            arg = v;
        } else if (reg == 0x04u) {
            block_count = static_cast<uint16_t>(v >> 16);
        } else if (reg == 0x58u) {
            desc_lo = v;
        } else if (reg == 0x0Cu) {
            command(v);
        }
    }
};
uint32_t Fake::port_base[64];

/* The bus policy is the real one; these two are what it asks for. */
int g_retunes, g_step_downs;

struct {
    Fake mmio;
    Adma2Desc64 *desc_va;
    uint64_t desc_pa;
    uint8_t *bounce = g_bounce;
    PhysSeg dma_segs[1];
    uint32_t dma_seg_count = 1u;
    uint64_t block_count = kBlocks;
    uint32_t rca = 0x12340000u, last_err;
    bool sdhc = true, use_adma2, has_cmd23, online = true, read_only, retune_enabled = true;
    bool direct_read = true, direct_write = true;
    IOLock *lock = reinterpret_cast<IOLock *>(g_bounce);
    const char *mode_name = "test";
    retune::Mode speed_mode = retune::Mode::Sdr104;
    retune::Policy retune;
    uint8_t g1_mask = 0x1Fu;
} g_ctl;

namespace led {
void activity() {}
} // namespace led
bool is_active_instance(const void *) {
    return true;
}
void gio_set_sd_rails(bool, bool) {}
bool reset_lines(uint32_t mask) {
    if (mask & 4u) g_ctl.mmio.line_busy = g_ctl.mmio.pio = false; /* the card may stay busy all the same */
    return true;
}
bool wait_transfer(uint32_t &st) {
    for (int i = 0; i < 1000; ++i) {
        if ((st = g_ctl.mmio.rd32(kRegIntStatus)) & 0x8002u) return true;
        udelay(4000u);
    }
    return false;
}
bool retune_bus() {
    ++g_retunes;
    return true;
}
void step_down_bus() {
    ++g_step_downs;
}
void publish_bus_state() {}

#include "sd_engine.inc"
#include "sd_request.inc"

/* A request as macOS sends it. */
IOReturn g_result;
void completed(void *, void *, IOReturn status, uint64_t) {
    g_result = status;
}
enum class Path { Dma23, Dma12, Pio };
constexpr struct {
    Path path;
    const char *name;
} kPaths[] = {{Path::Dma23, "DMA, CMD23"}, {Path::Dma12, "DMA, CMD12"}, {Path::Pio, "PIO"}};

struct Outcome {
    IOReturn result;
    int cmd13, data_cmds, retunes, step_downs;
    uint64_t took;
};

Outcome request(Path path, bool is_read, uint64_t lba, uint32_t count, Fault fault) {
    Fake &hw = g_ctl.mmio;
    hw = {};
    hw.fault = fault;
    hw.state = kTran;
    hw.resp[3] = 0xFFFFFFFFu; /* left over from CMD9; nobody may take it for an answer */
    g_ctl.use_adma2 = path != Path::Pio;
    g_ctl.has_cmd23 = path != Path::Dma12;
    g_ctl.desc_pa = fake::kPhysBase + (48ULL << 20);
    g_ctl.desc_va = reinterpret_cast<Adma2Desc64 *>(fake::at(g_ctl.desc_pa));
    g_ctl.retune = {};
    g_ctl.last_err = 0u;
    g_retunes = g_step_downs = 0;

    const uint64_t bytes = static_cast<uint64_t>(count) * 512u;
    fake::Descriptor d =
        fake::general(is_read ? kIODirectionIn : kIODirectionOut, bytes, fake::kPhysBase, bytes);
    uint8_t *ram = fake::at(fake::kPhysBase), *medium = g_disk + lba * 512u;
    std::memset(ram, is_read ? 0 : 0x5A, bytes);
    std::memset(medium, is_read ? 0x3C : 0, bytes);
    IOStorageCompletion done{};
    done.action = completed;
    g_result = kIOReturnBadArgument;
    const uint64_t start = g_now;
    CHECK(blk_doAsyncReadWrite(nullptr, d.md(), lba, count, nullptr, &done) == kIOReturnSuccess);
    if (g_result == kIOReturnSuccess) {
        CHECK(!std::memcmp(ram, medium, bytes) && medium[bytes - 1u] == (is_read ? 0x3C : 0x5A));
        CHECK(hw.state == kTran); /* a write is done when the card says so */
    }
    return {g_result, hw.cmd13, hw.data_cmds, g_retunes, g_step_downs, g_now - start};
}

Fault fault(When when, uint32_t bits, int times, bool stalls = false) {
    Fault f;
    f.when = when;
    f.bits = bits;
    f.times = times;
    f.stalls = stalls;
    return f;
}
Fault busy(uint64_t us, bool holds_line) {
    Fault f;
    f.times = 1000;
    f.busy_us = us;
    f.holds_line = holds_line;
    return f;
}

void run(Path path, const char *path_name, uint32_t count) {
    char name[128];
    const auto label = [&](const char *what) {
        std::snprintf(name, sizeof(name), "%s, %u blocks: %s", path_name, count, what);
        g_case = name;
    };
    const auto refused = [&](const Outcome &o) {
        CHECK(o.result == kIOReturnIOError);
        CHECK(o.data_cmds == 3); /* tried again, then given up */
        CHECK(o.retunes == 0 && o.step_downs == 0);
    };
    const auto retried = [&](const Outcome &o) {
        CHECK(o.result == kIOReturnSuccess);
        CHECK(o.data_cmds == 2);
        CHECK(o.retunes == 0 && o.step_downs == 0);
    };
    const bool stops = count > 1u && path != Path::Dma23;

    label("good write");
    Outcome o = request(path, false, 64u, count, {});
    CHECK(o.result == kIOReturnSuccess && o.data_cmds == 1);
    CHECK(o.cmd13 == 1 || (o.cmd13 == 2 && stops)); /* the usual price */
    label("good read");
    o = request(path, true, 64u, count, {});
    CHECK(o.result == kIOReturnSuccess && o.data_cmds == 1 && o.cmd13 == (stops ? 1 : 0));

    static const struct {
        const char *name;
        uint32_t bits;
    } kinds[] = {{"write protect", kProtected}, {"out of range", kRange}, {"failed cell", kFailedCell}};
    for (const auto &k : kinds) {
        for (const When when : {When::Answer, When::Data, When::Program}) {
            for (const bool stalls : {false, true}) {
                if (stalls && when == When::Program) continue;
                char what[96];
                std::snprintf(what, sizeof(what), "%s, write, stage %d%s", k.name, static_cast<int>(when),
                              stalls ? ", no more data" : "");
                label(what);
                refused(request(path, false, 64u, count, fault(when, k.bits, 1000, stalls)));
                retried(request(path, false, 64u, count, fault(when, k.bits, 1, stalls)));
            }
        }
    }

    label("out of range in the answer to a read");
    refused(request(path, true, 64u, count, fault(When::Answer, kRange, 1000)));
    label("unreadable block");
    refused(request(path, true, 64u, count, fault(When::Data, kEcc, 1000, true)));
    label("out of range after a read in the middle");
    if (stops) refused(request(path, true, 64u, count, fault(When::Data, kRange, 1000)));
    label("another error after a read of the last block");
    if (count > 1u)
        refused(request(path, true, kBlocks - count, count, fault(When::Data, kRange | kEcc, 1000)));
    label("out of range after a write of the last block");
    refused(request(path, false, kBlocks - count, count, fault(When::Data, kRange, 1000)));
    label("out of range in the answer to a read of the last block");
    refused(request(path, true, kBlocks - count, count, fault(When::Answer, kRange, 1000)));
    label("out of range after a read of the last block"); /* section 4.3.3 */
    if (count > 1u) {
        o = request(path, true, kBlocks - count, count, fault(When::Data, kRange, 1000));
        CHECK(o.result == kIOReturnSuccess && o.data_cmds == 1);
        CHECK(g_ctl.mmio.latched == 0u); /* or the next request gets the blame */
    }

    for (const bool line : {true, false}) {
        label(line ? "endless busy on the data line" : "endless busy in CMD13");
        o = request(path, false, 64u, count, busy(kNever, line));
        CHECK(o.result == kIOReturnIOError);
        CHECK(o.data_cmds == 1); /* a busy card gets no data command */
        CHECK(o.retunes == 0 && o.step_downs == 0);
        CHECK(o.took < 8000000u);
        label(line ? "400 ms busy on the data line" : "400 ms busy in CMD13");
        o = request(path, false, 64u, count, busy(400000u, line));
        CHECK(o.result == kIOReturnSuccess && o.data_cmds == 1 && o.took >= 400000u);
    }
    label("endless busy, and the controller waits for its end");
    Fault stuck = busy(kNever, true);
    stuck.waits = true;
    o = request(path, false, 64u, count, stuck);
    CHECK(o.result == kIOReturnIOError && o.data_cmds == 1 && o.took < 12000000u);
    CHECK(o.retunes == 0 && o.step_downs == 0);
    label("the data line stays low");
    Fault low = busy(0u, true);
    low.line_only = true;
    refused(request(path, false, 64u, count, low));
    label("busy for 2.5 s");
    Fault slow = busy(2500000u, true);
    slow.times = 1;
    retried(request(path, false, 64u, count, slow));

    label("a real bus error still re-tunes");
    Fault crc = fault(When::Never, 0u, 1);
    crc.crc = true;
    for (const bool is_read : {true, false}) {
        o = request(path, is_read, 64u, count, crc);
        CHECK(o.result == kIOReturnSuccess && o.retunes == 1);
    }
    crc.when = When::Data;
    crc.bits = kFailedCell;
    o = request(path, false, 64u, count, crc);
    CHECK(o.result == kIOReturnSuccess && o.retunes == 1);
    label("and still when the stop is lost as well");
    crc.when = When::Never;
    crc.deaf_stops = 1;
    o = request(path, false, 64u, count, crc);
    CHECK(o.result == kIOReturnSuccess && o.retunes >= 1 && o.took < 500000u);
    label("so does a data command that the card never heard");
    Fault deaf = fault(When::Never, 0u, 1);
    deaf.deaf = true;
    o = request(path, false, 64u, count, deaf);
    CHECK(o.result == kIOReturnSuccess && o.retunes == 1);
    label("so does silence without a word from the card");
    o = request(path, true, 64u, count, fault(When::Never, 0u, 1, true));
    CHECK(o.result == kIOReturnSuccess && o.retunes == 1);
}

/* What decides whether a fast bus mode stays. */
bool mode_kept(uint8_t content, Fault fault) {
    g_ctl.mmio = {};
    g_ctl.mmio.fault = fault;
    g_ctl.mmio.state = kTran;
    g_ctl.use_adma2 = false;
    g_ctl.retune = {};
    std::memset(g_disk, content, 34u * 512u);
    return bus_reads_right();
}

void bus_modes() {
    g_case = "a blank card keeps the fast mode";
    CHECK(mode_kept(0x00, {}));
    CHECK(mode_kept(0xFF, {}));
    g_case = "so does any other content";
    CHECK(mode_kept(0x3C, {}));
    g_case = "CRC errors end it";
    Fault crc = fault(When::Never, 0u, 1000);
    crc.crc = true;
    CHECK(!mode_kept(0x00, crc));
    g_case = "so does a wrong bit without a CRC error";
    Fault flip = fault(When::Never, 0u, 1);
    flip.flips = true;
    CHECK(!mode_kept(0x00, flip));
}

} // namespace malum::sdhci

void kpi_IOLockLock(IOLock *) {}
void kpi_IOLockUnlock(IOLock *) {}

int main() {
    using namespace malum::sdhci;
    for (const auto &p : kPaths)
        for (const uint32_t count : {1u, 8u, 1024u})
            run(p.path, p.name, count);
    bus_modes();
    if (g_failures) {
        std::fprintf(stderr, "%d failure(s)\n", g_failures);
        return 1;
    }
    std::puts("sd card errors: OK");
    return 0;
}
