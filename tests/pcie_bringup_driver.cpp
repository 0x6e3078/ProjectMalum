#include "pcie_bringup_bcm2712.hpp"

#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace {

using malum::MmioBlock;
using malum::MmioModel;
using malum::MmioRegion;
using malum::pcie::bring_up_pcie1;
using malum::pcie::bring_up_pcie1_with;
using malum::pcie::ep_rd32;
using malum::pcie::ep_wr32;
using malum::pcie::Pcie1Blocks;

int g_failures = 0;

void fail_msg(const char *test_name, const std::string &msg) {
    ++g_failures;
    std::fprintf(stderr, "FAIL [%s]: %s\n", test_name, msg.c_str());
}

#define CHECK(test_name, cond, msg)                                                                          \
    do {                                                                                                     \
        if (!(cond)) {                                                                                       \
            fail_msg((test_name), (msg));                                                                    \
        }                                                                                                    \
    } while (0)

const char *block_name(MmioBlock b) {
    switch (b) {
    case MmioBlock::Controller:
        return "RC";
    case MmioBlock::Rescal:
        return "RESCAL";
    case MmioBlock::Reset:
        return "RESET";
    }
    return "?";
}

struct TraceEvent {
    enum class Kind { Rd32, Wr32, Rd16, Wr16, Delay, Sleep };
    Kind kind;
    MmioBlock block;
    uint32_t off;
    uint32_t val;
    uint64_t time_us;
};

struct GoldenOp {
    TraceEvent::Kind kind;
    MmioBlock block;
    uint32_t off;
    uint32_t val;
};

const char *kind_name(TraceEvent::Kind k) {
    switch (k) {
    case TraceEvent::Kind::Rd32:
        return "RD32";
    case TraceEvent::Kind::Wr32:
        return "WR32";
    case TraceEvent::Kind::Rd16:
        return "RD16";
    case TraceEvent::Kind::Wr16:
        return "WR16";
    case TraceEvent::Kind::Delay:
        return "DELAY";
    case TraceEvent::Kind::Sleep:
        return "SLEEP";
    }
    return "?";
}

std::string fmt_u32(uint32_t v) {
    char buf[32];
    std::snprintf(buf, sizeof(buf), "0x%08x", v);
    return buf;
}

std::string fmt_u64(uint64_t v) {
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%llu", static_cast<unsigned long long>(v));
    return buf;
}

enum class LinkMode {
    Normal,
    EmptySlot,
    OnlyPhy,
    OnlyDl,
    DropDuringSettle,
};

struct PcieModel : public MmioModel {
    // Global guard against endless loops
    uint64_t max_ops = 10000ULL;
    uint64_t max_virtual_time_us = 2000000ULL;
    uint64_t total_ops = 0ULL;
    uint64_t now_us = 0ULL;

    std::vector<TraceEvent> trace;
    std::vector<std::string> logs;

    // Rescal model
    uint32_t rescal_start = 0u;
    bool rescal_started = false;
    uint32_t rescal_status_polls = 0u;
    int rescal_ready_on_poll = 1; // < 0 means never ready

    // Reset block model
    std::unordered_map<uint32_t, uint32_t> reset_state;

    // Controller registers
    std::unordered_map<uint32_t, uint32_t> ctrl_regs;

    // MDIO model
    uint16_t mdio_page = 0u;
    uint16_t mdio_cur_reg = 0u;
    bool mdio_cur_is_read = false;
    uint32_t mdio_wr_data_reg = 0u;
    uint32_t mdio_wr_polls = 0u;
    uint32_t mdio_rd_polls = 0u;
    uint32_t mdio_wr_txn_count = 0u;
    uint32_t mdio_rd_txn_count = 0u;
    int mdio_wr_ready_on_poll = 1; // < 0 means never done
    int mdio_rd_ready_on_poll = 1; // < 0 means never done
    int mdio_wr_fail_on_txn = -1;  // 1-based; -1 = disabled
    int mdio_rd_fail_on_txn = -1;  // 1-based; -1 = disabled
    std::map<std::pair<uint16_t, uint16_t>, uint16_t> mdio_regs;
    bool ssc_status_override_en = false;
    uint16_t ssc_status_override = 0u;

    // Link model
    LinkMode link_mode = LinkMode::Normal;
    uint64_t link_train_delay_us = 3000ULL;
    uint64_t link_drop_after_up_us = 50000ULL;
    bool link_is_training = false;
    bool link_is_up = false;
    bool link_dropped_on_perst = false;
    uint64_t link_train_start_us = 0ULL;
    uint64_t link_came_up_us = 0ULL;
    uint8_t ep_max_gen = 3u;
    uint8_t ep_width = 1u;

    // Endpoint config space (4 KiB = 1024 dwords)
    uint32_t ep_cfg[1024]{};
    uint32_t ext_cfg_index = 0u;

    // configure_endpoint hook state
    bool configure_ep_should_fail = false;
    uint32_t configure_ep_calls = 0u;
    uint32_t configure_ep_vid_did = 0u;

    PcieModel() {
        // Default power-on-like entry: PERSTB set, SERDES_IDDQ set, known endpoint VID/DID
        ctrl_regs[0x4064u] = 0x00000004u;
        ctrl_regs[0x4304u] = 0x08000000u;
        ep_cfg[0] = 0x5009144du;
        ep_cfg[1] = 0x00100006u;
        ep_cfg[2] = 0x01080200u;
        ep_cfg[1023] = 0xcafebabeu;
    }

    void check_limits(const char *where) noexcept {
        ++total_ops;
        if (total_ops > max_ops || now_us > max_virtual_time_us) {
            std::fprintf(stderr,
                         "FATAL: global poll/time limit exceeded in %s (ops=%llu/%llu, time=%llu/%llu us)\n",
                         where, static_cast<unsigned long long>(total_ops),
                         static_cast<unsigned long long>(max_ops), static_cast<unsigned long long>(now_us),
                         static_cast<unsigned long long>(max_virtual_time_us));
            std::_Exit(2);
        }
    }

    void advance_delay(uint32_t us) noexcept {
        check_limits("udelay");
        trace.push_back({TraceEvent::Kind::Delay, MmioBlock::Controller, 0u, us, now_us});
        now_us += static_cast<uint64_t>(us);
        if (now_us > max_virtual_time_us) {
            std::fprintf(stderr, "FATAL: virtual time limit exceeded (%llu > %llu us)\n",
                         static_cast<unsigned long long>(now_us),
                         static_cast<unsigned long long>(max_virtual_time_us));
            std::_Exit(2);
        }
    }

    void advance_sleep(unsigned int ms) noexcept {
        check_limits("kpi_IOSleep");
        trace.push_back(
            {TraceEvent::Kind::Sleep, MmioBlock::Controller, 0u, static_cast<uint32_t>(ms), now_us});
        now_us += static_cast<uint64_t>(ms) * 1000ULL;
        if (now_us > max_virtual_time_us) {
            std::fprintf(stderr, "FATAL: virtual time limit exceeded (%llu > %llu us)\n",
                         static_cast<unsigned long long>(now_us),
                         static_cast<unsigned long long>(max_virtual_time_us));
            std::_Exit(2);
        }
    }

    void record_log(const std::string &line) noexcept { logs.push_back(line); }

    void update_link_on_ctrl_change() noexcept {
        const bool perstb = (ctrl_regs[0x4064u] & 0x00000004u) != 0u;
        const bool iddq = (ctrl_regs[0x4304u] & 0x08000000u) != 0u;

        if (!perstb || iddq) {
            if (link_is_up || link_is_training) {
                if (!perstb) {
                    link_dropped_on_perst = true;
                }
            }
            link_is_up = false;
            link_is_training = false;
            return;
        }

        if (!link_is_up && !link_is_training) {
            link_is_training = true;
            link_train_start_us = now_us;
        }
    }

    uint32_t eval_pcie_status() noexcept {
        if (link_is_up) {
            if (link_mode == LinkMode::DropDuringSettle &&
                (now_us - link_came_up_us) >= link_drop_after_up_us) {
                link_is_up = false;
                return 0x00000000u;
            }
            return 0x00000030u;
        }
        if (link_is_training && (now_us - link_train_start_us) >= link_train_delay_us) {
            switch (link_mode) {
            case LinkMode::Normal:
            case LinkMode::DropDuringSettle:
                link_is_training = false;
                link_is_up = true;
                link_came_up_us = now_us;
                return 0x00000030u;
            case LinkMode::EmptySlot:
                return 0x00000000u;
            case LinkMode::OnlyPhy:
                return 0x00000010u;
            case LinkMode::OnlyDl:
                return 0x00000020u;
            }
        }
        return 0x00000000u;
    }

    uint32_t mdio_read_value(uint16_t page, uint16_t reg) const noexcept {
        if (page == 0x1100u && reg == 0x01u) {
            if (ssc_status_override_en) {
                return ssc_status_override;
            }
            auto it = mdio_regs.find({0x1100u, 0x02u});
            const uint16_t cntl = (it != mdio_regs.end()) ? it->second : 0u;
            if ((cntl & 0xc000u) == 0xc000u) {
                return 0x0c00u;
            }
            return 0x0000u;
        }
        auto it = mdio_regs.find({page, reg});
        return (it != mdio_regs.end()) ? static_cast<uint32_t>(it->second) : 0u;
    }

