/* Host test driver for Phase 8 (RP1 40-pin header: GPIO, I2C, SPI, PL011 UART,
 * RP1 PCIe2 endpoint discovery, firmware FDT header/target discovery).
 * Ported from Pectin (github.com/Cosmo/pectin, 60541f9) by Cosmo; used with permission.
 */

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <map>
#include <string>
#include <vector>

#include "firmware_fdt.hpp"
#include "header_config.hpp"
#include "header_pins.hpp"
#include "header_requests.hpp"
#include "i2c_transaction.hpp"
#include "rp1_endpoint.hpp"
#include "rp1_targets.hpp"
#include "serial_line.hpp"
#include "spi_ssi.hpp"

namespace {

int g_failures = 0;

#define CHECK(cond)                                                                                          \
    do {                                                                                                     \
        if (!(cond)) {                                                                                       \
            std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                             \
            ++g_failures;                                                                                    \
        }                                                                                                    \
    } while (0)

struct FdtBuilder {
    std::vector<uint8_t> structs;
    std::vector<uint8_t> strings;

    static void push_be32(std::vector<uint8_t> &buf, uint32_t v) {
        buf.push_back(static_cast<uint8_t>((v >> 24) & 0xffu));
        buf.push_back(static_cast<uint8_t>((v >> 16) & 0xffu));
        buf.push_back(static_cast<uint8_t>((v >> 8) & 0xffu));
        buf.push_back(static_cast<uint8_t>(v & 0xffu));
    }

    static void pad4(std::vector<uint8_t> &buf) {
        while (buf.size() & 3u)
            buf.push_back(0u);
    }

    uint32_t add_string(const char *s) {
        const uint32_t off = static_cast<uint32_t>(strings.size());
        const size_t n = std::strlen(s);
        strings.insert(strings.end(), s, s + n + 1);
        return off;
    }

    void begin_node(const char *name) {
        push_be32(structs, 1u);
        const size_t n = std::strlen(name);
        structs.insert(structs.end(), name, name + n + 1);
        pad4(structs);
    }

    void end_node() { push_be32(structs, 2u); }

    void prop_bytes(const char *name, const uint8_t *data, size_t len) {
        push_be32(structs, 3u);
        push_be32(structs, static_cast<uint32_t>(len));
        push_be32(structs, add_string(name));
        structs.insert(structs.end(), data, data + len);
        pad4(structs);
    }

    void prop_str(const char *name, const char *val) {
        prop_bytes(name, reinterpret_cast<const uint8_t *>(val), std::strlen(val) + 1);
    }

    void prop_u32(const char *name, uint32_t v) {
        uint8_t b[4] = {
            static_cast<uint8_t>((v >> 24) & 0xffu),
            static_cast<uint8_t>((v >> 16) & 0xffu),
            static_cast<uint8_t>((v >> 8) & 0xffu),
            static_cast<uint8_t>(v & 0xffu),
        };
        prop_bytes(name, b, 4);
    }

    void prop_u32_list(const char *name, const std::vector<uint32_t> &vals) {
        std::vector<uint8_t> b;
        b.reserve(vals.size() * 4);
        for (uint32_t v : vals)
            push_be32(b, v);
        prop_bytes(name, b.data(), b.size());
    }

