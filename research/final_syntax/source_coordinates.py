"""Coordinate adapter for a decoded UTF-8 source snapshot.

Parser locations are 1-based Unicode scalar coordinates after CRLF
normalization. Original byte offsets and LSP line/column encodings are
separate. Even a decoded UTF-8 snapshot with a forbidden physical source
scalar has representable coordinates; mapping does not accept it as code.
This is not an LSP server or a terminal display-width mapper.
"""
from bisect import bisect_right
from dataclasses import dataclass, replace

from validate import normalize_line_endings, SyntaxRuleError


ENCODINGS=("utf-8","utf-16","utf-32")


@dataclass(frozen=True)
class Position:
    line: int                  # zero-based physical line
    scalar: int                # zero-based scalar column
    utf8: int                  # bytes within the line
    utf16: int                 # UTF-16 code units within the line
    normalized_offset: int     # scalar offset after CRLF normalization
    original_byte_offset: int  # in the original UTF-8 byte stream
    virtual_eof: bool=False    # parser's synthetic final LF is not source data

    def lsp(self,encoding="utf-16"):
        if encoding not in ENCODINGS:
            raise ValueError("unsupported LSP position encoding")
        return {"line":self.line,"character":{"utf-8":self.utf8,"utf-16":self.utf16,
                                              "utf-32":self.scalar}[encoding]}

    def as_dict(self):
        return dict(line=self.line,scalar=self.scalar,utf8=self.utf8,utf16=self.utf16,
                    normalized_offset=self.normalized_offset,
                    original_byte_offset=self.original_byte_offset,virtual_eof=self.virtual_eof)


class SourceMap:
    def __init__(self,source):
        # Coordinate construction must not repeat physical-source validation:
        # it has to represent precisely the first forbidden scalar too.
        # Only CRLF is normalized; BOM, lone CR and prohibited but valid
        # UTF-8 Unicode scalars retain their original byte positions.
        # Encoding the raw lines strictly below still rejects host surrogates.
        self.normalized=normalize_line_endings(source)
        self.lines=self.normalized.split("\n")
        raw_lines=source.split("\n")
        self.raw_starts=[]
        self.normalized_starts=[]
        raw_offset=normalized_offset=0
        for index,(raw,line) in enumerate(zip(raw_lines,self.lines)):
            self.raw_starts.append(raw_offset)
            self.normalized_starts.append(normalized_offset)
            newline=index<len(self.lines)-1
            raw_offset+=len(raw.encode("utf-8"))+int(newline)
            normalized_offset+=len(line)+int(newline)
        self.byte_length=raw_offset
        assert len(raw_lines)==len(self.lines) and normalized_offset==len(self.normalized)

    def scalar_position(self,line,column):
        """Zero-based line and scalar column, including EOL boundaries."""
        if not 0<=line<len(self.lines):
            raise ValueError("line outside source")
        text=self.lines[line]
        if not 0<=column<=len(text):
            raise ValueError("scalar column outside source line")
        prefix=text[:column]
        utf8=len(prefix.encode("utf-8"))
        utf16=len(prefix.encode("utf-16-le"))//2
        return Position(line,column,utf8,utf16,
                        self.normalized_starts[line]+column,
                        self.raw_starts[line]+utf8)

    def parser_position(self,line,column):
        """Convert 1-based parser coordinates, including its synthetic LF."""
        if (line,column)==(len(self.lines)+1,1) and not self.normalized.endswith("\n"):
            # The parser appends a LF when the input has none. This is not a
            # real line in the editor; locate it at actual EOF instead.
            return replace(self.scalar_position(len(self.lines)-1,len(self.lines[-1])),
                           virtual_eof=True)
        return self.scalar_position(line-1,column-1)

    def from_normalized_offset(self,offset):
        if not 0<=offset<=len(self.normalized):
            raise ValueError("normalized offset outside source")
        line=bisect_right(self.normalized_starts,offset)-1
        return self.scalar_position(line,offset-self.normalized_starts[line])

    def from_lsp(self,line,character,encoding="utf-16",*,clamp_end=False):
        """Reverse an LSP coordinate; never split a UTF-8/UTF-16 scalar.

        The internal default is strict. A transport implementing LSP's
        out-of-range character convention can explicitly clamp to EOL.
        """
        if encoding not in ENCODINGS:
            raise ValueError("unsupported LSP position encoding")
        if not 0<=line<len(self.lines) or character<0:
            raise ValueError("LSP position outside source")
        text=self.lines[line]
        if encoding=="utf-32":
            return self.scalar_position(line,min(character,len(text)) if clamp_end else character)
        units=0
        for index,ch in enumerate(text):
            if units==character:
                return self.scalar_position(line,index)
            units+=(len(ch.encode("utf-8")) if encoding=="utf-8" else (2 if ord(ch)>0xffff else 1))
            if units>character:
                raise ValueError("LSP position splits a Unicode scalar")
        if units==character or clamp_end and units<character:
            return self.scalar_position(line,len(text))
        raise ValueError("LSP character outside source line")

    def from_original_byte(self,offset):
        if not 0<=offset<=self.byte_length:
            raise ValueError("byte offset outside source")
        line=bisect_right(self.raw_starts,offset)-1
        # An offset in the middle of CRLF or a scalar is not representable as
        # a source position. Both ends of the complete line ending are valid.
        return self.from_lsp(line,offset-self.raw_starts[line],"utf-8")


def token_span(mapping,token,base_line=1,base_column=1):
    """Half-open source span for a retained token, also inside a parsed f-field."""
    def absolute(line,column):
        return mapping.parser_position(base_line+line-1,
                     base_column+column-1 if line==1 else column)
    start=absolute(token.line,token.column)
    end=absolute(token.end_line,token.end_column)
    if end.original_byte_offset<start.original_byte_offset:
        raise ValueError("inverted token span")
    return start,end


def diagnostic_points(mapping,error,encoding="utf-16"):
    """Map primary/related diagnostic points; do not invent highlight ranges."""
    def point(line,column):
        pos=mapping.parser_position(line,column)
        return dict(parser_line=line,parser_column=column,
                    editor=pos.lsp(encoding),**pos.as_dict())
    if error.line is None or error.column is None:
        raise ValueError("diagnostic has no source position")
    data=dict(message=error.message,encoding=encoding,primary=point(error.line,error.column),
              related=[dict(label=label,**point(line,column)) for label,line,column in error.related])
    if error.grammar is not None:
        data["grammar"]=error.grammar
    return data


def render_diagnostic(source,error):
    """Plain-text source coordinates; never display a non-existent EOF line."""
    if not isinstance(error,SyntaxRuleError) or source is None or error.line is None or error.column is None:
        return str(error)
    try:
        mapping=SourceMap(source)
    except UnicodeEncodeError:
        # A host string containing isolated surrogates is not a decoded
        # UTF-8 source snapshot. Do not invent bytes for it.
        return str(error)
    def physical(line,column):
        point=mapping.parser_position(line,column)
        return f"{point.line+1}:{point.scalar+1}"
    related="".join(f"; {label} at {physical(line,column)}" for label,line,column in error.related)
    return f"{physical(error.line,error.column)}: {error.message}{related}"
