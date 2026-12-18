#!/usr/bin/env python3
"""Compare two insncheck result files: the reference (real Apple hardware) and the system under test.

Usage: compare.py REFERENCE.out TEST.out

Prints, per instruction kind, how many cases differ and how (signal, FPSR only, or values), with
the first differing case. Exits 1 if anything differs.
"""
from __future__ import annotations

import struct
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import gen_stubs  # noqa: E402

# struct record in insncheck.c: x0-x15, nzcv, fpsr, memory hash, signal, v0-v31 as (low, high)
RECORD = struct.Struct("<84Q")
FIELDS = ([f"x{i}" for i in range(16)] + ["nzcv", "fpsr", "memory", "signal"]
          + [f"v{i // 2}.{'lo' if i % 2 == 0 else 'hi'}" for i in range(64)])
FPSR, SIGNAL = FIELDS.index("fpsr"), FIELDS.index("signal")


def compare(reference: bytes, test: bytes, names: list[str]) -> tuple[list[str], list[str]]:
    """Return (kinds that match in every case, one report line per kind that differs)."""
    per_stub = RECORD.size * len(names)
    if len(reference) != len(test) or not reference or len(reference) % per_stub:
        raise ValueError(f"result sizes {len(reference)} and {len(test)} do not hold the same whole number "
                         f"of cases for {len(names)} stubs; were both produced by the same build?")
    cases = len(reference) // per_stub
    totals: dict[str, int] = {}
    differing: dict[str, dict[str, int]] = {}
    first: dict[str, str] = {}
    for stub, name in enumerate(names):
        totals[name] = totals.get(name, 0) + cases
        for case in range(cases):
            offset = (stub * cases + case) * RECORD.size
            ref = RECORD.unpack_from(reference, offset)
            got = RECORD.unpack_from(test, offset)
            fields = [i for i in range(len(FIELDS)) if ref[i] != got[i]]
            if not fields:
                continue
            if ref[SIGNAL] != got[SIGNAL]:
                how = f"signal {ref[SIGNAL]} on reference, {got[SIGNAL]} on test"
            elif fields == [FPSR]:
                how = "FPSR only"
            else:
                how = "values"
            kinds = differing.setdefault(name, {})
            kinds[how] = kinds.get(how, 0) + 1
            if name not in first:
                detail = ", ".join(f"{FIELDS[i]} {ref[i]:#x} vs {got[i]:#x}" for i in fields[:4])
                first[name] = f"stub {stub} case {case}: {detail}"
    same = [name for name in totals if name not in differing]
    report = []
    for name, kinds in differing.items():
        summary = "; ".join(f"{count} {how}" for how, count in kinds.items())
        report.append(f"DIFFERS {name}: {sum(kinds.values())} of {totals[name]} ({summary}); first {first[name]}")
    return same, report


def main(argv: list[str]) -> int:
    if len(argv) != 3:
        print(__doc__, file=sys.stderr)
        return 2
    names = [name for name, _ in gen_stubs.build()]
    try:
        same, report = compare(Path(argv[1]).read_bytes(), Path(argv[2]).read_bytes(), names)
    except (OSError, ValueError) as err:
        print(f"compare.py: {err}", file=sys.stderr)
        return 2
    print(f"same on both ({len(same)} kinds): {', '.join(same)}")
    for line in report:
        print(line)
    return 1 if report else 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
