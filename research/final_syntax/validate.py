#!/usr/bin/env python3
"""Executable syntax-design check, not an implementation of the language.

Uses Earley with a basic lexer to expose ambiguous parses of the test corpus.
Only lexical, layout, syntactic and selected context rules are checked.
No code is executed; no type, ownership, effect or backend guarantees tested.
"""
from __future__ import annotations
import argparse
import json
import re
from pathlib import Path

from lark import Lark, Token, Tree
from lark.exceptions import LarkError, UnexpectedInput
from lark.indenter import Indenter
from lark.lexer import BasicLexer
from format_lexer import FormatScanError, scan_format
from literal_lexer import LiteralScanError, scan_numeric_candidate, scan_ordinary_literal, scan_escape
from tree_utils import tokens as tree_tokens, first_identity_duplicate, interpolated_parts, direct_identifier
from binding_scope import inspect_bindings, pattern_capture_sites, binding_tokens
from syntax_diagnostics import grammar_failure
from unicode_profile import UNICODE_VERSION, NORMALIZATION_VERSION, identifier_spelling_error, has_property

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]
DOC = ROOT/"docs/syntax.md"
GRAMMAR = HERE/"grammar.lark"

RESERVED = frozenset("""
val var function return if elif else while for in break continue pass
match case do with defer unsafe ignore assert
struct enum type distinct record interface extends impl extend dyn
public package module private import from as init deinit
borrow inout take share requires ensures effects captures invariant where
comptime lazy and or not true false _
""".split())
CLAUSES = {"precondition":0, "postcondition":1,
           "effects_clause":2, "function_captures":3}
LITERAL_TYPES = {"TEXT_STRING","RAW_STRING","BYTE_STRING","FORMAT_STRING","CHAR"}


class SyntaxRuleError(ValueError):
    def __init__(self, message, line=None, column=None, *, related=(), continuation=None, grammar=None):
        self.message=message
        self.line=line
        self.column=column
        # Keep related coordinates structured so nested interpolation can
        # translate them together with the primary diagnostic location.
        self.related=tuple(related)
        self.continuation=continuation
        self.grammar=grammar
        detail=message+"".join(f"; {label} at {ln}:{col}" for label,ln,col in self.related)
        super().__init__(f"{line}:{column}: {detail}" if line is not None else detail)


class LogicalLineLayoutError(SyntaxRuleError):
    """A layout failure after a complete, delimiter-balanced logical line.

    The eager token-classifier can safely expose the already scanned
    prefix to the parser before raising this error. Failures inside an
    unfinished token or delimiter context are not of this kind.
    """


def coordinate(text, offset, line=1, column=1):
    """Translate a scalar offset in normalized source into a source location."""
    prefix=text[:offset]
    newlines=prefix.count("\n")
    if newlines:
        return line+newlines,len(prefix.rsplit("\n",1)[-1])+1
    return line,column+len(prefix)


def parse_with_diagnostics(text,parser,start,*,file_prefix=False):
    try:
        return parser.parse(text,start=start)
    except UnexpectedInput as exc:
        pos,message,grammar=grammar_failure(text,exc,parser)
        continuation={"kind":"grammar_prefix"} if file_prefix and grammar["kind"]!="unexpected_character" else None
        raise SyntaxRuleError(message,*coordinate(text,pos),
                              continuation=continuation,grammar=grammar) from None


def at(msg,line,column,*,related=(),continuation=None):
    raise SyntaxRuleError(msg,line,column,related=related,continuation=continuation)


def layout_at(msg,line,column,*,related=(),continuation=None):
    raise LogicalLineLayoutError(msg,line,column,related=related,continuation=continuation)


def node_position(node):
    if isinstance(node,Token):
        return node.line,node.column
    return node.meta.line,node.meta.column


def error(msg, node=None, *, related=(), continuation=None):
    if isinstance(node, Token) or isinstance(node, Tree) and not node.meta.empty:
        at(msg,*node_position(node),related=related,continuation=continuation)
    raise SyntaxRuleError(msg,related=related,continuation=continuation)


def conflicting(msg, current, previous, label="previous binding"):
    error(msg,current,related=((label,*node_position(previous)),))


class LiteralAwareLexer(BasicLexer):
    # Lark 1.2.2's stateful interface preserves original token coordinates.
    # Non-literal tokens are still delegated to the basic lexer.
    __future_interface__=True
    prefix_mode=False

    def match(self,text,pos):
        try:
            if text.startswith('f"',pos):
                end,_=scan_format(text,pos)
                return text[pos:end],"FORMAT_STRING"
            numeric=scan_numeric_candidate(text,pos)
            if numeric is not None:
                end,kind=numeric
                return text[pos:end],kind
            if text[pos] in "\"'" or text.startswith(('r"','b"'),pos):
                end,kind=scan_ordinary_literal(text,pos)
                return text[pos:end],kind
        except (FormatScanError,LiteralScanError) as exc:
            incomplete=getattr(exc,"incomplete",False)
            if self.prefix_mode and incomplete:
                # A triple literal may continue on the next physical line.
                # No partial token is emitted; the parser sees its true
                # preceding grammar prefix.
                raise EOFError(self) from None
            opening=getattr(exc,"opening",None)
            related=tuple((label,*coordinate(text,offset)) for label,offset in getattr(exc,"related",()))
            if opening is not None:
                related+=(("opening quote",*coordinate(text,opening)),)
            at(exc.message,*coordinate(text,exc.offset),related=related,
               continuation={"kind":"literal"} if incomplete else None)
        matched=super().match(text,pos)
        if matched is not None and matched[1]=="NAME":
            problem=identifier_spelling_error(matched[0])
            if problem is not None:
                offset,message=problem
                at(message,*coordinate(text,pos+offset))
        return matched


class ExactLayout(Indenter):
    NL_type = "_NL"
    OPEN_PAREN_types = ["_LPAR", "_LSQB", "_LBRACE", "_SPECIAL_START"]
    CLOSE_PAREN_types = ["_RPAR", "_RSQB", "_RBRACE"]
    INDENT_type = "_INDENT"
    DEDENT_type = "_DEDENT"
    tab_len = 4
    prefix_mode=False
    source_length=None

    def final_prefix_newline(self,token):
        return self.prefix_mode and token.end_pos==self.source_length

    def _process(self,stream):
        if not self.prefix_mode:
            yield from super()._process(stream)
            return
        # In a REPL prefix probe only actual next-line dedents exist.
        # The ordinary parser still finalizes every complete source.
        for token in stream:
            if token.type==self.NL_type:
                yield from self.handle_NL(token)
            else:
                yield token
            if token.type in self.OPEN_PAREN_types:
                self.paren_level+=1
            elif token.type in self.CLOSE_PAREN_types:
                self.paren_level-=1
                assert self.paren_level>=0

    def process(self, stream):
        def boundaries():
            previous=None
            logical_head=None
            logical_suite=False
            suite_openers={"if","elif","else","while","for","with","do","unsafe","defer","comptime",
                           "match","case","init","deinit","function","struct","enum","interface","impl","extend"}
            stack=[]
            closes={"_LPAR":"_RPAR","_LSQB":"_RSQB","_LBRACE":"_RBRACE","_SPECIAL_START":"_RSQB"}
            closers={"_RPAR":")","_RSQB":"]","_RBRACE":"}"}

            iterator=iter(stream)
            for token in iterator:
                if not stack:
                    if token.type=="_NL":
                        # More specific continuation diagnostics take
                        # precedence over the generic indentation failure.
                        if logical_head=="from" and previous is not None and str(previous)==",":
                            error("trailing comma requires parentheses around the from-import list",previous)
                        # All suites use ':' at the end of a logical line.
                        # Report a missing body or a stray increase at the
                        # next significant line, not the synthetic INDENT.
                        if previous is not None and previous.type!="_NL":
                            column=len(str(token).rsplit("\n",1)[-1])
                            current=self.indent_level[-1]
                            if str(previous)==":" and logical_suite:
                                related=(("block opened here",previous.line,previous.column),)
                                if column<=current:
                                    if not self.final_prefix_newline(token):
                                        layout_at("expected an indented block after ':'; add four spaces or use pass for an empty block",
                                           token.end_line,column+1,related=related,continuation={"kind":"suite"})
                                elif column!=current+4:
                                    layout_at(f"new block requires exactly four additional spaces; got {column}, expected {current+4}",
                                       token.end_line,column+1,related=related)
                            elif column>current:
                                # Only on an already invalid indentation,
                                # peek ahead for the dedicated pipe hint.
                                try:
                                    following=next(iterator,None)
                                except (LarkError,SyntaxRuleError):
                                    following=None
                                if following is not None and str(following)=="|>":
                                    error("pipeline continuation requires parentheses around the multiline expression and an input value before |>",following)
                                layout_at("unexpected indentation; previous logical line does not open a block",
                                   token.end_line,column+1,
                                   related=(("previous logical line ends",previous.end_line,previous.end_column-1),))
                        logical_head=None
                        logical_suite=False
                    else:
                        if logical_head is None:
                            logical_head=str(token)
                        # A terminal colon in an incomplete type annotation
                        # is not a suite opener. Only a top-level reserved
                        # block-introducing token makes it a candidate.
                        if str(token) in suite_openers:
                            logical_suite=True
                if str(token)=="|>" and not stack and (previous is None or previous.type=="_NL"):
                    error("pipeline continuation requires parentheses around the multiline expression and an input value before |>",token)
                if token.type in closes:
                    stack.append(token)
                elif token.type in closers:
                    if not stack:
                        error(f"unmatched closing delimiter {token}",token)
                    opener=stack.pop()
                    expected=closes[opener.type]
                    if expected!=token.type:
                        error(f"mismatched closing delimiter {token}; expected {closers[expected]} for {opener}",token,
                              related=(("opening delimiter",opener.line,opener.column),))
                if (previous is not None and previous.end_pos==token.start_pos
                        and str(previous)==str(token) and str(token) in {"+","-"}):
                    error("adjacent ++/-- are not operators; separate the signs with spaces",token)
                yield token
                previous=token
            if stack and not self.prefix_mode:
                opener=stack[-1]
                error(f"unclosed delimiter {opener}; expected {closers[closes[opener.type]]}",opener,
                      related=(("end of input",previous.end_line,previous.end_column),),
                      continuation={"kind":"delimiter"})
        return super().process(boundaries())

    def handle_NL(self, token):
        if self.paren_level==0 and self.final_prefix_newline(token):
            # Preserve the logical newline, not an EOF-induced dedent.
            yield token
            return
        if self.paren_level == 0:
            suffix = str(token).rsplit("\n", 1)[-1]
            column = len(suffix)
            if suffix.strip(" "):
                layout_at("non-space indentation",token.end_line,column+1)
            if column > self.indent_level[-1] and column != self.indent_level[-1] + 4:
                layout_at(f"new block requires exactly four additional spaces; got {column}, expected {self.indent_level[-1]+4}",token.end_line,column+1)
            if column < self.indent_level[-1] and column not in self.indent_level:
                layout_at(f"dedent does not match prior levels {self.indent_level}; got {column}",token.end_line,column+1)
        yield from super().handle_NL(token)


