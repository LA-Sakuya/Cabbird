"""Generate common/data/home_items.tsv from AzurPromiliaData (JP and CN common_item tables).

Usage: python -I tools/gen_home_items.py <AzurPromiliaData> <output.tsv>

One line per home item (common_item type 300..360: wood, stone, ore, crops, fruit, herbs, meat,
fish, seeds, particles, leather, flowers, crafts, cooking intermediates, ingots, dishes, golden
crops, cooking materials), tab separated:
    id  type  name_zh  name_ja
The game shows the JP name at runtime; the CN name lets the plugin show both.
"""
import json
import sys
from pathlib import Path

LOW, HIGH = 300, 360


def clean(text):
    return str(text or "").replace("\t", " ").replace("\n", " ").replace("\r", " ").strip()


def load(root, region, language):
    table = json.loads((root / region / "tables" / "common_item.json").read_text(encoding="utf-8"))
    texts = table.get("texts", {}).get(language, {})
    rows = {}
    for row in table["rows"]:
        name = row.get("name")
        rows[row["id"]] = (row.get("type") or 0, clean(texts.get(str(name), "")) if name else "")
    return rows


def main():
    root, output = Path(sys.argv[1]), Path(sys.argv[2])
    jp = load(root, "JP", "ja-JP")
    cn = load(root, "CN", "zh-CN")
    lines = []
    for item, (kind, ja) in sorted(jp.items()):
        if not LOW <= kind <= HIGH:
            continue
        zh = cn.get(item, (0, ""))[1]
        if not ja and not zh:
            continue
        lines.append(f"{item}\t{kind}\t{zh}\t{ja}")
    output.write_text("\n".join(lines) + "\n", encoding="utf-8", newline="\n")
    print(f"{len(lines)} items -> {output}")


if __name__ == "__main__":
    main()
