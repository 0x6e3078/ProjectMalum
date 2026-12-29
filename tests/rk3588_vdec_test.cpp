// SPDX-License-Identifier: MIT
/* Tests of rk3588_iommu.hpp and rk3588_vdec_power.hpp on the PC. Ends with 0 when all is well.
 *
 * The models of the memory unit, the PMU and the CRU are made from the manual (Rockchip RK3588 TRM Part 1, V1.0;
 * "p." is its page) and from TASK.md ("[M]"), with numbers of their own: they use none of the headers' constants. */
#include "rk3588_iommu.hpp"
#include "rk3588_vdec_power.hpp"

#include <cstdio>
#include <cstring>
#include <map>
#include <string>

static int failures = 0;
static int checks = 0;
static std::string scene;

static void check(bool good, const char *what, int line) {
    ++checks;
    if (good) return;
    ++failures;
    std::printf("line %d: %s [%s]\n", line, what, scene.c_str());
}
#define CHECK(x) check((x), #x, __LINE__)

/* Time goes on only while somebody waits. */
template <class Model> struct Clock {
    Model &model;
    uint32_t longest = 0; /* the longest patience that was asked for */
    template <class F> bool wait(uint32_t us, F done) {
        if (us > longest) longest = us;
        for (uint32_t t = 0;; ++t) {
            if (done()) return true;
            if (t == us) return false;
            model.tick();
        }
    }
    void delay(uint32_t us) {
        while (us--)
            model.tick();
    }
};

/* ------------------------------------------------ The memory unit ------------------------------------------------ */

struct Mmu {
    static constexpr uint32_t base = 0x740; /* p. 385: the one for writing */
    std::map<uint64_t, uint32_t> memory;    /* the words of the tables */

    bool paging = false, stalled = false, faulted = false; /* p. 541, status */
    uint32_t table = 0, raw = 0, fault_address = 0;
    std::map<uint32_t, uint32_t> kept; /* what it remembers: page of the device to entry */

    int busy = 0, command = -1; /* the command that is being carried out */
    int deaf = -1;              /* it ignores this command */
    bool deaf_table = false;
    std::string wrong;

    void bad(const char *what) {
        if (wrong.empty()) wrong = what;
    }
    void run(int c) {
        switch (c) { /* p. 542, MMU_CMD */
        case 0:
            paging = true;
            break;
        case 1:
            paging = false;
            break;
        case 2:
            stalled = true;
            break;
        case 3:
            stalled = false;
            break;
        case 4:
            kept.clear();
            break;
        case 5:
            faulted = false;
            break;
        case 6:
            paging = stalled = faulted = false;
            table = raw = fault_address = 0;
            kept.clear();
            break;
        default:
            bad("reserved command");
        }
    }
    void tick() {
        if (busy && --busy == 0) {
            run(command);
            command = -1;
        }
    }
    uint32_t rd32(uint32_t offset) {
        switch (offset - base) {
        case 0x00:
            return table;
        case 0x04:
            return uint32_t{paging} | uint32_t{faulted} << 1 | uint32_t{stalled} << 2 | 3u << 3; /* p. 541 */
        case 0x0C:
            return fault_address;
        case 0x14:
            return raw;
        }
        bad("read of a register that says nothing");
        return 0;
    }
    void wr32(uint32_t offset, uint32_t value) {
        switch (offset - base) {
        case 0x00:
            if (busy) bad("the table's address was written while a command was going on");
            if (paging && !stalled && !faulted)
                bad("the table's address was written while the unit was at work");
            else if (!deaf_table)
                table = value;
            return;
        case 0x08:
            if (value > 6) bad("reserved bits or command");
            if (busy) bad("a command on top of another");
            if (static_cast<int>(value) == deaf) return;
            if (value == 4) {
                run(4);
                return;
            } /* nothing shows its end, so the model needs no time for it */
            command = static_cast<int>(value);
            busy = 5;
            return;
        case 0x18:
            if (value & ~3u) bad("reserved bits");
            raw &= ~value;
            return;
        }
        bad("write to a register that nobody should write");
    }

