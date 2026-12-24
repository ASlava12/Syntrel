"""Iterative operations on reference trees (independent of Python call depth)."""
import hashlib
from itertools import zip_longest
from lark import Token, Tree


def tokens(tree):
    pending=list(reversed(tree.children))
    while pending:
        value=pending.pop()
        if isinstance(value,Tree):
            pending.extend(reversed(value.children))
        elif isinstance(value,Token):
            yield value


def equal(left,right,*,positions=False):
    """Structural equality; optionally compare retained token source spans."""
    pending=[(left,right)]
    while pending:
        a,b=pending.pop()
        if isinstance(a,Tree):
            if not isinstance(b,Tree) or a.data!=b.data or len(a.children)!=len(b.children):
                return False
            pending.extend(zip(reversed(a.children),reversed(b.children)))
        elif isinstance(a,Token):
            if not isinstance(b,Token) or a.type!=b.type or str(a)!=str(b):
                return False
            if positions and (a.start_pos,a.end_pos,a.line,a.column,a.end_line,a.end_column)!=(
                    b.start_pos,b.end_pos,b.line,b.column,b.end_line,b.end_column):
                return False
        elif isinstance(b,(Tree,Token)) or a!=b:
            return False
    return True


def interpolated_parts(token,interpolations,format_fields):
    """Exact literal segments and parsed field trees from one validated token."""
    entries=iter(interpolations.get(id(token),()))
    for kind,raw,offset in format_fields(token):
        if kind=="literal":
            yield kind,raw
        else:
            item=next(entries,None)
            if item is None or item[1]!=offset:
                raise ValueError("format identity requires the validated field tree and source offset")
            yield kind,item[0]
    if next(entries,None) is not None:
        raise ValueError("unexpected extra field tree")


def identity_events(root,format_parts=None):
    """Flat, unambiguous syntax identity; positions and layout are not data.

    With a validated format-parts provider the exact literal segments and
    parsed f-field trees replace the raw FORMAT_STRING token spelling.
    Without a provider ordinary retained-token identity is used.
    """
    pending=[("node",root)]
    while pending:
        kind,value=pending.pop()
        if kind=="literal":
            yield ("literal",value)
        elif kind=="expression":
            yield ("field",)
            pending.append(("node",value))
        elif isinstance(value,Tree):
            yield ("tree",str(value.data),len(value.children))
            pending.extend(("node",child) for child in reversed(value.children))
        elif isinstance(value,Token):
            if value.type=="FORMAT_STRING" and format_parts is not None:
                parts=list(format_parts(value))
                yield ("format",3 if str(value).startswith('f"""') else 1,len(parts))
                pending.extend(reversed(parts))
            else:
                yield ("token",value.type,str(value))
        elif value is None:
            yield ("none",)
        else:
            raise TypeError("unexpected reference AST leaf for syntax identity")


def identity_equal(left,right,left_parts=None,right_parts=None):
    """Exact equality of the shared structural identity, not a hash test."""
    missing=object()
    return all(a==b for a,b in zip_longest(identity_events(left,left_parts),
                                          identity_events(right,right_parts),fillvalue=missing))


def identity_fingerprint(node,format_parts=None):
    """Candidate index only; collisions must be verified by identity_equal."""
    digest=hashlib.blake2b(digest_size=16)
    for event in identity_events(node,format_parts):
        digest.update(bytes((len(event),)))
        for field in event:
            if isinstance(field,int):
                digest.update(b"I")
                digest.update(field.to_bytes(8,"little"))
            else:
                raw=field.encode("utf-8")
                digest.update(b"S")
                digest.update(len(raw).to_bytes(8,"little"))
                digest.update(raw)
    return digest.digest()


def first_identity_duplicate(nodes,*,format_parts=None,fingerprint=None,metrics=None):
    """Return the first repeated node and its first exact predecessor.

    The index is local to one ordered list. An ordinary bucket stores only
    one reference; a genuine distinct fingerprint collision expands the
    bucket and still requires exact structural comparison.
    """
    if metrics is not None:
        metrics.update(fingerprints=0,exact_comparisons=0,distinct_collisions=0)
    seen={}
    for node in nodes:
        key=identity_fingerprint(node,format_parts) if fingerprint is None else fingerprint(node)
        if metrics is not None:
            metrics["fingerprints"]+=1
        previous=seen.get(key)
        if previous is None:
            seen[key]=node
            continue
        candidates=previous if isinstance(previous,list) else [previous]
        for prior in candidates:
            if metrics is not None:
                metrics["exact_comparisons"]+=1
            if identity_equal(node,prior,format_parts,format_parts):
                return node,prior
        if metrics is not None:
            metrics["distinct_collisions"]+=1
        candidates.append(node)
        seen[key]=candidates
    return None


def direct_identifier(expression):
    """Return a written identifier only through transparent precedence
    wrappers, not explicit grouping, member access, operators or a call."""
    while expression.data in {"comparison", "power"}:
        children=[c for c in expression.children if isinstance(c,Tree)]
        if len(children)!=1:
            return None
        expression=children[0]
    if expression.data=="identifier":
        return next((str(t) for t in expression.children if isinstance(t,Token) and t.type=="NAME"),None)
    return None
