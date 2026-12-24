#!/usr/bin/env python3
"""Reproducible keyword-mention analysis of an existing public survey.

No new survey is conducted. Only published appendix Q12 is extracted.
Raw text is read in memory, never written to disk or reproduced in reports.
Multiple labels per answer are possible; this is not a prevalence estimate.
"""
from collections import Counter
from hashlib import sha256
from html.parser import HTMLParser
import json
from pathlib import Path
import re
from urllib.request import urlopen

URL = "https://ocaml-sf.org/docs/2023/survey-results.html"
HERE = Path(__file__).resolve().parent
SECTION = 'appendix-text-q12'
PATTERNS = {
    "documentation_learning": r"\b(?:doc(?:s|umentations?|strings?)?|tutorials?|books?|learning (?:material|resources?|sources?)|lack of information online|lack of resources|examples?|instructions?|manuals?|reference|training|teaching|guides?|how[- ]to|onboarding|intro(?:duction|ductory)?|authoritative|getting.started)\b",
    "tooling_build_setup": r"\b(?:tooling|tools?|tool chain|toolchain|dune|opam|build(?:ing)? (?:system|project|projects|ecosystem)|builds?|compilation of projects|makefile|nix|ppx|install(?:ation|ing)?|setup|set up|environment|IDE|LSP|editor|package manage(?:ment|r)|utop|REPL|starting a new project|fragmented ecosystem)\b",
    "syntax_notation": r"\b(?:syntax|notation|syntactic|punctuation|semicolon|let[- ]in|toplevel let|parenthes(?:is|es)|parens|operator (?:underloading|overloading)|float operations|indentation|unicode|ASCII|concrete syntax)\b|\+\.\s*\*\.|;;",
    "semantic_type_paradigm": r"\b(?:type (?:system|inference|checker|checking|variables|matching|signature|signatures)|typing|type safety|type errors?|types|polymorphic|GADTs?|contravariance|modules?|functors?|recursion|iteration|curr(?:ying|ified)|partial application|functional (?:programming|patterns|paradigm)|FP|paradigms?|OOP|object[- ]oriented|imperative|references|refs|shadowing|effects?|language extensions?|initialization|initialisation|mutable|mutability|monads?)\b",
    "diagnostics_debugging": r"\b(?:errors?|diagnostics?|debug(?:ging|ger)?|GDB|backtrace|warnings?|error messages?|compiler output|runtime introspection|libbacktrace)\b",
    "libraries_api": r"\b(?:libraries|library|stdlib|standard librar(?:y|ies)|packages?|batteries included|batteries|prettyprint(?:ing|er)?|printing|printers?|print(?:f)?|serialization|data structures|frameworks?|database|DB|deriving mechanism|hoogle)\b",
    "platform_performance": r"\b(?:Windows|Linux|macOS|WSL|platform|cross.compil\w*|performance|slow|speed|memory usage|disk|waiting for builds?)\b",
    "community_adoption": r"\b(?:community|colleagues?|alone|isolat\w*|co-workers?|coworkers?|other ocaml programmers|hiring|mentor\w*|jobs?)\b",
}
NO_REPORTED = re.compile(r"^(?:none[.!]?|none,.*|nothing(?: specific| that i recall)?[.!]?|nothing,.*|it was long ago, i don't remember|i (?:don't|do not|don’t) (?:remember(?: any)?|think of one)[.!]?|it is too good!|in my opinion, this is an uncomplicated language with no pain points and a smooth learning path\.)$", re.I)
# Preserve negative "no pain" responses; no reported specific difficulty does
# not automatically mean no difficulty existed.
COMPILED = {k: re.compile(v, re.I) for k, v in PATTERNS.items()}


class AppendixParser(HTMLParser):
    def __init__(self):
        super().__init__(convert_charrefs=True)
        self.in_section = False
        self.depth = 0
        self.field = None
        self.parts = []
        self.record = {}
        self.answers = []
    def handle_starttag(self, tag, attrs):
        at = dict(attrs)
        if not self.in_section:
            if tag == "div" and at.get("id") == SECTION:
                self.in_section = True
                self.depth = 1
            return
        if tag == "div":
            self.depth += 1
        if tag == "li":
            self.record = {}
        if tag == "span":
            cls = at.get("class", "")
            if cls in {"appendix-answer-text", "appendix-count"}:
                self.field, self.parts = cls, []
    def handle_data(self, data):
        if self.field:
            self.parts.append(data)
    def handle_endtag(self, tag):
        if not self.in_section:
            return
        if tag == "span" and self.field:
            self.record[self.field] = "".join(self.parts).strip()
            self.field = None
        if tag == "li" and "appendix-answer-text" in self.record:
            text = self.record["appendix-answer-text"]
            count = int(re.search(r"\d+", self.record.get("appendix-count", "1")).group())
            self.answers.append((text, count))
        if tag == "div":
            self.depth -= 1
            if self.depth == 0:
                self.in_section = False


def classify(text):
    labels = [label for label, pattern in COMPILED.items() if pattern.search(text)]
    if NO_REPORTED.fullmatch(text):
        return ["no_reported_pain"]
    return labels or ["unmatched"]


def main():
    with urlopen(URL, timeout=30) as response:
        html = response.read().decode("utf-8")
    parser = AppendixParser()
    parser.feed(html)
    source = parser.answers
    total = sum(n for _, n in source)
    if total != 223 or len(source) != 219:
        raise RuntimeError(f"Public source changed: expected 223 replies and 219 distinct records; got {total} / {len(source)}")
    counts, overlaps = Counter(), Counter()
    rows = []
    for text, weight in source:
        categories = classify(text)
        counts.update({label:weight for label in categories})
        overlaps.update({str(len(categories)):weight})
        rows.append({"id":sha256(text.encode("utf-8")).hexdigest(), "weight":weight, "labels":categories})
    report={
        "source":URL + "#"+SECTION, "question":"Q12: What is a pain point when learning the OCaml language?",
        "total_published_responses":total, "distinct_texts":len(source),
        "method":"case-insensitive predefined keyword matching; weighted by published duplicate counts; multiple labels allowed; no raw text stored",
        "corpus_sha256":sha256(json.dumps(source,ensure_ascii=False).encode("utf-8")).hexdigest(),
        "counts":dict(counts), "labels_per_answer":dict(overlaps), "rows":rows,
    }
    (HERE/"ocaml-q12-analysis.json").write_text(json.dumps(report,ensure_ascii=False,indent=2)+"\n")
    print(f"{total} published replies, {len(source)} distinct text records")
    for label,count in counts.most_common():
        print(f"{label:28} {count:3} / {total} ({count/total:6.1%})")
    # In-memory manual audit only; no text saved.
    print("Unmatched:",counts["unmatched"])
    return report


if __name__ == "__main__":
    main()