    /* As [M] has it: address bit 32 in bit 8, address bit 33 in bit 9. */
    static uint64_t address(uint32_t w) {
        return uint64_t{w / 4096} * 4096 + (w & 0x100 ? 0x100000000ull : 0) +
               (w & 0x200 ? 0x200000000ull : 0);
    }
    /* An access of the device: where it ends, or -1. Figure 5-9, p. 373. */
    int64_t access(uint32_t va, bool write) {
        if (busy || stalled || faulted) return -1;
        if (!paging) return va;
        const uint32_t page = va >> 12;
        if (!kept.count(page)) {
            const uint32_t d = memory[address(table) + 4 * (va >> 22)];
            const uint32_t p = d & 1 ? memory[address(d) + 4 * (va >> 12 & 1023)] : 0;
            if (!(p & 1)) return fault(va);
            kept[page] = p;
        }
        if (!(kept[page] & (write ? 2 : 4))) return fault(va);
        return static_cast<int64_t>(address(kept[page]) + (va & 4095));
    }
    int64_t fault(uint32_t va) {
        faulted = true;
        raw |= 1;
        fault_address = va;
        return -1;
    }

    void map(uint64_t first, uint64_t second, uint32_t va, uint64_t pa) {
        memory[first + 4 * (va >> 22)] = malum::iommu::table_entry(second);
        memory[second + 4 * (va >> 12 & 1023)] = malum::iommu::page_entry(pa);
    }
};

static void test_entries() {
    using namespace malum::iommu;
    scene = "entries";
    static_assert(table_entry(0) == 1 && page_entry(0) == 7);
    static_assert(table_entry(0x12345000) == 0x12345001 && page_entry(0x12345000) == 0x12345007); /* p. 373 */
    static_assert(table_entry(0x100000000) == 0x101 && page_entry(0x100000000) == 0x107);         /* [M] */
    static_assert(table_entry(0x200000000) == 0x201 && page_entry(0x200000000) == 0x207);         /* [M] */
    static_assert(page_entry(0x3FFFFF000) == 0xFFFFF307 && table_entry(0x3FFFFF000) == 0xFFFFF301);
    for (uint64_t pa = 0; pa < uint64_t{1} << 34; pa += 4096 * 97) {
        const uint32_t t = table_entry(pa), p = page_entry(pa);
        if (entry_address(t) != pa || entry_address(p) != pa || Mmu::address(t) != pa ||
            Mmu::address(p) != pa || (t & 0xCFF) != 1 || (p & 0xCFF) != 7) {
            CHECK(!"an entry and its address do not agree");
            break;
        }
    }
    for (int bit = 12; bit < 34; ++bit) {
        const uint64_t pa = uint64_t{1} << bit;
        CHECK(entry_address(table_entry(pa)) == pa && entry_address(page_entry(pa)) == pa);
        CHECK(Mmu::address(table_entry(pa)) == pa && Mmu::address(page_entry(pa)) == pa);
        CHECK((table_entry(pa) & 0xCFF) == 1 && (page_entry(pa) & 0xCFF) == 7);
    }
}

enum class Before { fresh, used, faulted, stalled };
static const Before all_before[] = {Before::fresh, Before::used, Before::faulted, Before::stalled};
static const char *const name_before[] = {"fresh", "used", "faulted", "stalled"};

/* A unit with the old table (one page) in the state that is asked for, and a new table with another page there. */
static void prepare(Mmu &m, Before before, uint64_t fresh_table) {
    m.map(0x10000, 0x11000, 0x00400000, 0x50000000);
    m.map(fresh_table, 0x2AAAA000, 0x00400000, 0x3BBBBB000);
    if (before == Before::fresh) return;
    m.table = 0x10001;
    m.paging = true;
    CHECK(m.access(0x00400010, true) == 0x50000010);
    if (before == Before::faulted) CHECK(m.access(0x00800000, false) == -1 && m.faulted);
    if (before == Before::stalled) m.stalled = true;
}