    uint32_t rd32(MmioBlock block, uint32_t off) noexcept override {
        check_limits("rd32");
        uint32_t val = 0u;

        if (block == MmioBlock::Rescal) {
            if (off == 0x00u) {
                val = rescal_start;
            } else if (off == 0x08u) {
                if (rescal_started) {
                    ++rescal_status_polls;
                    if (rescal_ready_on_poll > 0 &&
                        static_cast<int>(rescal_status_polls) >= rescal_ready_on_poll) {
                        val = 0x00000001u;
                    }
                }
            }
        } else if (block == MmioBlock::Reset) {
            val = 0u;
        } else {
            // Controller
            if (off == 0x4068u) {
                val = eval_pcie_status();
            } else if (off == 0x1104u) {
                ++mdio_wr_polls;
                const bool fail_this =
                    (mdio_wr_ready_on_poll < 0) ||
                    (mdio_wr_fail_on_txn > 0 && static_cast<int>(mdio_wr_txn_count) == mdio_wr_fail_on_txn);
                if (!fail_this && static_cast<int>(mdio_wr_polls) >= mdio_wr_ready_on_poll) {
                    mdio_wr_data_reg &= 0x7fffffffu;
                }
                val = mdio_wr_data_reg;
            } else if (off == 0x1108u) {
                ++mdio_rd_polls;
                const bool fail_this =
                    (mdio_rd_ready_on_poll < 0) ||
                    (mdio_rd_fail_on_txn > 0 && static_cast<int>(mdio_rd_txn_count) == mdio_rd_fail_on_txn);
                if (!fail_this && mdio_cur_is_read &&
                    static_cast<int>(mdio_rd_polls) >= mdio_rd_ready_on_poll) {
                    val = 0x80000000u | mdio_read_value(mdio_page, mdio_cur_reg);
                } else {
                    val = 0x00000000u;
                }
            } else if (off == 0x00bcu) {
                uint32_t base = ctrl_regs[0x00bcu] & 0x0000ffffu;
                if (link_is_up) {
                    uint32_t target = ctrl_regs[0x00dcu] & 0xfu;
                    if (target == 0u) {
                        target = 1u;
                    }
                    uint32_t neg_speed = (target < ep_max_gen) ? target : ep_max_gen;
                    uint32_t lstat = ((static_cast<uint32_t>(ep_width) & 0x3fu) << 4) | (neg_speed & 0xfu);
                    val = (lstat << 16) | base;
                } else {
                    val = base;
                }
            } else if (off == 0x9000u) {
                val = ext_cfg_index;
            } else if (off >= 0x8000u && off < 0x9000u) {
                if (!link_is_up || ext_cfg_index != 0x00100000u) {
                    val = 0xffffffffu;
                } else {
                    val = ep_cfg[(off - 0x8000u) >> 2];
                }
            } else {
                val = ctrl_regs[off];
            }
        }

        trace.push_back({TraceEvent::Kind::Rd32, block, off, val, now_us});
        return val;
    }

    void wr32(MmioBlock block, uint32_t off, uint32_t val) noexcept override {
        check_limits("wr32");
        trace.push_back({TraceEvent::Kind::Wr32, block, off, val, now_us});

        if (block == MmioBlock::Rescal) {
            if (off == 0x00u) {
                const bool was_set = (rescal_start & 0x1u) != 0u;
                rescal_start = val;
                if (!was_set && (val & 0x1u) != 0u) {
                    rescal_started = true;
                    rescal_status_polls = 0u;
                }
            }
            return;
        }

        if (block == MmioBlock::Reset) {
            const uint32_t bank = off / 24u;
            const uint32_t rem = off % 24u;
            if (rem == 0x00u) {
                reset_state[bank] |= val;
            } else if (rem == 0x04u) {
                reset_state[bank] &= ~val;
            }
            return;
        }

        // Controller
        if (off == 0x1100u) {
            ctrl_regs[off] = val;
            mdio_cur_is_read = ((val & 0x00100000u) != 0u);
            mdio_cur_reg = static_cast<uint16_t>(val & 0xffffu);
            if (mdio_cur_is_read) {
                ++mdio_rd_txn_count;
                mdio_rd_polls = 0u;
            }
        } else if (off == 0x1104u) {
            ctrl_regs[off] = val;
            mdio_wr_data_reg = val;
            ++mdio_wr_txn_count;
            mdio_wr_polls = 0u;
            const uint16_t data16 = static_cast<uint16_t>(val & 0xffffu);
            if (mdio_cur_reg == 0x1fu) {
                mdio_page = data16;
            } else {
                mdio_regs[{mdio_page, mdio_cur_reg}] = data16;
            }
        } else if (off == 0x9000u) {
            ext_cfg_index = val;
            ctrl_regs[off] = val;
        } else if (off >= 0x8000u && off < 0x9000u) {
            if (link_is_up && ext_cfg_index == 0x00100000u) {
                ep_cfg[(off - 0x8000u) >> 2] = val;
            }
        } else {
            ctrl_regs[off] = val;
            if (off == 0x4064u || off == 0x4304u) {
                update_link_on_ctrl_change();
            }
        }
    }

    uint16_t rd16(MmioBlock block, uint32_t off) noexcept override {
        check_limits("rd16");
        uint16_t val = 0u;
        if (block == MmioBlock::Controller) {
            const uint32_t aligned = off & ~3u;
            const uint32_t shift = (off & 2u) * 8u;
            val = static_cast<uint16_t>((ctrl_regs[aligned] >> shift) & 0xffffu);
        }
        trace.push_back({TraceEvent::Kind::Rd16, block, off, val, now_us});
        return val;
    }

    void wr16(MmioBlock block, uint32_t off, uint16_t val) noexcept override {
        check_limits("wr16");
        trace.push_back({TraceEvent::Kind::Wr16, block, off, val, now_us});
        if (block == MmioBlock::Controller) {
            const uint32_t aligned = off & ~3u;
            const uint32_t shift = (off & 2u) * 8u;
            const uint32_t mask = 0xffffu << shift;
            ctrl_regs[aligned] = (ctrl_regs[aligned] & ~mask) | (static_cast<uint32_t>(val) << shift);
        }
    }
};

PcieModel *g_model = nullptr;

struct ActiveModelGuard {
    PcieModel *prev;
    explicit ActiveModelGuard(PcieModel &m) : prev(g_model) { g_model = &m; }
    ~ActiveModelGuard() { g_model = prev; }
};

bool has_log_exact(const PcieModel &m, const std::string &expected) {
    for (const auto &line : m.logs) {
        if (line == expected) {
            return true;
        }
    }
    return false;
}

bool has_log_substr(const PcieModel &m, const std::string &needle) {
    for (const auto &line : m.logs) {
        if (line.find(needle) != std::string::npos) {
            return true;
        }
    }
    return false;
}

std::vector<GoldenOp> extract_writes_and_delays(const PcieModel &m) {
    std::vector<GoldenOp> out;
    for (const auto &ev : m.trace) {
        if (ev.kind == TraceEvent::Kind::Wr32 || ev.kind == TraceEvent::Kind::Wr16 ||
            ev.kind == TraceEvent::Kind::Delay || ev.kind == TraceEvent::Kind::Sleep) {
            out.push_back({ev.kind, ev.block, ev.off, ev.val});
        }
    }
    return out;
}

void check_no_long_udelay(const char *test_name, const PcieModel &m) {
    for (const auto &ev : m.trace) {
        if (ev.kind == TraceEvent::Kind::Delay) {
            CHECK(test_name, ev.val < 1000u,
                  "udelay must never be >= 1000 us, got " + fmt_u64(ev.val) + " us");
        } else if (ev.kind == TraceEvent::Kind::Sleep) {
            CHECK(test_name, ev.val >= 1u, "kpi_IOSleep must be >= 1 ms, got " + fmt_u64(ev.val) + " ms");
        }
    }
}

void check_link_timeout_log(const char *test_name, const PcieModel &m, uint32_t expected_status) {
    const std::string prefix = "[PI5-PCIE] Link did not train";
    const std::string status_hex = fmt_u32(expected_status);
    const std::string expected_exact =
        "[PI5-PCIE] Link did not train after 100 polls of 1 ms (status=" + status_hex + ")\n";
    bool found_prefix = false;
    bool found_exact = false;
    for (const auto &line : m.logs) {
        if (line.rfind(prefix, 0) == 0) {
            found_prefix = true;
            if (line == expected_exact) {
                found_exact = true;
            }
        }
    }
    CHECK(test_name, found_prefix, "missing log starting with '[PI5-PCIE] Link did not train'");
    CHECK(test_name, found_exact, "expected exact timeout log: " + expected_exact);
}

void check_golden_sequence(const char *test_name, const PcieModel &m, const std::vector<GoldenOp> &expected) {
    const auto actual = extract_writes_and_delays(m);
    if (actual.size() != expected.size()) {
        fail_msg(test_name, "golden op count mismatch: got " + fmt_u64(actual.size()) + ", expected " +
                                fmt_u64(expected.size()));
    }
    const size_t n = actual.size() < expected.size() ? actual.size() : expected.size();
    for (size_t i = 0; i < n; ++i) {
        const auto &a = actual[i];
        const auto &e = expected[i];
        if (a.kind != e.kind || a.block != e.block || a.off != e.off || a.val != e.val) {
            fail_msg(test_name, "golden mismatch at index " + fmt_u64(i) + ": got (" + kind_name(a.kind) +
                                    ", " + block_name(a.block) + ", " + fmt_u32(a.off) + ", " +
                                    fmt_u32(a.val) + "), expected (" + kind_name(e.kind) + ", " +
                                    block_name(e.block) + ", " + fmt_u32(e.off) + ", " + fmt_u32(e.val) +
                                    ")");
            break;
        }
    }
}

