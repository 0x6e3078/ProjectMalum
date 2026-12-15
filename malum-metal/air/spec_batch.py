"""Specialize every function WindowServer asked for, with the constants the capture plug-in logged.
Usage: python3 spec_batch.py <index.txt> <QuartzCore default.metallib> <airspec> <out dir>
index.txt lines (per process): "spec L<lib> base=<name> name=<specialized> vals=<class> n=<k>" then k lines
"c <index> <MTLDataType> <hex> <name|->"."""
import os
import re
import subprocess
import sys

idx, metallib, airspec, out = sys.argv[1:5]
lldir = sys.argv[5] if len(sys.argv) > 5 else None
_maps = {}
def name_map(base):
    """name -> index from !air.function_constants nodes in air2nir --ll output (ll_<base>.txt)."""
    if base in _maps:
        return _maps[base]
    m = {}
    path = os.path.join(lldir, "ll_%s.txt" % base) if lldir else None
    if path and os.path.exists(path):
        for line in open(path, encoding="utf-8", errors="replace"):
            mm = re.match(r'^!\d+ = !\{ptr addrspace\(2\) @\S+, !"\w+", !"(\w+)", i32 (\d+), i1 (?:true|false)\}', line)
            if mm:
                m[mm.group(1)] = int(mm.group(2))
    _maps[base] = m
    return m
os.makedirs(out, exist_ok=True)
specs = []
cur = None
for line in open(idx, encoding="utf-8", errors="replace"):
    parts = line.rstrip("\n").split(" ")
    if len(parts) < 3 or parts[1] != "WindowServer":
        continue
    kind = parts[2]
    if kind == "spec":
        kv = dict(p.split("=", 1) for p in parts[4:] if "=" in p)
        cur = {"lib": parts[3], "base": kv.get("base", "-"), "name": kv.get("name", "-"), "c": []}
        specs.append(cur)
    elif kind == "c" and cur is not None:
        cur["c"].append((int(parts[3]), int(parts[4]), parts[5], parts[6] if len(parts) > 6 else "-"))

seen = {}
rows = []
for s in specs:
    if s["lib"] != "L1":
        continue
    key = (s["base"], tuple(sorted(s["c"])))
    if key in seen:
        continue
    seen[key] = 1
    nm = name_map(s["base"])
    by_name = [c for c in s["c"] if c[0] < 0 and c[3] not in nm]
    args = ["%d=%s" % (c[0] if c[0] >= 0 else nm[c[3]], c[2]) for c in s["c"] if c[0] >= 0 or c[3] in nm]
    label = s["name"] if s["name"] != "-" else s["base"]
    r = subprocess.run([airspec, metallib, s["base"]] + args, capture_output=True, text=True, timeout=600)
    safe = re.sub(r"[^A-Za-z0-9_.-]", "_", "%s__%s" % (s["base"], label))
    with open(os.path.join(out, safe + ".nir"), "w") as f:
        f.write(r.stdout)
    m = re.search(r"nir_instrs=(\d+)", r.stderr)
    rows.append((s["base"], label, len(args), len(by_name), r.returncode, m.group(1) if m else "-",
                 r.stderr.strip().splitlines()[-1][:160] if r.stderr.strip() else ""))

ok = sum(1 for r in rows if r[4] == 0)
print("specializations: %d distinct, translated %d, failed %d" % (len(rows), ok, len(rows) - ok))
for r in sorted(rows):
    print("%-4s %-22s %-40s idx=%-3d named=%-3d instrs=%-6s %s" % ("OK" if r[4] == 0 else "FAIL", r[0], r[1], r[2], r[3], r[5],
                                                                 "" if r[4] == 0 else r[6]))
