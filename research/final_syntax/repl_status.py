"""Structural completeness of line-oriented REPL submissions.

Always attempt ordinary validation first. A continuation probe uses the same
grammar/lexer/layout, but does not finalize open delimiters, indentation, or
an unfinished triple literal at EOF. It never executes a partial tree.
"""
from lark import Lark
from lark.exceptions import LarkError, UnexpectedEOF, UnexpectedToken

from deterministic import ClassifyingLayout, derived_grammar
from source_coordinates import render_diagnostic
from validate import (ExactLayout, LiteralAwareLexer, GRAMMAR, SyntaxRuleError,
                      normalize_source, parse_source)


class PrefixLexer(LiteralAwareLexer):
    prefix_mode=True


class ObserveSealedUnits:
    """Record source boundaries from the ordinary logical layout tokens.

    The newest top-level unit is not sealed while it can still grow.
    An elif/else belongs to the current unit; attribute lines belong to
    the following declaration. No raw-line guessing across literals or
    open delimiters, and no parser re-run per preceding line.
    """
    def process(self,stream):
        self.sealed_end=0
        self.consumed_end=0
        tokens=super().process(stream)
        def observed():
            depth=0
            head=True
            have_unit=False
            attributes=False
            for token in tokens:
                pos=getattr(token,"end_pos",None)
                if pos is not None:
                    self.consumed_end=max(self.consumed_end,pos)
                if token.type==self.NL_type:
                    head=True
                elif token.type==self.INDENT_type:
                    depth+=1
                elif token.type==self.DEDENT_type:
                    depth-=1
                elif head:
                    if depth==0:
                        word=str(token)
                        if not attributes and word not in {"elif","else"}:
                            if have_unit:
                                self.sealed_end=token.start_pos
                            have_unit=True
                        attributes=word=="@"
                    head=False
                yield token
        return observed()


class PrefixLayout(ObserveSealedUnits,ExactLayout):
    prefix_mode=True


class PrefixClassifyingLayout(ObserveSealedUnits,ClassifyingLayout):
    prefix_mode=True


class PrefixParser:
    def __init__(self,engine="earley"):
        self.layout=PrefixLayout() if engine=="earley" else PrefixClassifyingLayout()
        options=dict(lexer=PrefixLexer,postlex=self.layout,start=["start"],
                     propagate_positions=True)
        if engine=="earley":
            self.parser=Lark(GRAMMAR.read_text(),parser="earley",ambiguity="explicit",**options)
        elif engine=="deterministic":
            self.parser=Lark(derived_grammar(),parser="lalr",**options)
        else:
            raise ValueError("unknown REPL prefix parser")

    def parse(self,text):
        self.layout.source_length=len(text)
        # Do not retain an observation from an earlier submission if a
        # lexer/parser failure occurs before the postlex stream is used.
        self.layout.sealed_end=0
        self.layout.consumed_end=0
        return self.parser.parse(text,start="start")


def classify(source,parser,prefix_parser):
    """Return complete/incomplete/invalid and the ordinary diagnostic.

    A line submission has a final logical LF. A valid completed source is
    'complete' even if the user could append another statement or else;
    the UI may collect more lines until explicit submission. An incomplete
    state is structural, not a guarantee that later HIR/context checks pass.
    """
    grammar=None
    def status(state,reason):
        report=dict(state=state,reason=reason,diagnostic=diagnostic)
        if grammar is not None:
            report["grammar"]=grammar
        return report

    try:
        parse_source(source,parser)
        return dict(state="complete",reason=None,diagnostic=None)
    except (SyntaxRuleError,LarkError) as exc:
        diagnostic=render_diagnostic(source,exc)
        grammar=getattr(exc,"grammar",None)
        continuation=getattr(exc,"continuation",None)
        if isinstance(exc,SyntaxRuleError) and continuation is None:
            return status("invalid","context_or_lexical")
    try:
        text=normalize_source(source)
        if not text.endswith("\n"):
            text+="\n"
    except SyntaxRuleError:
        return status("invalid","physical_source")

    def sealed_error(end):
        nonlocal diagnostic,grammar
        if not end:
            return None
        try:
            parse_source(text[:end],parser)
        except SyntaxRuleError as exc:
            # A definite context/lexical error in a closed unit cannot
            # be repaired by appending another unit. A value-if or
            # contract-only body also cannot be extended across the
            # observed boundary. Be conservative for other continuations.
            kind=(exc.continuation or {}).get("kind")
            if kind is None or kind in {"value_else","function_body"}:
                diagnostic=render_diagnostic(source,exc)
                grammar=exc.grammar
                return status("invalid","sealed_prefix")
        except LarkError:
            # The structural probe remains the authority for grammar
            # prefix acceptance. Do not invent a completed subtree.
            pass
        return None

    def incomplete(reason,*,complete_prefix=False):
        layout=prefix_parser.layout
        end=layout.consumed_end if complete_prefix else layout.sealed_end
        return sealed_error(end) or status("incomplete",reason)

    reason=continuation["kind"] if continuation else "grammar_prefix"
    if reason in {"value_else","function_body"}:
        # A missing else or function body can be appended only at
        # the tail. Later statements cannot be silently re-associated.
        tail=text[continuation["end_pos"]:]
        if all(not line.strip(" ") or line.lstrip(" ").startswith("#") for line in tail.split("\n")):
            try:
                prefix_parser.parse(text)
            except (SyntaxRuleError,LarkError):
                pass
            return incomplete(reason)
        return status("invalid",reason+"_not_tail")

    try:
        prefix_parser.parse(text)
    except UnexpectedEOF:
        return incomplete(reason)
    except UnexpectedToken as exc:
        if exc.token.type in {"$END","<EOF>"}:
            return incomplete(reason)
    except (SyntaxRuleError,LarkError):
        pass
    else:
        # A suppressed unfinished triple literal may follow a complete
        # statement list. Its ordinary scanner diagnostic still requires
        # a closing delimiter before the submission can be validated.
        if reason=="literal":
            return incomplete(reason,complete_prefix=True)
    return status("invalid","not_a_grammar_prefix")
