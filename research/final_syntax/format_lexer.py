"""Lexically locate f-literals with a nonrecursive text/field mode stack.

This is the lexical boundary recognizer, not a second expression grammar.
Field substrings are parsed by the language's ordinary expression parser.
"""
from dataclasses import dataclass, field
import re
from literal_lexer import LiteralScanError, quote_at, scan_ordinary_literal, scan_escape, scan_numeric_candidate
from unicode_profile import identifier_spelling_error


class FormatScanError(ValueError):
    def __init__(self, message, offset, *, incomplete=False, related=()):
        super().__init__(message)
        self.message=message
        self.offset=offset
        self.incomplete=incomplete
        self.related=tuple(related)


# Same broad candidate as NAME in grammar.lark, validated against the pinned
# Unicode repertoire later. Consume a whole identifier before looking for
# r", b" or f" prefixes again.
_NAME=re.compile(r"(?:[A-Za-z_]|[^\x00-\x7f])(?:[A-Za-z0-9_]|[^\x00-\x7f])*")
_OPEN={"(":")","[":"]","{":"}"}


@dataclass
class _Text:
    start: int
    quote: str


@dataclass
class _Field:
    start: int
    owner_quote: str
    brackets: list = field(default_factory=list)


def fail(message,offset,*,incomplete=False,related=()):
    raise FormatScanError(message,offset,incomplete=incomplete,related=related)


def unclosed_field(owner,boundary,label):
    related=[(label,boundary)]
    if owner.brackets:
        _,opening,_=owner.brackets[-1]
        related.append(("unclosed inner delimiter",opening))
    fail("unclosed f-string field",owner.start,related=related)


def scan_quoted(text,start,prefix,owner):
    """Share ordinary literal boundaries, retaining f-field recovery context."""
    quote=quote_at(text,start,allow_triple=prefix!="b")
    try:
        end,_=scan_ordinary_literal(text,start-1 if prefix else start,single_line_only=True)
        return end
    except LiteralScanError as exc:
        # A missing } makes the apparent outer closing quote look like an
        # opening inner quote. Keep the useful field-start diagnostic.
        if quote==owner.owner_quote and (
            exc.reason=="unterminated"
            or exc.reason=="newline" and exc.offset==start+len(quote)
        ):
            unclosed_field(owner,start,"quote encountered here")
        related=exc.related+(("opening quote",exc.opening),) if exc.opening is not None else exc.related
        if exc.reason=="newline":
            fail("multi-line f-string field",exc.offset,
                 related=(("field opened here",owner.start),)+related)
        fail(exc.message,exc.offset,related=related)


def escape_end(text,i,quote,format_start):
    """Validate the shared escape and skip its braces as literal data."""
    if i+1>=len(text):
        fail("unfinished format string escape",i)
    if text[i+1] in "\r\n":
        if len(quote)==1:
            fail("single-line format string contains a physical newline",i+1,
                 related=(("format string opened here",format_start),))
    try:
        end,_=scan_escape(text,i)
        return end
    except LiteralScanError as exc:
        hint="; use {{ or }} for a literal brace in formatted text" if text[i+1] in "{}" else ""
        fail(exc.message+hint,exc.offset,related=exc.related)


def scan_format(text,start=0):
    """Return (exclusive token end, direct field brace spans).

    Each nested interpolated literal pushes text mode, each replacement field
    pushes expression mode and its own delimiter stack. No host recursion and
    no regex approximation of nested quotes. Physical newlines/comments in
    fields are intentionally excluded by the current language design.
    """
    assert text.startswith('f"',start)
    quote=quote_at(text,start+1)
    modes=[_Text(start,quote)]
    i=start+1+len(quote)
    field_depth=0
    fields=[]
    while i<len(text):
        mode=modes[-1]
        ch=text[i]
        if field_depth and ch in "\r\n":
            if isinstance(mode,_Field) and i+1==len(text):
                unclosed_field(mode,i,"physical line ends here")
            owner=next(frame for frame in reversed(modes) if isinstance(frame,_Field))
            fail("f-string field must be a single expression, no comments",i,
                 related=(("field opened here",owner.start),))
        if isinstance(mode,_Text):
            if text.startswith(mode.quote,i):
                i+=len(mode.quote)
                modes.pop()
                if not modes:
                    return i,fields
                continue
            if ch in "\r\n" and len(mode.quote)==1:
                fail("single-line format string contains a physical newline",i,
                     related=(("format string opened here",mode.start),))
            if ch=="\\":
                if field_depth and i+1<len(text) and text[i+1] in "\r\n":
                    owner=next(frame for frame in reversed(modes) if isinstance(frame,_Field))
                    fail("multi-line f-string field",i+1,related=(("field opened here",owner.start),))
                i=escape_end(text,i,mode.quote,mode.start)
                continue
            if text.startswith("{{",i) or text.startswith("}}",i):
                i+=2
                continue
            if ch=="{":
                modes.append(_Field(i,mode.quote))
                field_depth+=1
                i+=1
                continue
            if ch=="}":
                fail("single closing brace in format string; use }} for a literal brace",i)
            i+=1
            continue

        # Expression mode. Quotes start new literals, not the surrounding
        # format string's closing delimiter.
        if ch=="#":
            fail("f-string field must be a single expression, no comments",i,
                 related=(("field opened here",mode.start),))
        if text.startswith('f"',i):
            quote=quote_at(text,i+1)
            modes.append(_Text(i,quote))
            i+=1+len(quote)
            continue
        if text.startswith(('r"','b"'),i):
            i=scan_quoted(text,i+1,ch,mode)
            continue
        if ch in "\"'":
            i=scan_quoted(text,i,"",mode)
            continue
        # Use the same whole numeric candidate as the ordinary lexer.
        # A digit-by-digit scan could otherwise treat an invalid suffix
        # (e.g. 1f"...") as an inner literal opener, or lose the actual
        # numeric error behind a later conflicting field delimiter.
        try:
            numeric=scan_numeric_candidate(text,i)
        except LiteralScanError as exc:
            fail("invalid interpolation expression: "+exc.message,exc.offset,related=exc.related)
        if numeric is not None:
            i=numeric[0]
            continue
        name=_NAME.match(text,i)
        if name is not None:
            problem=identifier_spelling_error(name[0])
            if problem is not None:
                offset,message=problem
                fail("invalid interpolation expression: "+message,i+offset)
            i=name.end()
            continue
        if ch in _OPEN:
            # The grammar treats ::[ as one opening token. Retain its
            # start just like the ordinary layout validator.
            opening=i-2 if ch=="[" and i>=2 and text[i-2:i]=="::" else i
            mode.brackets.append((_OPEN[ch],opening,text[opening:i+1]))
        elif ch in ")]}":
            if mode.brackets:
                expected,opening,spelling=mode.brackets.pop()
                if ch!=expected:
                    fail(f"mismatched delimiter in f-string field; expected {expected} for {spelling}",i,
                         related=(("opening delimiter",opening),))
            elif ch=="}":
                if len(modes)==2:
                    fields.append((mode.start,i))
                modes.pop()
                field_depth-=1
            else:
                fail("unmatched delimiter in f-string field",i,related=(("field opened here",mode.start),))
        i+=1
    mode=modes[-1]
    if isinstance(mode,_Field):
        unclosed_field(mode,len(text),"end of input")
    fail("unterminated format string",mode.start,incomplete=len(modes)==1 and len(mode.quote)==3,
         related=(("end of input",len(text)),))
