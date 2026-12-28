"""Union of rwa manifests: S (specialisation) and P (pipeline) lines keyed by their name; the first file wins on a clash."""
import sys
old, new, out = sys.argv[1:4]
seen, lines, added = set(), [], []
for i, path in enumerate((old, new)):
    for line in open(path, encoding="utf-8"):
        p = line.split(" ", 2)
        key = (p[0], p[1]) if len(p) > 1 else (line,)
        if key in seen:
            continue
        seen.add(key)
        lines.append(line if line.endswith("\n") else line + "\n")
        if i == 1 and p[0] == "P":
            added.append(p[1])
# S lines first, so every P finds its specialisations
lines.sort(key=lambda ln: 0 if ln.startswith("S ") else 1)
open(out, "w", encoding="utf-8").writelines(lines)
print("S", sum(ln.startswith("S ") for ln in lines), "P", sum(ln.startswith("P ") for ln in lines), "new pipelines:", added)
