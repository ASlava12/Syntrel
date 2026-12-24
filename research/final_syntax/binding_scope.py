"""Lexical binder inventory, not a substitute for HIR name resolution.

Only unambiguous lexical value/function declarations, explicit file
import aliases, declaration-order default views and known contract
header/context bindings are indexed. Type namespaces, imported targets, overload
selection, general forward resolution, captures'
legality and assignment rights remain HIR. Scope events preserve the order
of value initializers and binders, including loop/with/arm headers. Pipe
paths expose only their value root; explicit captures expose a source link
into the enclosing environment as well as their new local binding. A case
binding retains every physical declaration site across its alternatives.
Known local scopes inside a deferred metadata environment are still indexed;
lookup stops at their unproven parent edge, not at their own parameters.
Default views expose earlier header binders and reserve current/later names,
without expanding or copying the shared header table.
Bare pattern paths expose a lexical value candidate from the pre-case
environment; constructor/constant resolution remains HIR.
"""
from __future__ import annotations
from lark import Token, Tree
from tree_utils import direct_identifier


def children(node,kind=None):
    return [c for c in node.children if isinstance(c,Tree) and (kind is None or c.data==kind)]


def name_tokens(node):
    return [c for c in node.children if isinstance(c,Token) and c.type=="NAME"]


def position(item,frames):
    if isinstance(item,Token):
        line,column=item.line,item.column
    else:
        line,column=item.meta.line,item.meta.column
    for token,offset in reversed(frames):
        raw=str(token)
        quote_width=3 if raw.startswith('f"""') else 1
        prefix=raw[:1+quote_width+offset]
        n=prefix.count("\n")
        base_line=token.line+n
        base_col=len(prefix.rsplit("\n",1)[-1])+1 if n else token.column+len(prefix)
        column=base_col+column-1 if line==1 else column
        line=base_line+line-1
    return line,column


def binding_tokens(target):
    """Written leaf binders of one complete destructuring target, left to right."""
    result=[]
    pending=[target]
    while pending:
        node=pending.pop()
        if node.data=="name_binding":
            result.append(name_tokens(node)[0])
        elif node.data=="tuple_binding":
            # Grammar child order is physical source order. Do not walk
            # unrelated expression/type trees or repeatedly sort subtrees.
            pending.extend(reversed(children(node)))
        else:
            assert node.data=="discard_binding"
    return result


def pattern_capture_sites(pattern, name=None):
    """Physical capture tokens, never a product of alternative paths."""
    return sorted((token for n in pattern.iter_subtrees()
                   if n.data in {"capture_pattern","rest_capture_pattern"}
                   for token in name_tokens(n) if name is None or str(token)==name),
                  key=lambda t:t.start_pos)


def capture_groups_from_pattern(pattern):
    # Alternatives already passed the equal-binding-set validation. Group
    # physical occurrences by logical name, without expanding combinations
    # of independent alternatives.
    result={}
    for token in pattern_capture_sites(pattern):
        result.setdefault(str(token),[]).append(token)
    return list(result.values())


IMPORT_KINDS={"import_module","import_entity"}
NAMED_FILE_TYPES={"struct_definition","enum_definition","alias_definition",
                  "distinct_definition","interface_definition"}


def file_binding_events(tree):
    """Syntactic file declarations, without descending into any body.

    Path components and explicit aliases supply the only local import name.
    Type declaration names are included for import-name reservation, not
    treated as value binders or merged into the value namespace.
    """
    for top in children(tree):
        if top.data=="simple_line":
            nodes=children(top)
        elif top.data=="declaration":
            nodes=[]
            for child in children(top):
                nodes.extend(children(child) if child.data=="visible_binding" else [child])
        else:
            nodes=[top]
        for node in nodes:
            kind=node.data
            if kind=="import_statement":
                path=name_tokens(children(node,"qualified_name")[0])
                aliases=name_tokens(node)
                token=aliases[0] if aliases else path[-1]
                yield token,"import_module",[str(x) for x in path]
            elif kind=="from_import":
                path=[str(x) for x in name_tokens(children(node,"qualified_name")[0])]
                for item in children(node,"import_item"):
                    names=name_tokens(item)
                    yield names[-1],"import_entity",path+[str(names[0])]
            elif kind in {"binding","value_binding"}:
                head=children(node,"binding_head")[0]
                bind_kind="var" if children(head)[0].data=="mutable_binding" else "val"
                for token in binding_tokens(children(head)[1]):
                    yield token,bind_kind,None
            elif kind in {"function_definition","foreign_definition"}:
                yield name_tokens(children(node,"function_head")[0])[0],"function",None
            elif kind in NAMED_FILE_TYPES:
                yield name_tokens(node)[0],"type",None


