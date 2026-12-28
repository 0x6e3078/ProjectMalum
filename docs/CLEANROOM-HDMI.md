# HDMI mode-setting engine: clean-room provenance

`drivers/bcm2712/hdmi_kms_bcm2712.cpp` and `drivers/bcm2712/hdmi_kms_calc.hpp` drive the BCM2712 HDMI PHY and PLL, SCDC scrambling, the PixelValves, HVS6 channel setup, CSC and the AVI InfoFrame. Both files are original MIT code written under a clean-room process.

## Why
- An earlier version of this file, which arrived with the GPU stack merge, turned out to be derived from the Linux vc4/vc6 HDMI driver, which is GPL-2.0.
- GPL code cannot ship in Malum (MIT), so on 2026-12-17 that file was replaced by a stub. With the stub, the outputs keep the firmware's mode.

## Process
1. **Specification.** One party wrote a functional specification: register map, sequences, formulas, error contract and test vectors, in prose and tables, with no code. Register facts were cross-checked against public Raspberry Pi sources.
2. **Implementation.** A separate implementer wrote the new code. It worked in an isolated workspace with no access to the original file, the Malum repository or the network. Its only inputs were:
   - the specification;
   - the public interface header;
   - Malum's own helper headers (`vma2_kpi.hpp`, `vc_mailbox.hpp`, `display_edid.hpp`).

   Feedback to the implementer was limited to compiler errors, test results and references to sections of the specification.
3. **Verification.**
   - The implementation was checked for copying against a list of identifiers, comment phrases and code-shape fingerprints taken from the original. No strong or medium matches were found. The remaining name overlaps trace to the specification's own terms.
   - Function was checked with host tests built from the specification's test vectors (`tests/hdmi_kms_calc_test.cpp`) and a freestanding compile with the kext's flags, then tested on a Raspberry Pi 5.
4. **Integration.** The only edits made in this repository to the implementer's files were include-path adjustments.

The full record is kept by the maintainer: specification, isolation configuration, prompts, transcripts, workspace history, copy-check outputs and hash manifests. It is available on request for licensing review.

## Later mechanical rename

The C++ namespace, log tags and boot-args in these files were changed to the project's
current name (`malum`) by script. No logic changed. The records of the clean room keep the
names that were in use at the time.