void check_order_relations(const char *test_name, const PcieModel &m, bool has_reset_block) {
    int idx_perst_assert = -1;
    int idx_perst_release = -1;
    int idx_bridge_reset_set = -1;
    int idx_iddq_clear = -1;
    int idx_class_code = -1;
    int idx_endian_mode = -1;
    int idx_refclk_last = -1;
    int idx_speed_lctl2 = -1;
    int idx_speed_lcap = -1;
    int idx_link_up = -1;
    int idx_outbound_first = -1;
    int idx_first_cfg = -1;

    uint64_t time_link_up = 0ULL;
    uint64_t time_first_cfg = 0ULL;

    for (int i = 0; i < static_cast<int>(m.trace.size()); ++i) {
        const auto &ev = m.trace[static_cast<size_t>(i)];
        if (ev.kind == TraceEvent::Kind::Wr32 && ev.block == MmioBlock::Controller && ev.off == 0x4064u) {
            if ((ev.val & 0x00000004u) == 0u && idx_perst_assert < 0) {
                idx_perst_assert = i;
            }
            if ((ev.val & 0x00000004u) != 0u) {
                idx_perst_release = i;
            }
        }
        if (ev.kind == TraceEvent::Kind::Wr32 && ev.block == MmioBlock::Reset && idx_bridge_reset_set < 0) {
            idx_bridge_reset_set = i;
        }
        if (ev.kind == TraceEvent::Kind::Wr32 && ev.block == MmioBlock::Controller && ev.off == 0x4304u &&
            (ev.val & 0x08000000u) == 0u && idx_iddq_clear < 0) {
            idx_iddq_clear = i;
        }
        if (ev.kind == TraceEvent::Kind::Wr32 && ev.block == MmioBlock::Controller && ev.off == 0x043cu &&
            idx_class_code < 0) {
            idx_class_code = i;
        }
        if (ev.kind == TraceEvent::Kind::Wr32 && ev.block == MmioBlock::Controller && ev.off == 0x0188u &&
            idx_endian_mode < 0) {
            idx_endian_mode = i;
        }
        if (ev.kind == TraceEvent::Kind::Wr32 && ev.block == MmioBlock::Controller && ev.off == 0x184cu) {
            idx_refclk_last = i;
        }
        if (ev.kind == TraceEvent::Kind::Wr16 && ev.block == MmioBlock::Controller && ev.off == 0x00dcu) {
            idx_speed_lctl2 = i;
        }
        if (ev.kind == TraceEvent::Kind::Wr32 && ev.block == MmioBlock::Controller && ev.off == 0x00b8u) {
            idx_speed_lcap = i;
        }
        if (ev.kind == TraceEvent::Kind::Rd32 && ev.block == MmioBlock::Controller && ev.off == 0x4068u &&
            (ev.val & 0x00000030u) == 0x00000030u && idx_link_up < 0) {
            idx_link_up = i;
            time_link_up = ev.time_us;
        }
        if (ev.kind == TraceEvent::Kind::Wr32 && ev.block == MmioBlock::Controller &&
            (ev.off == 0x400cu || ev.off == 0x4010u || ev.off == 0x4070u || ev.off == 0x4080u ||
             ev.off == 0x4084u) &&
            idx_outbound_first < 0) {
            idx_outbound_first = i;
        }
        if (ev.block == MmioBlock::Controller &&
            (ev.off == 0x9000u || (ev.off >= 0x8000u && ev.off < 0x9000u)) && idx_first_cfg < 0) {
            idx_first_cfg = i;
            time_first_cfg = ev.time_us;
        }
    }

    CHECK(test_name, idx_perst_assert >= 0, "PERST assert not found");
    CHECK(test_name, idx_perst_release >= 0, "PERST release not found");
    CHECK(test_name, idx_iddq_clear >= 0, "IDDQ clear not found");
    CHECK(test_name, idx_class_code >= 0, "class code write not found");
    CHECK(test_name, idx_endian_mode >= 0, "endian mode write (0x188) not found");
    CHECK(test_name, idx_refclk_last >= 0, "refclk PHY_CTL_15 write not found");
    CHECK(test_name, idx_speed_lctl2 >= 0 && idx_speed_lcap >= 0, "speed limit writes not found");
    CHECK(test_name, idx_link_up >= 0, "link up read not found");
    CHECK(test_name, idx_outbound_first >= 0, "outbound window write not found");
    CHECK(test_name, idx_first_cfg >= 0, "first config access not found");

    if (has_reset_block) {
        CHECK(test_name, idx_bridge_reset_set >= 0, "bridge reset write not found");
        CHECK(test_name, idx_perst_assert < idx_bridge_reset_set,
              "PERST must be asserted before bridge reset");
    }
    CHECK(test_name, idx_perst_assert < idx_iddq_clear, "PERST must be asserted before IDDQ clear");
    CHECK(test_name, idx_class_code < idx_endian_mode,
          "endian mode write (0x188) must be after class code write (0x43c)");
    CHECK(test_name, idx_endian_mode < idx_perst_release,
          "endian mode write (0x188) must be before PERST is released");
    CHECK(test_name, idx_speed_lctl2 < idx_perst_release && idx_speed_lcap < idx_perst_release,
          "PERST must be released after speed limit");
    CHECK(test_name, idx_refclk_last < idx_perst_release, "PERST must be released after refclk setup");
    CHECK(test_name, idx_link_up < idx_outbound_first, "outbound window must be programmed after link up");
    CHECK(test_name, idx_link_up < idx_first_cfg, "first config access must be after link up");
    CHECK(test_name, time_first_cfg >= time_link_up + 100000ULL,
          "first config access must be at least 100 ms after link up (got delta " +
              fmt_u64(time_first_cfg - time_link_up) + " us)");
    check_no_long_udelay(test_name, m);
}

// ---------------------------------------------------------------------------
// Test 1: Golden good path with ALL reset blocks + SSC on (bring_up_pcie1_with)
// ---------------------------------------------------------------------------
void test_golden_full_with_blocks_and_ssc() {
    const char *T = "golden_full_with_blocks_and_ssc";
    PcieModel m;
    m.rescal_ready_on_poll = 2; // 2 polls, 1 delay of 100 us
    m.link_train_delay_us = 3000ULL;
    m.ctrl_regs[0x0188u] = 0xa5a5a50fu; // stale non-zero bits 3:2 (0x0c) + other bits
    ActiveModelGuard guard(m);

    MmioRegion rc(MmioBlock::Controller, &m);
    MmioRegion rescal(MmioBlock::Rescal, &m);
    MmioRegion reset(MmioBlock::Reset, &m);

    Pcie1Blocks blocks;
    blocks.rescal = &rescal;
    blocks.reset = &reset;
    blocks.reset_banks = 2u;
    blocks.bridge_id = 43u; // Pi 5 real numbers: bank 1 (offset 0x18/0x1c), bit 11 (0x00000800)
    blocks.enable_ssc = true;

    const bool ok = bring_up_pcie1_with(rc, blocks, 3u);
    CHECK(T, ok, "expected bring_up_pcie1_with to succeed");
    CHECK(T, m.configure_ep_calls == 1u, "configure_endpoint must be called once");
    CHECK(T, m.configure_ep_vid_did == 0x5009144du, "endpoint VID/DID mismatch");
    CHECK(T, has_log_exact(m, "[PI5-PCIE] PCIe1 link up: Gen3 x1\n"), "missing exact link-up log line");
    CHECK(T, m.ctrl_regs[0x0188u] == 0xa5a5a503u,
          "endian register 0x188 must clear bits 3:2 and preserve other bits, got " +
              fmt_u32(m.ctrl_regs[0x0188u]));

    // Literal numbers taken directly from bcmstbrescal.c, bcmstbreset.c, bcm2711_pcie.c,
    // Bcm2712Pcie.h, Bcm2712PciHostBridge.c, and INTERFACE.md.
    const std::vector<GoldenOp> golden = {
        // STEP 1: rescal (bcmstbrescal.c: RESCAL_START=0x00, bit 0; delay(100))
        {TraceEvent::Kind::Wr32, MmioBlock::Rescal, 0x0000u, 0x00000001u},
        {TraceEvent::Kind::Delay, MmioBlock::Controller, 0x0000u, 100u},
        {TraceEvent::Kind::Wr32, MmioBlock::Rescal, 0x0000u, 0x00000000u},

        // STEP 2: assert_perst (bcm2711_pcie.c: PCIE_MISC_PCIE_CTRL=0x4064, clear bit 2)
        {TraceEvent::Kind::Wr32, MmioBlock::Controller, 0x4064u, 0x00000000u},

        // STEP 3: bridge_reset (bcmstbreset.c: SW_INIT_SET(1)=0x18, SW_INIT_CLR(1)=0x1c, 1<<11=0x800;
        // delay(200))
        {TraceEvent::Kind::Wr32, MmioBlock::Reset, 0x0018u, 0x00000800u},
        {TraceEvent::Kind::Delay, MmioBlock::Controller, 0x0000u, 200u},
        {TraceEvent::Kind::Wr32, MmioBlock::Reset, 0x001cu, 0x00000800u},

        // STEP 4: clear_serdes_iddq (bcm2711_pcie.c: 0x4304 clear bit 27; delay(200))
        {TraceEvent::Kind::Wr32, MmioBlock::Controller, 0x4304u, 0x00000000u},
        {TraceEvent::Kind::Delay, MmioBlock::Controller, 0x0000u, 200u},

        // STEP 5: misc_ctrl (bcm2711_pcie.c: 0x4008 = (2<<20)|(1<<13)|(1<<12)|(1<<10)|(1<<7) = 0x00203480)
        {TraceEvent::Kind::Wr32, MmioBlock::Controller, 0x4008u, 0x00203480u},

        // STEP 6: ubus_errors_and_timeouts (bcm2711_pcie.c + Bcm2712PciHostBridge.c)
        {TraceEvent::Kind::Wr32, MmioBlock::Controller, 0x40a4u, 0x00082000u},
        {TraceEvent::Kind::Wr32, MmioBlock::Controller, 0x40a8u, 0x0b2d0000u},
        {TraceEvent::Kind::Wr32, MmioBlock::Controller, 0x405cu, 0x0aba0000u},

        // STEP 7: disable_msi_and_bar_windows (bcm2711_pcie.c + Bcm2712Pcie.h)
        {TraceEvent::Kind::Wr32, MmioBlock::Controller, 0x4044u, 0x00000000u},
        {TraceEvent::Kind::Wr32, MmioBlock::Controller, 0x4048u, 0x00000000u},
        {TraceEvent::Kind::Wr32, MmioBlock::Controller, 0x402cu, 0x00000000u},
        {TraceEvent::Kind::Wr32, MmioBlock::Controller, 0x403cu, 0x00000000u},

        // STEP 8: class_code (bcm2711_pcie.c: 0x043c = (0x06<<16)|(0x04<<8) = 0x00060400)
        {TraceEvent::Kind::Wr32, MmioBlock::Controller, 0x043cu, 0x00060400u},

        // STEP 9: endian_mode (Bcm2712Pcie.h: 0x0188 clear bits 3:2, keep other bits)
        {TraceEvent::Kind::Wr32, MmioBlock::Controller, 0x0188u, 0xa5a5a503u},

        // STEP 10: setup_bcm2712 (bcm2711_pcie.c: 0x4170, 8 MDIO writes, delay(100), 0x184c=18)
        {TraceEvent::Kind::Wr32, MmioBlock::Controller, 0x4170u, 0xffffffffu},
        {TraceEvent::Kind::Wr32, MmioBlock::Controller, 0x1100u, 0x0000001fu},
        {TraceEvent::Kind::Wr32, MmioBlock::Controller, 0x1104u, 0x80001600u},
        {TraceEvent::Kind::Wr32, MmioBlock::Controller, 0x1100u, 0x00000016u},
        {TraceEvent::Kind::Wr32, MmioBlock::Controller, 0x1104u, 0x800050b9u},
        {TraceEvent::Kind::Wr32, MmioBlock::Controller, 0x1100u, 0x00000017u},
        {TraceEvent::Kind::Wr32, MmioBlock::Controller, 0x1104u, 0x8000bda1u},
        {TraceEvent::Kind::Wr32, MmioBlock::Controller, 0x1100u, 0x00000018u},
        {TraceEvent::Kind::Wr32, MmioBlock::Controller, 0x1104u, 0x80000094u},
        {TraceEvent::Kind::Wr32, MmioBlock::Controller, 0x1100u, 0x00000019u},
        {TraceEvent::Kind::Wr32, MmioBlock::Controller, 0x1104u, 0x800097b4u},
        {TraceEvent::Kind::Wr32, MmioBlock::Controller, 0x1100u, 0x0000001bu},
        {TraceEvent::Kind::Wr32, MmioBlock::Controller, 0x1104u, 0x80005030u},
        {TraceEvent::Kind::Wr32, MmioBlock::Controller, 0x1100u, 0x0000001cu},
        {TraceEvent::Kind::Wr32, MmioBlock::Controller, 0x1104u, 0x80005030u},
        {TraceEvent::Kind::Wr32, MmioBlock::Controller, 0x1100u, 0x0000001eu},
        {TraceEvent::Kind::Wr32, MmioBlock::Controller, 0x1104u, 0x80000007u},
        {TraceEvent::Kind::Delay, MmioBlock::Controller, 0x0000u, 100u},
        {TraceEvent::Kind::Wr32, MmioBlock::Controller, 0x184cu, 0x00000012u},

        // STEP 11: speed_limit (Bcm2712Pcie.h: 0x00ac+0x30=0x00dc, 0x00ac+0x0c=0x00b8)
        {TraceEvent::Kind::Wr16, MmioBlock::Controller, 0x00dcu, 0x0003u},
        {TraceEvent::Kind::Wr32, MmioBlock::Controller, 0x00b8u, 0x00000003u},

        // STEP 12: deassert_perst (bcm2711_pcie.c: 0x4064 set bit 2)
        {TraceEvent::Kind::Wr32, MmioBlock::Controller, 0x4064u, 0x00000004u},

        // STEP 13: wait_link_up (3 ms -> 3 sleeps of 1 ms)
        {TraceEvent::Kind::Sleep, MmioBlock::Controller, 0x0000u, 1u},
        {TraceEvent::Kind::Sleep, MmioBlock::Controller, 0x0000u, 1u},
        {TraceEvent::Kind::Sleep, MmioBlock::Controller, 0x0000u, 1u},

        // STEP 14: post_link_wait (100 ms sleep)
        {TraceEvent::Kind::Sleep, MmioBlock::Controller, 0x0000u, 100u},

        // STEP 15: setup_ssc (bcm2711_pcie.c: set addr 0x1100, rd 0x02, wr 0x02|=0xc000, sleep(1), rd 0x01)
        {TraceEvent::Kind::Wr32, MmioBlock::Controller, 0x1100u, 0x0000001fu},
        {TraceEvent::Kind::Wr32, MmioBlock::Controller, 0x1104u, 0x80001100u},
        {TraceEvent::Kind::Wr32, MmioBlock::Controller, 0x1100u, 0x00100002u},
        {TraceEvent::Kind::Wr32, MmioBlock::Controller, 0x1100u, 0x00000002u},
        {TraceEvent::Kind::Wr32, MmioBlock::Controller, 0x1104u, 0x8000c000u},
        {TraceEvent::Kind::Sleep, MmioBlock::Controller, 0x0000u, 1u},
        {TraceEvent::Kind::Wr32, MmioBlock::Controller, 0x1100u, 0x00100001u},

        // STEP 16: outbound_window0 (INTERFACE.md: CPU 0x1b00000000..0x1b3fffffff -> PCIe 0)
        {TraceEvent::Kind::Wr32, MmioBlock::Controller, 0x400cu, 0x00000000u},
        {TraceEvent::Kind::Wr32, MmioBlock::Controller, 0x4010u, 0x00000000u},
        {TraceEvent::Kind::Wr32, MmioBlock::Controller, 0x4070u, 0x3ff00000u},
        {TraceEvent::Kind::Wr32, MmioBlock::Controller, 0x4080u, 0x0000001bu},
        {TraceEvent::Kind::Wr32, MmioBlock::Controller, 0x4084u, 0x0000001bu},

        // STEP 17: configure_endpoint calls ep_rd32(rc, 0x00) -> writes PCIE_EXT_CFG_INDEX
        {TraceEvent::Kind::Wr32, MmioBlock::Controller, 0x9000u, 0x00100000u},
    };

    check_golden_sequence(T, m, golden);
    check_order_relations(T, m, true);

    // Exact total virtual time: 100 + 200 + 200 + 100 + 3000 + 100000 + 1000 = 104600 us
    CHECK(T, m.now_us == 104600ULL, "expected total time 104600 us, got " + fmt_u64(m.now_us));
    CHECK(T, m.now_us <= 200000ULL, "exceeded upper time bound");
    CHECK(T, m.reset_state[1u] == 0u, "bridge reset bit must be cleared at end");
}