/* Added after the delivery (PROVENANCE.md): an address that no word can name must not become another one. */
static void test_addresses_too_high() {
    using namespace malum::iommu;
    scene = "addresses from 2^34 on";
    static_assert(table_entry(0x400000000) == 0 && page_entry(0x400000000) == 0);
    for (int bit = 34; bit < 64; ++bit)
        for (uint64_t low : {uint64_t{0}, uint64_t{0x1000}, uint64_t{0x3FFFFF000}}) {
            const uint64_t pa = uint64_t{1} << bit | low;
            CHECK(table_entry(pa) == 0 && page_entry(pa) == 0);
        }
    for (Before before : all_before) {
        Mmu m;
        Clock<Mmu> env{m};
        prepare(m, before, 0x20000);
        const uint32_t table = m.table;
        const bool paging = m.paging, stalled = m.stalled, faulted = m.faulted;
        CHECK(!start(m, Mmu::base, 0x400000000, env));
        CHECK(m.table == table && m.paging == paging && m.stalled == stalled && m.faulted == faulted);
        CHECK(m.wrong.empty());
    }
}

static void test_start() {
    for (uint64_t table : {uint64_t{0x20000}, uint64_t{0x100000000}, uint64_t{0x3FFFFF000}})
        for (Before before : all_before) {
            scene = std::string("start, ") + name_before[static_cast<int>(before)];
            Mmu m;
            Clock<Mmu> env{m};
            prepare(m, before, table);
            CHECK(malum::iommu::start(m, Mmu::base, table, env));
            CHECK(m.wrong.empty());
            CHECK(env.longest <= 1000);
            CHECK(m.paging && !m.stalled && !m.faulted && !m.busy && m.raw == 0);
            CHECK(m.access(0x00400010, true) ==
                  0x3BBBBB010); /* the new page: nothing of the old table is kept */
            CHECK(m.access(0x00400020, false) == 0x3BBBBB020);

            /* the tables change */
            m.map(table, 0x2AAAA000, 0x00400000, 0x60000000);
            CHECK(m.access(0x00400010, true) == 0x3BBBBB010);
            malum::iommu::forget(m, Mmu::base);
            CHECK(m.access(0x00400010, true) == 0x60000010);
        }

    /* Each thing that is waited for does not happen. */
    const struct {
        Before before;
        int deaf;
    } hopeless[] = {{Before::fresh, 0},   {Before::used, 2},    {Before::used, 3},
                    {Before::stalled, 3}, {Before::faulted, 6}, {Before::faulted, 0}};
    for (const auto &h : hopeless) {
        scene = std::string("start, ") + name_before[static_cast<int>(h.before)] + ", deaf to " +
                std::to_string(h.deaf);
        Mmu m;
        Clock<Mmu> env{m};
        prepare(m, h.before, 0x20000);
        m.deaf = h.deaf;
        CHECK(!malum::iommu::start(m, Mmu::base, 0x20000, env));
        CHECK(m.wrong.empty());
    }
    for (Before before : all_before) {
        scene = std::string("start, table not taken, ") + name_before[static_cast<int>(before)];
        Mmu m;
        Clock<Mmu> env{m};
        prepare(m, before, 0x20000);
        m.deaf_table = true;
        CHECK(!malum::iommu::start(m, Mmu::base, 0x20000, env));
        CHECK(m.wrong.empty());
    }
}

static void test_start_after_error() {
    scene = "start, in use, with an old bus error";
    Mmu m;
    Clock<Mmu> env{m};
    prepare(m, Before::used, 0x20000);
    m.raw = 2;
    CHECK(malum::iommu::start(m, Mmu::base, 0x20000, env));
    const auto f = malum::iommu::take_fault(m, Mmu::base);
    CHECK(!f.page && !f.bus && m.wrong.empty());
}

