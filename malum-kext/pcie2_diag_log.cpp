/* Boot-time log of the PCIe2 (RP1 link) root complex state. Read-only: see pcie2_diag.hpp. */
#include "pcie2_diag_log.hpp"
#include "malum_platform.hpp"
#include "pcie2_diag.hpp"
#include "vma2_kpi.hpp"

namespace ravyn::pcie2diag {
namespace {

/* Gives the snapshot code read access only; there is deliberately no wr32 here. */
struct ReadOnlyRegs {
    const MmioRegion &m;
    uint32_t rd32(uint32_t off) const noexcept { return m.rd32(off); }
};

MmioRegion g_rc;
bool g_mapped;
bool g_checked_arg;
bool g_enabled = true;

} // namespace

void log_state(const char *when) noexcept {
    if (!g_checked_arg) {
        g_checked_arg = true;
        uint32_t on = 1u;
        (void)kpi_PE_parse_boot_argn("malum_pcie2_diag", &on, sizeof(on));
        g_enabled = on != 0u;
        if (!g_enabled) klog("[RAVYN-PCIE2] diagnostic disabled (malum_pcie2_diag=0)\n");
    }
    if (!g_enabled) return;
    if (!g_mapped) {
        /* One mapping for the life of the kernel, reused by every call. */
        g_mapped = g_rc.map(platform::kPcie2RcBase, 0x10000u);
        if (!g_mapped) {
            klog("[RAVYN-PCIE2] %s: could not map the RC registers\n", when);
            return;
        }
    }
    const ReadOnlyRegs regs{g_rc};
    const Snapshot s = take(regs);

    klog("[RAVYN-PCIE2] %s: status=0x%08x (link %s) misc_ctrl=0x%08x misc_ctrl1=0x%08x ubus_ctrl=0x%08x "
         "ubus_timeout=0x%08x cfg_retry_timeout=0x%08x\n",
         when, s.status, link_up(s) ? "up" : "DOWN", s.misc_ctrl, s.misc_ctrl1, s.ubus_ctrl, s.ubus_timeout,
         s.cfg_retry_timeout);
    klog("[RAVYN-PCIE2] %s: axi_intf_ctrl=0x%08x axi_read_error_data=0x%08x qos=0x%08x/0x%08x\n", when,
         s.axi_intf_ctrl, s.axi_read_error_data, s.qos0, s.qos1);
    klog("[RAVYN-PCIE2] %s: bridge cmd/sta=0x%08x buses=0x%08x io/sec_sta=0x%08x pcie_cap@0x%x "
         "devctl/sta=0x%08x lnkctl/sta=0x%08x rootctl=0x%08x rootsta=0x%08x\n",
         when, s.cmd_status, s.bus_numbers, s.io_sec_status, s.pcie_cap, s.dev_ctl_sta, s.lnk_ctl_sta,
         s.root_ctl, s.root_sta);
    if (s.aer_cap != 0u) {
        klog("[RAVYN-PCIE2] %s: AER@0x%x uncor sta/mask/sev=0x%08x/0x%08x/0x%08x cor sta/mask=0x%08x/0x%08x "
             "capctl=0x%08x root cmd/sta=0x%08x/0x%08x src=0x%08x\n",
             when, s.aer_cap, s.uncor_status, s.uncor_mask, s.uncor_severity, s.cor_status, s.cor_mask,
             s.aer_cap_ctl, s.root_err_cmd, s.root_err_status, s.err_source_id);
    } else {
        klog("[RAVYN-PCIE2] %s: no AER capability found on the root port\n", when);
    }
    klog("[RAVYN-PCIE2] %s: summary: UBUS error replies %s, AXI read-error data 0x%08x, latched errors %s\n",
         when, error_replies_suppressed(s) ? "suppressed" : "ENABLED (an RP1 fault may raise an SError)",
         s.axi_read_error_data, errors_latched(s) ? "PRESENT" : "none");
}

} // namespace ravyn::pcie2diag
