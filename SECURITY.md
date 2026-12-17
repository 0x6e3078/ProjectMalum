# Security Policy

## Scope & Current Security Posture

Project Malum is an **active experimental bare-metal hardware enablement and research platform** for running Apple macOS 27.2.1 (`26B131`) on non-Apple ARM64 hardware (Raspberry Pi 5 / `BCM2712` + `RP1`). **It is not currently hardened for multi-user or hostile production use.**

Known bring-up security boundaries that contributors and users must understand:

1. **ARM64e → ARMv8.2-A Binary Translation (`malum-xlate/`):** Cortex-A76 lacks ARMv8.3-A Pointer Authentication (`FEAT_PAuth`). Static and runtime translation strips PAC instructions (`PAC*`/`AUT*`/`XPAC*`) and bypasses the corecrypto FIPS `__TEXT_EXEC` hash check that depends on unmodified arm64e opcodes. This provides architectural compatibility, **not** cryptographic pointer integrity.
2. **GPU submissions and scanout** — The experimental V3D driver checks client ownership of buffer handles and restricts direct framebuffer mapping to root and the `26B131` WindowServer account (UID 88 and process name). Clock changes require root. Display-directed swaps require a WindowServer negotiation and bind to the client and task. These checks do not isolate GPU memory. All clients share the V3D address space, and the driver cannot validate every address reachable through command lists, textures or shader code. A client with submission access could read or corrupt another client's memory. Use only a trusted bench workload on a dedicated device. Review all user-client and DMA paths with maintainers before enabling this on a supported target. Per-client GPU isolation and full validation of nested references remain open.
3. **Physical Test Harness (`malum-bmc/`):** The RP2040 BMC HTTP/USB control interface and TFTP/DHCP scripts are designed strictly for isolated local bench networks and are **not** authenticated for exposure on untrusted networks.
4. **Destructive Storage Operations:** Any SD/NVMe flashing tool must require explicit target selection, device identity verification, and preflight checks.

## Reporting a Vulnerability

Please report security defects responsibly:

- Open a **GitHub Security Advisory** (private vulnerability report) on `https://github.com/Cam396/projectmalum/security/advisories/new`, or contact the maintainer (`@Cam396`) directly before public disclosure.
- Include the affected module, exact commit hash, reproduction steps or malformed input, and impact assessment (e.g., kernel memory corruption, arbitrary physical DMA/MMIO exposure, privilege escalation, or storage corruption).