def make_parser():
    # Earley intentionally does not impose LALR one-token lookahead.
    # In particular a grouped expression and a lambda parameter list share a
    # prefix; the production is selected by the following =>. Ambiguities in
    # tested complete sources are errors, not resolved arbitrarily.
    return Lark(GRAMMAR.read_text(), parser="earley", lexer=LiteralAwareLexer,
                postlex=ExactLayout(), ambiguity="explicit",
                start=["start", "expr"], propagate_positions=True)


def children(node, kind=None):
    return [v for v in node.children if isinstance(v,Tree)
            and (kind is None or v.data==kind)]


def name_tokens(node):
    return [v for v in node.children if isinstance(v,Token) and v.type=="NAME"]


def names(node):
    return [str(v) for v in name_tokens(node)]


def unique(items, what):
    """Check keyed tokens/trees by physical source order, not walk order."""
    seen={}
    for name,item in sorted(items,key=lambda entry:node_position(entry[1])):
        if name in seen:
            conflicting(f"duplicate {what}: {name}",item,seen[name])
        seen[name]=item


def unique_names(tokens,what):
    unique(((str(t),t) for t in tokens),what)


def check_binding_target(target):
    """Uniqueness is a property of the whole target, not each nested tuple."""
    if target.data!="tuple_binding":
        return
    seen={}
    for token in binding_tokens(target):
        name=str(token)
        if name in seen:
            conflicting("duplicate tuple binding: "+name,token,seen[name])
        seen[name]=token


def check_reserved_name_token(token):
    s=str(token)
    if s in RESERVED:
        error(f"reserved name {s}",token)
    # Unicode spelling was checked as soon as the lexer emitted the NAME
    # candidate, before layout/grammar or an incomplete REPL tail.


def content_offset(token):
    s=str(token)
    prefix=1 if token.type in {"RAW_STRING","BYTE_STRING","FORMAT_STRING"} else 0
    width=3 if s[prefix:].startswith('"""') else 1
    return prefix+width


def literal_error(msg,token,offset,*,related_offsets=()):
    raw=str(token)
    origin=content_offset(token)
    line,column=coordinate(raw,origin+offset,token.line,token.column)
    related=tuple((label,*coordinate(raw,origin+pos,token.line,token.column))
                  for label,pos in related_offsets)
    at(msg,line,column,related=related)


def parse_escapes(s, kind, token, offset=0, *, scalar_offsets=None):
    """Decode permitted escapes for lexical validation and literal identity checks."""
    out=[]
    def append(ch,source_offset):
        out.append(ch)
        if scalar_offsets is not None:
            scalar_offsets.append(offset+source_offset)
    i=0
    while i<len(s):
        ch=s[i]
        if ch!="\\":
            n=ord(ch)
            if 0xD800<=n<=0xDFFF or kind=="bytes" and n>127:
                literal_error("non-scalar or non-ASCII byte literal",token,offset+i)
            append(ch,i); i+=1; continue
        escape_start=i
        try:
            i,value=scan_escape(s,i,bytes_only=kind=="bytes")
        except LiteralScanError as exc:
            literal_error(exc.message,token,offset+exc.offset,
                          related_offsets=tuple((label,offset+pos) for label,pos in exc.related))
        append(value,escape_start)
    return "".join(out)


def string_content(token):
    s=str(token)
    if token.type in ("RAW_STRING","BYTE_STRING","FORMAT_STRING"):
        s=s[1:]
    width=3 if s.startswith('"""') else 1
    return s[width:-width]


def translated_interpolation_error(token,offset,exc,context):
    base_line,base_col=coordinate(str(token),content_offset(token)+offset,token.line,token.column)
    rel_line=getattr(exc,"line",None)
    rel_col=getattr(exc,"column",None)
    if not isinstance(rel_line,int) or rel_line<1:
        rel_line=1
    if not isinstance(rel_col,int) or rel_col<1:
        rel_col=1
    msg=exc.message if isinstance(exc,SyntaxRuleError) else str(exc).splitlines()[0]
    related=tuple((label,base_line+ln-1,base_col+col-1 if ln==1 else col)
                  for label,ln,col in getattr(exc,"related",()))
    prefix=f"invalid interpolation {context}: "
    return SyntaxRuleError(msg if msg.startswith(prefix) else prefix+msg,base_line+rel_line-1,
       base_col+rel_col-1 if rel_line==1 else rel_col,related=related,grammar=getattr(exc,"grammar",None))


def interpolation_error(token,offset,exc,context):
    raise translated_interpolation_error(token,offset,exc,context)


def format_fields(token):
    """Use the same mode scanner for token boundaries and direct fields."""
    raw=str(token)
    try:
        end,fields=scan_format(raw)
    except FormatScanError as exc:
        related=tuple((label,*coordinate(raw,offset,token.line,token.column))
                      for label,offset in exc.related)
        at(exc.message,*coordinate(raw,exc.offset,token.line,token.column),related=related)
    assert end==len(raw)
    origin=content_offset(token)
    segment_start=origin
    for opening,closing in fields:
        yield ("literal",raw[segment_start:opening],segment_start-origin)
        expression=raw[opening+1:closing]
        offset=opening+1+len(expression)-len(expression.lstrip(" "))
        value=expression.strip(" ")
        if not value:
            literal_error("empty interpolation field",token,opening-origin)
        yield ("expression",value,offset-origin)
        segment_start=closing+1
    yield ("literal",raw[segment_start:len(raw)-(origin-1)],segment_start-origin)


def check_literal(token, parser, interpolations):
    content=string_content(token)
    parsed_fields=[]
    if token.type=="RAW_STRING":
        if any(0xD800<=ord(c)<=0xDFFF for c in content):
            error("invalid scalar in raw string",token)
    elif token.type=="FORMAT_STRING":
        for kind,text,offset in format_fields(token):
            if kind=="literal":
                parse_escapes(text,"text",token,offset)
            else:
                try:
                    field=parse_with_diagnostics(text,parser,"expr")
                    interpolations.setdefault(id(token), []).append((field,offset))
                    parsed_fields.append((field,token,offset))
                except (LarkError,SyntaxRuleError) as exc:
                    interpolation_error(token,offset,exc,"expression")
    else:
        offsets=[] if token.type=="CHAR" else None
        val=parse_escapes(content,"bytes" if token.type=="BYTE_STRING" else "text",token,
                          scalar_offsets=offsets)
        if token.type=="CHAR" and len(val)!=1:
            literal_error(f"Char must contain exactly one Unicode scalar, got {len(val)}; use Text for a sequence",
                          token,offsets[1] if len(offsets)>1 else 0)
    return parsed_fields


def primitive_map_key(expression):
    """A conservative literal identity, never host evaluation of an expr.

    HIR handles key types/equality, different numeric bases, floating point,
    signed/converted/computed expressions, and dynamic collision checks.
    """
    node=expression
    while node.data in {"comparison","power","postfix","grouping"}:
        operands=children(node)
        if len(operands)!=1:
            return None
        node=operands[0]
    kind=str(node.data)
    if kind in {"true_literal","false_literal","unit_literal"}:
        return (kind,),node
    if kind not in {"integer_literal","text_literal","raw_literal","byte_literal","char_literal"}:
        return None
    token=next((child for child in node.children if isinstance(child,Token)),None)
    if token is None:
        raise AssertionError("literal key has no token")
    if kind=="integer_literal":
        # Keep arbitrary-size digits as text; never convert to a host int.
        spelling=str(token).replace("_","").lower()
        base=spelling[:2] if spelling[:2] in {"0x","0o","0b"} else "decimal"
        digits=spelling[2:] if base!="decimal" else spelling
        return ("integer",base,digits.lstrip("0") or "0"),token
    if kind=="raw_literal":
        return ("text",string_content(token)),token
    category={"text_literal":"text","byte_literal":"bytes","char_literal":"char"}[kind]
    decoded=parse_escapes(string_content(token),"bytes" if category=="bytes" else "text",token)
    return (category,decoded),token


def check_literal_map_keys(node):
    seen={}
    for item in children(node,"map_item"):
        key=primitive_map_key(children(item)[0])
        if key is None:
            continue
        identity,site=key
        if identity in seen:
            conflicting("duplicate literal map key",site,seen[identity],"first map key")
        seen[identity]=site


def check_ordered_arguments(node):
    first_named=None
    used=[]
    for arg in children(node,"argument"):
        label=arg.children[0]
        if isinstance(label,Token) and label.type=="NAME":
            if first_named is None:
                first_named=label
            used.append(label)
        elif first_named is not None:
            conflicting("positional argument after named argument",arg,first_named,"first named argument")
    unique_names(used,"argument name")


def parameter_site(param):
    ordinary=name_tokens(param)
    if ordinary:
        return ordinary[0]
    return children(param,"discard_parameter")[0]


