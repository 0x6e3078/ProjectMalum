#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Makes payload.bin for the System76 Thelio Astra. README.md in the folder above has the steps before and after this."""
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[4] / "drivers/experimental/altra/boot"))
import altra_pack  # noqa: E402

if __name__ == "__main__":
    sys.exit(altra_pack.main("System76 Thelio Astra", "thelio-astra"))
