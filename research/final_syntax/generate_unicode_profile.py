"""Explicit maintenance command for the pinned reference Unicode profile.

Not called in normal validation; downloads only official versioned data and
writes a compact table with source SHA-256 values and the Unicode license.
Changing VERSION requires reviewing the language's Unicode compatibility.
"""
from __future__ import annotations
import hashlib
import json
from pathlib import Path
import urllib.request

HERE = Path(__file__).resolve().parent
VERSION = "16.0.0"
UCD = f"https://www.unicode.org/Public/{VERSION}/ucd/"
URLS = {
    "properties": UCD + "DerivedCoreProperties.txt",
    "scripts": UCD + "Scripts.txt",
    "extensions": UCD + "ScriptExtensions.txt",
    "aliases": UCD + "PropertyValueAliases.txt",
    "confusables": f"https://www.unicode.org/Public/security/{VERSION}/confusables.txt",
    "license": "https://www.unicode.org/license.txt",
}
PROPERTIES = {
    "XID_Start", "XID_Continue", "Default_Ignorable_Code_Point",
    "Lowercase", "Uppercase", "Cased",
}


def records(text):
    for line in text.splitlines():
        data = line.partition("#")[0].strip()
        if data:
            yield [part.strip() for part in data.split(";")]


def interval(text):
    values = [int(v, 16) for v in text.split("..")]
    return values[0], values[-1]


def compact_rows(rows):
    out = []
    for row in sorted(rows, key=lambda r: r[0]):
        row = list(row)
        if out and row[0] <= out[-1][1]:
            raise ValueError(f"overlapping Unicode ranges: {out[-1]} / {row}")
        if out and row[0] == out[-1][1] + 1 and row[2:] == out[-1][2:]:
            out[-1][1] = row[1]
        else:
            out.append(row)
    return out


def generate():
    raw = {}
    for name, url in URLS.items():
        with urllib.request.urlopen(url, timeout=30) as response:
            raw[name] = response.read()
    text = {name: blob.decode("utf-8") for name, blob in raw.items()}
    for name in ("properties", "scripts", "extensions", "aliases", "confusables"):
        if VERSION not in "\n".join(text[name].splitlines()[:15]):
            raise ValueError(f"unexpected data version for {name}")

    properties = {name: [] for name in sorted(PROPERTIES)}
    for fields in records(text["properties"]):
        codepoints, prop = fields[:2]
        if prop in properties:
            properties[prop].append(interval(codepoints))
    for prop, rows in properties.items():
        properties[prop] = compact_rows(rows)
        if not rows:
            raise ValueError(f"missing property {prop}")

    aliases = {}
    for fields in records(text["aliases"]):
        if fields[0] == "sc":
            for spelling in fields[1:]:
                if spelling:
                    aliases[spelling] = fields[1]
    scripts = compact_rows([(*interval(cp), aliases[script])
                            for cp, script in records(text["scripts"])])
    extensions = compact_rows([(*interval(cp), sorted(aliases[s] for s in names.split()))
                               for cp, names in records(text["extensions"])])
    skeleton = {}
    for source, target, status in records(text["confusables"]):
        cps = source.split()
        if len(cps) != 1 or status != "MA":
            raise ValueError("unexpected confusables data representation")
        cp = int(cps[0], 16)
        if cp in skeleton:
            raise ValueError(f"duplicate confusable mapping U+{cp:04X}")
        skeleton[cp] = [int(ch, 16) for ch in target.split()]

    result = {
        "format": 1,
        "version": VERSION,
        "sources": {name: {"url": URLS[name], "sha256": hashlib.sha256(blob).hexdigest()}
                    for name, blob in raw.items()},
        "properties": properties,
        "scripts": scripts,
        "script_extensions": extensions,
        "confusables": sorted(skeleton.items()),
    }
    # Compact arrays avoid keeping megabytes of duplicated raw UCD sources.
    path = HERE / "unicode-profile.json"
    path.write_text(json.dumps(result,ensure_ascii=True,separators=(",",":"))+"\n")
    (HERE / "UNICODE-LICENSE.txt").write_bytes(raw["license"])
    print(f"Unicode {VERSION}: {path.stat().st_size} bytes, "
          f"{len(skeleton)} mappings, {len(scripts)} script intervals")


if __name__ == "__main__":
    generate()