def check_parameters(node):
    params=children(node,"parameter")
    unique_names((t for p in params for t in name_tokens(p)),"parameter")
    first_default=None
    for p in params:
        default=p.children[-1]
        if default is not None:
            modes=children(p,"mode")
            if modes and str(modes[0].children[0])=="inout":
                conflicting("inout parameter requires an explicit writable argument and cannot have a default",
                            modes[0],default,"default value")
            if first_default is None:
                first_default=parameter_site(p)
        elif first_default is not None:
            conflicting("required parameter after default parameter",parameter_site(p),
                        first_default,"first default parameter")


def check_clauses(node):
    clause_nodes=[v for v in children(node) if v.data in CLAUSES]
    for previous,current in zip(clause_nodes,clause_nodes[1:]):
        if CLAUSES[previous.data]>CLAUSES[current.data]:
            conflicting("contract order: requires, ensures, effects, captures",
                        current,previous,"preceding contract clause")
    for clause_kind in ("effects_clause","function_captures"):
        repeated=children(node,clause_kind)
        if len(repeated)>1:
            conflicting("effects and captures may occur only once",repeated[1],repeated[0],"previous clause")
    postconditions=children(node,"postcondition")
    if postconditions:
        heads=children(node,"function_head")
        if heads:
            binders=[]
            for group in children(heads[0],"generic_params")+children(heads[0],"parameters"):
                binders.extend(t for item in children(group) for t in item.children
                               if isinstance(t,Token) and t.type=="NAME")
            for wrapper in children(node,"function_captures"):
                for clause in children(wrapper,"capture_clause"):
                    binders.extend(t for item in children(clause,"capture_item") for t in item.children
                                   if isinstance(t,Token) and t.type=="NAME")
            for token in binders:
                if str(token)=="result":
                    # All ensures in this signature share one contextual
                    # result. Its physical origins are the clause keywords,
                    # never a fabricated declaration of the name itself.
                    related=tuple(("contextual result introduced here" if i==0 else
                                   "same contextual result in another ensures",*node_position(clause))
                                  for i,clause in enumerate(postconditions))
                    error("result is contextual in ensures; rename the conflicting header binding",token,
                          related=related)


def attr_name(attr):
    head=children(attr,"attribute_head")[0]
    return ".".join(names(children(head,"qualified_name")[0]))


def check_abi_attribute(attr):
    """Validate the shared built-in ABI metadata header without evaluating it."""
    name=attr_name(attr)
    head=children(attr,"attribute_head")[0]
    args=children(head,"arguments")
    if not args:
        error(f"@{name} requires an ABI argument",attr)
    supplied={}
    for arg in children(args[0],"argument"):
        label=arg.children[0]
        if isinstance(label,Token) and label.type=="NAME":
            key=str(label)
            if key not in {"abi","symbol"}:
                error(f"@{name} unknown argument {key}; expected abi or symbol",arg)
        else:
            key="abi"
            if key in supplied:
                conflicting(f"@{name} accepts one positional ABI argument; symbol must be named",arg,
                            supplied[key],"previous argument")
        if key in supplied:
            conflicting(f"@{name} argument {key} was supplied more than once",
                        label if isinstance(label,Token) else arg,supplied[key],"previous argument")
        supplied[key]=label if isinstance(label,Token) else arg
    if "abi" not in supplied:
        error(f"@{name} requires an ABI argument",attr)
    # Actual abi/symbol values are typed comptime expressions; not restricted
    # to the spelling of string literals or to one particular target.


def check_abi_head(head):
    # function_head has NAME, optional generic_params, optional parameters, optional return type.
    if children(head,"generic_params"):
        error("ABI function cannot have generic parameters",head)
    ps=children(head,"parameters")
    if ps:
        for param in children(ps[0],"parameter"):
            if param.children[-2] is None:
                error("ABI parameter requires an explicit type",param)
            if param.children[-1] is not None:
                error("ABI parameter cannot have a default value",param)
    if head.children[-1] is None:
        error("ABI function requires an explicit return type (Unit if no result)",head)


def check_entry_declaration(node, attrs):
    entries=[a for a in attrs if attr_name(a)=="entry"]
    if not entries:
        return
    if len(entries)>1:
        conflicting("@entry requires one implemented module-level function; duplicate @entry attribute",
                    entries[1],entries[0],"previous attribute")
    if node.data!="declaration" or not children(node,"function_definition"):
        error("@entry requires one implemented module-level function",entries[0])
    if children(children(entries[0],"attribute_head")[0],"arguments"):
        error("@entry takes no arguments",entries[0])
    if any(attr_name(a) in {"extern","export"} for a in attrs):
        error("@entry cannot be combined with @extern or @export; use an adapter",node)
    function=children(node,"function_definition")[0]
    if children(function,"function_captures"):
        error("@entry cannot declare captures; use module state or a local closure",function)
    head=children(function,"function_head")[0]
    if children(head,"generic_params"):
        error("@entry function cannot have generic parameters",head)
    params=children(head,"parameters")
    ps=children(params[0],"parameter") if params else []
    if len(ps)>1:
        error("@entry takes zero parameters or one command-line argument list",head)
    for param in ps:
        if param.children[-1] is not None:
            error("@entry parameter cannot have a default value",param)
        if children(param,"mode"):
            error("@entry parameter cannot have an ownership mode",param)
    # The actual parameter and return types (including aliases/inference)
    # belong to HIR type checking, not spelling-based syntax rejection.


def file_entries(tree):
    return [node for node in children(tree,"declaration")
            if any(attr_name(a)=="entry" for a in children(node,"attribute"))]


def check_file_entry(tree):
    top=children(tree)
    entries=file_entries(tree)
    if len(entries)>1:
        first=next(a for a in children(entries[0],"attribute") if attr_name(a)=="entry")
        second=next(a for a in children(entries[1],"attribute") if attr_name(a)=="entry")
        conflicting("only one @entry is allowed in a module",second,first,"previous @entry")
    if not entries:
        return
    # Bindings alongside @entry are module declarations. Whether their
    # initializers are valid declarative module initialization is a type/effect
    # question checked in HIR. Other executable statements would introduce a
    # competing implicit entry point and can already be rejected here.
    declaration_kinds={"declaration","module_statement","init_block",
                       "deinit_block","comptime_block","value_binding"}
    for node in top:
        if node.data in declaration_kinds:
            continue
        if node.data=="simple_line" and all(
            ch.data in {"binding","import_statement","from_import"}
            for ch in children(node)):
            continue
        error("@entry cannot coexist with executable top-level script statements",node)


def source_location(node,frames):
    line,column=node.meta.line,node.meta.column
    for token,offset in reversed(frames):
        base_line,base_col=coordinate(str(token),content_offset(token)+offset,token.line,token.column)
        column=base_col+column-1 if line==1 else column
        line=base_line+line-1
    return line,column


def control_boundary(node,frames):
    line,column=source_location(node,frames)
    return (str(node.data),line,column)


# A disabled propagation destination with a more specific diagnostic.
# Unlike a return boundary, it cannot be recorded as a control target.
ASSERT_DIAGNOSTIC=object()


def check_context_rules(node, *, propagation=True, interpolations=None):
    # An explicit return-boundary descriptor is shared by return and Result
    # propagation. Loop targets are reset rather than captured across it.
    # Plain do, with and unsafe do not create a new return boundary.
    script=("implicit_script",1,1) if propagation else None
    pending=[(node,None,None,False,False,script,())]
    targets=[]
    while pending:
        node,return_target,loop_target,in_defer,module_scope,propagation_target,frames=pending.pop()
        try:
            kind=node.data
            target=None
            if kind in {"return_simple","value_return"}:
                if return_target is None or in_defer:
                    error("return requires a function or explicitly typed do body and cannot exit a defer",node)
                target=return_target
            if kind in {"break_statement","continue_statement"}:
                if loop_target is None:
                    error("break/continue requires a loop in this return boundary, cannot exit a defer",node)
                target=loop_target
            if kind=="propagate_error":
                if propagation_target is ASSERT_DIAGNOSTIC:
                    error("assert diagnostic message cannot propagate Result to an enclosing context; handle it locally",node)
                if propagation_target is None or in_defer:
                    error("cannot propagate out of this context",node)
                target=propagation_target
            if target is not None:
                line,column=source_location(node,frames)
                targets.append(dict(operation=str(kind),line=line,column=column,
                                    target_kind=target[0],target_line=target[1],target_column=target[2]))
            if kind=="module_statement" and not module_scope:
                error("module declaration must be at file scope",node)
            if kind in {"import_statement","from_import"} and not module_scope:
                error("import must be at file scope",node)
            if kind=="declaration" and not module_scope:
                if children(node,"visibility"):
                    error("visibility modifiers require module or type scope; local declarations are lexical",node)
                if any(c.data in {"impl_definition","extend_definition","interface_definition"} for c in children(node)):
                    error("interface/impl/extend declarations require file scope",node)
                if any(attr_name(a)=="entry" for a in children(node,"attribute")):
                    error("@entry requires file scope",node)
                if any(attr_name(a)=="export" for a in children(node,"attribute")):
                    error("@export requires file scope",node)
            if kind=="foreign_definition" and not module_scope:
                error("@extern requires file scope",node)
            if kind in {"init_block","deinit_block"} and not module_scope:
                error("init/deinit requires module/file scope",node)
            if kind in {"function_definition","lambda_expr","typed_do_block"}:
                boundary=control_boundary(node,frames)
                return_target=boundary
                propagation_target=boundary
                loop_target=None
                in_defer=False
            if kind in {"while_block","for_block"}:
                loop_target=control_boundary(node,frames)
            if kind=="defer_block":
                in_defer=True
                loop_target=None
                return_target=None
                propagation_target=None
            if kind in {"init_block","deinit_block"}:
                propagation_target=None
            if kind in {"comptime_block","comptime_expression","computed_type_argument","lazy_expression"}:
                # Separate evaluation cannot jump back into runtime control.
                return_target=None
                loop_target=None
                propagation_target=None
            if kind in CLAUSES or kind in {"invariant_clause","function_head","attribute_head","field_decl","distinct_definition"}:
                propagation_target=None
        except SyntaxRuleError as exc:
            for token,offset in reversed(frames):
                exc=translated_interpolation_error(token,offset,exc,"context")
            raise exc
        next_nodes=[]
        assert_message=(node.children[1] if kind=="assert_statement" and len(node.children)>1 else None)
        for child in node.children:
            if isinstance(child,Token):
                for field,offset in (interpolations or {}).get(id(child),[]):
                    next_nodes.append((field,return_target,loop_target,in_defer,False,
                                       propagation_target,frames+((child,offset),)))
            elif isinstance(child,Tree):
                # Simple lines are a syntactic newline wrapper, not a scope.
                file_child=(kind=="start") or (kind in {"simple_line","declaration"} and module_scope)
                # The condition is ordinary evaluation. Only the optional
                # diagnostic expression is entered after failure and cannot
                # escape that failure through an enclosing Result boundary.
                if child is assert_message:
                    next_nodes.append((child,None,None,in_defer,file_child,ASSERT_DIAGNOSTIC,frames))
                else:
                    next_nodes.append((child,return_target,loop_target,in_defer,file_child,propagation_target,frames))
        pending.extend(reversed(next_nodes))
    return targets


