#!/usr/bin/env python3
"""Secondary analysis of published SO 2026 CSV; no data collection or raw data on disk.

Outputs only aggregate counts, denominators, selected cross-tabulations,
pinned revision and data hash. Language usage is NOT syntax preference.
"""
from collections import Counter
import csv
import hashlib
import io
import json
from pathlib import Path
from urllib.request import urlopen

HERE = Path(__file__).resolve().parent
COMMIT = "b0b7590cc3da89ba80f5d195f60cb328a941b1fd"
SHA256 = "ad520b4d5d71f240141e63f0d6f81a3b1898cbdc69efe9ea985496533b15fc2c"
URL = f"https://media.githubusercontent.com/media/StackExchange/Survey/{COMMIT}/packages/archive/2026/survey_results_public.csv"
EXPECTED_ROWS = 30903
EXPECTED_ANSWERS = 13924
LANG_KEY = "LanguagesHaveWorkedWith"
MISSING = {"", "NA", None}

class HashStream(io.RawIOBase):
    def __init__(self, source):
        self.source = source
        self.hash = hashlib.sha256()
    def readable(self):
        return True
    def readinto(self, b):
        data = self.source.read(len(b))
        n = len(data)
        b[:n] = data
        self.hash.update(data)
        return n

def experience_years(v):
    if v == "Less than 1 year":
        return 0
    if v == "More than 50 years":
        return 51
    try:
        return int(v)
    except (ValueError, TypeError):
        return None

def groups(langs, row):
    yield "all_answered"
    if row["CodeMain"] == "I create code as a primary part of my job":
        yield "code_primary_job"
    yrs = experience_years(row["YearsCode"])
    if yrs is not None:
        if yrs <= 2:
            yield "coding_at_most_2_years"
        if yrs >= 10:
            yield "coding_at_least_10_years"
    role = row["Role"]
    if role == "Developer, embedded applications or devices":
        yield "embedded_role"
    if role in ("Developer, front-end", "Developer, full-stack", "Developer, back-end"):
        yield "web_roles"
    if role == "Developer, game or graphics":
        yield "game_role"
    if role in ("Data scientist", "Academic researcher", "AI/ML engineer", "Data engineer"):
        yield "science_data_roles"
    if langs & {"Python", "MicroPython"}:
        yield "python_family_users"
    else:
        yield "no_python_family_reported"
    if langs & {"JavaScript", "TypeScript"}:
        yield "js_ts_users"
    if langs & {"C", "C++", "Rust", "Zig"}:
        yield "systems_language_users"
    if langs & {"Haskell", "OCaml", "F#", "Elixir", "Gleam", "Scala", "Clojure", "Erlang"}:
        yield "functional_language_users"
    if "Rust" in langs:
        yield "rust_users"
    if "Go" in langs:
        yield "go_users"

def main():
    mapping = json.loads((HERE/"syntax-language-mapping.json").read_text())
    mapped = set(mapping["language_references"])
    tags = {k: set(v["languages"]) for k, v in mapping["forms"].items()}
    assert all(v <= mapped for v in tags.values())
    groups_n = Counter()
    hits = {}
    overlap_keys = [
        ("function_def", "function_function"),
        ("function_def", "function_fn"),
        ("function_function", "function_fn"),
        ("binding_let_immutable", "binding_let_mutable"),
        ("generic_square", "generic_angle"),
        ("block_significant", "logic_words"),
        ("pipe_first_argument", "pipe_symbol"),
    ]
    overlap_counts = {a+"__"+b: Counter() for a,b in overlap_keys}
    lang_counts = Counter()
    all_ids = set()
    n = answered = mapped_users = 0
    counts_profile = Counter()
    # This is only a profile of co-listed languages that document these shapes;
    # NOT a claim the same respondent used the constructs or wants them.
    profile_tags = (
       "block_significant", "function_def", "binding_let_var",
       "parameter_name_colon_type", "generic_square", "logic_words",
       "arrow_lambda", "pipe_first_argument", "error_try_prefix_result", "f_string"
    )
    csv.field_size_limit(16*1024*1024)
    with urlopen(URL, timeout=90) as response:
        stream = HashStream(response)
        with io.TextIOWrapper(io.BufferedReader(stream), encoding="utf-8-sig", newline="") as txt:
            reader = csv.DictReader(txt)
            assert {LANG_KEY,"ResponseId","YearsCode","CodeMain","Role"} <= set(reader.fieldnames)
            for row in reader:
                n += 1
                ident = row["ResponseId"]
                assert ident not in all_ids
                all_ids.add(ident)
                raw = row[LANG_KEY]
                if raw in MISSING:
                    continue
                langs = {x.strip() for x in raw.split(";") if x.strip()}
                if not langs:
                    continue
                answered += 1
                lang_counts.update(langs)
                mapped_users += bool(langs & mapped)
                flags = {k: bool(langs & v) for k,v in tags.items()}
                counts_profile[sum(flags[k] for k in profile_tags)] += 1
                for g in groups(langs, row):
                    groups_n[g] += 1
                    h = hits.setdefault(g, Counter())
                    h.update(k for k,v in flags.items() if v)
                for a,b in overlap_keys:
                    relation = ("both" if flags[a] and flags[b] else
                        "first_only" if flags[a] else "second_only" if flags[b] else "neither")
                    overlap_counts[a+"__"+b][relation] += 1
        digest = stream.hash.hexdigest()
    assert digest == SHA256, (digest,SHA256)
    assert (n, answered) == (EXPECTED_ROWS,EXPECTED_ANSWERS), (n,answered)
    assert mapped <= set(lang_counts), mapped-set(lang_counts)
    for k in overlap_counts:
        assert sum(overlap_counts[k].values()) == answered
    assert sum(counts_profile.values()) == answered
    assert groups_n["all_answered"] == answered
    result = {
       "source": "Stack Overflow Developer Survey 2026, public CSV (Stack Exchange Inc.)",
       "archive_url": f"https://github.com/StackExchange/Survey/tree/{COMMIT}/packages/archive/2026",
       "download": URL, "sha256": digest, "license": "ODbL 1.0; contents DbCL 1.0",
       "all_public_rows": n, "answered_languages": answered,
       "missing_language_rows": n-answered, "answerers_with_at_least_one_mapped_language": mapped_users,
       "mapped_languages": sorted(mapped),
       "counts_by_group": {
           g: {"n": groups_n[g], "forms": {k: hits[g][k] for k in tags}} for g in groups_n
       },
       "overlaps_all_answered": {k: dict(v) for k,v in overlap_counts.items()},
       "profile_tags": list(profile_tags),
       "distribution_of_profile_tag_support_counts": dict(sorted(counts_profile.items())),
       "language_counts": dict(lang_counts.most_common()),
       "limitations": "Non-probability sample, selected documented languages/forms, co-usage not feature use or preference, versions unknown, public CSV may differ from current website aggregate. All groups overlap unless stated otherwise."
    }
    (HERE/"syntax-familiarity-2026.json").write_text(json.dumps(result,indent=2,ensure_ascii=False)+"\n")
    print(f"{n} distinct rows; {answered} answered language usage; {mapped_users} reported at least one mapped language.")
    for form in tags:
        c=hits["all_answered"][form]
        print(f"{form:34} {c:5} / {answered}: {c/answered:6.1%}")
    print("groups", dict(groups_n))
    print("hash", digest)

if __name__ == "__main__":
    main()
