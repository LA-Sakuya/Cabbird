"""Generate common/data/kibo_points.tsv from AzurPromiliaData apc/ (kibo_sources + kibo_species).

Usage: python -I tools/gen_kibo_points.py <AzurPromiliaData/apc> <output.tsv>

One line per spawn point, tab separated:
    scene  kind  x  y  z  species  family  elements  name_zh  name_ja  line
kind: w = wild roaming, f = enemy (fixed), r = enemy (random), b = boss.
Source positions are [x, z, y] (the third value is the height); the output is x, y, z with y up.
family is the codex number without its suffix (regional variants share a family).
elements is a comma-separated list of element_type ids (0 none, 1 fire, ... 9 dark).
line is the evolution line: the codex number of the line's first form, 0 for leader forms (stage 4)
and forms without a growth stage. The data has no evolution table (pet.egg is the species itself), so
lines are inferred from the codex order: consecutive codex numbers whose growth stage rises
(1 -> 2 -> 3, or 1 -> 3) form one line; a stage 1 form, a gap, a stage that does not rise, or a
stage 4 / stage 0 form ends it. Verified for e.g. 168 -> 169 -> 170 (the 小浮蝶 line).
"""
import json
import sys
from pathlib import Path

KINDS = {"wild": "w", "enemy_fixed": "f", "enemy_random": "r", "boss": "b"}


def clean(text):
    return str(text or "").replace("\t", " ").replace("\n", " ").replace("\r", " ").strip()


def evolution_lines(species):
    stage = {}
    for spec in species.values():
        codex = spec.get("iconography")
        if not isinstance(codex, int) or codex <= 0:
            continue
        stage[codex] = min(stage.get(codex, 9), spec.get("stage") or 0)
    line, current, previous = {}, 0, None
    for codex in sorted(stage):
        value = stage[codex]
        if value in (0, 4):
            line[codex], current, previous = 0, 0, None
            continue
        if current == 0 or value == 1 or codex != previous + 1 or value <= stage[previous]:
            current = codex
        line[codex], previous = current, codex
    return line


def main():
    apc, output = Path(sys.argv[1]), Path(sys.argv[2])
    sources = json.loads((apc / "kibo_sources.json").read_text(encoding="utf-8"))
    species = {s["id"]: s for s in json.loads((apc / "kibo_species.json").read_text(encoding="utf-8"))}
    lines_of = evolution_lines(species)
    lines, seen = [], set()
    for source in sources:
        codex = source.get("codex")
        if not isinstance(codex, int) or codex <= 0:
            continue
        spec = species.get(source["id"], {})
        element = spec.get("element", [])
        elements = element if isinstance(element, list) else [element]
        names = source.get("name") or {}
        groups = [("wild", p) for p in source.get("wild") or []]
        groups += [(p.get("kind"), p) for p in source.get("fights") or []]
        for kind, point in groups:
            code = KINDS.get(kind)
            position = point.get("position")
            scene = point.get("scene")
            if not code or not isinstance(scene, int) or not position or len(position) != 3:
                continue
            x, z, y = (float(v) for v in position)
            key = (source["id"], code, scene, round(x, 2), round(y, 2), round(z, 2))
            if key in seen:
                continue
            seen.add(key)
            lines.append("\t".join([
                str(scene), code, f"{x:.3f}", f"{y:.3f}", f"{z:.3f}", source["id"], str(codex),
                ",".join(str(e) for e in elements), clean(names.get("zh-CN")), clean(names.get("ja-JP")),
                str(lines_of.get(codex, 0)),
            ]))
    lines.sort()
    output.parent.mkdir(parents=True, exist_ok=True)
    output.write_text("\n".join(lines) + "\n", encoding="utf-8", newline="\n")
    print(f"{len(lines)} points -> {output}")


if __name__ == "__main__":
    main()
