"""List the localization keys a plugin uses, as the Cabbird i18n checker finds them.

Usage: python -I tools/locale_keys.py <plugin.cpp> [locales/zh-CN.json]
Prints every key with its English fallback as JSON. With a catalog, prints only the keys the
catalog lacks and then the catalog keys the code no longer uses.
"""
import json
import re
import sys
from pathlib import Path

STRING = r'"((?:[^"\\]|\\.)*)"'
CALL = re.compile(r"\b\w+\s*\.\s*(?:Text|Format|Label)\s*\(\s*" + STRING + r"\s*,\s*" + STRING)
TABLE = re.compile(r"(?s)\b(?:constexpr|const)\s+StatusText\s+\w+\s*\[[^\]]*\]\s*=\s*\{(.*?)\};")
PAIR = re.compile(r"\{\s*" + STRING + r"\s*,\s*" + STRING + r"\s*\}")

source = Path(sys.argv[1]).read_text(encoding="utf-8")
keys = {}
for match in CALL.finditer(source):
    keys.setdefault(match.group(1), match.group(2))
for table in TABLE.finditer(source):
    for match in PAIR.finditer(table.group(1)):
        keys.setdefault(match.group(1), match.group(2))

if len(sys.argv) > 2 and Path(sys.argv[2]).exists():
    catalog = json.loads(Path(sys.argv[2]).read_text(encoding="utf-8"))["messages"]
    missing = {k: v for k, v in keys.items() if k not in catalog}
    print(json.dumps(missing, ensure_ascii=False, indent=1))
    print("unused:", sorted(k for k in catalog if k not in keys and not k.startswith("plugin.")))
else:
    print(json.dumps(keys, ensure_ascii=False, indent=1))