// ---------------------------------------------------------------------------
// Test 2: Golden good path for bring_up_pcie1 (no reset blocks, no SSC)
// ---------------------------------------------------------------------------
void test_golden_bring_up_pcie1_minimal() {
    const char *T = "golden_bring_up_pcie1_minimal";
    PcieModel m;
    m.link_train_delay_us = 2000ULL;
    ActiveModelGuard guard(m);

    MmioRegion rc(MmioBlock::Controller, &m);
    const bool ok = bring_up_pcie1(rc, 2u);
    CHECK(T, ok, "expected bring_up_pcie1 to succeed");
    CHECK(T, m.configure_ep_calls == 1u, "configure_endpoint must be called once");
    CHECK(T, has_log_exact(m, "[PI5-PCIE] PCIe1 link up: Gen2 x1\n"),
          "missing exact Gen2 x1 link-up log line");

    const std::vector<GoldenOp> golden = {
        // STEP 2: assert_perst
        {TraceEvent::Kind::Wr32, MmioBlock::Controller, 0x4064u, 0x00000000u},

        // STEP 3: bridge_reset (no reset block, but 200 us delay still executes)
        {TraceEvent::Kind::Delay, MmioBlock::Controller, 0x0000u, 200u},

        // STEP 4: clear_serdes_iddq
        {TraceEvent::Kind::Wr32, MmioBlock::Controller, 0x4304u, 0x00000000u},
        {TraceEvent::Kind::Delay, MmioBlock::Controller, 0x0000u, 200u},

        // STEP 5: misc_ctrl
        {TraceEvent::Kind::Wr32, MmioBlock::Controller, 0x4008u, 0x00203480u},

        // STEP 6: ubus_errors_and_timeouts
        {TraceEvent::Kind::Wr32, MmioBlock::Controller, 0x40a4u, 0x00082000u},
        {TraceEvent::Kind::Wr32, MmioBlock::Controller, 0x40a8u, 0x0b2d0000u},
        {TraceEvent::Kind::Wr32, MmioBlock::Controller, 0x405cu, 0x0aba0000u},

        // STEP 7: disable_msi_and_bar_windows
        {TraceEvent::Kind::Wr32, MmioBlock::Controller, 0x4044u, 0x00000000u},
        {TraceEvent::Kind::Wr32, MmioBlock::Controller, 0x4048u, 0x00000000u},
        {TraceEvent::Kind::Wr32, MmioBlock::Controller, 0x402cu, 0x00000000u},
        {TraceEvent::Kind::Wr32, MmioBlock::Controller, 0x403cu, 0x00000000u},

        // STEP 8: class_code
        {TraceEvent::Kind::Wr32, MmioBlock::Controller, 0x043cu, 0x00060400u},

        // STEP 9: endian_mode
        {TraceEvent::Kind::Wr32, MmioBlock::Controller, 0x0188u, 0x00000000u},

        // STEP 10: setup_bcm2712
        {TraceEvent::Kind::Wr32, MmioBlock::Controller, 0x4170u, 0xffffffffu},
        {TraceEvent::Kind::Wr32, MmioBlock::Controller, 0x1100u, 0x0000001fu},
        {TraceEvent::Kind::Wr32, MmioBlock::Controller, 0x1104u, 0x80001600u},
        {TraceEvent::Kind::Wr32, MmioBlock::Controller, 0x1100u, 0x00000016u},
        {TraceEvent::Kind::Wr32, MmioBlock::Controller, 0x1104u, 0x800050b9u},
        {TraceEvent::Kind::Wr32, MmioBlock::Controller, 0x1100u, 0x00000017u},
        {TraceEvent::Kind::Wr32, MmioBlock::Controller, 0x1104u, 0x8000bda1u},
        {TraceEvent::Kind::Wr32, MmioBlock::Controller, 0x1100u, 0x00000018u},
        {TraceEvent::Kind::Wr32, MmioBlock::Controller, 0x1104u, 0x80000094u},
        {TraceEvent::Kind::Wr32, MmioBlock::Controller, 0x1100u, 0x00000019u},
        {TraceEvent::Kind::Wr32, MmioBlock::Controller, 0x1104u, 0x800097b4u},
        {TraceEvent::Kind::Wr32, MmioBlock::Controller, 0x1100u, 0x0000001bu},
        {TraceEvent::Kind::Wr32, MmioBlock::Controller, 0x1104u, 0x80005030u},
        {TraceEvent::Kind::Wr32, MmioBlock::Controller, 0x1100u, 0x0000001cu},
        {TraceEvent::Kind::Wr32, MmioBlock::Controller, 0x1104u, 0x80005030u},
        {TraceEvent::Kind::Wr32, MmioBlock::Controller, 0x1100u, 0x0000001eu},
        {TraceEvent::Kind::Wr32, MmioBlock::Controller, 0x1104u, 0x80000007u},
        {TraceEvent::Kind::Delay, MmioBlock::Controller, 0x0000u, 100u},
        {TraceEvent::Kind::Wr32, MmioBlock::Controller, 0x184cu, 0x00000012u},

        // STEP 11: speed_limit (max_gen = 2)
        {TraceEvent::Kind::Wr16, MmioBlock::Controller, 0x00dcu, 0x0002u},
        {TraceEvent::Kind::Wr32, MmioBlock::Controller, 0x00b8u, 0x00000002u},

        // STEP 12: deassert_perst
        {TraceEvent::Kind::Wr32, MmioBlock::Controller, 0x4064u, 0x00000004u},

        // STEP 13: wait_link_up (2 ms -> 2 sleeps of 1 ms)
        {TraceEvent::Kind::Sleep, MmioBlock::Controller, 0x0000u, 1u},
        {TraceEvent::Kind::Sleep, MmioBlock::Controller, 0x0000u, 1u},

        // STEP 14: post_link_wait (100 ms sleep)
        {TraceEvent::Kind::Sleep, MmioBlock::Controller, 0x0000u, 100u},

        // STEP 16: outbound_window0
        {TraceEvent::Kind::Wr32, MmioBlock::Controller, 0x400cu, 0x00000000u},
        {TraceEvent::Kind::Wr32, MmioBlock::Controller, 0x4010u, 0x00000000u},
        {TraceEvent::Kind::Wr32, MmioBlock::Controller, 0x4070u, 0x3ff00000u},
        {TraceEvent::Kind::Wr32, MmioBlock::Controller, 0x4080u, 0x0000001bu},
        {TraceEvent::Kind::Wr32, MmioBlock::Controller, 0x4084u, 0x0000001bu},

        // STEP 17: configure_endpoint -> ep_rd32(rc, 0x00)
        {TraceEvent::Kind::Wr32, MmioBlock::Controller, 0x9000u, 0x00100000u},
    };

    check_golden_sequence(T, m, golden);
    check_order_relations(T, m, false);

    // Exact total virtual time: 200 + 200 + 100 + 2000 + 100000 = 102500 us
    CHECK(T, m.now_us == 102500ULL, "expected total time 102500 us, got " + fmt_u64(m.now_us));
    CHECK(T, m.now_us <= 200000ULL, "exceeded upper time bound");
}