BIT_OPERATORS={"bit_or","bit_xor","bit_and","shift"}
ARITHMETIC_OPERATORS={"addition","multiplication","power"}

def outer_operator(node):
    """Only inspect the unparenthesized outer expression, never call arguments."""
    while True:
        if node.data in {"power","comparison"}:
            op="power_op" if node.data=="power" else "comparison_op"
            if children(node,op):
                return str(node.data)
            operands=children(node)
            if not operands:
                return None
            node=operands[0]
        elif node.data=="unary_expression":
            # A simple unary sign must not conceal an ungrouped power.
            node=children(node)[-1]
        elif node.data=="explicit_conversion":
            # With conversion below power/signs, the converted expression
            # may itself have an exposed power. A cast is not parentheses.
            node=children(node)[0]
        elif node.data in BIT_OPERATORS|ARITHMETIC_OPERATORS:
            return str(node.data)
        else:
            return None


def check_operator_grouping(node):
    kind=str(node.data)
    if kind=="pipeline":
        initial,stage=children(node)[:2]
        if (initial.data in {"logical_and","logical_or","logical_not"}
                or initial.data=="comparison" and children(initial,"comparison_op")):
            conflicting("parenthesize logical or comparison expression at the pipeline boundary",
                        initial,stage,"first pipeline stage")
        return
    if kind not in BIT_OPERATORS|{"comparison"}:
        return
    if kind=="comparison" and not children(node,"comparison_op"):
        return
    for operand in children(node):
        inner=outer_operator(operand)
        if ((kind=="comparison" and inner in BIT_OPERATORS)
                or (kind in BIT_OPERATORS and inner in ARITHMETIC_OPERATORS)
                or (kind in BIT_OPERATORS and inner in BIT_OPERATORS and inner!=kind)):
            error("parenthesize mixed arithmetic, bitwise, shift or comparison operators",operand)


# Only expression nodes whose children can be at the same delimiter depth.
# Calls, grouped expressions, collections, nested subscriptions and type
# arguments are boundaries; their own children cannot be mistaken for a
# separator of the enclosing subscription.
INDEX_LEVEL_EXPRESSIONS=BIT_OPERATORS|ARITHMETIC_OPERATORS|{
    "comparison","postfix","logical_or","logical_and","logical_not",
    "unary_expression","pipeline","pipe_stage","explicit_specialization",
    "lambda_expr",
}


def exposed_index_specialization(expression):
    pending=[expression]
    while pending:
        node=pending.pop()
        if node.data=="specialization":
            return node
        if node.data=="explicit_conversion":
            pending.append(children(node)[0])
        elif node.data=="lambda_expr":
            # The parenthesized parameters are not the body. The body
            # of an ungrouped lambda does share the subscription depth.
            pending.append(children(node)[-1])
        elif node.data=="pipe_stage":
            # A lambda adapter in a pipe is always explicitly grouped.
            pending.extend(children(node,"specialization"))
        elif node.data in INDEX_LEVEL_EXPRESSIONS:
            pending.extend(reversed(children(node)))
    return None


def check_subscription_grouping(node):
    """Keep slice and specialization selection independent of whitespace."""
    selector=children(node)[0]
    if node.data=="index_target":
        expression=selector
    elif selector.data=="index":
        expression=children(selector)[0]
    else:
        # Slice slots retain omitted bounds as None. Only an omitted stop
        # followed immediately (in token order) by a list-starting step
        # could become the atomic ::[ token after a formatting change.
        _,stop,step=selector.children
        if stop is None and step is not None:
            first=step
            while first.data!="list_literal":
                operands=children(first)
                if (not operands or
                        operands[0].meta.start_pos!=step.meta.start_pos):
                    return
                first=operands[0]
            conflicting("parenthesize a list-starting slice step after an omitted stop",
                        first,node,"subscription opens here")
        return
    exposed=exposed_index_specialization(expression)
    if exposed is not None:
        conflicting("parenthesize specialization in an index to distinguish it from a slice",
                    exposed,node,"subscription opens here")


def check_trailing_pattern_rest(items,kind,description,following_label):
    rest=[item for item in items if item.data==kind]
    if len(rest)>1:
        conflicting(f"{description} pattern permits only one rest marker",rest[1],rest[0],"first rest marker")
    if rest and items[-1] is not rest[0]:
        following=items[items.index(rest[0])+1]
        conflicting(f"{description} rest marker must be final",rest[0],following,following_label)


def pattern_bindings(node,*,metrics=None):
    results={}
    pending_entries=0
    if metrics is not None:
        metrics.update(merge_probes=0,merge_moves=0,alternative_name_slots=0,
                       peak_pending_entries=0,peak_pending_maps=0)

    def consume(child):
        nonlocal pending_entries
        bound=results.pop(id(child))
        if metrics is not None:
            pending_entries-=len(bound)
        return bound

    for current in node.iter_subtrees():
        if current.data in {"capture_pattern","rest_capture_pattern"}:
            token=name_tokens(current)[0]
            result={str(token):token}
        elif current.data=="alternative_pattern":
            branches=children(current)
            first=consume(branches[0])
            for branch in branches[1:]:
                actual=consume(branch)
                if metrics is not None:
                    metrics["alternative_name_slots"]+=len(first)+len(actual)
                if first.keys()!=actual.keys():
                    missing=first.keys()-actual.keys()
                    extra=actual.keys()-first.keys()
                    details=[]
                    if missing:
                        details.append("missing "+", ".join(sorted(missing)))
                    if extra:
                        details.append("unexpected "+", ".join(sorted(extra)))
                    conflicting("pattern alternatives must bind the same names ("+"; ".join(details)+")",
                                branch,branches[0],"first alternative")
            # Alternative branches create the same logical bindings, not a
            # set of duplicate declarations in a single branch.
            result=first
        else:
            if current.data=="pattern_list":
                rest=[item for item in children(current) if item.data in {"rest_capture_pattern","rest_discard_pattern"}]
                if len(rest)>1:
                    conflicting("list pattern permits only one rest element",rest[1],rest[0],"first rest element")
            if current.data=="record_pattern":
                items=children(current)
                check_trailing_pattern_rest(items,"record_pattern_rest","record","following field")
                unique_names((name_tokens(item)[0] for item in items
                              if item.data=="record_pattern_field"),"record pattern field")
            if current.data=="pattern_args":
                items=children(current)
                check_trailing_pattern_rest(items,"constructor_pattern_rest","constructor","following subpattern")
                first_named=None
                labels=[]
                for arg in items:
                    if arg.data=="constructor_pattern_rest":
                        continue
                    if arg.data=="named_pattern":
                        label=name_tokens(arg)[0]
                        if first_named is None:
                            first_named=label
                        labels.append(label)
                    elif first_named is not None:
                        conflicting("positional pattern after named pattern",arg,first_named,"first named pattern")
                unique_names(labels,"pattern field")
            result={}
            parts=children(current)
            for i,child in enumerate(parts):
                bound=consume(child)
                # Consume child summaries rather than retaining a copy for
                # every ancestor. Probe the smaller map and merge it into
                # the larger one only after proving that they are disjoint.
                # Dictionary insertion order is not diagnostic order.
                smaller,larger=(result,bound) if len(result)<len(bound) else (bound,result)
                if metrics is not None:
                    metrics["merge_probes"]+=len(smaller)
                first_duplicate=None
                for name in smaller:
                    if name in larger and (first_duplicate is None or
                            bound[name].start_pos<bound[first_duplicate].start_pos):
                        first_duplicate=name
                if first_duplicate is not None:
                    name=first_duplicate
                    token=bound[name]
                    prior=result[name]
                    # Only on failure recover the immediate prior child
                    # from its representative token's physical span. All
                    # previous children are already valid logical groups.
                    earlier=next(part for part in parts[:i]
                                 if part.meta.start_pos<=prior.start_pos<part.meta.end_pos)
                    previous=pattern_capture_sites(earlier,name)
                    duplicate=pattern_capture_sites(child,name)
                    assert previous[0] is prior and duplicate[0] is token
                    related=[("previous binding",*node_position(previous[0]))]
                    related.extend(("alternate previous pattern binding",*node_position(site))
                                   for site in previous[1:])
                    related.extend(("alternate duplicate pattern binding",*node_position(site))
                                   for site in duplicate[1:])
                    error("duplicate pattern binding: "+name,token,related=related)
                larger.update(smaller)
                if metrics is not None:
                    metrics["merge_moves"]+=len(smaller)
                result=larger
        results[id(current)]=result
        if metrics is not None:
            pending_entries+=len(result)
            metrics["peak_pending_entries"]=max(metrics["peak_pending_entries"],pending_entries)
            metrics["peak_pending_maps"]=max(metrics["peak_pending_maps"],len(results))
    if metrics is not None:
        metrics["final_pending_entries"]=pending_entries
        metrics["final_pending_maps"]=len(results)
    return results[id(node)]


