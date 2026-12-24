"""Abstract field-shape and projection plan for a structural record pattern.

The supplied shape has already been recognized as a structural record, with
unique field identifiers. This is not runtime matching or type resolution.
"""
from dataclasses import dataclass
from lark import Tree, Token


@dataclass(frozen=True)
class RecordPatternPlan:
    fields: tuple[str,...]
    open: bool

    def project(self,available_fields):
        """Return requested indices in written order only after shape check."""
        available={name:index for index,name in enumerate(available_fields)}
        if len(available)!=len(available_fields):
            raise ValueError("structural record shape contains duplicate fields")
        if not self.open and len(available)!=len(self.fields):
            return None
        if any(name not in available for name in self.fields):
            return None
        return tuple(available[name] for name in self.fields)


def record_plan(node):
    if node.data!="record_pattern":
        raise ValueError("expected structural record pattern")
    parts=[child for child in node.children if isinstance(child,Tree)]
    fields=[]
    open_shape=False
    for index,part in enumerate(parts):
        if part.data=="record_pattern_rest":
            if open_shape or index!=len(parts)-1:
                raise ValueError("record rest marker must be unique and final")
            open_shape=True
        elif part.data=="record_pattern_field":
            fields.append(next(str(token) for token in part.children
                               if isinstance(token,Token) and token.type=="NAME"))
        else:
            raise ValueError("unexpected record pattern item")
    if len(fields)!=len(set(fields)) or not fields and not open_shape:
        raise ValueError("invalid structural record pattern fields")
    return RecordPatternPlan(tuple(fields),open_shape)