// ---------------------------------------------------------------------------
// Test 3: Exact poll counts & virtual time for every wait loop
// ---------------------------------------------------------------------------
void test_wait_poll_counts_and_virtual_times() {
    const char *T = "wait_poll_counts_and_virtual_times";

    // Subtest A: non-trivial multi-poll counts for rescal, MDIO wr, MDIO rd, link wait
    {
        PcieModel m;
        m.rescal_ready_on_poll = 4; // 4 reads of 0x08, 3 delays of 100 us = 300 us
        m.mdio_wr_ready_on_poll =
            3; // 3 reads of 0x1104 per write (10 writes total -> 30 reads, 20*10=200 us)
        m.mdio_rd_ready_on_poll = 4;     // 4 reads of 0x1108 per read (2 reads total -> 8 reads, 6*10=60 us)
        m.link_train_delay_us = 7000ULL; // 8 reads of 0x4068 during wait + 1 during settle + 1 in ep_rd32 =
                                         // 10 reads, 7*1000=7000 us
        ActiveModelGuard guard(m);

        MmioRegion rc(MmioBlock::Controller, &m);
        MmioRegion rescal(MmioBlock::Rescal, &m);
        MmioRegion reset(MmioBlock::Reset, &m);
        Pcie1Blocks blocks;
        blocks.rescal = &rescal;
        blocks.reset = &reset;
        blocks.reset_banks = 1u;
        blocks.bridge_id = 0u;
        blocks.enable_ssc = true;

        const bool ok = bring_up_pcie1_with(rc, blocks, 3u);
        CHECK(T, ok, "multi-poll good path must succeed");

        uint32_t rescal_reads = 0u, mdio_wr_reads = 0u, mdio_rd_reads = 0u, status_reads = 0u;
        uint32_t sleep_1ms = 0u, sleep_100ms = 0u;
        for (const auto &ev : m.trace) {
            if (ev.kind == TraceEvent::Kind::Rd32) {
                if (ev.block == MmioBlock::Rescal && ev.off == 0x08u) ++rescal_reads;
                if (ev.block == MmioBlock::Controller && ev.off == 0x1104u) ++mdio_wr_reads;
                if (ev.block == MmioBlock::Controller && ev.off == 0x1108u) ++mdio_rd_reads;
                if (ev.block == MmioBlock::Controller && ev.off == 0x4068u) ++status_reads;
            } else if (ev.kind == TraceEvent::Kind::Sleep) {
                if (ev.val == 1u)
                    ++sleep_1ms;
                else if (ev.val == 100u)
                    ++sleep_100ms;
            }
        }
        CHECK(T, rescal_reads == 4u, "rescal polls: expected 4, got " + fmt_u64(rescal_reads));
        CHECK(T, mdio_wr_reads == 30u, "mdio_wr polls: expected 30, got " + fmt_u64(mdio_wr_reads));
        CHECK(T, mdio_rd_reads == 8u, "mdio_rd polls: expected 8, got " + fmt_u64(mdio_rd_reads));
        CHECK(T, status_reads == 10u, "PCIE_STATUS polls: expected 10, got " + fmt_u64(status_reads));
        // 7 link polls + 1 SSC wait = 8 sleeps of 1 ms; 1 post-link settle = 1 sleep of 100 ms
        CHECK(T, sleep_1ms == 8u, "1 ms sleeps: expected 8, got " + fmt_u64(sleep_1ms));
        CHECK(T, sleep_100ms == 1u, "100 ms sleeps: expected 1, got " + fmt_u64(sleep_100ms));
        check_no_long_udelay(T, m);

        // Total time: 300 (rescal) + 200 (bridge) + 200 (iddq) + 160 (8*2*10 mdio wr refclk) +
        // 100 (refclk post) + 7000 (link) + 100000 (settle) + 40 (2*2*10 mdio wr ssc) +
        // 60 (2*3*10 mdio rd ssc) + 1000 (ssc sleep) = 109060 us
        CHECK(T, m.now_us == 109060ULL,
              "multi-poll total time: expected 109060 us, got " + fmt_u64(m.now_us));
        CHECK(T, m.now_us <= 200000ULL, "multi-poll exceeded upper time bound");
    }

    // Subtest B: immediate readiness (0 ms link train, 1st poll ready for all)
    {
        PcieModel m;
        m.rescal_ready_on_poll = 1;
        m.mdio_wr_ready_on_poll = 1;
        m.mdio_rd_ready_on_poll = 1;
        m.link_train_delay_us = 0ULL;
        ActiveModelGuard guard(m);

        MmioRegion rc(MmioBlock::Controller, &m);
        const bool ok = bring_up_pcie1(rc, 3u);
        CHECK(T, ok, "immediate link path must succeed");

        uint32_t status_reads = 0u, sleep_1ms = 0u, sleep_100ms = 0u;
        for (const auto &ev : m.trace) {
            if (ev.kind == TraceEvent::Kind::Rd32 && ev.block == MmioBlock::Controller && ev.off == 0x4068u) {
                ++status_reads;
            } else if (ev.kind == TraceEvent::Kind::Sleep) {
                if (ev.val == 1u)
                    ++sleep_1ms;
                else if (ev.val == 100u)
                    ++sleep_100ms;
            }
        }
        // 1 poll in wait_link_up + 1 check in post_link_wait + 1 in ep_rd32 = 3
        CHECK(T, status_reads == 3u, "immediate link status reads: expected 3, got " + fmt_u64(status_reads));
        CHECK(T, sleep_1ms == 0u, "immediate link 1 ms sleeps: expected 0, got " + fmt_u64(sleep_1ms));
        CHECK(T, sleep_100ms == 1u, "immediate link 100 ms sleeps: expected 1, got " + fmt_u64(sleep_100ms));
        check_no_long_udelay(T, m);
        // 200 (bridge) + 200 (iddq) + 100 (refclk) + 0 (link) + 100000 (settle) = 100500 us
        CHECK(T, m.now_us == 100500ULL,
              "immediate link total time: expected 100500 us, got " + fmt_u64(m.now_us));
    }
}