static void test_fault() {
    for (uint32_t raw = 0; raw < 4; ++raw) { /* p. 542: bit 0 page fault, bit 1 bus error */
        scene = "take_fault, " + std::to_string(raw);
        Mmu m;
        m.raw = raw;
        m.fault_address = 0x12345678;
        auto f = malum::iommu::take_fault(m, Mmu::base);
        CHECK(f.page == ((raw & 1) != 0) && f.bus == ((raw & 2) != 0));
        CHECK(f.address == (raw & 1 ? 0x12345678u : 0u));
        f = malum::iommu::take_fault(m, Mmu::base);
        CHECK(!f.page && !f.bus && f.address == 0);
        CHECK(m.wrong.empty());
    }
    scene = "take_fault, from an access";
    Mmu m;
    prepare(m, Before::used, 0x20000);
    CHECK(m.access(0x00C01234, false) == -1);
    const auto f = malum::iommu::take_fault(m, Mmu::base);
    CHECK(f.page && !f.bus && f.address == 0x00C01234);
}

/* --------------------------------------------- PMU, CRU and the domains --------------------------------------------- */

struct Board;
struct Pmu {
    Board &b;
    uint32_t rd32(uint32_t);
    void wr32(uint32_t, uint32_t);
};
struct Cru {
    Board &b;
    uint32_t rd32(uint32_t);
    void wr32(uint32_t, uint32_t);
};
struct Part { /* the interface has one type for both */
    Board &b;
    bool is_pmu;
    uint32_t rd32(uint32_t o) { return is_pmu ? Pmu{b}.rd32(o) : Cru{b}.rd32(o); }
    void wr32(uint32_t o, uint32_t v) {
        if (is_pmu)
            Pmu{b}.wr32(o, v);
        else
            Cru{b}.wr32(o, v);
    }
};

/* What can fail to happen, for each domain */
enum Stuck { nothing, power_on, power_off, repair, answer, idle, answer_end, idle_end };

struct Dom {
    const char *name;
    int power, fix, bus; /* bits: pp. 1195 and 1206; 1239 and 1266; 1180, 1184 and 1187. -1: has none */
    bool up = false, fixed = false, answered = false, resting = false;
    int power_timer = 0, fix_timer = 0, bus_timer = 0;
    Stuck stuck = nothing;
    int times_off = 0, times_on = 0;
};

struct Board {
    /* Values out of reset: p. 1105, 1106, 1108 and 37. */
    uint32_t idle_request = 0, power_switch = 0xFFF9, repair_on = 0;
    uint32_t clksel89 = 0x8100, clksel90 = 0x1801, clksel91 = 1, clksel98 = 0x21, gate40 = 0, gate44 = 0,
             reset40 = 0;
    Dom vcodec{"VD_VCODEC", 2, -1, -1}, vdpu{"PD_VDPU", 10, 9, 8}, dec{"PD_RKVDEC0", 8, 7, 6};

    bool garbage =
        true; /* the core's state is unknown: no reset with power and clocks since the power came */
    int reset_time = 0;
    bool old_job = false; /* it still writes to memory */
    std::string wrong;
    void bad(const std::string &what) {
        if (wrong.empty()) wrong = what;
    }

    Dom *all[3] = {&vcodec, &vdpu, &dec};