def syntactically_irrefutable(pattern):
    """Only unconditional capture/discard, groups and alternatives.

    Structural patterns, constants, constructor types and guards require
    HIR. The summary is iterative and never expands combinations of
    independent nested alternatives.
    """
    total={}
    for node in pattern.iter_subtrees():
        kind=node.data
        if kind in {"wildcard_pattern","capture_pattern"}:
            result=True
        elif kind=="grouped_pattern":
            result=total[id(children(node)[0])]
        elif kind=="alternative_pattern":
            unconditional=None
            for branch in children(node):
                if unconditional is not None:
                    conflicting("unreachable pattern alternative after an irrefutable alternative",
                                branch,unconditional,"irrefutable alternative")
                if total[id(branch)]:
                    unconditional=branch
            result=unconditional is not None
        else:
            result=False
        total[id(node)]=result
    return total[id(pattern)]


def check_match_reachability(node):
    terminal=None
    for arm in children(node,"case_arm"):
        if terminal is not None:
            conflicting("unreachable case after an unguarded irrefutable case",
                        arm,terminal,"irrefutable case")
        parts=children(arm)
        # Alternative order is independent of whether the entire arm
        # has a guard. The guard is tried only once after a match.
        total=syntactically_irrefutable(parts[0])
        if total and len(parts)==2:
            terminal=arm


def check_value_block(block):
    """Propagate value position to tail blocks using a bounded host stack."""
    root=block
    pending=[block]
    while pending:
        block=pending.pop()
        # An explicit typed boundary has its own independently checked value
        # tail. Do not repeatedly revisit a nested boundary from its parent.
        if block.data=="typed_do_block" and block is not root:
            continue
        if block.data=="if_block":
            if not children(block,"else_clause"):
                error("if used as a value requires else",block,
                      continuation={"kind":"value_else","end_pos":block.meta.end_pos})
            suites=children(block,"suite")
            for clause in children(block,"elif_clause")+children(block,"else_clause"):
                suites.extend(children(clause,"suite"))
        elif block.data=="match_block":
            suites=[suite for arm in children(block,"case_arm") for suite in children(arm,"suite")]
        elif block.data in {"do_block","typed_do_block","with_block","unsafe_block","comptime_block"}:
            suites=children(block,"suite")
        else:
            continue
        for suite in reversed(suites):
            statements=children(suite)
            if statements:
                # HIR determines types and reachability of normal tail values.
                pending.append(statements[-1])


def header_generics(head):
    generic=children(head,"generic_params")
    return {str(token):token for param in children(generic[0])
            for token in name_tokens(param)} if generic else {}


def capture_conflicts(node):
    clauses=children(node,"capture_clause")
    for wrapper in children(node,"function_captures"):
        clauses.extend(children(wrapper,"capture_clause"))
    heads=children(node,"function_head")
    params=children(heads[0],"parameters") if heads else []
    parameter_names=({str(token):token for param in children(params[0],"parameter")
                      for token in name_tokens(param)} if params else {})
    generic_names=header_generics(heads[0]) if heads else {}
    for lp in children(node,"lambda_params"):
        parameter_names.update((str(token),token) for token in name_tokens(lp))
    for clause in clauses:
        for item in children(clause,"capture_item"):
            token=name_tokens(item)[0]
            name=str(token)
            if name in parameter_names:
                parameter=parameter_names[name]
                # Explicit captures precede lambda parameters, but follow
                # named-function headers; mark the later binding as primary.
                if node_position(token)>node_position(parameter):
                    conflicting("capture name conflicts with parameter: "+name,token,parameter,"previous parameter")
                else:
                    conflicting("capture name conflicts with parameter: "+name,parameter,token,"previous capture")
            if name in generic_names:
                conflicting("capture name conflicts with generic parameter: "+name,token,
                            generic_names[name],"previous generic parameter")


def qualified_key(node):
    return ".".join(names(node))


def check_member_receiver(node):
    head=(children(children(node,"function_definition")[0],"function_head")[0]
          if node.data=="method_definition" else children(node,"function_head")[0])
    params=children(head,"parameters")
    if not params:
        return
    parameters=children(params[0],"parameter")
    for i,param in enumerate(parameters):
        if names(param)==["self"]:
            site=parameter_site(param)
            if i!=0:
                conflicting("receiver self must be the first parameter",site,parameter_site(parameters[0]),"first parameter")
            if param.children[-1] is not None:
                conflicting("receiver self cannot have a default value",site,param.children[-1],"default value")


def check_unique_type_refs(refs,interpolations,*,metrics=None,fingerprint=None):
    if len(refs)<2:
        return
    duplicate=first_identity_duplicate(
        refs,format_parts=lambda token:interpolated_parts(token,interpolations,format_fields),
        metrics=metrics,fingerprint=fingerprint)
    if duplicate is not None:
        ref,prior=duplicate
        conflicting("duplicate interface constraint or parent",ref,prior,"previous constraint or parent")


def pipeline_input_arguments(stage):
    """Only a direct argument whose entire expression is the contextual
    identifier it is a hole; nested expressions and lambdas never insert
    the input implicitly."""
    calls=children(stage,"call_args")
    if not calls:
        return []
    groups=children(calls[0],"arguments")
    if not groups:
        return []
    return [arg for arg in children(groups[0],"argument")
            if direct_identifier(children(arg)[-1])=="it"]


def normalize_pattern_names(tree):
    """Bare lowercase/caseless identifiers bind, PascalCase/qualified
    names remain nullary constructor candidates. No symbol lookup."""
    for node in tree.iter_subtrees():
        if node.data!="value_or_constructor_pattern" or children(node,"pattern_args"):
            continue
        path=children(node,"qualified_name")
        tokens=name_tokens(path[0]) if path else []
        if len(tokens)==1 and not has_property(str(tokens[0])[0],"Uppercase"):
            node.data="capture_pattern"
            node.children=[tokens[0]]


def check_declaration_shape(node,*,interpolations=None,deferred_constraints=None):
    d=node.data
    if d=="pipe_stage":
        holes=pipeline_input_arguments(node)
        calls=children(node,"call_args")
        if calls and not holes:
            error("pipeline call requires one direct it argument; omit parentheses for a unary stage",calls[0])
        if len(holes)>1:
            conflicting("pipeline call must contain exactly one direct it argument",holes[1],holes[0],"first pipeline input")
        if holes and children(node,"mode"):
            error("place the ownership mode on the explicit it argument",children(node,"mode")[0])
        lambdas=children(node,"lambda_expr")
        if lambdas:
            params=children(lambdas[0],"lambda_params")
            count=(len(name_tokens(params[0]))+len(children(params[0],"discard_parameter"))) if params else 0
            if count!=1:
                error("pipeline lambda must accept exactly one argument; a tuple is passed as one value, not unpacked",
                      params[0] if params else lambdas[0])
    if d=="function_head":
        generic_names=header_generics(node)
        params=children(node,"parameters")
        if params:
            for param in children(params[0],"parameter"):
                if not names(param):
                    continue
                name=names(param)[0]
                if name in generic_names:
                    conflicting("value parameter name conflicts with generic parameter: "+name,
                                name_tokens(param)[0],generic_names[name],"previous generic parameter")
    if d in {"signature","method_definition"}:
        check_member_receiver(node)
    if d in {"interface_definition","impl_definition","extend_definition"}:
        # Self belongs to the associated declaration, not to a fictitious
        # written binder at each member function. Anchor both owner and
        # member conflicts at the actual interface/impl/extend keyword.
        related=(("contextual Self introduced by this associated declaration",*node_position(node)),)
        generic=header_generics(node)
        if "Self" in generic:
            error("Self is contextual in interface/impl/extend declarations; rename the generic parameter",
                  generic["Self"],related=related)
        for member in children(node,"signature" if d=="interface_definition" else "method_definition"):
            head=(children(member,"function_head")[0] if d=="interface_definition" else
                  children(children(member,"function_definition")[0],"function_head")[0])
            generic=header_generics(head)
            if "Self" in generic:
                error("Self is contextual in associated type signatures; rename the generic parameter",
                      generic["Self"],related=related)
    if d=="distinct_definition":
        clauses=children(node,"where_clause")
        generic=header_generics(node)
        if clauses and "value" in generic:
            conflicting("value is contextual in where; rename the generic parameter",
                        generic["value"],clauses[0],"contextual value introduced here")
    if d=="declaration":
        if children(node,"visibility") and any(
                c.data in {"impl_definition","extend_definition"} for c in children(node)):
            error("visibility belongs to declared entities, not impl/extend blocks",node)
        bindings=children(node,"visible_binding")
        if bindings:
            for binding in bindings:
                head=next(binding.find_data("binding_head"))
                if not children(head,"name_binding"):
                    error("attributes/visibility on a binding require one named entity",binding)
    if d in {"signature","foreign_definition"}:
        if children(node,"function_captures"):
            error("bodyless signatures cannot declare captures",node)
        if d=="signature" and children(node,"visibility"):
            error("interface signature visibility is inherited from the interface",node)
    if d=="impl_definition":
        for method in children(node,"method_definition"):
            if children(method,"visibility"):
                error("implementation method visibility follows the interface",method)
    if d=="named_effects":
        unique(((qualified_key(c),c) for c in children(node,"qualified_name")),"effect")
    if d=="from_import":
        unique_names((name_tokens(item)[-1] for item in children(node,"import_item")),"import binding")
    if d=="attribute_head":
        args=children(node,"arguments")
        if args and any(children(a,"mode") for a in children(args[0],"argument")):
            error("attribute arguments are metadata values, not ownership-mode arguments",node)
    if d in {"type_parameter","interface_definition"}:
        # Repeated syntactically identical constraints/parents are likely a
        # mistake. Use the formatter's structural identity, not semantic
        # alias/type equality. Nested f-field trees must be validated first.
        refs=children(node,"type_ref")
        if len(refs)>1:
            if deferred_constraints is not None and any(
                    token.type=="FORMAT_STRING" for ref in refs for token in tree_tokens(ref)):
                deferred_constraints.append(refs)
            else:
                check_unique_type_refs(refs,interpolations if interpolations is not None else {})
    if d in {"function_definition","lambda_expr"}:
        capture_conflicts(node)


