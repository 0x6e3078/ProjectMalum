#!/usr/bin/env python3
"""Per-job GPU census from the frame trace of a MALUM_GRAPHICS_DIAGNOSTICS=1 plug-in.

  gpu_census.py LOG            every traced frame's jobs added up by kind, per frame
  gpu_census.py --jobs N LOG   also the jobs of the first N traced frames, one line each

The trace is /private/tmp/malum_perf_frames.log (drivers/v3d71/air2v3d/runtime/mfcs.c, perf_frames_log). Traced
frames run each job alone and once more for its binning, so their own length means nothing; the job
times do. A job's time is submit to retired, about 10 us of which are the call itself."""
import argparse
import collections
import re

FORMATS = ["BGRA8", "RGBA8", "R32U", "RGBA16F", "R8U", "D32F", "D24S8", "D16", "RG16F", "R16F", "RGBA32F",
           "RG32F", "R32F", "R8", "RG8", "RGB10A2", "RGBA8s", "BGRA8s", "RG16U", "XR10", "BGR10A2"]
TARGETS = ["BGRA8", "RGBA8", "R8", "RG8", "XR10", "RGBA16F", "RGBA16Fr", "RGBA32F", "XR10_2P", "XR10_1P",
           "RGBA16U", "RG16U"]
OPS = ["color", "img", "mua", "m1a", "shadow", "pnc", "bds", "glass", "bvc", "vcm", "lrp", "add", "spl",
       "s1a", "blur", "vblur", "sdf_out", "sdf_rim", "sdf_dkf", "copy", "glass_tex", "cs_cap", "cs_blur",
       "hdr_quarter", "24", "25", "26", "27", "28", "29", "air"]  # air: folded passes
ENDED = {"T": "target", "D": "dependency", "A": "air", "W": "wait", "C": "full", "L": "clear", "P": "present", "F": "flush", "H": "heldclear", "?": "-"}

JOB = re.compile(r"J(\d+)x(\d+)/h(\d+)/d(\d+)/L(\d+)/r(\d+)/o([0-9a-f]+)/t(\d+)/k(\d+)/u(\d+)(B?)/s(\d+)(.)(.*):"
                 r"(\d+)(?:/(\d+))?$")
WINDOW = re.compile(r"W(.)/f(\d+)(\+[tS])?/b(\d+),(\d+),(\d+),(\d+)/T(\d+)x(\d+)/s(\d+),(\d+),(\d+)/"
                    r"w(\d+),(\d+),(\d+)x(\d+)(?:/c(\d+)/a(\d+),(\d+))?$")
FOLDED = re.compile(r"A(\d+)x(\d+)/h(\d+)/d(\d+)$")
KIND = re.compile(r"K([0-9a-f]+)/n(\d+)/p(\d+)/q(\d+)/t(\d+)$")
VERTICES = re.compile(r"V\d+/[^/]*/[^/]*/[^/]*/[^/]*/(.*)$")
PASS = re.compile(r"P(\d+)x(\d+)/h(\d+)/d(\d+):(\d+)$")
RENDER = re.compile(r"R(\d+)/b(\d+),(\d+),(\d+),(\d+)/s(\d+),(\d+)$")
LAST = re.compile(r"G(\d+)/(\d+)/f(\d+)/T(\d+)x(\d+)/n(\d+)/c(\d+)/(.):(\d+)/(\d+)$")
SPLIT = re.compile(r"X(\d+)/d(\d+)/s(\d+),(\d+):(\d+)/(\d+)$")


def name(table, i):
    return table[i] if 0 <= i < len(table) else str(i)


class Job:
    """One render job: kind and target name it, the rest are numbers."""

    def __init__(self, engine, kind, target, us, binning=0):
        self.engine, self.kind, self.target, self.us, self.bin = engine, kind, target, us, binning
        self.draws = self.px = self.loaded = self.shaded = self.frame_px = 0
        self.note = ""


