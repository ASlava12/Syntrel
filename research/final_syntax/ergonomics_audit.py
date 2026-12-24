"""Compare existing one-shot helper idioms to an explicitly typed local block.

Metrics are descriptive source structure, not human-comprehension data or
semantic-equivalence proofs. Both versions use the current reference parser.
"""
import json
from validate import HERE, parse_source
from tree_utils import tokens as tree_tokens


def metrics(source,parser):
    tree=parse_source(source,parser)
    lines=[line for line in source.splitlines() if line.strip()]
    return dict(lines=len(lines),lexical_tokens=sum(1 for t in parser.lex(source+"\n")
                if t.type not in {"_NL","_INDENT","_DEDENT"}),
                max_indent=max((len(line)-len(line.lstrip(" ")) for line in lines),default=0)//4,
                named_functions=sum(1 for _ in tree.find_data("function_definition")),
                lambdas=sum(1 for _ in tree.find_data("lambda_expr")),
                typed_blocks=sum(1 for _ in tree.find_data("typed_do_block")))


def run(parser):
    data=json.loads((HERE/"ergonomics-cases.json").read_text())
    outcomes=[]
    for entry in data["cases"]:
        before=metrics(entry["before"],parser)
        after=metrics(entry["after"],parser)
        if before["typed_blocks"] or after["typed_blocks"]!=1:
            raise AssertionError(f"typed boundary absent or unexpected: {entry['id']}")
        outcomes.append(dict(id=entry["id"],before=before,after=after,
                             delta={k:after[k]-before[k] for k in before}))
    ignore_pairs=[]
    for ident,before_source,after_source in [
        ("ignored_local_result",
         "function refresh():\n    val outcome = do -> Result[Unit, Error]:\n        update()?\n        Ok(())\n    ignore outcome",
         "function refresh():\n    ignore do -> Result[Unit, Error]:\n        update()?\n        Ok(())"),
        ("ignored_with_resource",
         "function refresh():\n    val outcome = with val resource = open():\n        resource.flush()\n    ignore outcome",
         "function refresh():\n    ignore with val resource = open():\n        resource.flush()"),
    ]:
        before=metrics(before_source,parser)
        after=metrics(after_source,parser)
        if before["lines"]-after["lines"]!=1 or before["typed_blocks"]!=after["typed_blocks"]:
            raise AssertionError("ignore comparison did not preserve block boundary")
        before_tree=parse_source(before_source,parser)
        after_tree=parse_source(after_source,parser)
        if (sum(d["name"]=="outcome" for d in before_tree.meta.binding_scope["declarations"])!=1
                or any(d["name"]=="outcome" for d in after_tree.meta.binding_scope["declarations"])):
            raise AssertionError("ignore block did not remove temporary binding")
        ignore_pairs.append(dict(id=ident,before=before,after=after,
                                 delta={k:after[k]-before[k] for k in before}))
    report=dict(cases=outcomes,ignore_pairs=ignore_pairs,
                limitations=["source structure only; no user experiment or execution",
                             "named reusable helpers and short expression lambdas remain useful"])
    (HERE/"ergonomics-results.json").write_text(json.dumps(report,ensure_ascii=True,indent=2)+"\n")
    print("Ergonomics: local-boundary pairs",len(outcomes))
    for row in outcomes+ignore_pairs:
        print(f"  {row['id']}: lines {row['before']['lines']} -> {row['after']['lines']}, "
              f"tokens {row['before']['lexical_tokens']} -> {row['after']['lexical_tokens']}, "
              f"named functions {row['before']['named_functions']} -> {row['after']['named_functions']}")
