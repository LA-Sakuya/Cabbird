"""Writes the locale catalogs of the packages built from a shared source.

Usage: python -I tools/sync_variant_locales.py
  * AutoCollect, KiboRoute (plugins/Farm/farm.inc): the shared plugins/Farm/locales/<locale>.json
  * RouteCapture (plugins/Capture/plugin.cpp with AZUR_ROUTE_CAPTURE): plugins/Capture/locales/<locale>.json
Every package gets its own window.title and plugin.description on top.
"""
import json
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
SOURCES = {"AutoCollect": "Farm", "KiboRoute": "Farm", "RouteCapture": "Capture"}
TITLES = {"AutoCollect": {"zh-CN": "SS_自动采集"}, "KiboRoute": {"zh-CN": "SS_奇波路线"}, "RouteCapture": {"zh-CN": "SS_路线捕捉"}}
DESCRIPTIONS = {
    "AutoCollect": {"zh-CN": "依次贴地传送到宝箱、采集物、奇波蛋和星瞳，途中自动范围采集并开启杀戮光环"},
    "KiboRoute": {"zh-CN": "按族、进化线、系别或整张地图沿奇波刷新点贴地传送，开启杀戮光环，空站点自动跳过"},
    "RouteCapture": {"zh-CN": "星结自动捕捉（附近、全图、补充图鉴、路线四种模式）：按族、进化线、系别或整张地图规划路线，捕捉名单和杀戮名单可同时指定"},
}

for package, descriptions in DESCRIPTIONS.items():
    if not (ROOT / "plugins" / package).is_dir():
        continue  # a source tree that ships only some packages
    for source in sorted((ROOT / "plugins" / SOURCES[package] / "locales").glob("*.json")):
        shared = json.loads(source.read_text(encoding="utf-8"))
        catalog = dict(shared)
        catalog["messages"] = {**shared["messages"], "window.title": TITLES[package][shared["locale"]],
                               "plugin.description": descriptions[shared["locale"]]}
        target = ROOT / "plugins" / package / "locales" / source.name
        target.parent.mkdir(parents=True, exist_ok=True)
        target.write_text(json.dumps(catalog, ensure_ascii=False, indent=2) + "\n", encoding="utf-8")
        print(target.relative_to(ROOT))
