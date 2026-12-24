"""Check coverage of visible reference-tree nodes and retained term alternatives.

This does not count EBNF expansion paths or prove language unambiguity.
It ensures every mandatory visible node kind and every literal alternative
of a retained-operator/literal rule is exercised by the positive corpus.
"""
import json
import re
from lark import Token
from validate import HERE, ROOT, DOC, documentation_examples, parse_source, read_source
from naming import source_trees


def run(parser):
    expected_nodes=set()
    expected_terminals={}
    for rule in parser.rules:
        origin=str(rule.origin.name)
        if rule.alias:
            expected_nodes.add(str(rule.alias))
        elif not origin.startswith("_") and not rule.options.expand1:
            expected_nodes.add(origin)
        if (not origin.startswith("_") and rule.options.keep_all_tokens
                and rule.expansion and all(symbol.is_term for symbol in rule.expansion)):
            expected_terminals.setdefault(origin,set()).add(tuple(str(symbol.name) for symbol in rule.expansion))

    corpus=[(f"doc:{i}",source) for i,source in enumerate(
        documentation_examples(),1)]
    corpus.extend((str(path.relative_to(ROOT)),read_source(path)) for path in sorted((ROOT/"examples").glob("*.lang")))
    fixtures=json.loads((HERE/"cases.json").read_text())
    corpus.extend(("positive:"+c["id"],c["source"]) for c in fixtures["valid"])
    observed_nodes=set()
    observed_terminals={key:set() for key in expected_terminals}
    for label,source in corpus:
        tree=parse_source(source,parser)
        for parsed,_,_ in source_trees(tree):
            for node in parsed.iter_subtrees():
                kind=str(node.data)
                observed_nodes.add(kind)
                if kind in observed_terminals:
                    observed_terminals[kind].add(tuple(c.type for c in node.children if isinstance(c,Token)))

    missing_nodes=sorted(expected_nodes-observed_nodes)
    missing_terminal_alternatives={key:sorted([list(alt) for alt in expected_terminals[key]-observed_terminals[key]])
                                   for key in expected_terminals if expected_terminals[key]-observed_terminals[key]}
    unexpected_terminal_alternatives={key:sorted([list(alt) for alt in observed_terminals[key]-expected_terminals[key]])
                                      for key in expected_terminals if observed_terminals[key]-expected_terminals[key]}
    result=dict(corpus=len(corpus),expected_nodes=len(expected_nodes),
                observed_expected_nodes=len(expected_nodes & observed_nodes),
                observed_inline_nodes=sorted(observed_nodes-expected_nodes),
                expected_terminal_alternatives=sum(map(len,expected_terminals.values())),
                observed_terminal_alternatives=sum(len(expected_terminals[k]&observed_terminals[k]) for k in expected_terminals),
                missing_nodes=missing_nodes,missing_terminal_alternatives=missing_terminal_alternatives,
                unexpected_terminal_alternatives=unexpected_terminal_alternatives,
                limitations=["visible node kinds and retained terminal signatures, not full production or semantic coverage"])
    (HERE/"coverage-results.json").write_text(json.dumps(result,ensure_ascii=True,indent=2)+"\n")
    print(f"Coverage: {result['observed_expected_nodes']}/{result['expected_nodes']} visible kinds, "
          f"{result['observed_terminal_alternatives']}/{result['expected_terminal_alternatives']} retained alternatives")
    if missing_nodes or missing_terminal_alternatives or unexpected_terminal_alternatives:
        print("Missing nodes:",missing_nodes)
        print("Missing terminal alternatives:",missing_terminal_alternatives)
        print("Unexpected terminal alternatives:",unexpected_terminal_alternatives)
        raise AssertionError("visible grammar coverage incomplete")
