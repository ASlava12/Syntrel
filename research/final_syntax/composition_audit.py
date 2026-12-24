"""Reproducible compositional and edit-based syntax audit.

Generation recipes are independently written from the selected surface forms,
not generated from grammar.lark. Mutations may remain legal; the criterion
for them is agreement and no unhandled host exceptions, not blanket rejection.
"""
import hashlib
import json
import random
from validate import HERE,parse_source
from naming import source_trees
from deterministic import DeterministicParser
from tree_utils import equal
from lark.exceptions import LarkError
from validate import SyntaxRuleError
SEED=190067
r=random.Random(SEED)
def ty(d):
    if d<=0: return r.choice(["Int","Text","Unit","Self","UInt[8]","T","dyn Interface"])
    a=lambda:ty(d-1)
    choice=r.randrange(9)
    if choice==0:return f"List[{a()}]"
    if choice==1:return f"({a()}, {a()})"
    if choice==2:return f"({a()},)"
    if choice==3:return f"record(first: {a()}, second: {a()})"
    if choice==4:return f"({r.choice(['borrow ','take ','inout ',''])}{a()}) -> ({a()}) effects [io]"
    if choice==5:return f"Array[{a()}, comptime({expr(d-1,False)})]"
    if choice==6:return f"({a()})"
    if choice==7:return f"Pair[{a()}, {a()}]"
    return "Int"
def expr(d,prop=True):
    if d<=0:return r.choice(["value","item","None","true","1","0xFF","1.0e-2",'"text"',"'a'",'r"raw"',"()"])
    a=lambda:expr(d-1,prop)
    group=lambda:f"({a()})"
    choice=r.randrange(23)
    if choice==0:return f"({a()})"
    if choice==1:return f"-({a()})"
    if choice==2:return f"({a()}) {r.choice(['+','-','*','**','//','&','|','^','<<','==','not in','and','or'])} ({a()})"
    if choice==3:return f"({a()}).field"
    if choice==4:return f"({a()})({a()}, flag = {a()})"
    if choice==5:return f"({a()})[({a()})]"
    if choice==6:return f"({a()})[({a()}):({a()}):({a()})]"
    if choice==7:return f"({a()})?" if prop else group()
    if choice==8:return f"({a()}) as {ty(d-1)}"
    if choice==9:return f"[{a()}, {a()},]"
    if choice==10:return f"({a()}, {a()})"
    if choice==11:return f"{{({a()}): ({a()}),}}"
    if choice==12:return f"record(first = {a()}, second = {a()})"
    if choice==13:return f"lazy({expr(d-1,False)})"
    if choice==14:return f"comptime({expr(d-1,False)})"
    if choice==15:return f"(x) => {expr(d-1,True)}"
    if choice==16:return f"captures [borrow config] (x) => {expr(d-1,True)}"
    if choice==17:return f"({a()}) |> f({r.choice(['','take ','borrow ','share ','inout '])}it, {a()}, flag = {a()})"+("?" if prop and r.random()<.4 else "")
    if choice==18:return f"({a()}) |> ((x) => {expr(d-1,True)})"+("?" if prop and r.random()<.4 else "")
    if choice==19:return f'f"{{ {a()} }}"'
    if choice==20:return f"f::[{ty(d-1)}]({a()})"
    if choice==21:return f"not ({a()})"
    return f"({a()},)"
TEMPLATES=[
 lambda e:f"val result = {e}",
 lambda e:f"function run():\n    return {e}",
 lambda e:f"function run():\n    with val (left, right) = {e}:\n        pass",
 lambda e:f"function run():\n    for (left, right) in {e}:\n        pass",
 lambda e:f"function run():\n    match value:\n        case Some(val item) if {e}:\n            pass",
 lambda e:f"function run():\n    values[({e})] += do:\n        1",
 lambda e:f"function run():\n    val result: {ty(3)} = {e}",
 lambda e:f"function run():\n    val result = if {e}:\n        1\n    else:\n        2",
]


def program():
    expression=expr(r.choice([2,3,3,4]),True)
    return r.choice(TEMPLATES)(expression)


