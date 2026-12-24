#!/usr/bin/env python3
"""Verify cross-year stability of selected syntax proxies using public SO CSV.

No new survey. All rows processed in memory, no raw data or identifiers emitted.
2025 and 2026 are separate, potentially overlapping nonprobability samples.
"""
from collections import Counter
import csv
import io
import json
from pathlib import Path
from urllib.request import urlopen

from syntax_familiarity import HashStream, experience_years, MISSING

HERE=Path(__file__).resolve().parent
COMMIT="6ae2209cd35a55e92739ba82f7887fb86807a069"
SHA256="2d1f65308877282edfb4470520eabbc08cb499118432a3dcec6a66c086aa2baa"
URL=f"https://media.githubusercontent.com/media/StackExchange/Survey/{COMMIT}/packages/archive/2025/results.csv"

def main():
    mapping=json.loads((HERE/"syntax-language-mapping.json").read_text())
    d26=json.loads((HERE/"syntax-familiarity-2026.json").read_text())
    forms={k:set(v["languages"]) for k,v in mapping["forms"].items()}
    n=answered=0
    ids=set()
    language_counts=Counter()
    groups=Counter()
    tag_counts={}
    overlaps={k:Counter() for k in d26["overlaps_all_answered"]}
    csv.field_size_limit(16*1024*1024)
    with urlopen(URL,timeout=90) as response:
        stream=HashStream(response)
        with io.TextIOWrapper(io.BufferedReader(stream), encoding="utf-8-sig", newline="") as txt:
            reader=csv.DictReader(txt)
            assert {"ResponseId","LanguageHaveWorkedWith","YearsCode"} <= set(reader.fieldnames)
            for row in reader:
                ident=row["ResponseId"]
                assert ident not in ids
                ids.add(ident)
                n+=1
                v=row["LanguageHaveWorkedWith"]
                if v in MISSING:
                    continue
                langs={x.strip() for x in v.split(";") if x.strip()}
                if not langs:
                    continue
                answered+=1
                language_counts.update(langs)
                flags={k:bool(langs&v) for k,v in forms.items()}
                yr=experience_years(row["YearsCode"])
                gs=["all_answered", "python_family_users" if langs & {"Python","MicroPython"} else "no_python_family_reported"]
                if langs & {"JavaScript","TypeScript"}: gs.append("js_ts_users")
                if langs & {"C","C++","Rust","Zig"}: gs.append("systems_language_users")
                if langs & {"Haskell","OCaml","F#","Elixir","Gleam","Scala","Clojure","Erlang"}: gs.append("functional_language_users")
                if yr is not None and yr<=2: gs.append("coding_at_most_2_years")
                if yr is not None and yr>=10: gs.append("coding_at_least_10_years")
                for g in gs:
                    groups[g]+=1
                    tag_counts.setdefault(g,Counter()).update(k for k,v in flags.items() if v)
                for key in overlaps:
                    a,b=key.split("__")
                    relation=("both" if flags[a] and flags[b] else "first_only" if flags[a] else "second_only" if flags[b] else "neither")
                    overlaps[key][relation]+=1
        digest=stream.hash.hexdigest()
    assert digest==SHA256,(digest,SHA256)
    assert n==len(ids) and answered==groups["all_answered"]
    assert all(sum(c.values())==answered for c in overlaps.values())
    absent=set(mapping["language_references"])-set(language_counts)
    results={
      "source":"Stack Overflow Developer Survey 2025, public CSV (Stack Exchange Inc.)",
      "archive_url":f"https://github.com/StackExchange/Survey/tree/{COMMIT}/packages/archive/2025",
      "download":URL,"sha256":digest,"license":"ODbL 1.0; contents DbCL 1.0",
      "all_public_rows":n,"answered_languages":answered,
      "mapped_languages_not_in_2025_answers":sorted(absent),
      "language_counts":dict(language_counts.most_common()),
      "counts_by_group":{g:{"n":groups[g],"forms":{k:tag_counts[g][k] for k in forms}} for g in groups},
      "overlaps_all_answered":{k:dict(v) for k,v in overlaps.items()},
      "comparison_all_answered":{k:{"2025_count":tag_counts["all_answered"][k],"2025_percent":round(100*tag_counts["all_answered"][k]/answered,4),
       "2026_count":d26["counts_by_group"]["all_answered"]["forms"][k],"2026_percent":round(100*d26["counts_by_group"]["all_answered"]["forms"][k]/d26["answered_languages"],4)}
       for k in forms},
      "limitations":"Both surveys are nonprobability samples; potentially overlapping respondents, no matching records across years. Differences may be sample composition; syntax labels reflect current documentation and version unknown, not historical usage or preference."
    }
    (HERE/"syntax-familiarity-2025-comparison.json").write_text(json.dumps(results,indent=2,ensure_ascii=False)+"\n")
    print(f"{n} rows with unique IDs; {answered} answered languages; absent mapped names: {sorted(absent)}")
    for k,v in results["comparison_all_answered"].items(): print(f"{k:35} {v['2025_percent']:5.1f}% {v['2026_percent']:5.1f}%")
    print("verified hash",digest)

if __name__=="__main__":
    main()
