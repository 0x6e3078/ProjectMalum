#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Makes the boot image for the Radxa ROCK 5B. README.md in the folder above has the steps before and after this."""
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[4] / "drivers/experimental/rk3588/boot"))
import rk3588_pack  # noqa: E402
from rk3588_boot_data import Board  # noqa: E402

BOARD = Board(name="Radxa ROCK 5B", ram="LPDDR4X", dynamic_ram=True, nvme=True)

if __name__ == "__main__":
    sys.exit(rk3588_pack.main(BOARD, "rock-5b"))
