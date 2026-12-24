"""Deterministic numeric/quoted literal boundaries, with precise errors.

Numbers stay as source spellings: no host integer/float conversion, rounding,
or fixed-width limit. Escape recognition is shared with the decoder; ordinary unclosed literals retain boundary diagnostics.
"""
from __future__ import annotations
import re


class LiteralScanError(ValueError):
    def __init__(self,message,offset,*,reason=None,opening=None,incomplete=False,related=()):
        super().__init__(message)
        self.message=message
        self.offset=offset
        self.reason=reason
        self.opening=opening
        self.incomplete=incomplete
        self.related=tuple(related)


DECIMAL=frozenset("0123456789")
BASES={
    "x":(16,frozenset("0123456789abcdefABCDEF"),"hexadecimal"),
    "o":(8,frozenset("01234567"),"octal"),
    "b":(2,frozenset("01"),"binary"),
}
ESCAPE_VALUES={"\\":"\\",'"':'"',"'":"'", "n":"\n","r":"\r","t":"\t","0":"\0"}
_HEX_ESCAPE=re.compile(r"[0-9a-fA-F]{2}")
_UNICODE_ESCAPE=re.compile(r"\{([0-9a-fA-F]{1,6})\}")


def at_char(text,index):
    return text[index] if index<len(text) else ""


def scan_escape(text,start,*,bytes_only=False):
    """One escape spelling and value, with offsets in this input string.

    The format boundary recognizer and the literal decoder use exactly
    this rule. Only bounded 2/6-digit scalar conversions occur here.
    """
    assert text[start]=="\\"
    ch=at_char(text,start+1)
    i=start+2
    def fail(message,offset=start,*,related=()):
        raise LiteralScanError(message,offset,reason="escape",related=related)
    if not ch:
        fail("unfinished escape")
    if ch in ESCAPE_VALUES:
        if ch=="0" and at_char(text,i) in DECIMAL:
            fail(r"\0 escape cannot be followed by an ASCII decimal digit; use \x00 before literal digits; octal escapes are not supported",
                 i,related=(("zero escape starts here",start),))
        return i,ESCAPE_VALUES[ch]
    if ch=="x":
        match=_HEX_ESCAPE.match(text,i)
        if match is None:
            fail("expected two hex digits after x escape")
        return match.end(),chr(int(match[0],16))
    if ch=="u":
        if bytes_only:
            fail("Unicode escapes are not byte literals")
        match=_UNICODE_ESCAPE.match(text,i)
        if match is None:
            fail("expected u{1–6 hex digits}")
        value=int(match[1],16)
        if value>0x10FFFF or 0xD800<=value<=0xDFFF:
            fail("escape is not a Unicode scalar")
        return match.end(),chr(value)
    if ch in "\r\n":
        fail(r"backslash before physical newline is not a line continuation; use a literal newline in triple text or \n")
    fail("unknown escape "+(ch if ch.isprintable() else repr(ch)))


def name_start(ch):
    return bool(ch) and (ch=="_" or "a"<=ch<="z" or "A"<=ch<="Z" or ord(ch)>127)


def digit_sequence(text,i,alphabet,label):
    ch=at_char(text,i)
    if ch not in alphabet:
        if ch=="_":
            raise LiteralScanError("numeric literal digit separator _ must be between two valid digits",i)
        raise LiteralScanError(f"expected {label} digit in numeric literal",i)
    i+=1
    while i<len(text):
        ch=text[i]
        if ch in alphabet:
            i+=1
        elif ch=="_":
            if at_char(text,i+1) not in alphabet:
                raise LiteralScanError("numeric literal digit separator _ must be between two valid digits",i)
            i+=2
        else:
            break
    return i