// ---------------------------------------------------------------------------
// Test 4: Error paths (return values, exact log lines, exact timeout polls/times)
// ---------------------------------------------------------------------------
void test_error_paths() {
    // 4a: Empty slot (no link bits, status=0x00000000)
    {
        const char *T = "error_empty_slot";
        PcieModel m;
        m.link_mode = LinkMode::EmptySlot;
        ActiveModelGuard guard(m);

        MmioRegion rc(MmioBlock::Controller, &m);
        const bool ok = bring_up_pcie1(rc, 3u);
        CHECK(T, !ok, "empty slot must return false");
        CHECK(T, m.configure_ep_calls == 0u, "configure_endpoint must not be called on link fail");
        check_link_timeout_log(T, m, 0x00000000u);

        uint32_t status_reads = 0u, sleep_1ms = 0u, sleep_100ms = 0u;
        for (const auto &ev : m.trace) {
            if (ev.kind == TraceEvent::Kind::Rd32 && ev.block == MmioBlock::Controller && ev.off == 0x4068u) {
                ++status_reads;
            } else if (ev.kind == TraceEvent::Kind::Sleep) {
                if (ev.val == 1u)
                    ++sleep_1ms;
                else if (ev.val == 100u)
                    ++sleep_100ms;
            }
        }
        CHECK(T, status_reads == 100u,
              "empty slot must poll PCIE_STATUS 100 times, got " + fmt_u64(status_reads));
        CHECK(T, sleep_1ms == 100u, "empty slot must sleep 1 ms 100 times, got " + fmt_u64(sleep_1ms));
        CHECK(T, sleep_100ms == 0u, "empty slot must not do 100 ms sleep");
        check_no_long_udelay(T, m);
        // 200 + 200 + 100 + 100*1000 = 100500 us
        CHECK(T, m.now_us == 100500ULL, "empty slot time: expected 100500 us, got " + fmt_u64(m.now_us));
        CHECK(T, m.now_us <= 120000ULL, "empty slot exceeded upper time bound");
    }

    // 4b: Only PHY bit (status=0x00000010)
    {
        const char *T = "error_only_phy_bit";
        PcieModel m;
        m.link_mode = LinkMode::OnlyPhy;
        m.link_train_delay_us = 1000ULL;
        ActiveModelGuard guard(m);

        MmioRegion rc(MmioBlock::Controller, &m);
        const bool ok = bring_up_pcie1(rc, 3u);
        CHECK(T, !ok, "only PHY bit must return false");
        check_link_timeout_log(T, m, 0x00000010u);
        check_no_long_udelay(T, m);
        CHECK(T, m.now_us == 100500ULL, "only PHY bit time: expected 100500 us, got " + fmt_u64(m.now_us));
    }

    // 4c: Only DL bit (status=0x00000020)
    {
        const char *T = "error_only_dl_bit";
        PcieModel m;
        m.link_mode = LinkMode::OnlyDl;
        m.link_train_delay_us = 1000ULL;
        ActiveModelGuard guard(m);

        MmioRegion rc(MmioBlock::Controller, &m);
        const bool ok = bring_up_pcie1(rc, 3u);
        CHECK(T, !ok, "only DL bit must return false");
        check_link_timeout_log(T, m, 0x00000020u);
        check_no_long_udelay(T, m);
        CHECK(T, m.now_us == 100500ULL, "only DL bit time: expected 100500 us, got " + fmt_u64(m.now_us));
    }

    // 4d: Link drops during the 100 ms settle
    {
        const char *T = "error_link_drops_during_settle";
        PcieModel m;
        m.link_mode = LinkMode::DropDuringSettle;
        m.link_train_delay_us = 4000ULL;
        m.link_drop_after_up_us = 50000ULL;
        ActiveModelGuard guard(m);

        MmioRegion rc(MmioBlock::Controller, &m);
        const bool ok = bring_up_pcie1(rc, 3u);
        CHECK(T, !ok, "link drop during settle must return false");
        CHECK(T, m.configure_ep_calls == 0u, "configure_endpoint must not be called after drop");
        CHECK(T, has_log_exact(m, "[PI5-PCIE] Link dropped after training\n"),
              "must log '[PI5-PCIE] Link dropped after training'");
        check_no_long_udelay(T, m);
        // 200 + 200 + 100 + 4000 + 100000 = 104500 us
        CHECK(T, m.now_us == 104500ULL, "drop time: expected 104500 us, got " + fmt_u64(m.now_us));
    }

    // 4e: configure_endpoint fails
    {
        const char *T = "error_configure_endpoint_fails";
        PcieModel m;
        m.configure_ep_should_fail = true;
        m.link_train_delay_us = 1000ULL;
        ActiveModelGuard guard(m);

        MmioRegion rc(MmioBlock::Controller, &m);
        const bool ok = bring_up_pcie1(rc, 3u);
        CHECK(T, !ok, "configure_endpoint failure must return false");
        CHECK(T, m.configure_ep_calls == 1u, "configure_endpoint must have been called");
        CHECK(T, has_log_exact(m, "[PI5-PCIE] configure_endpoint failed\n"),
              "must log '[PI5-PCIE] configure_endpoint failed'");
        CHECK(T, !has_log_substr(m, "PCIe1 link up"), "must not log link up on configure_endpoint failure");
        check_no_long_udelay(T, m);
        CHECK(T, m.now_us == 101500ULL, "cfg fail time: expected 101500 us, got " + fmt_u64(m.now_us));
    }

    // 4f: rescal never ready (timeout -> logs and skips clearing RESCAL_START, continues)
    {
        const char *T = "error_rescal_timeout";
        PcieModel m;
        m.rescal_ready_on_poll = -1;
        m.link_train_delay_us = 1000ULL;
        ActiveModelGuard guard(m);

        MmioRegion rc(MmioBlock::Controller, &m);
        MmioRegion rescal(MmioBlock::Rescal, &m);
        Pcie1Blocks blocks;
        blocks.rescal = &rescal;

        const bool ok = bring_up_pcie1_with(rc, blocks, 3u);
        CHECK(T, ok, "rescal timeout is non-fatal, bring-up should continue and succeed");
        CHECK(T, has_log_exact(m, "[PI5-PCIE] rescal timeout\n"), "must log '[PI5-PCIE] rescal timeout'");
        CHECK(T, m.rescal_status_polls == 10u,
              "rescal timeout must poll 10 times, got " + fmt_u64(m.rescal_status_polls));
        CHECK(T, (m.rescal_start & 0x1u) == 0x1u, "RESCAL_START must NOT be cleared on timeout");
        check_no_long_udelay(T, m);
        // 10*100 (rescal) + 200 + 200 + 100 + 1000 + 100000 = 102500 us
        CHECK(T, m.now_us == 102500ULL, "rescal timeout time: expected 102500 us, got " + fmt_u64(m.now_us));
    }

    // 4g: MDIO write timeout on each of the 8 writes of refclk setup (with link coming up)
    {
        struct RefclkWrite {
            int txn;
            const char *addr_hex;
        };
        const RefclkWrite writes[] = {
            {1, "0x1f"}, {2, "0x16"}, {3, "0x17"}, {4, "0x18"},
            {5, "0x19"}, {6, "0x1b"}, {7, "0x1c"}, {8, "0x1e"},
        };
        for (const auto &w : writes) {
            const std::string tname = std::string("error_refclk_mdio_wr_link_up_txn") + fmt_u64(w.txn);
            const char *T = tname.c_str();
            PcieModel m;
            m.mdio_wr_fail_on_txn = w.txn;
            m.link_train_delay_us = 1000ULL;
            ActiveModelGuard guard(m);

            MmioRegion rc(MmioBlock::Controller, &m);
            const bool ok = bring_up_pcie1(rc, 3u);
            CHECK(T, !ok, "refclk MDIO write timeout with link up must return false");
            CHECK(T,
                  has_log_exact(m, std::string("[PI5-PCIE] mdio write timeout (addr=") + w.addr_hex + ")\n"),
                  std::string("must log mdio write timeout for addr=") + w.addr_hex);
            CHECK(T, has_log_exact(m, "[PI5-PCIE] can't set refclk\n"),
                  "must log '[PI5-PCIE] can't set refclk'");
            CHECK(T, has_log_exact(m, "[PI5-PCIE] Link came up with reference clock not set up\n"),
                  "must log '[PI5-PCIE] Link came up with reference clock not set up'");
            CHECK(T, !has_log_substr(m, "PCIe1 link up"),
                  "must not log PCIe1 link up when refclk setup failed");
            CHECK(T, m.mdio_wr_polls == 10u, "MDIO write timeout must poll 10 times");
            CHECK(T, m.configure_ep_calls == 0u,
                  "configure_endpoint must not be called when refclk setup failed");

            bool wrote_phy_ctl_15 = false;
            bool wrote_outbound = false;
            bool slept_100ms = false;
            for (const auto &ev : m.trace) {
                if (ev.kind == TraceEvent::Kind::Wr32 && ev.block == MmioBlock::Controller) {
                    if (ev.off == 0x184cu) {
                        wrote_phy_ctl_15 = true;
                    }
                    if (ev.off == 0x400cu || ev.off == 0x4010u || ev.off == 0x4070u || ev.off == 0x4080u ||
                        ev.off == 0x4084u) {
                        wrote_outbound = true;
                    }
                }
                if (ev.kind == TraceEvent::Kind::Sleep && ev.val == 100u) {
                    slept_100ms = true;
                }
            }
            CHECK(T, !wrote_phy_ctl_15, "0x184c must be skipped when refclk MDIO write fails");
            CHECK(T, !wrote_outbound, "no outbound window write when refclk MDIO write fails");
            CHECK(T, !slept_100ms, "no 100 ms sleep when refclk MDIO write fails");
            check_no_long_udelay(T, m);
            // 200 (bridge) + 200 (iddq) + 100 (10*10 mdio timeout) + 0 (100us skipped) + 1000 (link) +
            // 0 (100 ms settle skipped) = 1500 us
            CHECK(T, m.now_us == 1500ULL,
                  "refclk fail + link up time: expected 1500 us, got " + fmt_u64(m.now_us));
        }

        // 4h: MDIO write timeout on refclk setup with a link that does NOT come up
        for (const auto &w : writes) {
            const std::string tname = std::string("error_refclk_mdio_wr_no_link_txn") + fmt_u64(w.txn);
            const char *T = tname.c_str();
            PcieModel m;
            m.mdio_wr_fail_on_txn = w.txn;
            m.link_mode = LinkMode::EmptySlot;
            ActiveModelGuard guard(m);

            MmioRegion rc(MmioBlock::Controller, &m);
            const bool ok = bring_up_pcie1(rc, 3u);
            CHECK(T, !ok, "refclk MDIO write timeout with no link must return false");
            CHECK(T,
                  has_log_exact(m, std::string("[PI5-PCIE] mdio write timeout (addr=") + w.addr_hex + ")\n"),
                  std::string("must log mdio write timeout for addr=") + w.addr_hex);
            CHECK(T, has_log_exact(m, "[PI5-PCIE] can't set refclk\n"),
                  "must log '[PI5-PCIE] can't set refclk'");
            check_link_timeout_log(T, m, 0x00000000u);
            CHECK(T, !has_log_exact(m, "[PI5-PCIE] Link came up with reference clock not set up\n"),
                  "must not log link-came-up line when link did not train");
            CHECK(T, m.configure_ep_calls == 0u,
                  "configure_endpoint must not be called when link did not train");
            check_no_long_udelay(T, m);
            // 200 (bridge) + 200 (iddq) + 100 (10*10 mdio timeout) + 100*1000 (link timeout) = 100500 us
            CHECK(T, m.now_us == 100500ULL,
                  "refclk fail + no link time: expected 100500 us, got " + fmt_u64(m.now_us));
        }
    }

    // 4i: MDIO read timeout (separate from MDIO write!) during SSC (addr 0x02)
    {
        const char *T = "error_mdio_read_timeout_ssc_cntl";
        PcieModel m;
        m.mdio_wr_ready_on_poll = 1;  // writes succeed
        m.mdio_rd_ready_on_poll = -1; // reads never set DONE
        m.link_train_delay_us = 1000ULL;
        ActiveModelGuard guard(m);

        MmioRegion rc(MmioBlock::Controller, &m);
        Pcie1Blocks blocks;
        blocks.enable_ssc = true;

        const bool ok = bring_up_pcie1_with(rc, blocks, 3u);
        CHECK(T, ok, "SSC MDIO read timeout is non-fatal");
        CHECK(T, has_log_exact(m, "[PI5-PCIE] mdio read timeout (addr=0x2)\n"),
              "must log '[PI5-PCIE] mdio read timeout (addr=0x2)'");
        CHECK(T, has_log_exact(m, "[PI5-PCIE] can't enable SSC\n"), "must log '[PI5-PCIE] can't enable SSC'");
        CHECK(T, m.mdio_rd_polls == 10u,
              "MDIO read timeout must poll 10 times, got " + fmt_u64(m.mdio_rd_polls));
        check_no_long_udelay(T, m);
        // 200 + 200 + 100 + 1000 + 100000 + 100 (10*10 mdio rd timeout; skips 1 ms SSC sleep) = 101600 us
        CHECK(T, m.now_us == 101600ULL, "mdio rd timeout time: expected 101600 us, got " + fmt_u64(m.now_us));
    }

    // 4j: MDIO read timeout on 2nd read (SSC_STATUS, addr 0x01)
    {
        const char *T = "error_mdio_read_timeout_ssc_status";
        PcieModel m;
        m.mdio_rd_fail_on_txn = 2; // 2nd MDIO read (addr 0x01)
        m.link_train_delay_us = 1000ULL;
        ActiveModelGuard guard(m);

        MmioRegion rc(MmioBlock::Controller, &m);
        Pcie1Blocks blocks;
        blocks.enable_ssc = true;

        const bool ok = bring_up_pcie1_with(rc, blocks, 3u);
        CHECK(T, ok, "SSC status read timeout is non-fatal");
        CHECK(T, has_log_exact(m, "[PI5-PCIE] mdio read timeout (addr=0x1)\n"),
              "must log '[PI5-PCIE] mdio read timeout (addr=0x1)'");
        CHECK(T, has_log_exact(m, "[PI5-PCIE] can't enable SSC\n"), "must log '[PI5-PCIE] can't enable SSC'");
        check_no_long_udelay(T, m);
    }

    // 4k: MDIO write timeout during SSC (9th MDIO write = SSC MDIO_SET_ADDR 0x1f; 10th = MDIO_SSC_CNTL 0x02)
    for (int fail_txn : {9, 10}) {
        const char *T =
            (fail_txn == 9) ? "error_mdio_write_timeout_ssc_addr" : "error_mdio_write_timeout_ssc_cntl";
        PcieModel m;
        m.mdio_wr_fail_on_txn = fail_txn;
        m.link_train_delay_us = 1000ULL;
        ActiveModelGuard guard(m);

        MmioRegion rc(MmioBlock::Controller, &m);
        Pcie1Blocks blocks;
        blocks.enable_ssc = true;

        const bool ok = bring_up_pcie1_with(rc, blocks, 3u);
        CHECK(T, ok, "SSC MDIO write timeout is non-fatal");
        const std::string expected_wr_log = (fail_txn == 9) ? "[PI5-PCIE] mdio write timeout (addr=0x1f)\n"
                                                            : "[PI5-PCIE] mdio write timeout (addr=0x2)\n";
        CHECK(T, has_log_exact(m, expected_wr_log), "missing expected MDIO write timeout log");
        CHECK(T, has_log_exact(m, "[PI5-PCIE] can't enable SSC\n"), "must log '[PI5-PCIE] can't enable SSC'");
        check_no_long_udelay(T, m);
    }

    // 4l: SSC status missing SSC bit (0x0800 only) or missing PLL_LOCK bit (0x0400 only)
    for (uint16_t bad_status :
         {static_cast<uint16_t>(0x0400u), static_cast<uint16_t>(0x0800u), static_cast<uint16_t>(0x0000u)}) {
        const char *T = "error_ssc_status_bits_missing";
        PcieModel m;
        m.ssc_status_override_en = true;
        m.ssc_status_override = bad_status;
        m.link_train_delay_us = 1000ULL;
        ActiveModelGuard guard(m);

        MmioRegion rc(MmioBlock::Controller, &m);
        Pcie1Blocks blocks;
        blocks.enable_ssc = true;

        const bool ok = bring_up_pcie1_with(rc, blocks, 3u);
        CHECK(T, ok, "missing SSC status bits is non-fatal");
        CHECK(T, has_log_exact(m, "[PI5-PCIE] can't enable SSC\n"),
              "must log '[PI5-PCIE] can't enable SSC' when status=" + fmt_u32(bad_status));
        check_no_long_udelay(T, m);
    }
}

