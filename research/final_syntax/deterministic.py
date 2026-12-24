"""Deterministic parser experiment using a mechanically derived grammar.

The public grammar remains the Earley reference. Only syntactic token
classification (matching delimiters and complete logical statement heads)
is added here; no name/type resolution or user-visible syntax changes.
"""
from __future__ import annotations
from lark import Lark, Token, Tree
import re
from validate import GRAMMAR, ExactLayout, LiteralAwareLexer, LogicalLineLayoutError

_ASSIGN_RULE=re.search(r"^!assign_op: (.+)$",GRAMMAR.read_text(),re.M)
if not _ASSIGN_RULE:
    raise RuntimeError("missing assignment-operator inventory")
ASSIGNMENTS=frozenset(re.findall(r'"([^"]+)"',_ASSIGN_RULE[1]))
OPEN=frozenset(ExactLayout.OPEN_PAREN_types)
CLOSE=frozenset(ExactLayout.CLOSE_PAREN_types)
LAYOUT=frozenset({ExactLayout.NL_type,ExactLayout.INDENT_type,ExactLayout.DEDENT_type})


def derived_grammar():
    original=GRAMMAR.read_text()
    replacements=[
        ('lvalue: NAME lvalue_tail*','lvalue: TARGET_NAME lvalue_tail*'),
        ('function_head: "function" NAME [generic_params] _LPAR [parameters]',
         'function_head: "function" NAME [generic_params] (_LPAR | _ARROW_LPAR) [parameters]'),
        ('function_type: _LPAR [function_type_param','function_type: _ARROW_LPAR [function_type_param'),
        ('lambda_expr: capture_clause? _LPAR [lambda_params]','lambda_expr: capture_clause? _LAMBDA_LPAR [lambda_params]'),
    ]
    for old,new in replacements:
        if original.count(old)!=1:
            raise AssertionError(f"reference grammar changed: cannot derive {old!r}")
        original=original.replace(old,new,1)
    return original+"\n%declare TARGET_NAME _ARROW_LPAR _LAMBDA_LPAR\n"


def mark_tokens(tokens):
    """Classify in linear passes, after physical layout has been resolved."""
    stack=[]
    matching={}
    replacements={}
    statement_head=None
    statements=[]
    for i,token in enumerate(tokens):
        kind=token.type
        if kind in LAYOUT:
            if statement_head is not None:
                statements.append((statement_head,i))
            statement_head=None
        elif statement_head is None:
            statement_head=i

        # The reference layout check already verifies matching kinds.
        if kind in OPEN:
            stack.append(i)
        elif kind in CLOSE:
            head=stack.pop()
            matching[head]=i
            if tokens[head].type=="_LPAR" and i+1<len(tokens):
                arrow=str(tokens[i+1])
                if arrow=="=>":
                    replacements[head]="_LAMBDA_LPAR"
                elif arrow=="->":
                    replacements[head]="_ARROW_LPAR"
    if statement_head is not None:
        statements.append((statement_head,len(tokens)))

    # A statement beginning with NAME is an assignment only after the
    # complete lvalue prefix, not merely because an '=' occurs later.
    # In particular, a struct field "name: Type = value" is not a target.
    for head,end in statements:
        if tokens[head].type!="NAME":
            continue
        i=head+1
        while i<end:
            if str(tokens[i])=="." and i+1<end and tokens[i+1].type=="NAME":
                i+=2
            elif tokens[i].type=="_LSQB" and i in matching and matching[i]<end:
                i=matching[i]+1
            else:
                break
        if i<end and str(tokens[i]) in ASSIGNMENTS:
            replacements[head]="TARGET_NAME"
    for i,kind in replacements.items():
        tokens[i]=Token.new_borrow_pos(kind,str(tokens[i]),tokens[i])
    return tokens


class ClassifyingLayout(ExactLayout):
    def process(self, stream):
        # Classification requires the complete logical head, but eager
        # collection must not hide an earlier grammar error behind a
        # later physical indentation error. Only a balanced-line layout
        # failure permits safe classification of the already collected
        # prefix. The parser either rejects an earlier token itself, or
        # requests the next token and receives the original layout error.
        tokens=[]
        deferred=None
        try:
            tokens.extend(super().process(stream))
        except LogicalLineLayoutError as exc:
            deferred=exc
        yield from mark_tokens(tokens)
        if deferred is not None:
            raise deferred


def _restore_names(tree):
    # The marked target name is a parser technique, not a new AST category.
    for node in tree.iter_subtrees():
        for i,child in enumerate(node.children):
            if isinstance(child,Token) and child.type=="TARGET_NAME":
                node.children[i]=Token.new_borrow_pos("NAME",str(child),child)
    return tree


class DeterministicParser:
    def __init__(self):
        self.parser=Lark(derived_grammar(),parser="lalr",lexer=LiteralAwareLexer,
                         postlex=ClassifyingLayout(),start=["start","expr"],
                         propagate_positions=True)

    @property
    def terminals(self):
        return self.parser.terminals

    @property
    def ignore_tokens(self):
        return self.parser.ignore_tokens

    def parse(self,text,start="start"):
        tree=self.parser.parse(text,start=start)
        return _restore_names(tree)