    static bool live(uint32_t field) { return field != 2; } /* AUPLL may stand still: the code cannot know */
    bool vdpu_clocks() const { return !(gate44 & 0x77) && live(clksel98 >> 5 & 3); } /* pp. 146, 89 */
    bool dec_clocks() const {                                                        /* pp. 143, 86-87 */
        return !(gate40 & 0x3FF) && live(clksel89 >> 7 & 3) && live(clksel89 >> 14 & 3) &&
               live(clksel90 >> 11 & 3);
    }
    bool bus_works(const Dom &d) const {
        if (!d.up) return false;
        if (&d == &vdpu) return vdpu_clocks();
        /* table 7-3, p. 1269: PD_VDPU on, with the clock of its bus unit */
        return dec_clocks() && !(reset40 & 0x60) && vdpu.up && vdpu_clocks() && !vdpu.resting;
    }
    void tick() {
        for (Dom *d : all) {
            const bool want = !(power_switch >> d->power & 1);
            if (want == d->up)
                d->power_timer = 0;
            else if (d->stuck != (want ? power_on : power_off) && ++d->power_timer == 20) {
                d->up = want;
                d->power_timer = 0;
                d->fixed = false;
                if (want)
                    ++d->times_on;
                else
                    ++d->times_off;
                d->fix_timer = 0;
                if (d == &dec) {
                    garbage = true;
                    if (!want) old_job = false;
                }
                if (!want) d->answered = d->resting = false;
            }
            if (d->up && d->fix >= 0 && !d->fixed && (repair_on >> d->fix & 1) && d->stuck != repair &&
                ++d->fix_timer == 30)
                d->fixed = true;
            if (d->bus < 0 || !bus_works(*d)) continue;
            const bool rest = idle_request >> d->bus & 1;
            if (d->answered == rest && d->resting == rest) {
                d->bus_timer = 0;
                continue;
            }
            ++d->bus_timer;
            if (d->bus_timer >= 5 && d->stuck != (rest ? answer : answer_end)) d->answered = rest;
            if (d->bus_timer >= 9 && d->stuck != (rest ? idle : idle_end)) d->resting = rest;
            if (d->answered == rest && d->resting == rest) d->bus_timer = 0;
        }
        if (dec.up && dec_clocks() && (reset40 & 0x3FC) == 0x3FC) {
            if (++reset_time >= 5) garbage = false;
        } else
            reset_time = 0;
    }
    bool usable() const {
        return vcodec.up && vdpu.up && vdpu.fixed && dec.up && dec.fixed && vdpu_clocks() && dec_clocks() &&
               !vdpu.answered && !vdpu.resting && !dec.answered && !dec.resting && !(reset40 & 0x3FC) &&
               !garbage && !(idle_request & 0x140);
    }
};

/* The upper half names the bits that change: every register that is written here has that. */
static void put(Board &b, uint32_t &reg, uint32_t value, uint32_t ours, const char *name) {
    const uint32_t mask = value >> 16;
    if (mask & ~ours) b.bad(std::string(name) + ": bits that are not the decoder's");
    if (value & 0xFFFF & ~mask) b.bad(std::string(name) + ": a value without its write enable");
    reg = (reg & ~mask) | (value & mask);
}