def verify_local_tree(tree,parser,interpolations,deferred_constraints):
    parsed_fields=[]
    ambiguity=next(tree.find_data("_ambig"),None)
    if ambiguity is not None:
        # Keep the ambiguity visible: do not resolve by first parse.
        error("ambiguous grammar for input\n"+ambiguity.pretty()[:800],ambiguity)
    normalize_pattern_names(tree)
    for token in tree_tokens(tree):
        if token.type=="NAME": check_reserved_name_token(token)
        if token.type in LITERAL_TYPES:
            parsed_fields.extend(check_literal(token,parser,interpolations))
    for node in tree.iter_subtrees():
        d=node.data
        check_operator_grouping(node)
        check_declaration_shape(node,interpolations=interpolations,
                                deferred_constraints=deferred_constraints)
        if d in {"subscription","index_target"}:
            check_subscription_grouping(node)
        if d=="postfix":
            parts=children(node)
            if (len(parts)>1 and parts[0].data in {"integer_literal","float_literal"}
                    and parts[1].data=="member_access"):
                error("parenthesize a numeric literal before member access; a decimal fraction requires digits on both sides of the point",parts[1])
        if d=="case_arm":
            pattern_bindings(children(node)[0])
        if d=="match_block":
            check_match_reachability(node)
        if d=="binding_head":
            check_binding_target(children(node)[1])
        if d=="for_block":
            check_binding_target(children(node)[0])
        if d=="with_block":
            parts=children(node)
            if len(parts)==3:  # explicit val bind_target = acquisition
                check_binding_target(parts[0])
        if d=="enum_definition":
            unique_names((name_tokens(c)[0] for c in children(node,"enum_variant")),"enum variant")
        if d=="enum_variant":
            unique_names((name_tokens(c)[0] for c in children(node,"variant_field")),"variant field")
        if d=="arguments": check_ordered_arguments(node)
        if d=="parameters": check_parameters(node)
        if d in ("function_definition","signature","foreign_definition"): check_clauses(node)
        if d=="foreign_definition":
            attrs=[a for a in children(node,"attribute")
                   if attr_name(a)=="extern"]
            if len(attrs)>1:
                conflicting("bodyless function requires exactly one @extern attribute",attrs[1],attrs[0],"previous attribute")
            if not attrs:
                if any(child.data in CLAUSES for child in children(node)):
                    error("implemented function requires a statement after its contracts; use pass for an empty body",node,
                          continuation={"kind":"function_body","end_pos":node.meta.end_pos})
                error("bodyless function requires exactly one @extern attribute",node)
            if any(attr_name(a)=="export" for a in children(node,"attribute")):
                error("@extern and @export cannot decorate the same function",node)
            check_abi_head(children(node,"function_head")[0])
            check_abi_attribute(attrs[0])
        attrs=children(node,"attribute")+children(node,"inline_attribute")
        if attrs:
            check_entry_declaration(node,attrs)
        if attrs and d!="foreign_definition":
            if any(attr_name(a)=="extern" for a in attrs):
                error("@extern may only decorate a foreign function without implementation",node)
            export_attrs=[a for a in attrs if attr_name(a)=="export"]
            if export_attrs:
                if len(export_attrs)>1:
                    conflicting("@export requires one implemented ABI function; duplicate @export attribute",
                                export_attrs[1],export_attrs[0],"previous attribute")
                if d!="declaration" or not children(node,"function_definition"):
                    error("@export requires one implemented ABI function",node)
                function=children(node,"function_definition")[0]
                check_abi_head(children(function,"function_head")[0])
                if children(function,"function_captures"):
                    error("ABI export cannot declare captures; use a module-level adapter",function)
                check_abi_attribute(export_attrs[0])
        if d=="lambda_params": unique_names(name_tokens(node),"lambda parameter")
        if d=="generic_params":
            unique_names((name_tokens(p)[0] for p in children(node)),"generic parameter")
        if d=="capture_clause":
            unique_names((name_tokens(c)[0] for c in children(node,"capture_item")),"capture")
        if d=="typed_do_block":
            check_value_block(node)
        if d in ("value_binding","value_assignment","value_return","value_ignore"):
            block=children(node)[-1]
            if block.data!="typed_do_block":
                check_value_block(block)
        if d=="struct_definition":
            unique_names((name_tokens(c)[0] for c in children(node,"field_decl")),"struct field")
            if children(node,"empty_struct") and len([x for x in children(node)
                 if x.data in ("empty_struct","field_decl","invariant_clause")])!=1:
                error("pass is only the sole item of an empty structure",node)
        if d=="map_literal":
            check_literal_map_keys(node)
        if d=="record_literal":
            unique_names((name_tokens(x)[0] for x in children(node,"record_item")),"record field")
        if d=="structural_record_type":
            unique_names((name_tokens(x)[0] for x in children(node,"type_field")),"record field")
    return parsed_fields


def verify_tree(tree,parser,*,check_context=True,interpolations=None):
    if interpolations is None:
        interpolations={}
    # Nested interpolation uses the same parser, but a worklist rather than
    # recursive host calls. Related coordinates use the same frame chain.
    pending=[(tree,())]
    deferred=[]
    while pending:
        parsed,frames=pending.pop()
        local_constraints=[]
        try:
            fields=verify_local_tree(parsed,parser,interpolations,local_constraints)
        except (LarkError,SyntaxRuleError) as exc:
            for token,offset in reversed(frames):
                exc=translated_interpolation_error(token,offset,exc,"expression")
            raise exc
        deferred.extend((refs,frames) for refs in local_constraints)
        pending.extend((field,frames+((token,offset),))
                       for field,token,offset in reversed(fields))
    # A format token's nested fields may have required additional worklist
    # entries; compare only after all of them have validated ASTs.
    for refs,frames in deferred:
        try:
            check_unique_type_refs(refs,interpolations)
        except SyntaxRuleError as exc:
            for token,offset in reversed(frames):
                exc=translated_interpolation_error(token,offset,exc,"expression")
            raise exc
    if check_context:
        top=children(tree)
        modules=[]
        for i,n in enumerate(top):
            if n.data=="module_statement":
                modules.append(i)
        if len(modules)>1:
            conflicting("module must occur once, before other statements",top[modules[1]],top[modules[0]],
                        "previous module declaration")
        if modules and modules!=[0]:
            error("module must occur once, before other statements",top[modules[0]])
        for lifecycle in ("init_block","deinit_block"):
            blocks=children(tree,lifecycle)
            if len(blocks)>1:
                conflicting(f"duplicate {lifecycle}",blocks[1],blocks[0],"previous lifecycle block")
        check_file_entry(tree)
        # A file with an explicit entry has no synthetic script-return
        # boundary for declarative top-level initializers. A nested function
        # or lambda still establishes its own Result context.
        tree.meta.control_targets=check_context_rules(tree,propagation=not bool(file_entries(tree)),interpolations=interpolations)
        tree.meta.binding_scope=inspect_bindings(tree,interpolations,at)


BIDI_CONTROLS=frozenset({0x061C,0x200E,0x200F,*range(0x202A,0x202F),*range(0x2066,0x206A)})


def normalize_line_endings(source):
    """Physical line layout only; this does not validate source syntax."""
    return source.replace("\r\n","\n")


def normalize_source(source):
    if source.startswith("\ufeff"):
        at("source must be UTF-8 without BOM",1,1)
    source=normalize_line_endings(source)
    # A physical source line uses only LF. Preserve ordinary Unicode letters,
    # emoji, combining marks, explicit escapes and tabs inside literals/comments.
    for offset,ch in enumerate(source):
        cp=ord(ch)
        # These physical-source ranges are fixed, not a host-UCD query.
        control=(cp<0x20 or 0x7F<=cp<=0x9F) and cp not in {0x09,0x0A}
        if control or 0xD800<=cp<=0xDFFF or cp in {0x2028,0x2029,0xFEFF} or cp in BIDI_CONTROLS:
            line,column=coordinate(source,offset)
            at(f"disallowed physical source character U+{ord(ch):04X}; use an explicit escape in text data",line,column)
    return source


def parse_source(source,parser):
    source=normalize_source(source)
    # Leading indentation would otherwise be ignored by the lexer before its
    # first NEWLINE token. Blank/comment lines may be indented freely.
    for line,ln in enumerate(source.split("\n"),1):
        stripped=ln.lstrip(" ")
        if stripped and not stripped.startswith("#"):
            if stripped!=ln: at("first significant line must not be indented",line,len(ln)-len(stripped)+1)
            break
    if not source.endswith("\n"): source+="\n"
    tree=parse_with_diagnostics(source,parser,"start",file_prefix=True)
    interpolations={}
    verify_tree(tree,parser,interpolations=interpolations)
    # Keep parsed fields accessible for advisory linting. Meta is deliberately
    # outside Lark tree equality, so whitespace/source positions remain trivia.
    tree.meta.interpolations=interpolations
    return tree


def check_shape(tree, expected, absent):
    nodes={str(n.data) for n in tree.iter_subtrees()}
    if set(expected)-nodes or set(absent)&nodes:
        raise AssertionError(f"missing shapes: {set(expected)-nodes}; forbidden: {set(absent)&nodes}")


def extract_documentation_examples(text):
    """The syntax specification uses strict, balanced ~~~lang/text fences."""
    blocks=[]
    current=None
    opened=0
    content=[]
    for line_no,line in enumerate(text.splitlines(keepends=True),1):
        spelling=line.rstrip("\n")
        if spelling.startswith("~~~"):
            if current is None:
                if spelling not in {"~~~lang","~~~text"}:
                    raise AssertionError(f"unexpected specification fence at line {line_no}: {spelling!r}")
                current=spelling[3:]
                opened=line_no
                content=[]
            else:
                if spelling!="~~~":
                    raise AssertionError(f"unclosed {current} fence at line {opened}; invalid fence at {line_no}")
                if current=="lang":
                    blocks.append("".join(content))
                current=None
            continue
        if current is not None:
            content.append(line)
    if current is not None:
        raise AssertionError(f"unclosed {current} fence at line {opened}")
    return blocks


def documentation_examples():
    return extract_documentation_examples(DOC.read_text())


