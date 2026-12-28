# Security

Malum runs macOS 27.2.1 (`26B131`) bare-metal on non-Apple ARM64 hardware (Raspberry Pi 5, `BCM2712` + `RP1`).
It's an experimental research project, and it isn't hardened for multi-user or hostile production use.

Known gaps:

1. arm64e to ARMv8.2-A translation (`core/kernel/`). The Cortex-A76 doesn't have ARMv8.3-A pointer authentication (`FEAT_PAuth`).
   Static and runtime translation strips the PAC instructions (`PAC*`/`AUT*`/`XPAC*`) and bypasses the
   corecrypto FIPS `__TEXT_EXEC` hash check, which depends on unmodified arm64e opcodes. It's there for
   compatibility and gives you no cryptographic pointer integrity.
2. GPU submissions and scanout. The experimental V3D driver checks that clients own the buffer handles they
   pass, and only root and the `26B131` WindowServer account (UID 88, plus the process name) can map the
   framebuffer directly. Clock changes need root, and display-directed swaps need a WindowServer negotiation and
   stay bound to the client and task. None of that isolates GPU memory. Every client shares the V3D address space, and
   the driver can't validate every address reachable through command lists, textures or shader code, so a client
   that can submit work could read or corrupt another client's memory. Only run trusted bench workloads, on a
   dedicated device. Review all user-client and DMA paths with the maintainers before enabling this on a
   supported target. Per-client GPU isolation and full validation of nested references are still open.
3. Test harness (`malum-bmc/`). The BMC's HTTP/USB control interface (RP2040) and the TFTP/DHCP scripts are for
   an isolated local bench network. They aren't authenticated well enough to face an untrusted one.
4. Destructive storage operations. Any SD/NVMe flashing tool must make you pick the target explicitly, check
   that it's the right device, and run preflight checks first.
5. Code signing. AMFI still checks a program's signature when it starts. Three things around it are changed:
   - `cs_validate_page` never marks a changed code page as tainted. We rewrite instructions in place, and that would fail the
     check. It also hides any other change to those pages.
   - The launch constraints in the trust cache are cleared, so system programs can be started from places Apple doesn't allow.
   - Rosetta's translated files no longer need a trust cache entry in `supplementalVnodeCheckSignature`. They still need
     AMFI's own local signature ([docs/ROSETTA.md](docs/ROSETTA.md)).
6. Keychain and saved passwords. A Pi has no Secure Enclave and no hardware key. The AES step of the key store
   (`core/kernel/hw_crypt.S`) uses one fixed key that's the same in every install and public in this repo, and the xART
   seeds are kept in memory only, with an all-zero key. Nothing ties the keychain to your board: somebody with a copy of the drive only has
   your password left to guess.
7. Protections that are off. System Integrity Protection is off (`csr_active_config = 0x1ff7`), so a program with root rights can change
   system files. macOS no longer checks the seal of its system volume, because Malum adds files to it. FairPlay is off, and one
   self-test of the crypto library is skipped (see 1). [docs/SIP-MINIMAL.md](docs/SIP-MINIMAL.md) says where the SIP value is set, and which
   parts of SIP we hope to turn back on.

## Reporting a vulnerability

Please report it privately first. Open a GitHub Security Advisory at
`https://github.com/Cam396/projectmalum/security/advisories/new`, or contact the maintainer (`@Cam396`) directly
before disclosing it publicly.

Include the affected module, the exact commit hash, and reproduction steps or the malformed input. Say what the
impact is, for example kernel memory corruption, arbitrary physical DMA/MMIO exposure, privilege escalation or
storage corruption.