uint32_t Pmu::rd32(uint32_t offset) {
    uint32_t v = 0;
    switch (offset) {
    case 0x810C:
        return b.idle_request;
    case 0x814C:
        return b.power_switch;
    case 0x8204:
        return b.repair_on;
    case 0x8118:
        for (Dom *d : b.all)
            if (d->bus >= 0) v |= uint32_t{d->answered} << d->bus;
        return v;
    case 0x8120:
        for (Dom *d : b.all)
            if (d->bus >= 0) v |= uint32_t{d->resting} << d->bus;
        return v;
    case 0x8180:
        v = 0x00FFFAFB;
        for (Dom *d : b.all)
            v = (v & ~(1u << d->power)) | uint32_t{!d->up} << d->power;
        return v;
    case 0x8290:
        for (Dom *d : b.all)
            if (d->fix >= 0) v |= uint32_t{d->fixed} << d->fix;
        return v;
    }
    b.bad("PMU: read of another register");
    return 0;
}
void Pmu::wr32(uint32_t offset, uint32_t value) {
    switch (offset) {
    case 0x810C:
        put(b, b.idle_request, value, 1u << 8 | 1u << 6, "idle request");
        return;
    case 0x8204:
        put(b, b.repair_on, value, 1u << 9 | 1u << 7, "memory repair");
        return;
    case 0x814C: {
        const uint32_t before = b.power_switch;
        put(b, b.power_switch, value, 1u << 10 | 1u << 8 | 1u << 2, "power switch");
        const uint32_t on = before & ~b.power_switch, off = b.power_switch & ~before;
        if ((on & 1u << 10) && !(b.repair_on & 1u << 9)) b.bad("PD_VDPU on without repair"); /* p. 1269 */
        if (on & 1u << 8) {
            if (!(b.repair_on & 1u << 7)) b.bad("PD_RKVDEC0 on without repair"); /* p. 1269 */
            if (!b.vcodec.up) b.bad("PD_RKVDEC0 on before VD_VCODEC");
            if (!b.vdpu.up || !b.vdpu.fixed || b.vdpu.resting)
                b.bad("PD_RKVDEC0 on before PD_VDPU"); /* table 7-3 */
        }
        if (off & 1u << 8 && !(b.dec.answered && b.dec.resting && (b.idle_request & 1u << 6)))
            b.bad("PD_RKVDEC0 off while its bus unit was not at rest"); /* p. 1269 */
        if (off & (1u << 10 | 1u << 2)) b.bad("a domain that others use was switched off");
        return;
    }
    }
    b.bad("PMU: write to another register");
}
uint32_t Cru::rd32(uint32_t offset) {
    switch (offset) {
    case 0x464:
        return b.clksel89;
    case 0x468:
        return b.clksel90;
    case 0x46C:
        return b.clksel91;
    case 0x488:
        return b.clksel98;
    case 0x8A0:
        return b.gate40;
    case 0x8B0:
        return b.gate44;
    case 0xAA0:
        return b.reset40;
    }
    b.bad("CRU: read of another register");
    return 0;
}
void Cru::wr32(uint32_t offset, uint32_t value) {
    switch (offset) {
    case 0x464:
        put(b, b.clksel89, value, 0xFFFF, "CLKSEL_CON89");
        return;
    case 0x468:
        put(b, b.clksel90, value, 0x1FFF, "CLKSEL_CON90");
        return;
    case 0x46C:
        put(b, b.clksel91, value, 0x003F, "CLKSEL_CON91");
        return;
    case 0x488:
        put(b, b.clksel98, value, 0x067F, "CLKSEL_CON98");
        return; /* not aclk_vdpu_low_root, 8:7 */
    case 0x8A0:
        put(b, b.gate40, value, 0x03FF, "GATE_CON40");
        return;
    case 0x8B0:
        put(b, b.gate44, value, 0x0077, "GATE_CON44");
        return; /* not the JPEG units' and the VPU's */
    case 0xAA0:
        if ((value >> 16 & value & 0x3FC) && b.dec.up) b.bad("reset of a core that has power");
        put(b, b.reset40, value, 0x03FC, "SOFTRST_CON40");
        return;
    }
    b.bad("CRU: write to another register");
}

/* MHz, from the fields as pp. 86-89 describe them, with GPLL at 1188 and CPLL at 1500 [M]; 0 for other sources. */
static uint32_t pll(uint32_t source, uint32_t div) {
    return (source == 0 ? 1188u : source == 1 ? 1500u : 0u) / (div + 1);
}
static void check_speeds(const Board &b) {
    CHECK(pll(b.clksel91 >> 5 & 1, b.clksel91 & 31) == 594);       /* core */
    CHECK(pll(b.clksel90 >> 5 & 1, b.clksel90 & 31) == 594);       /* ca */
    CHECK(pll(b.clksel90 >> 11 & 3, b.clksel90 >> 6 & 31) == 594); /* hevc_ca */
    CHECK(pll(b.clksel89 >> 7 & 3, b.clksel89 >> 2 & 31) == 750);  /* aclk of RKVDEC0 */
    CHECK(pll(b.clksel89 >> 14 & 3, b.clksel89 >> 9 & 31) == 750); /* aclk of the CCU */
    CHECK(pll(b.clksel98 >> 5 & 3, b.clksel98 & 31) == 750);       /* aclk of PD_VDPU */
    CHECK((b.clksel89 & 3) == 0 && (b.clksel98 >> 9 & 3) == 0);    /* hclk: the 200 MHz source */
}

static void lift(Dom &d) {
    d.up = true;
    d.fixed = d.fix >= 0;
}