def scan_number(text,start):
    """Return exclusive end and INT/FLOAT; signs are separate operators."""
    assert text[start] in DECIMAL
    next_char=at_char(text,start+1)
    if text[start]=="0" and next_char.lower() in BASES:
        base,alphabet,label=BASES[next_char.lower()]
        i=digit_sequence(text,start+2,alphabet,label)
        ch=at_char(text,i)
        if ch in DECIMAL or name_start(ch):
            # A letter might be a following name, but cannot be adjacent.
            raise LiteralScanError(f"invalid digit or suffix of base-{base} numeric literal; separate a following word",i)
        if ch=="." and at_char(text,i+1) in DECIMAL:
            raise LiteralScanError("non-decimal numeric literal cannot contain a decimal point",i)
        return i,"INT"

    if text[start]=="0" and (next_char in DECIMAL
            or next_char=="_" and at_char(text,start+2) in DECIMAL):
        raise LiteralScanError("decimal numeric literal cannot have a leading zero",start+1)
    i=digit_sequence(text,start,DECIMAL,"decimal")
    kind="INT"
    if at_char(text,i)=="." and at_char(text,i+1) in DECIMAL:
        kind="FLOAT"
        i=digit_sequence(text,i+1,DECIMAL,"fractional decimal")
    if at_char(text,i) in {"e","E"}:
        kind="FLOAT"
        i+=1
        if at_char(text,i) in {"+","-"}:
            i+=1
        i=digit_sequence(text,i,DECIMAL,"exponent decimal")
    ch=at_char(text,i)
    if name_start(ch):
        raise LiteralScanError("numeric literal and following word require a separator",i)
    if ch==".":
        if at_char(text,i+1) in DECIMAL:
            raise LiteralScanError("unexpected extra decimal point in numeric literal",i)
        # Leave a syntactically possible bare numeric member to the existing
        # grouping diagnostic (1.foo(), 1 .foo(), 1.e+3).
        after=i+1
        while at_char(text,after)==" ":
            after+=1
        if not name_start(at_char(text,after)):
            raise LiteralScanError("decimal fraction requires digits on both sides of the point",i)
    return i,kind


def scan_numeric_candidate(text,start):
    """Shared start/boundary rule for ordinary tokens and f-field lexing."""
    ch=at_char(text,start)
    if ch in DECIMAL:
        return scan_number(text,start)
    if ch=="." and at_char(text,start+1) in DECIMAL:
        raise LiteralScanError("decimal fraction requires digits on both sides of the point",start)
    return None


def quote_at(text,i,*,allow_triple=True):
    return '"""' if allow_triple and text.startswith('"""',i) else text[i]


def scan_ordinary_literal(text,start,*,single_line_only=False):
    """Return a closed token boundary; do not materialize its payload."""
    prefix=text[start] if text.startswith(('r"','b"'),start) else ""
    opening=start+bool(prefix)
    ch=text[opening]
    if prefix=="b" and text.startswith('"""',opening):
        raise LiteralScanError("Bytes literal does not support triple quotes",opening+2)
    quote=quote_at(text,opening,allow_triple=prefix!="b")
    kind=({"r":"RAW_STRING","b":"BYTE_STRING"}.get(prefix)
          or ("CHAR" if ch=="'" else "TEXT_STRING"))
    label={"CHAR":"Char","TEXT_STRING":"Text","RAW_STRING":"raw Text","BYTE_STRING":"Bytes"}[kind]
    multiline=len(quote)==3 and not single_line_only
    i=opening+len(quote)
    first_content_error=None
    while i<len(text):
        if text.startswith(quote,i):
            if first_content_error is not None:
                raise first_content_error
            return i+len(quote),kind
        current=text[i]
        if current in "\r\n" and not multiline:
            raise LiteralScanError(f"{label} literal must close before a physical newline",i,
                                   reason="newline",opening=opening)
        if current=="\\" and prefix!="r":
            if i+1>=len(text):
                break
            if text[i+1] in "\r\n" and not multiline:
                raise LiteralScanError(f"{label} literal must close before a physical newline",i+1,
                                       reason="newline",opening=opening)
            try:
                i,_=scan_escape(text,i,bytes_only=kind=="BYTE_STRING")
            except LiteralScanError as exc:
                # A plain open triple literal still needs a closing quote
                # before ordinary content validation. Remember the first
                # escape error, then locate its actual token boundary.
                if first_content_error is None:
                    first_content_error=exc
                i+=2
        else:
            if kind=="BYTE_STRING" and ord(current)>127 and first_content_error is None:
                first_content_error=LiteralScanError("non-scalar or non-ASCII byte literal",i,reason="content")
            i+=1
    raise LiteralScanError(f"unterminated {label} literal",opening,reason="unterminated",
                           incomplete=len(quote)==3 and not single_line_only)