def mutate(original):
    edit=r.choice(("delete","replace","insert"))
    replacement=r.choice(("(",")","[","]","{","}",":",",","?","=","=>","->","|>",
                          " ","\n","val","take","_","0","x",' " ',"#"))
    if edit=="insert":
        pos=r.randrange(len(original)+1)
        return original[:pos]+replacement+original[pos:]
    pos=r.randrange(len(original))
    if edit=="delete":
        return original[:pos]+original[pos+1:]
    if replacement==original[pos]:
        replacement=" " if original[pos]!=" " else "?"
    return original[:pos]+replacement+original[pos+1:]


def equivalent(a,b):
    left=list(source_trees(a))
    right=list(source_trees(b))
    if len(left)!=len(right):
        return False,0
    for (x,xline,xcol),(y,yline,ycol) in zip(left,right):
        if (xline,xcol)!=(yline,ycol) or not equal(x,y,positions=True):
            return False,0
    return (a.meta.control_targets==b.meta.control_targets
            and a.meta.binding_scope==b.meta.binding_scope),len(left)-1


def subscription_audit(engines,failures):
    # Both interpretations of the former whitespace-sensitive sequence
    # must require a delimiter, independent of a parser's own precedence.
    # Ordinary omitted bounds, explicit stop, and nested specialization
    # remain unchanged. Expected selector types are independent of grammar.
    cases=[]
    for start in ("","start","lookup()","start + offset"):
        for gap in (" ","  ","\n    ", " # note\n    "):
            raw=f"{start}::{gap}[1, 2].length()"
            cases.append((raw,None))
            cases.append((f"{start}::{gap}([1, 2].length())","slice"))
            cases.append((f"{start}:stop:{gap}[1, 2].length()","slice"))
        cases.append((f"{start}::step","slice"))
        cases.append((f"{start}::[1].length()",None))
    for step in ("[1]","[1, 2].length() + stride","[1][0]",
                 "[1].length() as Int","[1] |> count"):
        cases.extend([(f"start:: {step}",None),(f"start::({step})","slice")])
    for expr in ("choose::[Int](x)","choose::[1].length()",
                 "offset + choose::[Int](x)", "choose::[Int](x) + offset",
                 "-choose::[Int](x)", "choose::[Int](x)?",
                 "choose::[Int](x) as Int", "x |> choose::[Int]",
                 "(x) => choose::[Int](x)"):
        cases.extend([(expr,None),(f"({expr})","index")])
    cases.extend((expr,"index") for expr in (
        "choose((other::[Int](x)))","choose(other::[Int](x))",
        "offset + (choose::[Int](x))", "(choose::[Int](x)) + offset",
        "other[(choose::[Int](x))]", "[choose::[Int](x)][0]",
        "record(item = choose::[Int](x)).item",
        "{1: choose::[Int](x)}[1]",
        "a as Array[Int, comptime(choose::[Int](x))]",
        'f"{choose::[Int](x)}".length()',
    ))
    cases.extend((expr,"slice") for expr in (
        "choose::[Int](x):stop","start:choose::[Int](x)",
        "start::choose::[Int](x)","::choose::[Int](x)",
        "start:stop:choose::[Int](x)","start::-[1].length()",
        "start::call([1])","start::","::",":","start:stop:",
    ))
    checks=0
    for parser in engines:
        for selector,wanted in cases:
            for context in ("val result = values[{}]", "return values[{}]"):
                source=context.format(selector)
                if context.startswith("return"):
                    source="function run():\n    "+source.replace("\n","\n    ")
                inspect_subscription(source,wanted,parser,failures)
                checks+=1
        # Assignment targets use the same rule, even though they cannot
        # be slices. The grammar still allows nested grouped indexes.
        for selector,wanted in cases:
            if wanted=="slice":
                continue
            source=f"values[{selector}] += amount"
            inspect_subscription(source,"index_target" if wanted else None,parser,failures)
            checks+=1
        pairs=[
            ("values[start::([1].length())]","values[start: : ([1].length())]"),
            ("values[::([1].length())]","values[\n    : :\n    ([1].length())\n]"),
            ("values[(choose::[Int](x))]","values[ (choose::[ Int ](x)) ]"),
            ("values[start:stop:[1].length()]","values[start : stop : [1].length()]"),
            ("values[choose(lookup::[Int](x))]","values[choose( lookup::[ Int ](x) )]"),
        ]
        for left,right in pairs:
            a=parse_source("val result = "+left,parser)
            b=parse_source("val result = "+right,parser)
            if not equal(a,b):
                failures.append(dict(source=left,alternate=right,reason="selector formatting changed tree"))
            checks+=1
        for selector,slots in [
            (":",(False,False,False)),
            ("::",(False,False,False)),
            ("start:",(True,False,False)),
            (":stop",(False,True,False)),
            ("::step",(False,False,True)),
            ("start::step",(True,False,True)),
            (":stop:step",(False,True,True)),
            ("start:stop:step",(True,True,True)),
        ]:
            tree=parse_source(f"val result = values[{selector}]",parser)
            actual=tuple(item is not None for item in next(tree.find_data("slice")).children)
            if actual!=slots:
                failures.append(dict(source=selector,reason="slice slots",expected=slots,actual=actual))
            checks+=1
    return checks


