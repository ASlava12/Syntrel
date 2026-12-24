"""Source-level attachment of ## documentation blocks to declared entities.

No semantic symbol resolution, Markdown parsing, or automatic warnings.
Attachment identifies a stable structural AST path, not a guessed name.
"""
from lark import Tree, Token

from tree_utils import tokens
from binding_scope import binding_tokens
from validate import LITERAL_TYPES, children, name_tokens, normalize_source


WRAPPERS={"declaration","visible_binding","method_definition"}
ATTRIBUTES={"attribute","inline_attribute"}
TARGETS={
    "module_statement","function_definition","foreign_definition","signature",
    "struct_definition","enum_definition","interface_definition","impl_definition",
    "extend_definition","alias_definition","distinct_definition","binding","value_binding",
    "field_decl","enum_variant","variant_field","type_field","parameter",
    "type_parameter","constant_parameter","init_block","deinit_block",
}


def location(item):
    return (item.line,item.column) if isinstance(item,Token) else (item.meta.line,item.meta.column)


def first_column(line):
    return len(line)-len(line.lstrip(" "))+1


def target_names(node):
    kind=str(node.data)
    if kind in {"function_definition","foreign_definition","signature"}:
        return [str(t) for t in name_tokens(children(node,"function_head")[0])]
    if kind in {"binding","value_binding"}:
        head=children(node,"binding_head")[0]
        return [str(token) for token in binding_tokens(children(head)[1])]
    if kind=="module_statement":
        path=children(node,"qualified_name")[0]
        return [".".join(str(t) for t in name_tokens(path))]
    return [str(t) for t in name_tokens(node)]


def attachment_sites(node,wrappers,lines):
    """Only an actual first token on a physical line is an attachment site."""
    sites=set()
    def add(item):
        line,col=location(item)
        if 1<=line<=len(lines) and col==first_column(lines[line-1]):
            sites.add((line,col))
    for wrapper in (*wrappers,node):
        add(wrapper)
        for child in children(wrapper):
            if child.data in ATTRIBUTES|{"visibility"}:
                add(child)
    # The actual head after a sequence of attributes may begin on a later
    # line. Retained leading tokens/modes/heads are possible sites.
    leading=next((c for c in node.children if isinstance(c,Token)
                  or isinstance(c,Tree) and c.data not in ATTRIBUTES),None)
    if leading is not None:
        add(leading)
        # These filtered leading keywords precede the first retained child.
        # All other heads already have a retained/meta start at the keyword.
        # A constant generic has a retained constant_parameter_marker,
        # so its name on a continuation line is not a declaration start.
        keyword={"module_statement":"module",
                 "init_block":"init","deinit_block":"deinit"}.get(str(node.data))
        if keyword:
            line,col=location(leading)
            if 1<=line<=len(lines):
                physical=lines[line-1]
                start=first_column(physical)
                prefix=physical[start-1:col-1].strip()
                if prefix==keyword:
                    sites.add((line,start))
    return sites


def targets(tree,lines):
    """Map same-line beginning sites to concrete declaration identities."""
    result={}
    pending=[(tree,(),())]
    while pending:
        node,path,wrappers=pending.pop()
        kind=str(node.data)
        if kind in TARGETS:
            identity=dict(path=list(path),kind=kind,names=target_names(node))
            for site in attachment_sites(node,wrappers,lines):
                old=result.get(site)
                if old is None or len(identity["path"])<len(old["path"]):
                    result[site]=identity
        for index,child in reversed(list(enumerate(node.children))):
            if isinstance(child,Tree):
                carried=(*wrappers,node) if kind in WRAPPERS and child.data not in ATTRIBUTES|{"visibility"} else ()
                pending.append((child,path+(index,),carried))
    return result


def documentation_map(source,tree):
    """Return blocks in source order, retaining unattached blocks as trivia.

    ## at a physical line's first nonspace (outside literals), consecutive
    same-indentation lines form a block. It attaches only to the immediately
    following entity/attribute site with the same indentation.
    """
    source=normalize_source(source)
    lines=source.split("\n")
    sites=targets(tree,lines)
    protected=set()
    for token in tokens(tree):
        if token.type in LITERAL_TYPES:
            protected.update(range(token.line,token.end_line+1))
    blocks=[]
    line=1
    while line<=len(lines):
        raw=lines[line-1]
        stripped=raw.lstrip(" ")
        col=first_column(raw)
        if line in protected or not stripped.startswith("##"):
            line+=1
            continue
        start=line
        text=[]
        while line<=len(lines):
            raw=lines[line-1]
            stripped=raw.lstrip(" ")
            if line in protected or first_column(raw)!=col or not stripped.startswith("##"):
                break
            content=stripped[2:]
            text.append(content[1:] if content.startswith(" ") else content)
            line+=1
        target=sites.get((line,col))
        blocks.append(dict(start_line=start,end_line=line-1,column=col,text=text,
                           target=target,target_site=[line,col] if target is not None else None))
    return blocks


def equivalent(left_source,left_tree,right_source,right_tree):
    """Preserve doc payload/order and its entity, not physical coordinates."""
    def identity(source,tree):
        return [(row["target"],row["text"]) for row in documentation_map(source,tree)]
    return identity(left_source,left_tree)==identity(right_source,right_tree)
