"""Abstract payload projection against a resolved nominal constructor.

This plan is only a check on a supplied declaration's ordered field names.
It does not resolve constructors, check field types, or execute matching.
"""
from dataclasses import dataclass
from lark import Tree, Token


class ProjectionError(ValueError):
    def __init__(self,code,message):
        self.code=code
        super().__init__(message)


@dataclass(frozen=True)
class ConstructorPatternPlan:
    positional_count: int
    named_fields: tuple[str,...]
    open: bool

    def project(self,declared_fields):
        """Map written subpatterns to unique declared positions or reject."""
        if len(set(declared_fields))!=len(declared_fields):
            raise ProjectionError("invalid_shape","constructor has duplicate field names")
        if not declared_fields:
            raise ProjectionError("no_payload","constructor without payload uses a bare pattern")
        if self.positional_count>len(declared_fields):
            raise ProjectionError("too_many_positionals","too many positional subpatterns")
        positions={name:i for i,name in enumerate(declared_fields)}
        unknown=next((name for name in self.named_fields if name not in positions),None)
        if unknown is not None:
            raise ProjectionError("unknown_field",f"unknown constructor field: {unknown}")
        overlap=next((name for name in self.named_fields if positions[name]<self.positional_count),None)
        if overlap is not None:
            raise ProjectionError("overlap",f"constructor field already matched positionally: {overlap}")
        if not self.open and self.positional_count+len(self.named_fields)!=len(declared_fields):
            raise ProjectionError("incomplete","closed constructor pattern must cover all fields")
        return tuple(range(self.positional_count))+tuple(positions[name] for name in self.named_fields)


def constructor_plan(node):
    if node.data!="value_or_constructor_pattern":
        raise ValueError("expected constructor pattern")
    args=[child for child in node.children if isinstance(child,Tree) and child.data=="pattern_args"]
    if len(args)!=1:
        raise ValueError("bare constructor/constant has no written payload")
    parts=[child for child in args[0].children if isinstance(child,Tree)]
    positionals=0
    fields=[]
    open_shape=False
    for index,part in enumerate(parts):
        if part.data=="constructor_pattern_rest":
            if open_shape or index!=len(parts)-1:
                raise ValueError("constructor rest marker must be unique and final")
            open_shape=True
        elif part.data=="named_pattern":
            fields.append(next(str(token) for token in part.children
                               if isinstance(token,Token) and token.type=="NAME"))
        else:
            if fields or open_shape:
                raise ValueError("positional pattern after named pattern")
            positionals+=1
    if len(fields)!=len(set(fields)) or not positionals and not fields and not open_shape:
        raise ValueError("invalid constructor payload")
    return ConstructorPatternPlan(positionals,tuple(fields),open_shape)