def inspect_subscription(source,wanted,parser,failures):
    try:
        tree=parse_source(source,parser)
    except (SyntaxRuleError,LarkError) as exc:
        if wanted is not None:
            failures.append(dict(source=source,reason="unexpected selector rejection",detail=str(exc)))
        return
    nodes=list(tree.find_data("index_target"))+list(tree.find_data("subscription"))
    outer=min(nodes,key=lambda n:n.meta.start_pos)
    actual="index_target" if outer.data=="index_target" else str(outer.children[0].data)
    if wanted!=actual:
        failures.append(dict(source=source,reason="selector classification",expected=wanted,actual=actual))


def run(reference):
    deterministic=DeterministicParser()
    failures=[]
    totals={}
    field_trees=0
    for mode,count in (("valid",1000),("mutated",1500)):
        r.seed(SEED)
        sources=set()
        accepted=rejected=0
        digest=hashlib.sha256()
        for index in range(count):
            original=program()
            source=mutate(original) if mode=="mutated" else original
            if mode=="mutated":
                assert source!=original
            digest.update(source.encode("utf-8")+b"\0")
            sources.add(source)
            results=[]
            for parser in (reference,deterministic):
                try:
                    results.append((parse_source(source,parser),None,False))
                except (SyntaxRuleError,LarkError) as exc:
                    results.append((None,str(exc),False))
                except Exception as exc:
                    results.append((None,repr(exc),True))
            (a,ae,ah),(b,be,bh)=results
            if ah or bh or (a is None)!=(b is None) or (mode=="valid" and a is None):
                failures.append(dict(corpus=mode,index=index,source=source,original=original,
                                     reference=ae,deterministic=be,host_exception=ah or bh))
            elif a is None:
                rejected+=1
            else:
                same,fields=equivalent(a,b)
                if not same:
                    failures.append(dict(corpus=mode,index=index,source=source,reason="tree, interpolation, control or lexical scope mismatch"))
                else:
                    accepted+=1
                    field_trees+=fields
        totals[mode]=dict(cases=count,distinct_sources=len(sources),accepted=accepted,rejected=rejected,
                          sha256=digest.hexdigest())
    subscription_checks=subscription_audit((reference,deterministic),failures)
    report=dict(seed=SEED,corpora=totals,interpolation_tree_comparisons=field_trees,
                subscription_checks=subscription_checks,
                failures=failures,limitations=["generated syntactic forms only, not typed executable programs",
                                               "mutations may be valid and are not a negative oracle",
                                               "shared lexer/context rules need separate independent tests"])
    (HERE/"composition-results.json").write_text(json.dumps(report,ensure_ascii=True,indent=2)+"\n")
    print(f"Composition: {totals['valid']['accepted']}/{totals['valid']['cases']} valid, "
          f"{totals['mutated']['accepted']} accepted and {totals['mutated']['rejected']} rejected edits, "
          f"{field_trees} interpolation trees, {subscription_checks} subscription checks, {len(failures)} failures")
    for failure in failures[:10]:
        print(json.dumps(failure,ensure_ascii=True))
    if failures:
        raise AssertionError("compositional/mutation audit")