    std::vector<uint8_t> finish() {
        push_be32(structs, 9u); // FDT_END
        constexpr uint32_t hdr_size = 40u;
        constexpr uint32_t rsv_size = 16u;
        const uint32_t off_struct = hdr_size + rsv_size;
        const uint32_t off_strings = off_struct + static_cast<uint32_t>(structs.size());
        const uint32_t total = off_strings + static_cast<uint32_t>(strings.size());

        std::vector<uint8_t> blob;
        blob.reserve(total);
        push_be32(blob, 0xd00dfeedU);
        push_be32(blob, total);
        push_be32(blob, off_struct);
        push_be32(blob, off_strings);
        push_be32(blob, hdr_size);
        push_be32(blob, 17u);
        push_be32(blob, 16u);
        push_be32(blob, 0u);
        push_be32(blob, static_cast<uint32_t>(strings.size()));
        push_be32(blob, static_cast<uint32_t>(structs.size()));
        blob.insert(blob.end(), rsv_size, 0u);
        blob.insert(blob.end(), structs.begin(), structs.end());
        blob.insert(blob.end(), strings.begin(), strings.end());
        return blob;
    }
};

void test_serial_line() {
    using namespace ravyn::serial;
    // 115200 baud (rate in half-units = 230400): 50MHz / (16 * 115200) = 27.1267 -> 27*64 + 8 = 1736
    Line l{115200u * 2u, 16u, 1u, 2u, false};
    CHECK(l.valid());
    CHECK(l.divisor() == 1736u);
    CHECK(l.format() == ((3u << 5) | 16u));

    // Parity odd (2), even (3), mark (4), space (5) and 2 stop bits (4) + break
    Line l2{9600u * 2u, 14u, 3u, 4u, true};
    CHECK(l2.valid());
    CHECK((l2.format() & 1u) == 1u); // break
    CHECK((l2.format() & 8u) == 8u); // 2 stop bits
    CHECK((l2.format() & 6u) == 6u); // parity enable + even

    // Invalid parameters
    CHECK(!(Line{0u, 16u, 1u, 2u, false}).valid());
    CHECK(!(Line{115200u * 2u, 15u, 1u, 2u, false}).valid()); // odd half-bits
    CHECK(!(Line{115200u * 2u, 16u, 0u, 2u, false}).valid());
    CHECK(!(Line{115200u * 2u, 16u, 1u, 3u, false}).valid());

    // Receive events
    CHECK(receiveEvent(0x41u) == kPdEValidDataByte);
    CHECK(receiveEvent(0x841u) == pd_op(26));
    CHECK(receiveEvent(0x400u) == kPdRs232ELineBreak);
    CHECK(receiveEvent(0x200u) == pd_op(24));
    CHECK(receiveEvent(0x100u) == pd_op(23));

    // Queue FIFO
    Queue q{};
    CHECK(q.event() == kPdEEoq);
    CHECK((q.flags() & kPdSTxqEmpty) != 0u);
    q.push(0x41u);
    q.push(0x142u);
    CHECK(q.count == 2u);
    CHECK(q.event() == kPdEValidDataByte);
    CHECK(q.pop() == 0x41u);
    CHECK(q.event() == pd_op(23));
    CHECK(q.pop() == 0x42u);
    CHECK(q.count == 0u);
    q.clear();
    CHECK(q.event() == kPdEEoq);
}

void test_header_pins_and_requests() {
    using namespace ravyn::header;

    CHECK(bit(0) == 1u);
    CHECK(bit(27) == (1u << 27));
    CHECK(bit(28) == 0u);

    // Claims ownership, reservation & save/restore with mock RP1 GPIO bank
    struct MockReg {
        std::map<uint32_t, uint32_t> m;
        uint32_t rd32(uint32_t off) const {
            auto it = m.find(off);
            return it == m.end() ? 0u : it->second;
        }
        void wr32(uint32_t off, uint32_t v) { m[off] = v & ~(1u << 28); }
    };
    MockReg ctrl{}, pads{}, rio{};
    // Put pins 2,3,4 in reset/disabled funcsel=31 so bank.available() is true
    ctrl.m[Bank<MockReg>::ctrl(2)] = 31u;
    ctrl.m[Bank<MockReg>::ctrl(3)] = 31u;
    ctrl.m[Bank<MockReg>::ctrl(4)] = 31u;
    Bank<MockReg> bank{ctrl, pads, rio};

    Claims c{};
    c.reserved = bit(2) | bit(3);
    int c1 = 1, c2 = 2;
    CHECK(!c.claim(bank, 2, &c1, 0, false, false)); // reserved
    CHECK(c.claim(bank, 4, &c1, 0, true, true));
    CHECK(!c.claim(bank, 4, &c2, 0, false, false)); // already owned by c1
    CHECK(c.owner[4] == &c1 && (c.outputs & bit(4)) != 0u);
    c.release(bank, 4, &c2); // wrong client -> ignored
    CHECK(c.owner[4] == &c1);
    c.release(bank, 4, &c1);
    CHECK(c.owner[4] == nullptr && (c.used & bit(4)) == 0u);
    CHECK(c.claim(bank, 4, &c2, 0, false, false));
    c.release(bank, 4, &c2);

    // Port op filtering
    CHECK(accepts(Interface::gpio, RP1Inventory));
    CHECK(accepts(Interface::gpio, RP1Claim));
    CHECK(accepts(Interface::gpio, RP1Edges));
    CHECK(accepts(Interface::gpio, RP1Watch));
    CHECK(!accepts(Interface::gpio, RP1I2CTransfer));
    CHECK(!accepts(Interface::gpio, RP1SPITransfer));

    CHECK(accepts(Interface::i2c, RP1Inventory));
    CHECK(accepts(Interface::i2c, RP1I2CTransfer));
    CHECK(!accepts(Interface::i2c, RP1Claim));

    CHECK(accepts(Interface::spi, RP1Inventory));
    CHECK(accepts(Interface::spi, RP1SPITransfer));
    CHECK(!accepts(Interface::spi, RP1I2CTransfer));

    // Request validation
    RP1Request r{};
    r.version = RP1Version;
    CHECK(valid(RP1Inventory, r));
    r.target = 1;
    CHECK(!valid(RP1Inventory, r)); // inventory requires target == 0

    // GPIO claim input vs output
    r = {};
    r.version = RP1Version;
    r.target = 17;
    r.direction = RP1Input;
    r.bias = RP1PullUp;
    CHECK(valid(RP1Claim, r));
    r.level = 1;
    CHECK(!valid(RP1Claim, r)); // input cannot set level

    r = {};
    r.version = RP1Version;
    r.target = 17;
    r.direction = RP1Output;
    r.level = 1;
    CHECK(valid(RP1Claim, r));
    r.bias = RP1PullUp;
    CHECK(!valid(RP1Claim, r)); // output cannot set bias

    // Edges timeout bounds
    r = {};
    r.version = RP1Version;
    r.target = 17;
    r.timeoutMs = 500;
    CHECK(valid(RP1Edges, r));
    r.timeoutMs = 1001;
    CHECK(!valid(RP1Edges, r));
    r.timeoutMs = 10;
    CHECK(!valid(RP1Read, r));

    // I2C transfer validation
    r = {};
    r.version = RP1Version;
    r.target = 0x50;
    r.writeCount = 1;
    r.readCount = 4;
    CHECK(valid(RP1I2CTransfer, r));
    r.target = 0x07;
    CHECK(!valid(RP1I2CTransfer, r)); // reserved 7-bit address
    r.target = 0x78;
    CHECK(!valid(RP1I2CTransfer, r));

    // SPI transfer validation
    r = {};
    r.version = RP1Version;
    r.target = 0;
    r.mode = 3;
    r.hz = 1000000;
    r.writeCount = 4;
    r.readCount = 4;
    CHECK(valid(RP1SPITransfer, r));
    r.readCount = 3;
    CHECK(!valid(RP1SPITransfer, r)); // full-duplex requires readCount == writeCount
    r.readCount = 4;
    r.mode = 4;
    CHECK(!valid(RP1SPITransfer, r));
    r.mode = 0;
    r.target = 2;
    CHECK(!valid(RP1SPITransfer, r));
}

void test_i2c_transaction() {
    using namespace ravyn::i2c;

    struct MockI2C {
        bool enabled = false;
        bool nack = false;
        uint32_t tar = 0;
        uint32_t raw_intr = 0;
        uint32_t abrt_src = 0;
        std::vector<uint8_t> written;
        std::vector<uint8_t> reply;
        std::vector<uint8_t> rx_fifo;
        size_t reply_pos = 0;

        uint32_t rd32(uint32_t off) {
            switch (off) {
            case kDwIcEnableStatus:
                return enabled ? 1u : 0u;
            case kDwIcEnable:
                return enabled ? 1u : 0u;
            case kDwIcStatus: {
                uint32_t s = kDwStatusTfnf;
                if (!rx_fifo.empty()) s |= kDwStatusRfne;
                return s;
            }
            case kDwIcRawIntrStat:
                return raw_intr;
            case kDwIcTxAbrtSource:
                return abrt_src;
            case kDwIcClrIntr:
                raw_intr = 0;
                abrt_src = 0;
                return 0;
            case kDwIcDataCmd: {
                uint8_t v = rx_fifo.front();
                rx_fifo.erase(rx_fifo.begin());
                return v;
            }
            default:
                return 0;
            }
        }
        void wr32(uint32_t off, uint32_t val) {
            if (off == kDwIcEnable) {
                enabled = (val & 1u) != 0u;
            } else if (off == kDwIcTar) {
                tar = val;
            } else if (off == kDwIcDataCmd) {
                if (nack) {
                    raw_intr |= kDwIntrTxAbrt;
                    abrt_src |= 1u;
                    return;
                }
                if (val & kDwCmdRead) {
                    uint8_t b = reply_pos < reply.size() ? reply[reply_pos++] : 0xffu;
                    rx_fifo.push_back(b);
                } else {
                    written.push_back(static_cast<uint8_t>(val & 0xffu));
                }
                if (val & kDwCmdStop) raw_intr |= kDwIntrStopDet;
            }
        }
    };

    uint64_t ticks = 0;
    auto now = [&]() { return ++ticks; };

    // Combined write + read
    MockI2C io{};
    io.reply = {0xde, 0xad};
    const uint8_t tx[1] = {0x0f};
    uint8_t rx[2] = {};
    auto res = transfer(io, now, 200000000u, 400000u, 0x48u, tx, 1, rx, 2);
    CHECK(res == Result::success);
    CHECK(io.tar == 0x48u);
    CHECK(io.written.size() == 1 && io.written[0] == 0x0f);
    CHECK(rx[0] == 0xde && rx[1] == 0xad);
    CHECK(!io.enabled);

    // 7-bit address NACK -> noDevice
    MockI2C nack_io{};
    nack_io.nack = true;
    res = transfer(nack_io, now, 200000000u, 100000u, 0x49u, tx, 1, nullptr, 0);
    CHECK(res == Result::noDevice);
    CHECK(!nack_io.enabled);

    // Invalid rate
    res = transfer(io, now, 200000000u, 250000u, 0x48u, tx, 1, nullptr, 0);
    CHECK(res == Result::failed);
}

void test_spi_ssi() {
    using namespace ravyn::spi;

    CHECK(divisor(200000000u, 1000000u) == 200u);
    CHECK(divisor(200000000u, 200000000u) == 2u);
    CHECK(divisor(200000000u, 0u) == 0u);
    CHECK(divisor(0u, 1000000u) == 0u);

    struct MockSPI {
        uint32_t ctrlr0 = 0;
        uint32_t div = 0;
        uint32_t ser = 0;
        bool en = false;
        std::vector<uint8_t> rx_fifo;

        uint32_t rd32(uint32_t off) {
            switch (off) {
            case 0x00:
                return ctrlr0;
            case 0x28: {
                uint32_t sr = 2u;               // TFNF
                if (!rx_fifo.empty()) sr |= 8u; // RFNE
                return sr;
            }
            case 0x60: {
                uint8_t v = rx_fifo.front();
                rx_fifo.erase(rx_fifo.begin());
                return v;
            }
            default:
                return 0;
            }
        }
        void wr32(uint32_t off, uint32_t val) {
            if (off == 0x00)
                ctrlr0 = val & 0x001f00c0u; // simulate DFS_32 hardware
            else if (off == 0x08)
                en = (val != 0);
            else if (off == 0x10)
                ser = val;
            else if (off == 0x14)
                div = val;
            else if (off == 0x60)
                rx_fifo.push_back(static_cast<uint8_t>((val & 0xffu) ^ 0xffu));
        }
    };

    uint64_t ticks = 0;
    auto now = [&]() { return ++ticks; };
    bool cs_active = false;
    int cs_edges = 0;
    auto sel = [&](bool on) {
        cs_active = on;
        ++cs_edges;
    };

    MockSPI spi{};
    const uint8_t tx[3] = {0x12, 0x34, 0x56};
    uint8_t rx[3] = {};
    CHECK(exchange(spi, now, sel, 200000000u, 10000000u, 2u, 0u, tx, rx, 3u));
    CHECK(rx[0] == 0xedu && rx[1] == 0xcbu && rx[2] == 0xa9u);
    CHECK(!cs_active && cs_edges == 2);
    CHECK(spi.div == 20u);
    CHECK(!spi.en);
}

void test_rp1_endpoint() {
    using namespace ravyn::rp1;

    struct MockHost {
        std::map<uint32_t, uint32_t> regs;
        uint32_t rd32(uint32_t off) const {
            auto it = regs.find(off);
            return it == regs.end() ? 0u : it->second;
        }
        void wr32(uint32_t off, uint32_t val) { regs[off] = val; }
    };

    // Link down -> empty endpoint
    MockHost down{};
    CHECK(discover(down).base == 0u);

    // Valid RP1 endpoint on PCIe2: WIN0 maps CPU 0x1f00000000..0x1f003fffff to PCI 0x00000000
    MockHost host{};
    host.regs[kPcieMiscPcieStatus] = 0x30u;
    host.regs[0x18] = 0x00010100u; // sec=1, sub=1
    // first = 0x1f0000 (MiB), last = 0x1f0003 (MiB)
    host.regs[0x4080] = 0x1fu;
    host.regs[0x4084] = 0x1fu;
    host.regs[0x4070] = (0x000u << 4) | (0x003u << 20);
    host.regs[0x400c] = 0x00000000u;
    host.regs[0x4010] = 0x00000000u;
    host.regs[0xbc] = 0x10420000u; // link status

    // Config space of RP1 (vendor 0x1de4, device 0x0001)
    host.regs[kPcieExtCfgData + 0x00] = 0x00011de4u;
    host.regs[kPcieExtCfgData + 0x04] = 0x00100006u; // mem + bus master + cap list
    host.regs[kPcieExtCfgData + 0x08] = 0x02000020u;
    host.regs[kPcieExtCfgData + 0x14] = 0x00000000u; // BAR1 = 0
    host.regs[kPcieExtCfgData + 0x2c] = 0x00011de4u;
    host.regs[kPcieExtCfgData + 0x34] = 0x80u;
    host.regs[kPcieExtCfgData + 0x80] = 0x00000011u; // MSI-X cap

    const auto ep = discover(host);
    CHECK(ep.base == 0x1f00000000ULL);
    CHECK(ep.id == 0x00011de4u);
    CHECK(ep.link == 0x1042u);

    Access acc(host);
    CHECK(acc.msix() == 0x80u);
}

std::vector<uint8_t> build_header_fdt(bool en_i2c, bool en_spi, bool en_uart0, bool en_uart1, bool uart1_flow,
                                      bool add_targets, bool add_mip) {
    FdtBuilder b;
    b.begin_node("");

    // /clocks/clk_xosc (50 MHz crystal, phandle 3)
    b.begin_node("clocks");
    b.begin_node("clk_xosc");
    b.prop_u32("phandle", 3u);
    b.prop_u32("clock-frequency", 50000000u);
    b.end_node();
    b.end_node();

    // /soc@107c000000/interrupt-controller@7fff9000 (phandle 4)
    b.begin_node("soc@107c000000");
    b.begin_node("interrupt-controller@7fff9000");
    b.prop_u32("phandle", 4u);
    b.end_node();
    b.end_node();

    b.begin_node("axi");

    if (add_mip) {
        b.begin_node("msi-controller@1000130000");
        b.prop_u32("phandle", 5u);
        b.prop_str("status", "okay");
        b.prop_str("compatible", "brcm,bcm2712-mip");
        b.prop_u32_list("reg", {16u, 0x130000u, 0u, 0xc0u, 255u, 0xfffff000u, 0u, 0x1000u});
        b.prop_u32_list("msi-ranges", {4u, 0u, 128u, 1u, 64u});
        b.prop_u32("brcm,msi-offset", 0u);
        b.end_node();
    }

    b.begin_node("pcie@1000120000");
    b.prop_str("status", "okay");
    if (add_mip) {
        b.prop_u32("msi-parent", 5u);
        b.prop_u32_list("dma-ranges", {0x3000000u, 255u, 0xfffff000u, 16u, 0x130000u, 0u, 0x1000u});
    }
    b.begin_node("rp1");
    b.prop_str("status", "okay");

    // clocks@18000 (phandle 1)
    b.begin_node("clocks@18000");
    b.prop_u32("phandle", 1u);
    b.prop_str("status", "okay");
    b.prop_u32("clocks", 3u);
    b.prop_u32_list("assigned-clocks", {1u, 12u});
    b.prop_u32_list("assigned-clock-rates", {200000000u});
    b.end_node();

    // gpio@d0000 (phandle 2)
    b.begin_node("gpio@d0000");
    b.prop_u32("phandle", 2u);
    b.prop_str("status", "okay");
    b.prop_str("compatible", "raspberrypi,rp1-gpio");
    b.prop_u32_list("reg", {0xc0u, 0x400d0000u, 0u, 0xc000u, 0xc0u, 0x400e0000u, 0u, 0xc000u, 0xc0u,
                            0x400f0000u, 0u, 0xc000u});
    b.prop_u32_list("interrupts", {0u, 4u, 1u, 4u, 2u, 4u});

    // pinctrl subnodes
    b.begin_node("rp1_uart0_14_15");
    b.prop_u32("phandle", 10u);
    b.end_node();
    b.begin_node("rp1_uart1_0_1");
    b.prop_u32("phandle", 11u);
    b.end_node();
    b.begin_node("rp1_uart1_ctsrts_2_3");
    b.prop_u32("phandle", 12u);
    b.end_node();
    b.begin_node("rp1_i2c1_2_3");
    b.prop_u32("phandle", 13u);
    b.end_node();
    b.begin_node("rp1_spi0_gpio9");
    b.prop_u32("phandle", 14u);
    b.end_node();
    b.begin_node("rp1_spi0_cs_gpio7");
    b.prop_u32("phandle", 15u);
    b.end_node();
    b.end_node(); // gpio@d0000

    if (en_i2c) {
        b.begin_node("i2c@74000");
        b.prop_str("status", "okay");
        b.prop_str("compatible", "snps,designware-i2c");
        b.prop_u32_list("reg", {0xc0u, 0x40074000u, 0u, 0x1000u});
        b.prop_u32_list("clocks", {1u, 12u});
        b.prop_u32("clock-frequency", 400000u);
        b.prop_u32("pinctrl-0", 13u);
        if (add_targets) {
            b.begin_node("sensor@48");
            b.prop_str("compatible", "ti,tmp102");
            b.prop_u32("reg", 0x48u);
            b.prop_str("status", "okay");
            b.end_node();

            b.begin_node("off@49");
            b.prop_str("compatible", "ti,tmp102");
            b.prop_u32("reg", 0x49u);
            b.prop_str("status", "disabled");
            b.end_node();
        }
        b.end_node();
    }

    if (en_spi) {
        b.begin_node("spi@50000");
        b.prop_str("status", "okay");
        b.prop_str("compatible", "snps,dw-apb-ssi");
        b.prop_u32_list("reg", {0xc0u, 0x40050000u, 0u, 0x130u});
        b.prop_u32_list("clocks", {1u, 12u});
        b.prop_u32_list("pinctrl-0", {14u, 15u});
        b.prop_u32_list("cs-gpios", {2u, 8u, 1u, 2u, 7u, 1u});
        if (add_targets) {
            b.begin_node("flash@0");
            b.prop_str("compatible", "jedec,spi-nor");
            b.prop_u32("reg", 0u);
            b.prop_u32("spi-max-frequency", 10000000u);
            b.prop_str("status", "okay");
            b.end_node();

            b.begin_node("spidev@1");
            b.prop_str("compatible", "spidev");
            b.prop_u32("reg", 1u);
            b.prop_u32("spi-max-frequency", 5000000u);
            b.prop_str("status", "okay");
            b.end_node();
        }
        b.end_node();
    }

    if (en_uart0) {
        b.begin_node("serial@30000");
        b.prop_str("status", "okay");
        b.prop_str("compatible", "arm,pl011-axi");
        b.prop_u32_list("reg", {0xc0u, 0x40030000u, 0u, 0x100u});
        b.prop_u32_list("clocks", {1u, 15u, 1u, 6u});
        b.prop_u32_list("interrupts", {25u, 4u});
        b.prop_u32("pinctrl-0", 10u);
        b.end_node();
    }

    if (en_uart1) {
        b.begin_node("serial@34000");
        b.prop_str("status", "okay");
        b.prop_str("compatible", "arm,pl011-axi");
        b.prop_u32_list("reg", {0xc0u, 0x40034000u, 0u, 0x100u});
        b.prop_u32_list("clocks", {1u, 15u, 1u, 6u});
        b.prop_u32_list("interrupts", {42u, 4u});
        if (uart1_flow)
            b.prop_u32_list("pinctrl-0", {11u, 12u});
        else
            b.prop_u32("pinctrl-0", 11u);
        b.end_node();
    }

    b.end_node(); // rp1
    b.end_node(); // pcie@1000120000
    b.end_node(); // axi
    b.end_node(); // root
    return b.finish();
}

void test_header_config_and_targets() {
    using namespace ravyn::header;
    using ravyn::firmware::Tree;

    // 1. All enabled, no console conflict, no pin conflict, with targets & MIP0
    {
        auto blob = build_header_fdt(true, true, true, true, false, true, true);
        Tree t(blob.data(), static_cast<uint32_t>(blob.size()));
        CHECK(supportsInterrupts(t));

        Target *targets = nullptr;
        CHECK(walk_targets(blob.data(), static_cast<uint32_t>(blob.size()), targets,
                           [](size_t n) -> void * { return new uint8_t[n]; }));
        CHECK(targets != nullptr);

        const auto cfg = discover(t, /*headerConsole=*/false, targets);
        CHECK(cfg.valid);
        CHECK(cfg.interruptMap);
        CHECK(cfg.busClock == 200000000u);
        CHECK(cfg.i2cHz == 400000u);
        CHECK(cfg.spiHz[0] == 10000000u);
        CHECK(cfg.spiHz[1] == 5000000u);
        CHECK((cfg.uarts & 1u) != 0u && (cfg.flow & 1u) == 0u);
        CHECK((cfg.uarts & 2u) != 0u && (cfg.flow & 2u) == 0u);
        CHECK((cfg.reserved & i2cPins) == i2cPins);
        CHECK((cfg.reserved & spiPins) == spiPins);
        CHECK((cfg.reserved & uartPins(0, false)) == uartPins(0, false));
        CHECK((cfg.reserved & uartPins(1, false)) == uartPins(1, false));

        // Verify targets: sensor@48 (i2c) and flash@0 (spi); off@49 disabled & spidev@1 is generic spidev
        int count = 0;
        bool saw_i2c = false, saw_spi = false;
        for (auto *p = targets; p; p = p->next) {
            ++count;
            if (!p->spi && p->address == 0x48u) saw_i2c = true;
            if (p->spi && p->address == 0u && p->hz == 10000000u) saw_spi = true;
        }
        CHECK(count == 2);
        CHECK(saw_i2c && saw_spi);

        while (targets) {
            auto *n = targets->next;
            delete[] reinterpret_cast<uint8_t *>(targets);
            targets = n;
        }
    }

    // 2. Header console active -> UART0 must be skipped, pins 14..15 reserved
    {
        auto blob = build_header_fdt(false, false, true, false, false, false, false);
        Tree t(blob.data(), static_cast<uint32_t>(blob.size()));
        CHECK(!supportsInterrupts(t));
        const auto cfg = discover(t, /*headerConsole=*/true, nullptr);
        CHECK(cfg.valid);
        CHECK((cfg.uarts & 1u) == 0u);
        CHECK((cfg.reserved & uartPins(0, false)) == uartPins(0, false));
    }

    // 3. Pin conflict: UART1 with CTS/RTS (pins 2..3) conflicts with I2C1 (pins 2..3)
    {
        auto blob = build_header_fdt(true, false, false, true, true, false, false);
        Tree t(blob.data(), static_cast<uint32_t>(blob.size()));
        const auto cfg = discover(t, /*headerConsole=*/false, nullptr);
        CHECK(cfg.valid);
        CHECK((cfg.conflict & i2cPins) == i2cPins);
        CHECK(cfg.i2cHz == 0u);
        CHECK((cfg.uarts & 2u) == 0u); // both conflicting interfaces rejected
    }
}

/* RP1 USB hosts as the Pi 5 firmware describes them (rp1_interrupts.hpp, from Pectin PR #19). */
struct UsbFdt {
    bool mip = true, selfParent = true, usb1 = true;
    const char *usb0Mode = "host";
    uint32_t usb0Trigger = 1u; // IRQ_TYPE_EDGE_RISING
};

std::vector<uint8_t> build_usb_fdt(const UsbFdt &o) {
    FdtBuilder b;
    b.begin_node("");
    b.begin_node("soc@107c000000");
    b.begin_node("interrupt-controller@7fff9000");
    b.prop_u32("phandle", 4u);
    b.end_node();
    b.end_node();
    b.begin_node("axi");
    if (o.mip) {
        b.begin_node("msi-controller@1000130000");
        b.prop_u32("phandle", 5u);
        b.prop_str("compatible", "brcm,bcm2712-mip");
        b.prop_u32_list("reg", {16u, 0x130000u, 0u, 0xc0u, 255u, 0xfffff000u, 0u, 0x1000u});
        b.prop_u32_list("msi-ranges", {4u, 0u, 128u, 1u, 64u});
        b.prop_u32("brcm,msi-offset", 0u);
        b.end_node();
    }
    b.begin_node("pcie@1000120000");
    b.prop_u32("msi-parent", 5u);
    b.prop_u32_list("dma-ranges", {0x2000000u, 16u, 0u, 0u, 0u, 16u, 0u,                         // RAM
                                   0x3000000u, 255u, 0xfffff000u, 16u, 0x130000u, 0u, 0x1000u}); // MIP0
    b.begin_node("rp1");
    b.prop_u32("phandle", 6u);
    b.prop_u32("interrupt-parent", o.selfParent ? 6u : 4u);
    const auto host = [&](const char *name, uint32_t address, uint32_t line, uint32_t trigger,
                          const char *mode, bool enabled) {
        b.begin_node(name);
        b.prop_str("compatible", "snps,dwc3");
        b.prop_str("dr_mode", mode);
        b.prop_str("status", enabled ? "okay" : "disabled");
        b.prop_u32_list("reg", {0xc0u, address, 0u, 0x100000u});
        b.prop_u32_list("interrupts", {line, trigger});
        b.end_node();
    };
    host("usb@200000", 0x40200000u, 31u, o.usb0Trigger, o.usb0Mode, true);
    host("usb@300000", 0x40300000u, 36u, 1u, "host", o.usb1);
    b.end_node(); // rp1
    b.end_node(); // pcie
    b.end_node(); // axi
    b.end_node(); // root
    return b.finish();
}

void test_rp1_usb_interrupts() {
    using ravyn::firmware::Tree;
    const auto mask = [](const UsbFdt &o) {
        const auto blob = build_usb_fdt(o);
        return ravyn::rp1::usbInterrupts(Tree(blob.data(), static_cast<uint32_t>(blob.size())));
    };
    CHECK(mask({}) == 3u);
    UsbFdt o;
    o.usb1 = false;
    CHECK(mask(o) == 1u);
    o = {};
    o.usb0Trigger = 4u; // level: not what the edge router programs
    CHECK(mask(o) == 2u);
    o = {};
    o.usb0Mode = "otg";
    CHECK(mask(o) == 2u);
    o = {};
    o.mip = false;
    CHECK(mask(o) == 0u);
    o = {};
    o.selfParent = false;
    CHECK(mask(o) == 0u);
}

} // namespace

int main(int argc, char **argv) {
    const std::string which = argc > 1 ? argv[1] : "all";
    if (which == "all" || which == "serial_line") test_serial_line();
    if (which == "all" || which == "header_pins_and_requests") test_header_pins_and_requests();
    if (which == "all" || which == "i2c_transaction") test_i2c_transaction();
    if (which == "all" || which == "spi_ssi") test_spi_ssi();
    if (which == "all" || which == "rp1_endpoint") test_rp1_endpoint();
    if (which == "all" || which == "header_config_and_targets") test_header_config_and_targets();
    if (which == "all" || which == "rp1_usb_interrupts") test_rp1_usb_interrupts();
    return g_failures ? 1 : 0;
}