def check_documentation_fences():
    assert extract_documentation_examples("~~~lang\npass\n~~~\n~~~text\nignored\n~~~\n")==["pass\n"]
    malformed=["~~~lang\npass\n","~~~lang\npass\n~~~ text\n",
               "~~~lang\n~~~text\n~~~\n","~~~\n","~~~ lang\npass\n~~~\n"]
    for text in malformed:
        try:
            extract_documentation_examples(text)
        except AssertionError:
            continue
        raise AssertionError("malformed documentation fence accepted")
    return 1+len(malformed)


def check_reference_consistency():
    # Every requirement ID appears in the syntax-coverage matrix, including
    # ranges. This is an exhaustive inventory check, not a semantic proof.
    req=set(re.findall(r"^\| (R\d\d\.\d\d) \|",
                      (ROOT/"docs/requirements.md").read_text(),re.M))
    covered=set()
    for line in (ROOT/"docs/syntax-coverage.md").read_text().splitlines():
        if not line.startswith("| R"):
            continue
        cell=line.split("|")[1]
        for family,first,last in re.findall(r"R(\d\d)\.(\d\d)(?:–(\d\d))?",cell):
            for n in range(int(first),int(last or first)+1):
                covered.add(f"R{family}.{n:02d}")
    if req!=covered:
        raise AssertionError(f"coverage differs: missing {req-covered}, unknown {covered-req}")
    grammar_lines="\n".join(l for l in GRAMMAR.read_text().splitlines()
                           if not l.lstrip().startswith("//"))
    grammar_words=set(re.findall(r'"([a-z_]+)"',grammar_lines))
    if grammar_words!=RESERVED:
        raise AssertionError(f"keyword mismatch: {grammar_words^RESERVED}")
    words_text=re.search(r"## 18\. Зарезервированные слова.*?^~~~text\n(.*?)^~~~$",
                        DOC.read_text(),re.M|re.S)
    if not words_text or set(words_text[1].split())|{"_"}!=RESERVED:
        raise AssertionError("reserved words documentation differs from lexical set")
    return len(req),len(RESERVED)-1


def check_precedence(parser):
    # Structural checks, not only lexical membership of node types.
    unary=parser.parse("-2 ** 2",start="expr")
    u=next(unary.find_data("unary_expression"))
    assert children(u)[-1].data=="power"
    p=parser.parse("2 ** 3 ** 4",start="expr")
    power=children(p,"power")[0]
    assert children(power)[-1].data=="power"
    assert children(children(power)[-1])[-1].data=="power"
    a=next(parser.parse("a + b * c",start="expr").find_data("addition"))
    assert children(a)[-1].data=="multiplication"
    logical=parser.parse("not a in b and c or d",start="expr")
    assert logical.data=="logical_or" and children(logical)[0].data=="logical_and"
    assert children(children(logical)[0])[0].data=="logical_not"
    assert children(children(children(logical)[0])[0])[0].data=="comparison"
    conversion=next(parser.parse("x as T + y",start="expr").find_data("addition"))
    assert children(conversion)[0].data=="explicit_conversion"
    signed=next(parser.parse("-128 as Int[8]",start="expr").find_data("explicit_conversion"))
    assert children(signed)[0].data=="unary_expression"
    powered=next(parser.parse("2 ** 3 ** 4 as Float[64]",start="expr").find_data("explicit_conversion"))
    base=children(powered)[0]
    assert base.data=="power" and children(base,"power_op")
    assert children(base)[-1].data=="power" and children(children(base)[-1],"power_op")
    negated=next(parser.parse("-2 ** -3 as Int",start="expr").find_data("explicit_conversion"))
    neg=children(negated)[0]
    assert neg.data=="unary_expression" and children(neg)[-1].data=="power"
    assert children(children(neg)[-1])[-1].data=="unary_expression"
    pipe=parser.parse("x |> f(it, 1) |> g",start="expr")
    assert pipe.data=="pipeline" and len(children(pipe,"pipe_stage"))==2
    return 9


def check_tree_distinctions(parser):
    # These forms have different semantics even if they share the same grammar
    # production. Do not let token filtering erase the difference.
    pairs=[
        ("ignore do:\n    load()","do:\n    load()"),
        ("ignore do -> Result[Int, Error]:\n    load()","do -> Result[Int, Error]:\n    load()"),
        ("match value:\n    case Payload(val item):\n        pass","match value:\n    case Payload(val item, *_):\n        pass"),
        ("match value:\n    case Payload(val item, *_):\n        pass","match value:\n    case Payload(value = val item, *_):\n        pass"),
        ("match value:\n    case Payload(*_):\n        pass","match value:\n    case Payload(_):\n        pass"),
        ("match value:\n    case record(name = val name):\n        pass","match value:\n    case record(name = val name, *_):\n        pass"),
        ("match value:\n    case record(first = _, second = _):\n        pass","match value:\n    case record(second = _, first = _):\n        pass"),
        ("match value:\n    case record(name = val name):\n        pass","match value:\n    case Record(name = val name):\n        pass"),
        ("match values:\n    case [val first, *val rest]:\n        pass","match values:\n    case [val first, val rest]:\n        pass"),
        ("match values:\n    case [*_]:\n        pass","match values:\n    case [_]:\n        pass"),
        ("match values:\n    case [*val rest, _]:\n        pass","match values:\n    case [_, *val rest]:\n        pass"),
        ("val x = a + b","val x = a - b"),
        ("val x = a * b","val x = a / b"),
        ("val x = a < b","val x = a == b"),
        ("val x = a in b","val x = a not in b"),
        ("val x = a << b","val x = a >> b"),
        ("val x = a & b","val x = a | b"),
        ("val x = +a","val x = -a"),
        ("x += 1","x -= 1"),
        ("f(borrow x)","f(take x)"),
        ("public function f():\n    pass","private function f():\n    pass"),
        ("struct X:\n    var x: Int","struct X:\n    x: Int"),
        ("match a:\n    case true:\n        pass","match a:\n    case false:\n        pass"),
        ("match a:\n    case -1:\n        pass","match a:\n    case 1:\n        pass"),
        ("val x = a |> f","val x = a |> f?"),
        ("val x = a as Int","val x = a as UInt"),
        ("val x = a ** b","val x = a * b"),
        ("val f: (borrow Buffer) -> Int = reader","val f: (take Buffer) -> Int = reader"),
        ("val f: (inout Buffer) -> Unit = writer","val f: (Buffer) -> Unit = writer"),
        ("from math import (sin, cos)","from math import (sin, cos as cosine)"),
        ("from math import (sin, cos)","from math import (cos, sin)"),
        ("interface X extends (A, B):\n    function f()","interface X extends (A, C):\n    function f()"),
        ("count = do:\n    load()","count += do:\n    load()"),
        ("data[i()] += do:\n    load()","data[j()] += do:\n    load()"),
        ("val x = source |> f","val x = source |> take f"),
        ("val x = source |> f(borrow it, take other)","val x = source |> f(take it, borrow other)"),
        ("val x = source |> take f","val x = source |> inout f"),
        ("val x = source |> ((value) => f(config, value))","val x = source |> ((value) => f(value, config))"),
        ("val x = source |> ((pair) => f(pair[1], pair[0]))","val x = source |> ((pair) => f(pair[0], pair[1]))"),
        ("val x = source |> ((value) => f(value))?","val x = source |> ((value) => f(value)?)"),
        ("val x = source |> ((value) => f(value))","val x = source |> take ((value) => f(value))"),
    ]
    for a,b in pairs:
        assert parse_source(a,parser)!=parse_source(b,parser), f"tree collision: {a!r} and {b!r}"
    return len(pairs)


def read_source(path):
    data=path.read_bytes()
    try:
        return data.decode("utf-8")
    except UnicodeDecodeError as exc:
        # The prefix before the first decoding error is valid UTF-8.
        prefix=normalize_line_endings(data[:exc.start].decode("utf-8"))
        line,column=coordinate(prefix,len(prefix))
        at(f"invalid UTF-8 source at byte offset {exc.start}",line,column)


def check_external_file(path,parser,*,include_source=False):
    source=None
    try:
        source=read_source(path)
        tree=parse_source(source,parser)
        return (source,tree) if include_source else tree
    except (OSError,SyntaxRuleError,LarkError) as exc:
        # Reference diagnostics; user source errors should not produce Python
        # tracebacks. Internal validator defects still propagate.
        import sys
        sys.modules.setdefault("validate",sys.modules[__name__])
        from source_coordinates import render_diagnostic
        print(f"{path}: {render_diagnostic(source,exc)}",file=sys.stderr)
        raise SystemExit(1) from None