def file_imports(tree,fail):
    """Reserve file aliases independent of declaration order.

    Report the later physical declaration and the first competing name.
    Non-import collisions retain their existing lexical/HIR rules.
    """
    seen={}
    imports=[]
    for token,kind,path in file_binding_events(tree):
        name=str(token)
        previous=seen.get(name)
        if previous is not None and (kind in IMPORT_KINDS or previous[1] in IMPORT_KINDS):
            previous_token,previous_kind=previous
            duplicate=kind in IMPORT_KINDS and previous_kind in IMPORT_KINDS
            message=("duplicate file import binding: " if duplicate else
                     "import binding conflicts with file declaration: ")+name
            label="previous import binding" if previous_kind in IMPORT_KINDS else "previous file declaration"
            fail(message,token.line,token.column,
                 related=((label,previous_token.line,previous_token.column),))
        if previous is None:
            seen[name]=(token,kind)
        if kind in IMPORT_KINDS:
            imports.append((token,kind,path))
    return imports


class Scope:
    def __init__(self,parent,kind,scope_id,*,parent_lookup=True):
        self.parent=parent
        # This is an analysis fence, not a language visibility rule.
        self.parent_lookup=parent_lookup
        self.kind=kind
        self.id=scope_id
        self.bindings={}
        self.header_entries=None
        self.header_limit=None

    def lookup(self,name):
        scope=self
        while scope is not None:
            if name in scope.bindings:
                return scope.bindings[name]
            if scope.header_entries is not None and name in scope.header_entries:
                index,entry=scope.header_entries[name]
                if index<scope.header_limit:
                    return entry
                # The current/later name is reserved, not a visible outer
                # binder and not a candidate for fallback to another scope.
                return dict(entry,unavailable=True)
            scope=scope.parent if scope.parent_lookup else None
        return None