// ---------------------------------------------------------------------------
// Test 5: Link already up at entry and going down on PERST assert
// ---------------------------------------------------------------------------
void test_link_already_up_at_entry() {
    const char *T = "link_already_up_at_entry";
    PcieModel m;
    // Simulate link already trained & active at entry
    m.ctrl_regs[0x4064u] = 0x00000004u; // PERSTB set
    m.ctrl_regs[0x4304u] = 0x00000000u; // IDDQ clear
    m.link_is_up = true;
    m.link_train_delay_us = 5000ULL;
    ActiveModelGuard guard(m);

    MmioRegion rc(MmioBlock::Controller, &m);
    const bool ok = bring_up_pcie1(rc, 3u);
    CHECK(T, ok, "bring-up from already-up link must succeed");
    CHECK(T, m.link_dropped_on_perst, "link must have gone down when PERST was asserted");
    CHECK(T, m.link_is_up, "link must be back up after re-training");
    check_order_relations(T, m, false);
    // 200 + 200 + 100 + 5000 (retrain) + 100000 (settle) = 105500 us
    CHECK(T, m.now_us == 105500ULL, "retrain time: expected 105500 us, got " + fmt_u64(m.now_us));
}

// ---------------------------------------------------------------------------
// Test 6: Stale state at entry (MSI_BAR_CONFIG, BAR1/BAR3 size, PERSTB, RMW preservation)
// ---------------------------------------------------------------------------
void test_stale_state_at_entry() {
    const char *T = "stale_state_at_entry";
    PcieModel m;
    m.ctrl_regs[0x4044u] = 0xdead0001u; // stale MSI_BAR_CONFIG_LO (with EN=1)
    m.ctrl_regs[0x4048u] = 0x0000000fu; // stale MSI_BAR_CONFIG_HI
    m.ctrl_regs[0x402cu] = 0x1234561fu; // stale BAR1 size = 0x1f, upper bits 0x12345600
    m.ctrl_regs[0x403cu] = 0xabcdef15u; // stale BAR3 size = 0x15, upper bits 0xabcdef00
    m.ctrl_regs[0x4064u] = 0x00000005u; // stale PERSTB=1 + unrelated bit 0
    m.ctrl_regs[0x4008u] = 0x80300001u; // stale MAX_BURST_SIZE=3 (0x3<<20) + unrelated bits
    m.ctrl_regs[0x043cu] = 0xaa123456u; // stale class code + upper byte 0xaa
    m.ctrl_regs[0x0188u] = 0x5a5a5a0fu; // stale endian bits 3:2 = 0b11 + other bits
    m.ctrl_regs[0x184cu] = 0x555555ffu; // stale PM_CLK_PERIOD=0xff + upper bits
    m.ctrl_regs[0x00dcu] = 0x00001231u; // stale LCTL2 target=1 + upper bits 0x1230
    m.ctrl_regs[0x00b8u] = 0x76543211u; // stale LCAP speed=1 + upper bits
    m.link_train_delay_us = 1000ULL;
    ActiveModelGuard guard(m);

    MmioRegion rc(MmioBlock::Controller, &m);
    MmioRegion reset(MmioBlock::Reset, &m);
    Pcie1Blocks blocks;
    blocks.reset = &reset;
    blocks.reset_banks = 1u;
    blocks.bridge_id = 64u; // bank 2 >= reset_banks(1): must NOT touch reset block

    const bool ok = bring_up_pcie1_with(rc, blocks, 3u);
    CHECK(T, ok, "stale state bring-up must succeed");

    CHECK(T, m.ctrl_regs[0x4044u] == 0x00000000u, "MSI_BAR_CONFIG_LO must be cleared to 0");
    CHECK(T, m.ctrl_regs[0x4048u] == 0x00000000u, "MSI_BAR_CONFIG_HI must be cleared to 0");
    CHECK(T, m.ctrl_regs[0x402cu] == 0x12345600u,
          "BAR1 size bits must be cleared while preserving upper bits, got " + fmt_u32(m.ctrl_regs[0x402cu]));
    CHECK(T, m.ctrl_regs[0x403cu] == 0xabcdef00u,
          "BAR3 size bits must be cleared while preserving upper bits, got " + fmt_u32(m.ctrl_regs[0x403cu]));
    CHECK(T, m.ctrl_regs[0x4064u] == 0x00000005u,
          "PERSTB must end set with unrelated bits preserved, got " + fmt_u32(m.ctrl_regs[0x4064u]));
    CHECK(T, m.ctrl_regs[0x4008u] == 0x80203481u,
          "MISC_CTRL must clear stale burst bits and preserve unrelated bits, got " +
              fmt_u32(m.ctrl_regs[0x4008u]));
    CHECK(T, m.ctrl_regs[0x043cu] == 0xaa060400u,
          "PRIV1_ID_VAL3 must update low 24 bits and preserve upper byte, got " +
              fmt_u32(m.ctrl_regs[0x043cu]));
    CHECK(T, m.ctrl_regs[0x0188u] == 0x5a5a5a03u,
          "VENDOR_SPECIFIC_REG1 (0x188) must clear bits 3:2 and preserve other bits, got " +
              fmt_u32(m.ctrl_regs[0x0188u]));
    CHECK(T, m.ctrl_regs[0x184cu] == 0x55555512u,
          "PHY_CTL_15 must update low 8 bits and preserve upper bits, got " + fmt_u32(m.ctrl_regs[0x184cu]));
    CHECK(T, (m.ctrl_regs[0x00dcu] & 0xffffu) == 0x1233u,
          "LCTL2 must preserve upper bits, got " + fmt_u32(m.ctrl_regs[0x00dcu]));
    CHECK(T, m.ctrl_regs[0x00b8u] == 0x76543213u,
          "LCAP must preserve upper bits, got " + fmt_u32(m.ctrl_regs[0x00b8u]));
    check_order_relations(T, m, false);

    bool touched_reset = false;
    for (const auto &ev : m.trace) {
        if (ev.block == MmioBlock::Reset) {
            touched_reset = true;
        }
    }
    CHECK(T, !touched_reset, "out-of-range bridge_id bank must not write to reset block");
}

// ---------------------------------------------------------------------------
// Test 7: max_gen = 0, 1, 2, 3, 7
// ---------------------------------------------------------------------------
void test_max_gen_values() {
    const char *T = "max_gen_values";
    struct Case {
        uint8_t max_gen;
        uint32_t expected_speed;
        const char *expected_log;
    };
    const Case cases[] = {
        {0u, 2u, "[PI5-PCIE] PCIe1 link up: Gen2 x1\n"}, {1u, 1u, "[PI5-PCIE] PCIe1 link up: Gen1 x1\n"},
        {2u, 2u, "[PI5-PCIE] PCIe1 link up: Gen2 x1\n"}, {3u, 3u, "[PI5-PCIE] PCIe1 link up: Gen3 x1\n"},
        {7u, 3u, "[PI5-PCIE] PCIe1 link up: Gen3 x1\n"},
    };

    for (const auto &c : cases) {
        PcieModel m;
        m.link_train_delay_us = 1000ULL;
        m.ctrl_regs[0x00dcu] = 0x0000abc0u;
        m.ctrl_regs[0x00b8u] = 0xdef00000u;
        ActiveModelGuard guard(m);

        MmioRegion rc(MmioBlock::Controller, &m);
        const bool ok = bring_up_pcie1(rc, c.max_gen);
        CHECK(T, ok, "max_gen=" + fmt_u64(c.max_gen) + " must succeed");
        CHECK(T, (m.ctrl_regs[0x00dcu] & 0xffffu) == (0xabc0u | c.expected_speed),
              "max_gen=" + fmt_u64(c.max_gen) + " LCTL2 mismatch: " + fmt_u32(m.ctrl_regs[0x00dcu]));
        CHECK(T, m.ctrl_regs[0x00b8u] == (0xdef00000u | c.expected_speed),
              "max_gen=" + fmt_u64(c.max_gen) + " LCAP mismatch: " + fmt_u32(m.ctrl_regs[0x00b8u]));
        CHECK(T, has_log_exact(m, c.expected_log),
              "max_gen=" + fmt_u64(c.max_gen) + " missing log " + std::string(c.expected_log));
        check_no_long_udelay(T, m);
    }
}

