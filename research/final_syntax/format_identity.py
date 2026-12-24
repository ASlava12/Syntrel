"""Conservative formatting identity for validated syntax trees.

The raw token tree is deliberately preserved for lexing/differential tests.
An f-token additionally has decoded *structure*: exact raw literal segments
and parsed field expressions. Ignore field whitespace, but never alter the
literal payload, escapes, quote width, grouping, or order of operations.
"""
from format_lexer import scan_format
from naming import source_trees
from source_coordinates import SourceMap, token_span
from tree_utils import tokens, identity_equal, interpolated_parts
from validate import format_fields, normalize_source


def parts(token,interpolations):
    return interpolated_parts(token,interpolations,format_fields)


def equivalent(left,right):
    """Compare validated trees modulo layout (including f-field layout).

    This is a sufficient conservative structural check, not semantic
    equivalence or documentation-comment attachment validation.
    """
    left_fields=getattr(left.meta,"interpolations",None)
    right_fields=getattr(right.meta,"interpolations",None)
    if left_fields is None or right_fields is None:
        raise ValueError("format identity requires parse_source results")
    return identity_equal(left,right,lambda token:parts(token,left_fields),
                          lambda token:parts(token,right_fields))


def source_equivalent(left_source,left_tree,right_source,right_tree):
    """Conservative syntax + documentation identity for source formatting.

    Ordinary comment trivia is still a separate production formatter concern.
    """
    from documentation import equivalent as documentation_equivalent
    return (equivalent(left_tree,right_tree)
            and documentation_equivalent(left_source,left_tree,right_source,right_tree))


def field_spans(source,tree):
    """Absolute scalar half-open expression spans for all nested f-fields."""
    mapping=SourceMap(source)
    source=mapping.normalized
    for view,line,column in source_trees(tree):
        for token in tokens(view):
            if token.type!="FORMAT_STRING":
                continue
            begin,finish=token_span(mapping,token,line,column)
            start=begin.normalized_offset
            raw=str(token)
            if source[start:finish.normalized_offset]!=raw:
                raise ValueError("field token does not match the original source")
            end,fields=scan_format(raw)
            if end!=len(raw):
                raise ValueError("incomplete format token")
            for opening,closing in fields:
                yield start+opening+1,start+closing


def rewrite_boundaries(source,tree,*,padding=False):
    """Reference formatter fragment: only spaces adjacent to field braces.

    Preserve a separating space before a top-level map brace, otherwise
    removing the separator could turn the field into a literal doubled brace.
    Nested fields are edited at original absolute offsets in one output pass.
    No ordinary literal payload or interior expression spelling is changed.
    """
    source=normalize_source(source)
    changes=[]
    count=0
    for start,end in field_spans(source,tree):
        count+=1
        raw=source[start:end]
        expression=raw.strip(" ")
        assert expression
        before=len(raw)-len(raw.lstrip(" "))
        after=len(raw)-len(raw.rstrip(" "))
        if padding:
            changes.extend(((start,start," "),(end,end," ")))
        else:
            leading=" " if expression.startswith("{") else ""
            trailing=" " if expression.endswith("}") else ""
            changes.extend(((start,start+before,leading),(end-after,end,trailing)))
    # Non-overlapping boundary edits even when one field contains another.
    # Build output in one pass rather than copying the whole file per edit.
    chunks=[]
    cursor=0
    for first,end,replacement in sorted(changes):
        if first<cursor:
            raise ValueError("overlapping field-boundary edits")
        chunks.extend((source[cursor:first],replacement))
        cursor=end
    chunks.append(source[cursor:])
    return "".join(chunks),count
