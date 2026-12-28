# The Pi 5 armstub

`malum-24mhz.bin` is Trusted Firmware-A 2.16.0 for the Raspberry Pi 5, built by us with the two changes in this
directory. It's here ready-made because the Xcode command line tools can't build it, and an install from a Mac needs it.

| | |
|---|---|
| Built with | [build_armstub.py](../build_armstub.py), GCC and binutils for `aarch64-linux-gnu` |
| Source | [TF-A v2.16.0](https://github.com/ARM-software/arm-trusted-firmware), revision `87cc230066271910096e025cf07376dba6c361d8` |
| Source archive, SHA-256 | `70d19ea79f677ea87b432b8954a3bbff8316776da927487eacde5e559e009008` |
| Our changes | `syscnt.patch`, `rpi5_setup.c` |
| `malum-24mhz.bin`, SHA-256 | `340592b0b53fdef8396d2f3708ed377b0362b25d48309d210d381880ed9aefa8` |
| Licences | [tf-a.txt](tf-a.txt), [tf-a-runtime.txt](tf-a-runtime.txt), [LLVM](../../../../licenses/llvm.txt), [Pectin](../../../../licenses/pectin.txt), [Project Malum](../../../../LICENSE) |

The installer puts all of these licences on the BOOT partition as `malum-24mhz-notices.txt`.

To rebuild it, download the archive and run the builder on Linux, as in
[core/kernel/README.md](../../../../core/kernel/README.md). Then copy `build/work/malum-24mhz.bin` here and update the two hashes in
`build_armstub.py` and the one above. `tests/test_armstub.py` builds it again and compares the bytes if
`build/downloads/tf-a-2.16.0.tar.gz` (or `MALUM_TFA_ARCHIVE`) and the toolchain are there. Another compiler version can
give other bytes.
