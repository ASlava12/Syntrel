"""Translate parser-specific rejections into source-language diagnostics.

The expected set is a description of a parser state, not a proposed edit or
a proof that inserting any one token produces a valid program.
"""
from lark.exceptions import UnexpectedCharacters, UnexpectedEOF, UnexpectedToken

# Regex terminals and the deterministic parser's virtual categories.
# String terminals are obtained from the parser's own terminal catalogue.
LABELS={
    "NAME":"identifier", "TARGET_NAME":"identifier",
    "INT":"integer literal", "FLOAT":"floating-point literal",
    "CHAR":"character literal", "TEXT_STRING":"text literal",
    "RAW_STRING":"raw text literal", "BYTE_STRING":"byte literal",
    "FORMAT_STRING":"interpolated text literal",
    "_NL":"end of line", "_INDENT":"indented block", "_DEDENT":"end of block",
    "$END":"end of input", "<EOF>":"end of input",
    "_ARROW_LPAR":"'('", "_LAMBDA_LPAR":"'('",
}

def terminal_labels(parser):
    catalogue=dict(LABELS)
    for terminal in parser.terminals:
        if terminal.name in catalogue:
            continue
        if terminal.pattern.type=="str":
            catalogue[terminal.name]=repr(terminal.pattern.value)
        else:
            # Fail the inventory audit instead of silently leaking a regex
            # name if a new meaningful terminal is added without a label.
            # Ignored whitespace/comment patterns do not reach parser states.
            if terminal.name not in parser.ignore_tokens:
                raise ValueError(f"missing source-language label for {terminal.name}")
    return catalogue


def normalized_expected(names,catalogue):
    # The Earley grammar may offer duplicates; internal categories for
    # lambda/type parentheses and assignment targets are not distinct input.
    names=set(names)
    missing=names-catalogue.keys()
    if missing:
        raise ValueError(f"missing source-language labels: {sorted(missing)}")
    return sorted({catalogue[name] for name in names},
                  key=lambda label:(not label.startswith("'"), label))


def display_token(value):
    limit=48
    return repr(value[:limit]+("…" if len(value)>limit else ""))


EXPRESSION_LABELS={
    "identifier","integer literal","floating-point literal","character literal",
    "text literal","raw text literal","byte literal","interpolated text literal",
    *(repr(s) for s in ("(","[","{","+","-","~","not","true","false","lazy","comptime","record","captures")),
}
EXPRESSION_REQUIRED={"identifier","integer literal","'('","'lazy'","'record'","interpolated text literal"}


def summarize(expected,limit=8):
    # A whole set of operand starters is much clearer as "an expression".
    # The discriminators distinguish expression starters from patterns and
    # type syntax. Keep the original expected labels in the structured data.
    if EXPRESSION_REQUIRED<=set(expected):
        expected=["an expression"]+[label for label in expected if label not in EXPRESSION_LABELS]
    if not expected:
        return ""
    if len(expected)==1:
        return "; expected "+expected[0]
    if len(expected)<=limit:
        return "; expected "+", ".join(expected[:-1])+" or "+expected[-1]
    return "; expected "+", ".join(expected[:limit])+f", or {len(expected)-limit} other alternatives"


def grammar_failure(text,exc,parser):
    """Return a normalized source offset, message and structured grammar state."""
    catalogue=terminal_labels(parser)
    if isinstance(exc,UnexpectedCharacters):
        # The shared basic lexer reports its entire allowed inventory, not
        # the parser's current expected grammar state. Do not imply that
        # replacing the character by any of those tokens is a valid edit.
        pos=exc.pos_in_stream
        received=display_token(text[pos:pos+1])
        kind="unexpected_character"
        expected=[]
        message="unexpected character "+received
    elif isinstance(exc,UnexpectedEOF) or (isinstance(exc,UnexpectedToken)
            and exc.token.type in {"$END","<EOF>"}):
        # LALR's synthetic $END often borrows the preceding token position.
        # Earley EOF may not have a position at all. Both point at real EOF.
        pos=len(text)
        received="end of input"
        kind="unexpected_eof"
        expected=normalized_expected(exc.expected,catalogue)
        message="unexpected end of input"+summarize(expected)
    elif isinstance(exc,UnexpectedToken):
        token=exc.token
        kind="unexpected_token"
        if token.type in {"_NL","_INDENT","_DEDENT"}:
            received=catalogue[token.type]
            pos=token.start_pos if token.type=="_NL" else token.end_pos
        else:
            received=display_token(str(token))
            pos=token.start_pos
        expected=normalized_expected(exc.expected,catalogue)
        message="unexpected "+received+summarize(expected)
        if token.type=="_SPECIAL_START" and "':'" in expected and EXPRESSION_REQUIRED<=set(expected):
            message+="; if this is a slice step, parenthesize it after '::'"
        if str(token)=="**" and "'*'" in expected and "'and'" in expected:
            message+="; when exponentiating an explicitly converted value, parenthesize the conversion"
        if (str(token) in {"and","or","not","==","!=","<","<=",">",">=","in"}
                and "'|>'" in expected and "'and'" not in expected and "'or'" not in expected):
            # A completed stage admits another stage/propagation/closing
            # delimiter, not a bare boolean operand. Keep this a hint:
            # the expected set alone is not a proof of a proposed edit.
            message+="; when applying a logical or comparison operator to a pipeline, parenthesize the pipeline"
    else:
        raise TypeError("unsupported grammar diagnostic type")
    assert isinstance(pos,int) and 0<=pos<=len(text)
    return pos,message,dict(kind=kind,received=received,expected=expected)