def inspect_bindings(tree,interpolations,fail):
    scopes=[]
    declarations=[]
    shadowing=[]
    references=[]

    def new_scope(parent,kind,*,parent_lookup=True,header_entries=None,header_limit=None,header_source=None):
        scope=Scope(parent,kind,len(scopes),parent_lookup=parent_lookup)
        scope.header_entries=header_entries
        scope.header_limit=header_limit
        entry=dict(id=scope.id,parent=parent.id if parent else None,kind=kind,
                   parent_lookup=parent_lookup)
        if header_entries is not None:
            entry["header_limit"]=header_limit
        if header_source is not None:
            entry["header_source"]=header_source
        scopes.append(entry)
        return scope

    def declare(scope,token,kind,frames,*,record_shadow=True,site_tokens=None,import_path=None):
        name=str(token)
        line,column=position(token,frames)
        sites=[dict(line=ln,column=col) for ln,col in
               (position(site,frames) for site in (site_tokens if site_tokens is not None else [token]))]
        assert sites and sites[0]==dict(line=line,column=column)
        entry=dict(name=name,kind=kind,line=line,column=column,scope=scope.id,sites=sites)
        if import_path is not None:
            entry["import_path"]=import_path
        previous=scope.bindings.get(name)
        if previous is not None:
            # Several function declarations can form an overload set; a
            # value/parameter/capture cannot be overloaded with a function.
            if kind=="function" and previous["kind"]=="function":
                declarations.append(entry)
                return
            related=tuple((f"previous {previous['kind']}" if i==0 else "alternate pattern binding",
                           site["line"],site["column"]) for i,site in enumerate(previous["sites"]))
            fail(f"duplicate lexical binding {name}",line,column,related=related)
        if record_shadow and scope.parent is not None and scope.parent_lookup:
            outer=scope.parent.lookup(name)
            if outer is not None and not outer.get("unavailable"):
                shadowing.append(dict(name=name,line=line,column=column,
                                            previous_line=outer["line"],previous_column=outer["column"],
                                            previous_kind=outer["kind"],scope=scope.id))
        scope.bindings[name]=entry
        declarations.append(entry)

    def contextual_binding(scope,name,kind,origin,sites,frames):
        # These names have no written binder token. Anchor the logical
        # binding at the actual clause opener(s), explicitly marked as
        # synthetic so tools never pretend the keyword is a renameable
        # identifier.
        locations=[dict(line=ln,column=col) for ln,col in (position(site,frames) for site in sites)]
        entry=dict(name=name,kind=kind,line=locations[0]["line"],column=locations[0]["column"],
                   scope=scope.id,sites=locations,synthetic=True,origin=origin)
        assert name not in scope.bindings
        scope.bindings[name]=entry
        declarations.append(entry)

    def header_view(parent,kind,kinds):
        view=new_scope(parent,kind,parent_lookup=False,header_source=parent.id)
        view.bindings.update((name,entry) for name,entry in parent.bindings.items()
                             if entry["kind"] in kinds)
        return view

    def contract_views(owner,local,frames):
        views={}
        for clause_kind,view_kind in (("precondition","requires"),("postcondition","ensures")):
            clauses=children(owner,clause_kind)
            if not clauses:
                continue
            view=header_view(local,view_kind,{"parameter","capture"})
            if clause_kind=="postcondition":
                contextual_binding(view,"result","contract_result","ensures",clauses,frames)
            views[clause_kind]=view
        return views

    def known_reference(scope,token,frames,kind):
        name=str(token)
        target=scope.lookup(name)
        if target is not None and target.get("unavailable"):
            line,column=position(token,frames)
            fail("default expression references its own or a later "+target["kind"]+": "+name,
                 line,column,related=(("unavailable "+target["kind"],target["line"],target["column"]),))
        # Generic/type names and overload sets require HIR resolution.
        if target is not None and target["kind"] not in {"generic","function"}:
            line,column=position(token,frames)
            references.append(dict(name=name,kind=kind,line=line,column=column,
                                   target_line=target["line"],target_column=target["column"],
                                   target_kind=target["kind"],target_scope=target["scope"]))

    root=new_scope(None,"file")
    # Imports are declarative aliases usable throughout the file, including
    # in earlier declarations. Reserve them before sequential val/var events.
    for token,kind,path in file_imports(tree,fail):
        declare(root,token,kind,(),record_shadow=False,import_path=path)
    # Work events make initializer-before-binding and scope seeding explicit.
    # visit, node/token, scope, interpolation frames, flags
    pending=[("visit",tree,root,(),{"reuse":True,"resolve":True,"member":False})]

    def visit(node,scope,frames,*,reuse=False,resolve=True,member=False):
        return ("visit",node,scope,frames,dict(reuse=reuse,resolve=resolve,member=member))

    def declaration_event(token,scope,frames,kind,record_shadow=True,site_tokens=None):
        return ("declare",token,scope,frames,dict(kind=kind,record_shadow=record_shadow,site_tokens=site_tokens))

    def header_events(items,scope,frames,default_kind,sequence=None,contexts=None):
        # One shared table per header, viewed through a prefix index. No
        # quadratic snapshots of earlier parameter/field environments.
        entries={str(t):(i,scope.bindings[str(t)])
                 for i,item in enumerate(items) for t in name_tokens(item)}
        indices={id(item):i for i,item in enumerate(items)}
        events=[]
        for item in items if sequence is None else sequence:
            if id(item) not in indices:
                view=(contexts or {}).get(item.data) if isinstance(item,Tree) else None
                events.append(visit(item,view or scope,frames,resolve=view is not None))
                continue
            i=indices[id(item)]
            default=item.children[-1]
            for part in item.children:
                if isinstance(default,Tree) and part is default:
                    prefix=new_scope(scope,default_kind,parent_lookup=False,
                                     header_entries=entries,header_limit=i)
                    events.append(visit(part,prefix,frames,resolve=True))
                else:
                    events.append(visit(part,scope,frames,resolve=False))
        return events

    def head_events(head,scope,frames):
        events=[]
        for child in head.children:
            if isinstance(child,Tree) and child.data=="parameters":
                events.extend(header_events(children(child,"parameter"),scope,frames,"parameter_default"))
            else:
                events.append(visit(child,scope,frames,resolve=False))
        return events

    while pending:
        event,node,scope,frames,flags=pending.pop()
        if event=="declare":
            declare(scope,node,flags["kind"],frames,record_shadow=flags["record_shadow"],site_tokens=flags["site_tokens"])
            continue
        resolve=flags["resolve"]
        if isinstance(node,Token):
            for field,offset in reversed(interpolations.get(id(node),[])):
                pending.append(visit(field,scope,frames+((node,offset),),resolve=resolve))
            continue
        if not isinstance(node,Tree):
            continue
        kind=str(node.data)
        next_events=[]

        if kind=="suite":
            body=scope if flags["reuse"] else new_scope(scope,"block")
            next_events=[visit(c,body,frames,resolve=resolve) for c in node.children]
        elif kind in {"binding","value_binding"}:
            head=children(node,"binding_head")[0]
            bind_kind=children(head)[0].data
            target=children(head)[1]
            rhs=children(node)[-1]
            next_events=[visit(head,scope,frames,resolve=False),
                         visit(rhs,scope,frames,resolve=resolve)]
            next_events.extend(declaration_event(t,scope,frames,
                              "var" if bind_kind=="mutable_binding" else "val")
                               for t in binding_tokens(target))
        elif kind=="function_definition":
            head=children(node,"function_head")[0]
            if not flags["member"]:
                declare(scope,name_tokens(head)[0],"function",frames)
            local=new_scope(scope,"function")
            for group in children(head,"generic_params"):
                for param in children(group):
                    declare(local,name_tokens(param)[0],"generic",frames)
            for group in children(head,"parameters"):
                for param in children(group,"parameter"):
                    for token in name_tokens(param):
                        declare(local,token,"parameter",frames)
            for wrapper in children(node,"function_captures"):
                for clause in children(wrapper,"capture_clause"):
                    for capture in children(clause,"capture_item"):
                        token=name_tokens(capture)[0]
                        if resolve:
                            known_reference(scope,token,frames,"capture_source")
                        declare(local,token,"capture",frames,record_shadow=False)
            views=contract_views(node,local,frames)
            for child in children(node):
                clause=child.data in {"function_head","precondition","postcondition","effects_clause","function_captures"}
                if child is head:
                    next_events.extend(head_events(head,local,frames))
                elif child.data in views:
                    next_events.append(visit(child,views[child.data],frames,resolve=True))
                else:
                    # Contract/type metadata still requires HIR lookup.
                    next_events.append(visit(child,local,frames,resolve=resolve and not clause))
        elif kind=="signature":
            head=children(node,"function_head")[0]
            local=new_scope(scope,"signature",parent_lookup=False)
            for group in children(head,"parameters"):
                for param in children(group,"parameter"):
                    for token in name_tokens(param):
                        declare(local,token,"parameter",frames,record_shadow=False)
            views=contract_views(node,local,frames)
            for child in node.children:
                if child is head:
                    next_events.extend(head_events(head,local,frames))
                elif isinstance(child,Tree) and child.data in views:
                    next_events.append(visit(child,views[child.data],frames,resolve=True))
                else:
                    next_events.append(visit(child,local,frames,resolve=False))
        elif kind=="struct_definition":
            fields=children(node,"field_decl")
            local=new_scope(scope,"struct_fields",parent_lookup=False)
            for field in fields:
                for token in name_tokens(field):
                    declare(local,token,"field",frames,record_shadow=False)
            # Invariants apply to the complete field set, unlike defaults.
            # Other structure metadata remains in the deferred environment.
            invariant=header_view(local,"invariant",{"field"}) if children(node,"invariant_clause") else None
            contexts={"invariant_clause":invariant} if invariant is not None else None
            next_events=header_events(fields,local,frames,"field_default",sequence=node.children,contexts=contexts)
        elif kind=="distinct_definition":
            clauses=children(node,"where_clause")
            view=None
            if clauses:
                view=new_scope(scope,"where",parent_lookup=False)
                contextual_binding(view,"value","constraint_value","where",clauses,frames)
            for child in node.children:
                if isinstance(child,Tree) and child.data=="where_clause":
                    next_events.append(visit(child,view,frames,resolve=True))
                else:
                    next_events.append(visit(child,scope,frames,resolve=False))
        elif kind=="foreign_definition":
            head=children(node,"function_head")[0]
            declare(scope,name_tokens(head)[0],"function",frames)
            # A foreign declaration has no local execution body, but
            # its contract refers to its own declared parameters.
            local=new_scope(scope,"foreign_signature",parent_lookup=False)
            for group in children(head,"parameters"):
                for param in children(group,"parameter"):
                    for token in name_tokens(param):
                        declare(local,token,"parameter",frames,record_shadow=False)
            views=contract_views(node,local,frames)
            for child in children(node):
                if child is head:
                    next_events.extend(head_events(head,local,frames))
                elif child.data in views:
                    next_events.append(visit(child,views[child.data],frames,resolve=True))
                else:
                    next_events.append(visit(child,local,frames,resolve=False))
        elif kind=="method_definition":
            next_events=[visit(c,scope,frames,resolve=resolve,member=c.data=="function_definition")
                         for c in children(node)]
        elif kind=="lambda_expr":
            # Header/default/metadata environments have unresolved external
            # names, but a lambda's own binding sites and nested lexical
            # scopes are known. Do not infer across an unproven parent edge.
            local=new_scope(scope,"lambda",parent_lookup=resolve)
            for group in children(node,"lambda_params"):
                for token in name_tokens(group):
                    declare(local,token,"parameter",frames,record_shadow=resolve)
            for clause in children(node,"capture_clause"):
                for capture in children(clause,"capture_item"):
                    token=name_tokens(capture)[0]
                    if resolve:
                        known_reference(scope,token,frames,"capture_source")
                    declare(local,token,"capture",frames,record_shadow=False)
            next_events=[visit(children(node)[-1],local,frames,resolve=True)]
        elif kind=="for_block":
            local=new_scope(scope,"for")
            target,iterable,suite=children(node)
            next_events=[visit(iterable,scope,frames,resolve=resolve)]
            next_events.extend(declaration_event(t,local,frames,"loop") for t in binding_tokens(target))
            next_events.append(visit(suite,local,frames,reuse=True,resolve=resolve))
        elif kind=="with_block":
            local=new_scope(scope,"with")
            parts=children(node)
            acquisition,suite=parts[-2:]
            target=parts[0] if len(parts)==3 else None
            next_events=[visit(acquisition,scope,frames,resolve=resolve)]
            if target is not None:
                next_events.extend(declaration_event(t,local,frames,"resource") for t in binding_tokens(target))
            next_events.append(visit(suite,local,frames,reuse=True,resolve=resolve))
        elif kind=="case_arm":
            local=new_scope(scope,"case")
            parts=children(node)
            # A bare path is a possible existing value, not a binder.
            # Inspect the whole pattern in the incoming environment before
            # introducing any of this case's new names, regardless of order.
            next_events=[visit(parts[0],scope,frames,resolve=resolve)]
            next_events.extend(declaration_event(group[0],local,frames,"pattern",site_tokens=group)
                               for group in capture_groups_from_pattern(parts[0]))
            for guard in parts[1:-1]:
                next_events.append(visit(guard,local,frames,resolve=resolve))
            next_events.append(visit(parts[-1],local,frames,reuse=True,resolve=resolve))
        elif kind in {"value_or_constructor_pattern","value_pattern"}:
            # No payload means either a constant/value path or a nullary
            # constructor. Report only the known root as a lexical candidate.
            # Payload-bearing constructor names and all remaining path
            # segments require HIR resolution, but their subpatterns may
            # themselves contain bare paths.
            if resolve and not children(node,"pattern_args"):
                path=children(node,"qualified_name")[0]
                known_reference(scope,name_tokens(path)[0],frames,"pattern_path")
            next_events=[visit(c,scope,frames,resolve=resolve) for c in node.children]
        elif kind=="pipe_stage":
            # The input expression has already been visited. Named stages
            # use a qualified path, rather than a postfix identifier AST.
            # Its root is a lexical value candidate just as in f(x) or
            # receiver.f(x); other segments and types need HIR resolution.
            paths=children(node,"qualified_name")
            if resolve and paths:
                known_reference(scope,name_tokens(paths[0])[0],frames,"read")
            next_events=[]
            for c in node.children:
                if isinstance(c,Tree) and c.data=="call_args":
                    for group in children(c,"arguments"):
                        for arg in children(group,"argument"):
                            expr=children(arg)[-1]
                            if direct_identifier(expr)=="it":
                                continue
                            next_events.append(visit(arg,scope,frames,resolve=resolve))
                else:
                    next_events.append(visit(c,scope,frames,resolve=resolve))
        elif kind=="identifier":
            if resolve:
                known_reference(scope,name_tokens(node)[0],frames,"read")
        elif kind=="lvalue":
            if resolve:
                known_reference(scope,name_tokens(node)[0],frames,"target")
            next_events=[visit(c,scope,frames,resolve=resolve) for c in children(node)]
        elif kind in {"enum_definition","alias_definition","interface_definition",
                      "attribute_head","type_ref","function_head","computed_type_argument"}:
            # These are separate declaration/type/metadata environments.
            # A computed type argument has the same environment whether
            # nested in type_ref or directly in an explicit specialization
            # (including a named pipe stage). Do not let its containing
            # runtime/default/contract expression determine lexical lookup.
            # Nested lambdas still expose their own proven local bindings.
            next_events=[visit(c,scope,frames,resolve=False) for c in node.children]
        else:
            next_events=[visit(c,scope,frames,resolve=resolve) for c in node.children]
        pending.extend(reversed(next_events))

    return dict(scopes=scopes,declarations=declarations,shadowing=shadowing,
                known_references=references,
                limitations="lexical value, file import alias, default prefix and known contract-context inventory only; parent_lookup=false is a deferred lookup edge, not a language restriction; HIR resolves types, imported targets, overloads, pattern_path constructor/constant candidates, captures, general forward references and writes")