def main():
    ap=argparse.ArgumentParser()
    ap.add_argument("--audit", action="store_true", help="run the independent pain-oriented audit")
    ap.add_argument("--strict", action="store_true", help="fail on normative audit gaps, tree collisions or canonical naming regressions")
    ap.add_argument("--stress", action="store_true", help="run deterministic cross-context checks")
    ap.add_argument("--layout", action="store_true", help="run metamorphic layout and source-location tests")
    ap.add_argument("--unicode", action="store_true", help="run pinned Unicode profile and diagnostics checks")
    ap.add_argument("--types", action="store_true", help="run cross-context type syntax checks")
    ap.add_argument("--attributes", action="store_true", help="run attribute target and known contract checks")
    ap.add_argument("--coverage", action="store_true", help="check visible grammar node and retained terminal alternative coverage")
    ap.add_argument("--parser-audit", action="store_true", help="run independent deterministic parser and conflict audit")
    ap.add_argument("--ergonomics", action="store_true", help="compare local Result idiom structure")
    ap.add_argument("--control", action="store_true", help="check exact syntactic jump destinations")
    ap.add_argument("--patterns", action="store_true", help="check sequence/record/constructor pattern shapes and abstract projections")
    ap.add_argument("--scope", action="store_true", help="check lexical binder scopes and diagnostics")
    ap.add_argument("--diagnostics", action="store_true", help="check primary and related diagnostic coordinates")
    ap.add_argument("--format", action="store_true", help="check interpolated string lexing, fields and source positions")
    ap.add_argument("--assignments", action="store_true", help="check all assignment forms and abstract evaluation plans")
    ap.add_argument("--pipelines", action="store_true", help="check injected argument modes and call roles")
    ap.add_argument("--literals", action="store_true", help="check literal spellings, token spans and precise diagnostics")
    ap.add_argument("--composition", action="store_true", help="run seeded composition and single-edit differential tests")
    ap.add_argument("--format-identity", action="store_true", help="check structural equality and canonical f-field boundaries")
    ap.add_argument("--documentation", action="store_true", help="check source documentation attachment and formatting identity")
    ap.add_argument("--coordinates", action="store_true", help="check source coordinates and UTF-8/16/32 editor positions")
    ap.add_argument("--repl-audit", action="store_true", help="check line-oriented REPL completeness against valid source prefixes")
    ap.add_argument("--repl-status", action="store_true", help="classify explicit files as complete/incomplete/invalid REPL submissions (JSON)")
    ap.add_argument("--lint-names", action="store_true", help="report canonical name warnings without rejecting valid syntax")
    ap.add_argument("--scope-map", action="store_true", help="print lexical declaration groups, sites, scopes and references for explicit files (JSON)")
    ap.add_argument("--doc-map", action="store_true", help="print source documentation attachments for explicit files (JSON)")
    ap.add_argument("--show-shadowing", action="store_true", help="include informational lexical shadowing relationships with --lint-names")
    ap.add_argument("--engine", choices=["earley","deterministic"], default="earley", help="research parser for external-file syntax checks")
    ap.add_argument("file",nargs="*",type=Path,help="optional files to check instead of corpus")
    args=ap.parse_args()
    file_report_modes=(args.repl_status,args.doc_map,args.scope_map)
    if sum(file_report_modes)>1 or any(file_report_modes) and (not args.file or args.lint_names):
        ap.error("--repl-status, --doc-map and --scope-map are exclusive file reports; require explicit files, without --lint-names")
    if args.show_shadowing and not args.lint_names:
        ap.error("--show-shadowing requires --lint-names")
    if args.strict and not args.audit:
        ap.error("--strict requires --audit")
    suite_flags=(args.audit,args.stress,args.layout,args.unicode,args.types,args.attributes,args.coverage,args.parser_audit,args.ergonomics,args.control,args.scope,args.patterns,args.diagnostics,args.format,args.assignments,args.pipelines,args.literals,args.composition,args.format_identity,args.documentation,args.coordinates,args.repl_audit)
    suite_mode=any(suite_flags)
    if sum(suite_flags)>1 or suite_mode and (args.file or args.lint_names or any(file_report_modes)):
        ap.error("choose one audit mode without file arguments or --lint-names; use run-check.sh --all for the full suite")
    if args.engine=="deterministic":
        if suite_mode or not args.file:
            ap.error("--engine deterministic is for explicit files, with optional --lint-names, --doc-map, --scope-map or --repl-status")
        import sys
        sys.modules.setdefault("validate",sys.modules[__name__])
        from deterministic import DeterministicParser
        p=DeterministicParser()
    else:
        p=make_parser()
    if suite_mode:
        import sys
        sys.modules.setdefault("validate", sys.modules[__name__])
        if args.repl_audit:
            from repl_audit import run
            run(p)
        elif args.coordinates:
            from coordinate_audit import run
            run(p)
        elif args.documentation:
            from documentation_audit import run
            run(p)
        elif args.format_identity:
            from format_identity_audit import run
            run(p)
        elif args.composition:
            from composition_audit import run
            run(p)
        elif args.literals:
            from literal_audit import run
            run(p)
        elif args.pipelines:
            from pipeline_audit import run
            run(p)
        elif args.assignments:
            from assignment_audit import run
            run(p)
        elif args.format:
            from format_audit import run
            run(p)
        elif args.diagnostics:
            from diagnostic_audit import run
            run(p)
        elif args.patterns:
            from pattern_audit import run
            run(p)
        elif args.scope:
            from scope_audit import run
            run(p)
        elif args.control:
            from control_audit import run
            run(p)
        elif args.ergonomics:
            from ergonomics_audit import run
            run(p)
        elif args.parser_audit:
            from parser_audit import run
            run(p)
        elif args.coverage:
            from coverage_audit import run
            run(p)
        elif args.attributes:
            from attribute_audit import run
            run(p)
        elif args.types:
            from type_audit import run
            run(p)
        elif args.unicode:
            from unicode_audit import run
            run(p)
        elif args.layout:
            from layout_audit import run
            run(p)
        elif args.stress:
            from stress import run
            run(p)
        else:
            from audit import run
            run(p,strict=args.strict)
        return
    if args.repl_status:
        import sys
        sys.modules.setdefault("validate",sys.modules[__name__])
        from repl_status import PrefixParser, classify
        prefix=PrefixParser(args.engine)
        submissions=[]
        for file in args.file:
            try:
                status=classify(read_source(file),p,prefix)
            except SyntaxRuleError as exc:
                status=dict(state="invalid",reason="physical_source",diagnostic=str(exc))
            submissions.append(dict(source=str(file),**status))
        print(json.dumps(submissions,ensure_ascii=False,indent=2))
        return
    if args.scope_map:
        reports=[]
        for file in args.file:
            parsed=check_external_file(file,p)
            reports.append(dict(source=str(file),**parsed.meta.binding_scope))
        print(json.dumps(reports,ensure_ascii=False,indent=2))
        return
    if args.doc_map:
        from documentation import documentation_map
        documents=[]
        for file in args.file:
            source,parsed=check_external_file(file,p,include_source=True)
            documents.append(dict(source=str(file),blocks=documentation_map(source,parsed)))
        print(json.dumps(documents,ensure_ascii=False,indent=2))
        return
    if args.lint_names:
        from naming import naming_audit
        files=args.file or sorted((ROOT/"examples").glob("*.lsyn"))
        report=naming_audit([(str(f),check_external_file(f,p)) for f in files],
                            include_shadowing=args.show_shadowing)
        for finding in report["exceptions"]:
            print(f'{finding["source"]}:{finding["line"]}:{finding["column"]}: '
                  f'{finding["name"]}: expected {finding["expected"]} for {finding["category"]}')
        for finding in report["deferred"]:
            print(f'{finding["source"]}:{finding["line"]}: {finding["name"]}: {finding["reason"]}')
        for finding in report["unicode_warnings"]:
            location=f'{finding["source"]}:{finding["line"]}:{finding["column"]}'
            if finding["kind"]=="mixed_scripts":
                print(f'{location}: {finding["name"]}: mixed scripts {", ".join(finding["scripts"])}')
            else:
                print(f'{location}: {finding["name"]}: visually similar spelling to {finding["other"]} '
                      f'at {finding["other_line"]}:{finding["other_column"]}')
        for finding in report["shadowing"]:
            print(f'{finding["source"]}:{finding["line"]}:{finding["column"]}: '
                  f'info: {finding["name"]}: shadows outer {finding["previous_kind"]} '
                  f'at {finding["previous_line"]}:{finding["previous_column"]}')
        print(f'Naming warnings: {len(report["exceptions"])}; Unicode warnings: ' 
              f'{len(report["unicode_warnings"])}; semantic questions: {len(report["deferred"])}')
        if args.show_shadowing:
            print(f'Shadowing relationships (information): {len(report["shadowing"])}')
        return
    if args.file:
        for f in args.file:
            check_external_file(f,p)
            print(f"OK {f}")
        return
    coverage,keywords=check_reference_consistency()
    precedence=check_precedence(p)
    distinctions=check_tree_distinctions(p)
    fence_checks=check_documentation_fences()
    code=documentation_examples()
    assert code, "no examples in docs/syntax.md"
    for i,c in enumerate(code,1):
        try:parse_source(c,p)
        except Exception as exc:
            raise AssertionError(f"documentation block {i}: {c.splitlines()[0]}\n{exc}") from exc
    example_files=sorted((ROOT/"examples").glob("*.lsyn"))
    assert example_files, "no example source programs"
    for example in example_files:
        parse_source(read_source(example),p)
    fixtures=json.loads((HERE/"cases.json").read_text())
    for c in fixtures["valid"]:
        try:
            t=parse_source(c["source"],p)
            check_shape(t,c.get("nodes",[]),c.get("absent",[]))
        except (LarkError,SyntaxRuleError,AssertionError) as exc:
            raise AssertionError(f"{c['id']}: {exc}") from exc
    rejected=[]
    for c in fixtures["invalid"]:
        try:
            parse_source(c["source"],p)
        except (LarkError,SyntaxRuleError) as exc:
            if "ambiguous grammar" in str(exc):
                raise AssertionError(f"{c['id']}: parser ambiguity instead of expected error") from exc
            if c.get("message") and c["message"] not in str(exc):
                raise AssertionError(f"{c['id']}: unexpected diagnostic {exc}") from exc
            rejected.append(c["id"])
        else:
            raise AssertionError(f"invalid case accepted: {c['id']}")
    report={"grammar":"surface-1.0","parser":"Earley + explicit ambiguity detection + exact layout",
        "documentation_blocks":len(code),"example_programs":[str(f.relative_to(ROOT)) for f in example_files],"additional_positive":len(fixtures["valid"]),
        "negative_rejected":len(rejected),"negative_ids":rejected,
        "precedence_checks":precedence,"tree_distinctions":distinctions,"documentation_fence_checks":fence_checks,"requirements_covered":coverage,"reserved_words":keywords,
        "reference_unicode_data":UNICODE_VERSION,
        "normalization_backend_version":NORMALIZATION_VERSION,
        "limitations":["finite corpus; not a proof of whole-grammar unambiguity",
          "no semantics/type checking, ownership, effects, runtime, LLVM or formatter implementation"]}
    (HERE/"validation.json").write_text(json.dumps(report,ensure_ascii=False,indent=2)+"\n")
    print(f"OK: {len(code)} documentation blocks, {len(example_files)} example programs, {len(fixtures['valid'])} additional positive cases, {len(rejected)} rejected negatives; no ambiguity in positive corpus; {precedence} precedence checks, {distinctions} tree distinctions, {coverage} requirement IDs, {keywords} reserved words matched.")

if __name__=="__main__":
    main()