def parse_trace(line):
    """The jobs of one trace line, in order."""
    jobs, shaders, last_render = [], [], None
    for ev in line.split()[1:]:
        if m := JOB.match(ev):
            ops = "+".join(name(OPS, i) for i in range(32) if int(m[7], 16) >> i & 1) or "clear"
            j = Job("hand", ops, f"{m[1]}x{m[2]}", int(m[15]), int(m[16] or 0))
            j.draws, j.px, j.frame_px = int(m[4]), int(m[6]), int(m[1]) * int(m[2])
            j.loaded = j.px if m[5] == "1" else 0
            j.note = f"h{m[3]} " + ("load" if m[5] == "1" else "clear" if m[5] == "2" else f"L{m[5]}")
            jobs.append(j)
        elif (m := WINDOW.match(ev)) and jobs:
            j = jobs[-1]
            j.target += " " + name(TARGETS, int(m[2])) + (m[3] or "")
            emit, noload = int(m[10]), int(m[11])
            if j.loaded and emit:
                j.loaded = j.px * (emit - noload) // emit
            j.frame_px = int(m[15]) * int(m[16])
            j.note += (f" box {m[4]},{m[5]}-{m[6]},{m[7]} st {emit}/{m[12]} noload {noload}"
                       f" window {m[15]}x{m[16]} ended:{ENDED.get(m[1], m[1])}")
            if m[17]:
                j.note += f" copied {m[17]} folded {m[18]} ({m[19]} draws)"
        elif (m := KIND.match(ev)) and jobs:
            j = jobs[-1]
            j.shaded += int(m[3])
            key = int(m[1], 16)
            j.note += f" [{name(OPS, key & 31)} {m[2]}x {int(m[3])}px {m[4]}i {m[5]}t]"
        elif m := VERTICES.match(ev):
            shaders.append(m[1])
        elif m := SPLIT.match(ev):
            j = Job("AIR", "split:" + kinds(shaders), "", int(m[5]), int(m[6]))
            j.draws, j.note = int(m[2]), f"reason {m[1]} st {m[3]}/{m[4]}"
            jobs.append(j)
            shaders = []
        elif FOLDED.match(ev):
            shaders = []  # its draws are part of the compositor's next job
        elif m := PASS.match(ev):
            last_render = [m, None]
        elif (m := RENDER.match(ev)) and last_render:
            last_render[1] = m
        elif (m := LAST.match(ev)) and last_render:
            p, r = last_render
            j = Job("AIR", kinds(shaders), f"{p[1]}x{p[2]} {name(FORMATS, int(m[3]))}", int(m[9]), int(m[10]))
            j.draws, j.frame_px = int(p[4]), int(p[1]) * int(p[2])
            if r:
                emit, grid = int(r[6]), int(r[7])
                j.px = j.frame_px * emit // grid if grid else 0
                j.loaded = j.px if r[1] == "1" else 0
                j.note = (f"h{p[3]} L{r[1]} box {r[2]},{r[3]}-{r[4]},{r[5]} st {emit}/{grid}"
                          f" tile {m[4]}x{m[5]} jobs {m[6]}")
            jobs.append(j)
            shaders, last_render = [], None
        elif ev[0] in "CT" and ":" in ev or re.match(r"T\d+$", ev):
            what, _, us = ev[1:].rpartition(":")
            jobs.append(Job("TFU" if ev[0] == "T" else "compute", what or "-", "", int(us)))
    return jobs


def kinds(shaders):
    return "+".join(f"{s}*{n}" if n > 1 else s for s, n in collections.Counter(shaders).items()) or "-"


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--jobs", type=int, default=0, metavar="N")
    ap.add_argument("log")
    args = ap.parse_args()
    with open(args.log, errors="replace") as f:
        frames = [parse_trace(line) for line in f if line.startswith("trace ")]
    frames = [jobs for jobs in frames if jobs]
    if not frames:
        raise SystemExit("no traced frames in the log")
    for i, jobs in enumerate(frames[: args.jobs]):
        print(f"-- frame {i}: {sum(j.us for j in jobs) / 1000:.2f} ms in {len(jobs)} jobs")
        for j in jobs:
            print(f"{j.us:6d} us bin {j.bin:4d}  {j.engine:7s} {j.target:22s} d{j.draws:<3d} px {j.px:8d}  "
                  f"{j.kind[:90]}  {j.note}")
    n = len(frames)
    table = collections.defaultdict(lambda: [0] * 7)
    engines = collections.Counter()
    for jobs in frames:
        for j in jobs:
            row = table[(j.engine, j.target, re.sub(r"\*\d+", "", j.kind))]
            for k, v in enumerate((1, j.us, j.bin, j.draws, j.px, j.loaded, j.shaded)):
                row[k] += v
            engines[j.engine] += j.us
            engines["binning"] += j.bin
    total = sum(v for k, v in engines.items() if k != "binning")
    print(f"== {n} traced frames, per frame: {total / n / 1000:.2f} ms ("
          + ", ".join(f"{k} {v / n / 1000:.2f}" for k, v in engines.most_common()) + "; binning is part of the jobs)")
    print("  us/frame   bin  jobs draws  stored kpx loaded kpx shaded kpx  engine  target, kind")
    for (engine, target, kind), r in sorted(table.items(), key=lambda kv: -kv[1][1])[:45]:
        print(f"{r[1] / n:10.0f} {r[2] / n:5.0f} {r[0] / n:5.1f} {r[3] / n:5.1f} {r[4] / n / 1000:11.1f}"
              f" {r[5] / n / 1000:10.1f} {r[6] / n / 1000:10.1f}  {engine:7s} {target}, {kind[:110]}")


if __name__ == "__main__":
    main()