enum class Power { all_off, outer_on, all_on, vcodec_off };
static const Power all_power[] = {Power::all_off, Power::outer_on, Power::all_on, Power::vcodec_off};
static const char *const name_power[] = {"all off", "outer domains on", "all on", "VD_VCODEC off too"};

/* `noise` goes into every bit that is not the decoder's, to see that it stays. */
static void set_up(Board &b, Power p, uint32_t noise) {
    b.idle_request = noise & 0xFEBF;
    b.repair_on = noise & 0xFD7E;
    b.power_switch = (noise & 0xFAFB) | 0x500;
    b.gate40 = noise & 0xFC00;
    b.gate44 = noise & 0xFF88;
    b.reset40 = noise & 0xFC03;
    b.clksel98 = (noise & 0xF980) | 0x21;
    if (p == Power::vcodec_off)
        b.power_switch |= 4;
    else
        b.vcodec.up = true;
    if (p == Power::outer_on || p == Power::all_on) {
        b.power_switch &= ~0x400u;
        lift(b.vdpu);
        b.repair_on |= 0x200;
    }
    if (p == Power::all_on) {
        b.power_switch &= ~0x100u;
        lift(b.dec);
        b.repair_on |= 0x80;
        b.garbage = false;
    }
}
static bool noise_stays(const Board &b, uint32_t noise) {
    return (b.idle_request & 0xFEBF) == (noise & 0xFEBF) && (b.repair_on & 0xFD7F) == (noise & 0xFD7E) &&
           (b.power_switch & 0xFAFB) == (noise & 0xFAFB) && (b.gate40 & 0xFC00) == (noise & 0xFC00) &&
           (b.gate44 & 0xFF88) == (noise & 0xFF88) && (b.reset40 & 0xFC03) == (noise & 0xFC03) &&
           (b.clksel98 & 0xF980) == (noise & 0xF980);
}

static const char *call_on(Board &b) {
    Part pmu{b, true}, cru{b, false};
    Clock<Board> env{b};
    const char *what = malum::vdec_power::on(pmu, cru, env);
    CHECK(env.longest <= 10000);
    return what;
}
static const char *call_restart(Board &b) {
    Part pmu{b, true}, cru{b, false};
    Clock<Board> env{b};
    const char *what = malum::vdec_power::restart(pmu, cru, env);
    CHECK(env.longest <= 10000);
    return what;
}