// ---------------------------------------------------------------------------
// Test 8: ep_rd32 / ep_wr32 (alignment masking, 0xfff, link down, bad index, read-back flush, out-of-range)
// ---------------------------------------------------------------------------
void test_ep_cfg_access() {
    const char *T = "ep_cfg_access";
    PcieModel m;
    ActiveModelGuard guard(m);
    MmioRegion rc(MmioBlock::Controller, &m);

    // 8a: Link down (neither bit, only PHY bit, only DL bit) -> read PCIE_STATUS only, no 0x9000/0x8000..
    // access
    struct DownCase {
        LinkMode mode;
        uint32_t expected_status;
        const char *label;
    };
    const DownCase down_cases[] = {
        {LinkMode::EmptySlot, 0x00000000u, "link down (0x00)"},
        {LinkMode::OnlyPhy, 0x00000010u, "only PHY bit (0x10)"},
        {LinkMode::OnlyDl, 0x00000020u, "only DL bit (0x20)"},
    };
    for (const auto &dc : down_cases) {
        m.link_is_up = false;
        m.link_is_training = true;
        m.link_train_start_us = 0ULL;
        m.link_train_delay_us = 0ULL;
        m.link_mode = dc.mode;

        const uint32_t prev0 = m.ep_cfg[0];
        const uint32_t prev1023 = m.ep_cfg[1023];
        m.ext_cfg_index = 0x00200000u;

        for (uint16_t off : {static_cast<uint16_t>(0x000u), static_cast<uint16_t>(0xfffu)}) {
            m.trace.clear();
            const uint32_t v = ep_rd32(rc, off);
            CHECK(T, v == 0xffffffffu,
                  std::string("ep_rd32(") + fmt_u32(off) + ") must return all ones when " + dc.label);
            CHECK(T,
                  m.trace.size() == 1u && m.trace[0].kind == TraceEvent::Kind::Rd32 &&
                      m.trace[0].off == 0x4068u && m.trace[0].val == dc.expected_status,
                  std::string("ep_rd32(") + fmt_u32(off) + ") must only read PCIE_STATUS (" +
                      fmt_u32(dc.expected_status) + ") with no 0x9000/0x8000.. access when " + dc.label);

            m.trace.clear();
            ep_wr32(rc, off, 0x12345678u);
            CHECK(T,
                  m.trace.size() == 1u && m.trace[0].kind == TraceEvent::Kind::Rd32 &&
                      m.trace[0].off == 0x4068u && m.trace[0].val == dc.expected_status,
                  std::string("ep_wr32(") + fmt_u32(off) + ") must only read PCIE_STATUS (" +
                      fmt_u32(dc.expected_status) + ") with no write to 0x9000/0x8000.. when " + dc.label);
            CHECK(T, m.ext_cfg_index == 0x00200000u,
                  std::string("ep_wr32 must not change EXT_CFG_INDEX when ") + dc.label);
            CHECK(T, m.ep_cfg[0] == prev0 && m.ep_cfg[1023] == prev1023,
                  std::string("ep_wr32 must not modify ep_cfg when ") + dc.label);
        }
    }
    m.link_mode = LinkMode::Normal;
    m.link_is_training = false;

    // 8b: Link up, wrong PCIE_EXT_CFG_INDEX directly on model -> reading 0x8000 gives all ones
    m.link_is_up = true;
    rc.wr32(0x9000u, 0x00200000u); // wrong bus (bus 2)
    CHECK(T, rc.rd32(0x8000u) == 0xffffffffu,
          "direct read of 0x8000 with wrong EXT_CFG_INDEX must return all ones");

    // 8c: ep_rd32 reads PCIE_STATUS, sets EXT_CFG_INDEX=0x00100000, and ignores low two bits
    m.ep_cfg[0] = 0x11223344u;
    m.ep_cfg[1023] = 0x89abcdefu;
    for (uint16_t off : {static_cast<uint16_t>(0x000u), static_cast<uint16_t>(0x001u),
                         static_cast<uint16_t>(0x002u), static_cast<uint16_t>(0x003u)}) {
        m.trace.clear();
        const uint32_t v = ep_rd32(rc, off);
        CHECK(T, v == 0x11223344u, "ep_rd32(" + fmt_u32(off) + ") expected 0x11223344, got " + fmt_u32(v));
        CHECK(T, m.trace.size() == 3u, "ep_rd32 must emit exactly 3 MMIO ops");
        if (m.trace.size() == 3u) {
            CHECK(T, m.trace[0].kind == TraceEvent::Kind::Rd32 && m.trace[0].off == 0x4068u,
                  "ep_rd32 must read PCIE_STATUS (0x4068) first");
            CHECK(T,
                  m.trace[1].kind == TraceEvent::Kind::Wr32 && m.trace[1].off == 0x9000u &&
                      m.trace[1].val == 0x00100000u,
                  "ep_rd32 must write 0x00100000 to 0x9000 after PCIE_STATUS check");
            CHECK(T, m.trace[2].kind == TraceEvent::Kind::Rd32 && m.trace[2].off == 0x8000u,
                  "ep_rd32 must mask low two bits to 0x8000");
        }
    }

    // 8d: 0xfff (and 0xffc..0xffe) all map to 0x8ffc
    for (uint16_t off : {static_cast<uint16_t>(0xffcu), static_cast<uint16_t>(0xffdu),
                         static_cast<uint16_t>(0xffeu), static_cast<uint16_t>(0xfffu)}) {
        m.trace.clear();
        const uint32_t v = ep_rd32(rc, off);
        CHECK(T, v == 0x89abcdefu, "ep_rd32(" + fmt_u32(off) + ") expected 0x89abcdef, got " + fmt_u32(v));
        CHECK(T, m.trace.size() == 3u, "ep_rd32(0xffc..0xfff) must emit exactly 3 MMIO ops");
        if (m.trace.size() == 3u) {
            CHECK(T, m.trace[0].kind == TraceEvent::Kind::Rd32 && m.trace[0].off == 0x4068u,
                  "ep_rd32(0xfff) must read PCIE_STATUS (0x4068) first");
            CHECK(T,
                  m.trace[1].kind == TraceEvent::Kind::Wr32 && m.trace[1].off == 0x9000u &&
                      m.trace[1].val == 0x00100000u,
                  "ep_rd32(0xfff) must write 0x00100000 to 0x9000");
            CHECK(T, m.trace[2].kind == TraceEvent::Kind::Rd32 && m.trace[2].off == 0x8ffcu,
                  "ep_rd32(0xfff) must access 0x8ffc");
        }
    }

    // 8e: ep_wr32 reads PCIE_STATUS, ignores low two bits, handles 0xfff, and ends with a read back
    m.trace.clear();
    ep_wr32(rc, 0xfffu, 0x55aa66bbu);
    CHECK(T, m.ep_cfg[1023] == 0x55aa66bbu, "ep_wr32(0xfff) did not write dword 1023");
    CHECK(T, m.trace.size() == 4u, "ep_wr32 must emit exactly 4 MMIO ops");
    if (m.trace.size() == 4u) {
        CHECK(T, m.trace[0].kind == TraceEvent::Kind::Rd32 && m.trace[0].off == 0x4068u,
              "ep_wr32 must read PCIE_STATUS (0x4068) first");
        CHECK(T,
              m.trace[1].kind == TraceEvent::Kind::Wr32 && m.trace[1].off == 0x9000u &&
                  m.trace[1].val == 0x00100000u,
              "ep_wr32 must write 0x00100000 to 0x9000 after PCIE_STATUS check");
        CHECK(T,
              m.trace[2].kind == TraceEvent::Kind::Wr32 && m.trace[2].off == 0x8ffcu &&
                  m.trace[2].val == 0x55aa66bbu,
              "ep_wr32(0xfff) must write to 0x8ffc");
        CHECK(T, m.trace[3].kind == TraceEvent::Kind::Rd32 && m.trace[3].off == 0x9000u,
              "ep_wr32 must end with a read back of PCIE_EXT_CFG_INDEX (0x9000)");
    }

    // Round-trip at unaligned offset 0x013 -> 0x8010
    m.trace.clear();
    ep_wr32(rc, 0x013u, 0xdeadbeefu);
    CHECK(T,
          m.trace.size() == 4u && m.trace[0].kind == TraceEvent::Kind::Rd32 && m.trace[0].off == 0x4068u &&
              m.trace[2].off == 0x8010u && m.trace[3].kind == TraceEvent::Kind::Rd32 &&
              m.trace[3].off == 0x9000u,
          "ep_wr32(0x013) must check PCIE_STATUS, write 0x8010, and end with a read back");
    CHECK(T, ep_rd32(rc, 0x010u) == 0xdeadbeefu, "ep_rd32(0x010) round-trip mismatch");

    // 8f: Out-of-range offsets (0x1000, 0xffff) send nothing even when link is up
    for (uint16_t off : {static_cast<uint16_t>(0x1000u), static_cast<uint16_t>(0xffffu)}) {
        m.trace.clear();
        const uint32_t v = ep_rd32(rc, off);
        CHECK(T, v == 0xffffffffu, "ep_rd32(" + fmt_u32(off) + ") must return all ones");
        CHECK(T, m.trace.empty(), "ep_rd32(" + fmt_u32(off) + ") must send no MMIO ops");

        m.trace.clear();
        ep_wr32(rc, off, 0x13579bdfu);
        CHECK(T, m.trace.empty(), "ep_wr32(" + fmt_u32(off) + ") must send no MMIO ops");
    }
}

} // namespace

namespace malum {

void udelay(uint32_t us) noexcept {
    if (g_model) {
        g_model->advance_delay(us);
    }
}

void klog(const char *fmt, ...) noexcept {
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    std::vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    if (g_model) {
        g_model->record_log(buf);
    }
}

} // namespace malum

void kpi_IOSleep(unsigned int milliseconds) noexcept {
    if (g_model) {
        g_model->advance_sleep(milliseconds);
    }
}

namespace malum::pcie {

bool configure_endpoint(MmioRegion &rc) noexcept {
    if (!g_model) {
        return false;
    }
    ++g_model->configure_ep_calls;
    g_model->configure_ep_vid_did = ep_rd32(rc, 0x00u);
    return !g_model->configure_ep_should_fail;
}

} // namespace malum::pcie

int main() {
    test_golden_full_with_blocks_and_ssc();
    test_golden_bring_up_pcie1_minimal();
    test_wait_poll_counts_and_virtual_times();
    test_error_paths();
    test_link_already_up_at_entry();
    test_stale_state_at_entry();
    test_max_gen_values();
    test_ep_cfg_access();

    if (g_failures != 0) {
        std::fprintf(stderr, "TOTAL FAILURES: %d\n", g_failures);
        return 1;
    }
    std::printf("ALL TESTS PASSED\n");
    return 0;
}
