"""Non-semantic canonical naming diagnostics for the research corpus.

Unicode identifiers with no casing are supported. Imported names and aliases
with unresolved entity kinds cannot be checked by a syntax-only linter.
"""
from collections import Counter
from lark import Token
from tree_utils import tokens as tree_tokens
from unicode_profile import has_property, mixed_scripts, skeleton


CATEGORY = {
    "function_head": "function",
    "parameter": "parameter",
    "field_decl": "field",
    "variant_field": "field",
    "record_item": "field",
    "type_field": "field",
    "name_binding": "binding",
    "capture_pattern": "binding",
    "rest_capture_pattern": "binding",
    "struct_definition": "type",
    "enum_definition": "type",
    "interface_definition": "type",
    "alias_definition": "type",
    "distinct_definition": "type",
    "enum_variant": "variant",
    "type_parameter": "generic",
    "constant_parameter": "generic",
}
PASCAL_CATEGORIES = {"type", "variant", "generic"}


def direct_names(node):
    return [t for t in node.children if isinstance(t, Token) and t.type == "NAME"]


def classify(text):
    # Work from the same pinned Unicode properties as identifier acceptance,
    # rather than host-dependent str.isupper()/islower().
    core = text.strip("_")
    if not core:
        return "other"
    cased = [c for c in core if has_property(c, "Cased")]
    if not cased:
        return "uncased"
    if any(not part for part in core.split("_")):
        return "other"
    if all(has_property(c,"Lowercase") for c in cased):
        return "snake_case"
    if all(has_property(c,"Uppercase") for c in cased):
        return "uppercase"
    if "_" not in core:
        first=core[0]
        if has_property(first,"Cased") and not has_property(first,"Lowercase"):
            return "PascalCase"
        if has_property(first,"Lowercase"):
            return "camelCase"
    return "other"


def declared_names(tree):
    for node in tree.iter_subtrees():
        kind = str(node.data)
        tokens = direct_names(node)
        if kind in CATEGORY and tokens:
            yield CATEGORY[kind], tokens[0]
        if kind == "lambda_params":
            yield from (("parameter", t) for t in tokens)
        if kind in {"module_statement", "import_statement", "from_import", "attribute_head", "named_effects"}:
            category = {"attribute_head": "attribute", "named_effects": "effect"}.get(kind, "module")
            for path in node.children:
                if getattr(path, "data", None) == "qualified_name":
                    yield from ((category, t) for t in direct_names(path))
            if kind == "import_statement" and tokens:
                yield "module", tokens[-1]  # explicit module alias


def translate(token,base_line,base_column):
    return (base_line+token.line-1,
            base_column+token.column-1 if token.line==1 else token.column)


def source_trees(tree,base_line=1,base_column=1,interpolations=None):
    """Yield parsed trees with absolute coordinate origins, without recursion."""
    if interpolations is None:
        interpolations=getattr(tree.meta,"interpolations",{})
    pending=[(tree,base_line,base_column)]
    while pending:
        parsed,line_origin,column_origin=pending.pop()
        yield parsed,line_origin,column_origin
        nested=[]
        for token in (t for t in tree_tokens(parsed) if t.type=="FORMAT_STRING"):
            token_line,token_column=translate(token,line_origin,column_origin)
            raw=str(token)
            quote_width=3 if raw.startswith('f"""') else 1
            for field,offset in interpolations.get(id(token),[]):
                prefix=raw[:1+quote_width+offset]
                newlines=prefix.count("\n")
                line=token_line+newlines
                column=len(prefix.rsplit("\n",1)[-1])+1 if newlines else token_column+len(prefix)
                nested.append((field,line,column))
        pending.extend(reversed(nested))


def unicode_name_warnings(label,names):
    """Warn about script mixing and skeleton collisions of distinct spellings.

    The scope is a source file (or isolated documentation example). Resolved
    semantic scopes and cross-file references are a later HIR/LSP concern.
    """
    findings=[]
    seen=set()
    skeletons={}
    for line,column,name in sorted(names):
        if name in seen:
            continue
        seen.add(name)
        scripts=mixed_scripts(name)
        if scripts:
            findings.append(dict(source=label,line=line,column=column,name=name,
                                 kind="mixed_scripts",scripts=scripts))
        key=skeleton(name)
        previous=skeletons.get(key)
        if previous is not None:
            earlier_line,earlier_column,earlier_name=previous
            findings.append(dict(source=label,line=line,column=column,name=name,
                                 kind="confusable_names",other=earlier_name,
                                 other_line=earlier_line,other_column=earlier_column))
        else:
            skeletons[key]=(line,column,name)
    return findings


def naming_audit(trees, *, include_shadowing=False):
    counts = {}
    warnings = []
    deferred = []
    unicode_warnings=[]
    shadowing=[]
    for label, tree in trees:
        scope=getattr(tree.meta,"binding_scope",{})
        if include_shadowing:
            shadowing.extend(dict(source=label,**entry) for entry in scope.get("shadowing",[]))
        identifiers=[]
        for parsed,base_line,base_column in source_trees(tree):
            for token in (t for t in tree_tokens(parsed) if t.type=="NAME"):
                line,column=translate(token,base_line,base_column)
                identifiers.append((line,column,str(token)))
            for category, token in declared_names(parsed):
                name = str(token)
                line,column=translate(token,base_line,base_column)
                style = classify(name)
                counts.setdefault(category, Counter())[style] += 1
                if style == "uncased":
                    continue
                if category == "binding" and style == "uppercase":
                    # Could be an intentional named constant; HIR determines
                    # its actual immutability/compile-time status.
                    deferred.append(dict(source=label,line=line,column=column,name=name,
                                         reason="constant status requires semantic resolution"))
                    continue
                allowed = {"PascalCase", "uppercase"} if category in PASCAL_CATEGORIES else {"snake_case"}
                if style not in allowed:
                    warnings.append(dict(source=label,line=line,column=column,
                                         category=category,name=name,style=style,
                                         expected="PascalCase" if category in PASCAL_CATEGORIES else "snake_case"))
        unicode_warnings.extend(unicode_name_warnings(label,identifiers))
    return {"counts": counts, "exceptions": warnings, "deferred": deferred,
            "unicode_warnings":unicode_warnings,"shadowing":shadowing,
            "scope": "syntactic name categories, lexical shadowing and file-local Unicode warnings including parsed interpolation; not resolved imports, constants, FFI names or semantic scopes"}