static void test_on() {
    for (uint32_t noise : {0u, 0xFFFFu, 0xA5A5u, 0x5A5Au})
        for (Power p : all_power) {
            scene =
                std::string("on, ") + name_power[static_cast<int>(p)] + ", noise " + std::to_string(noise);
            Board b;
            set_up(b, p, noise);
            const char *what = call_on(b);
            CHECK(what == nullptr);
            if (what) std::printf("  %s\n", what);
            CHECK(b.wrong.empty());
            if (!b.wrong.empty()) std::printf("  %s\n", b.wrong.c_str());
            CHECK(b.usable());
            check_speeds(b);
            CHECK(noise_stays(b, noise));
            /* what was on has stayed on */
            CHECK(b.vcodec.times_off + b.vdpu.times_off + b.dec.times_off == 0);
            CHECK(b.dec.times_on == (p == Power::all_on ? 0 : 1));
            CHECK(b.vdpu.times_on == (p == Power::all_on || p == Power::outer_on ? 0 : 1));

            CHECK(call_on(b) == nullptr && b.wrong.empty() && b.usable()); /* and once more */
            CHECK(b.vcodec.times_off + b.vdpu.times_off + b.dec.times_off == 0);
        }

    scene = "on, all has power, but bus units at rest, clocks stopped and resets held";
    {
        Board b;
        set_up(b, Power::all_on, 0);
        b.idle_request = 0x140;
        b.vdpu.answered = b.vdpu.resting = b.dec.answered = b.dec.resting = true;
        b.gate40 = 0x3FF;
        b.gate44 = 0x77;
        b.reset40 = 0x3FC;
        CHECK(call_on(b) == nullptr && b.wrong.empty() && b.usable());
        CHECK(b.dec.times_off == 0);
    }

    /* Each thing that is waited for does not happen. The text names the domain. */
    const struct {
        Dom Board::*dom;
        Stuck stuck;
        Power from;
    } hopeless[] = {
        {&Board::vcodec, power_on, Power::vcodec_off}, {&Board::vdpu, power_on, Power::all_off},
        {&Board::vdpu, repair, Power::all_off},        {&Board::vdpu, answer_end, Power::outer_on},
        {&Board::vdpu, idle_end, Power::outer_on},     {&Board::dec, power_on, Power::outer_on},
        {&Board::dec, repair, Power::outer_on},        {&Board::dec, answer_end, Power::all_on},
        {&Board::dec, idle_end, Power::all_on}};
    for (const auto &h : hopeless) {
        Board b;
        set_up(b, h.from, 0);
        Dom &d = b.*h.dom;
        d.stuck = h.stuck;
        if (h.stuck == answer_end || h.stuck == idle_end) {
            b.idle_request |= 1u << d.bus;
            d.answered = d.resting = true;
        }
        scene = std::string("on, ") + d.name + " stuck at " + std::to_string(h.stuck);
        const char *what = call_on(b);
        CHECK(what != nullptr && std::strstr(what, d.name) == what);
        CHECK(what && std::strstr(what, h.stuck == power_on ? "power"
                                        : h.stuck == repair ? "repair"
                                                            : "bus unit"));
        CHECK(b.wrong.empty());
        CHECK(&d == &b.dec || b.dec.times_on == 0); /* nothing further in was switched on */
        /* A second call does not take it for done, and a third one ends well when it has come loose. */
        what = call_on(b);
        CHECK(what != nullptr && std::strstr(what, d.name) == what);
        d.stuck = nothing;
        CHECK(call_on(b) == nullptr && b.wrong.empty() && b.usable());
    }
}

static void test_restart() {
    for (uint32_t noise : {0u, 0xFFFFu, 0xA5A5u}) {
        scene = "restart, noise " + std::to_string(noise);
        Board b;
        set_up(b, Power::all_off, noise);
        CHECK(call_on(b) == nullptr);
        for (int round = 1; round <= 3; ++round) {
            b.old_job = true;
            const char *what = call_restart(b);
            CHECK(what == nullptr);
            if (what) std::printf("  %s\n", what);
            CHECK(b.wrong.empty()); /* the model watches that the bus unit is at rest before the power goes */
            if (!b.wrong.empty()) std::printf("  %s\n", b.wrong.c_str());
            CHECK(!b.old_job && b.usable());
            CHECK(b.dec.times_off == round);
            CHECK(b.vcodec.times_off == 0 && b.vdpu.times_off == 0);
            check_speeds(b);
            CHECK(noise_stays(b, noise));
        }
    }

    for (Stuck s : {answer, idle, power_off, power_on, repair, answer_end, idle_end}) {
        scene = "restart, stuck at " + std::to_string(s);
        Board b;
        set_up(b, Power::all_off, 0);
        CHECK(call_on(b) == nullptr);
        b.old_job = true;
        b.dec.stuck = s;
        const char *what = call_restart(b);
        CHECK(what != nullptr && std::strstr(what, "PD_RKVDEC0") == what);
        CHECK(b.wrong.empty());
        if (s == answer || s == idle)
            CHECK(b.dec.times_off == 0 && (b.idle_request & 0x40)); /* the request stays */
        CHECK(b.vcodec.times_off == 0 && b.vdpu.times_off == 0);
        b.dec.stuck = nothing; /* what was stuck comes loose, and it is tried again */
        CHECK(call_restart(b) == nullptr);
        CHECK(b.wrong.empty() && !b.old_job && b.usable());
    }
}

int main() {
    test_entries();
    test_addresses_too_high();
    test_start();
    test_start_after_error();
    test_fault();
    test_on();
    test_restart();
    std::printf("%d checks, %d failed\n", checks, failures);
    return failures ? 1 : 0;
}
