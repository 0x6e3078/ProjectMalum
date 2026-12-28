"""Lay out the fixed V3D programs once, when the plug-in is built."""
import hashlib
import json
from pathlib import Path
import re
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parent
RENDER = ("coordinate", "vertex", "fragment")
CAPACITY = 64 * 1024


def digest(record):
    data = json.dumps(record, sort_keys=True, separators=(",", ":"))
    return hashlib.sha256(data.encode()).hexdigest()


def manifest():
    pins = {}
    for line in (ROOT / "programs.sha256").read_text().splitlines():
        checksum, name = line.split()
        if name in pins or not name.isidentifier():
            raise ValueError(f"invalid shader name in manifest: {name}")
        pins[name] = checksum
    return pins


class Image:
    def __init__(self):
        self.words = []
        self.uploads = []
        self.uniforms = []
        self.pipelines = {}
        self.kernels = {}

    def place(self, program):
        state = program["state"]
        if len(state) != 16 or any(type(v) is not int or not 0 <= v <= 255 for v in state):
            raise ValueError("state does not fit the program descriptor")

        # Each instruction occupies eight bytes. Allow speculative fetches
        # past the final instruction without touching inter-program gaps.
        start = (len(self.words) + 7) & ~7
        code = program["code"]
        count = len(code) + 2
        if (start + count) * 8 > CAPACITY:
            raise ValueError("fixed programs exceed the resident buffer")
        self.words.extend(["0"] * (start - len(self.words)))
        self.words.extend(code)
        self.words.extend(["0", "0"])
        self.uploads.append((start, count))

        first = len(self.uniforms)
        self.uniforms.extend(program["uniforms"])
        if len(self.uniforms) > 65535:
            raise ValueError("uniform table exceeds its index range")
        return (8 * start, first, len(program["uniforms"]), *state)


def link(records, pins):
    image = Image()
    seen = set()
    for group in records:
        render = "pipeline" in group
        key = "pipeline" if render else "kernel"
        roles = RENDER if render else ("compute",)
        if set(group) != {key, *roles}:
            raise ValueError(f"incomplete {key} or unexpected stage")
        label = group[key]
        target = image.pipelines if render else image.kernels
        if label in target or not re.fullmatch("[a-z][a-z0-9_]*", label):
            raise ValueError(f"duplicate or invalid {key} {label}")
        stages = {}
        for role in roles:
            program = group[role].copy()
            name = program.pop("name")
            if name in seen or name not in pins:
                raise ValueError(f"duplicate or unknown program {name}")
            seen.add(name)
            if digest(program) != pins[name]:
                raise ValueError(f"{name} changed its QPU instructions, bindings or pipeline state")
            stages[role] = image.place(program)
        target[label] = stages
    if seen != pins.keys():
        raise ValueError("fixed shader names do not agree with the manifest")
    return image


def descriptor(fields):
    values = ", ".join(map(str, fields[:-4]))
    attributes = ", ".join(map(str, fields[-4:]))
    return f"{{{values}, {{{attributes}}}}}"


def header(image):
    yield "#pragma once"
    yield "static const uint64_t malum_code[] = {"
    for start in range(0, len(image.words), 4):
        yield "    " + " ".join(f"0x{v}ULL," for v in image.words[start:start + 4])
    yield "};"
    for kind, name, pairs in (("Upload", "uploads", image.uploads),
                              ("Uniform", "bindings", image.uniforms)):
        yield f"static const Malum{kind} malum_{name}[] = {{"
        for a, b in pairs:
            yield f"    {{{a}, {b}}},"
        yield "};"
    yield "enum {"
    for name in image.pipelines:
        yield f"    MALUM_{name.upper()},"
    yield "    MALUM_PIPELINE_COUNT"
    yield "};"
    yield "static const MalumPipeline malum_pipelines[MALUM_PIPELINE_COUNT] = {"
    for name, stages in image.pipelines.items():
        yield f"    [MALUM_{name.upper()}] = {{"
        for role, fields in stages.items():
            yield f"        .{role} = {descriptor(fields)},"
        yield "    },"
    yield "};"
    for name, stages in image.kernels.items():
        yield f"static const MalumProgram malum_{name} = {descriptor(stages['compute'])};"


def main(compiler, output):
    pins = manifest()
    run = subprocess.run([compiler], stdout=subprocess.PIPE, text=True, check=True)
    image = link(map(json.loads, run.stdout.splitlines()), pins)
    result = "\n".join(header(image)) + "\n"
    target = Path(output)
    with tempfile.NamedTemporaryFile(mode="w", dir=target.parent, delete=False) as tmp:
        tmp.write(result)
    Path(tmp.name).replace(target)
    print(f"V3D compiled and verified {len(pins)} programs, {len(image.words)*8} resident bytes")


if __name__ == "__main__":
    main(*sys.argv[1:])
