"""Abstract lowering of one immediate list/slice pattern.

The plan fixes only length checks and source index ranges. It does not
execute user-defined sequence contracts, move values, or establish lifetimes.
"""
from dataclasses import dataclass
from lark import Tree, Token

REST_KINDS={"rest_capture_pattern","rest_discard_pattern"}

@dataclass(frozen=True)
class Projection:
    prefix_indices: tuple
    suffix_indices: tuple
    rest_span: tuple | None


@dataclass(frozen=True)
class SequencePatternPlan:
    prefix_count: int
    suffix_count: int
    rest_kind: str | None
    rest_name: str | None

    def project(self,length):
        """None on length mismatch; otherwise use disjoint valid ranges."""
        if length<0:
            raise ValueError("sequence length cannot be negative")
        required=self.prefix_count+self.suffix_count
        if self.rest_kind is None:
            if length!=required:
                return None
        elif length<required:
            return None
        end=length-self.suffix_count
        span=(self.prefix_count,end) if self.rest_kind=="capture" else None
        return Projection(tuple(range(self.prefix_count)),tuple(range(end,length)),span)


def sequence_plan(node):
    if node.data!="list_pattern":
        raise ValueError("expected list pattern")
    items=[child for child in node.children if isinstance(child,Tree)]
    if not items:
        return SequencePatternPlan(0,0,None,None)
    assert len(items)==1 and items[0].data=="pattern_list"
    parts=[child for child in items[0].children if isinstance(child,Tree)]
    rest=[(i,part) for i,part in enumerate(parts) if part.data in REST_KINDS]
    if not rest:
        return SequencePatternPlan(len(parts),0,None,None)
    if len(rest)!=1:
        raise ValueError("multiple rests in one list")
    i,part=rest[0]
    name=next((str(token) for token in part.children
               if isinstance(token,Token) and token.type=="NAME"),None)
    kind="capture" if part.data=="rest_capture_pattern" else "discard"
    return SequencePatternPlan(i,len(parts)-i-1,kind,name)
