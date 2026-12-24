"""Pinned Unicode identifier properties and advisory name diagnostics.

The grammar accepts this version's XID repertoire plus leading underscore,
minus default-ignorable characters. NFC/NFD on the pinned, assigned repertoire
are stable with a normalization database at least as new as this version.
No identifier is ever normalized into a different spelling or renamed.
"""
from __future__ import annotations
import bisect
import json
from pathlib import Path
import unicodedata as _host_ucd

DATA_PATH = Path(__file__).resolve().with_name("unicode-profile.json")
_DATA = json.loads(DATA_PATH.read_text(encoding="utf-8"))
UNICODE_VERSION = "16.0.0"
if _DATA["format"] != 1 or _DATA["version"] != UNICODE_VERSION:
    raise RuntimeError("Unicode profile data does not match reference syntax")


def _version(s):
    return tuple(int(x) for x in s.split("."))


if _version(_host_ucd.unidata_version) >= _version(UNICODE_VERSION):
    normalization = _host_ucd
else:
    # The runner installs this pinned fallback only on older Python UCDs.
    try:
        import unicodedata2 as normalization
    except ImportError as exc:
        raise RuntimeError("reference Unicode profile requires a UCD >= 16.0.0; use run-check.sh") from exc
    if normalization.unidata_version != UNICODE_VERSION:
        raise RuntimeError("reference Unicode normalization fallback must be version 16.0.0")

NORMALIZATION_VERSION = normalization.unidata_version


class RangeTable:
    def __init__(self, rows):
        self.rows = rows
        self.starts = [r[0] for r in rows]

    def row(self, codepoint):
        index = bisect.bisect_right(self.starts, codepoint) - 1
        if index >= 0 and codepoint <= self.rows[index][1]:
            return self.rows[index]
        return None

    def contains(self, codepoint):
        return self.row(codepoint) is not None


PROPS = {name: RangeTable(rows) for name, rows in _DATA["properties"].items()}
SCRIPTS = RangeTable(_DATA["scripts"])
SCRIPT_EXTENSIONS = RangeTable(_DATA["script_extensions"])
CONFUSABLES = {cp: "".join(map(chr, target)) for cp, target in _DATA["confusables"]}


def has_property(char, prop):
    return PROPS[prop].contains(ord(char))


def identifier_problem(name):
    """Return (scalar index, explanation), or None for a legal name."""
    if not name:
        return 0, "empty identifier"
    for i, char in enumerate(name):
        if has_property(char, "Default_Ignorable_Code_Point"):
            return i, f"default-ignorable character U+{ord(char):04X} is not permitted in identifiers"
        prop = "XID_Start" if i == 0 else "XID_Continue"
        if char != "_" and not has_property(char, prop):
            return i, f"U+{ord(char):04X} is outside the pinned Unicode {UNICODE_VERSION} {prop} repertoire"
    if normalization.normalize("NFC", name) != name:
        return 0, "identifier is not NFC; do not normalize distinct spellings silently"
    return None


def identifier_spelling_error(name):
    """Shared diagnostic for a complete lexical name candidate.

    Keywords and the separate discard token are grammar categories, not
    Unicode spelling errors. This checks only the pinned identifier profile.
    """
    # Both lexical callers obtain the broad NAME candidate from a regex;
    # its ASCII subset is already a valid XID spelling (including '_').
    if name.isascii() and name and (name[0].isalpha() or name[0]=="_") and all(
            c.isalnum() or c=="_" for c in name):
        return None
    problem=identifier_problem(name)
    if problem is None:
        return None
    offset,reason=problem
    return offset,f"identifier must be an NFC Unicode XID identifier: {reason}"


def _script_options(char):
    cp = ord(char)
    record = SCRIPT_EXTENSIONS.row(cp)
    if record is not None:
        scripts = set(record[2])
    else:
        record = SCRIPTS.row(cp)
        scripts = {record[2]} if record is not None else set()
    scripts.difference_update({"Zyyy", "Zinh", "Zzzz"})
    # Resolved-script-set style combinations used for East Asian writing
    # systems. Common/Inherited without explicit extensions do not constrain.
    expanded = set(scripts)
    if scripts & {"Hani", "Hira", "Kana"}:
        expanded.add("Jpan")
    if scripts & {"Hani", "Bopo"}:
        expanded.add("Hanb")
    if scripts & {"Hani", "Hang"}:
        expanded.add("Kore")
    return scripts, expanded


def mixed_scripts(name):
    """Advisory mixed-script result; legitimate combinations remain legal."""
    resolved = None
    encountered = set()
    for char in name:
        scripts, expanded = _script_options(char)
        if not expanded:
            continue
        encountered.update(scripts)
        resolved = expanded if resolved is None else resolved & expanded
    return sorted(encountered) if resolved == set() else []


def skeleton(name):
    """Basic UTS #39 confusable skeleton (NFD, mapping, NFD).

    This is for collision warnings, not a replacement for source names or
    a claim of complete UTS #39 security-profile conformance.
    """
    nfd = normalization.normalize("NFD", name)
    mapped = "".join(CONFUSABLES.get(ord(c), c) for c in nfd)
    return normalization.normalize("NFD", mapped)
