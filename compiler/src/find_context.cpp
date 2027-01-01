#include "find_context.hpp"
#include "find.hpp"
#include "data_cost.hpp"
#include <llvm/Support/JSON.h>
#include <map>
#include <set>

namespace lang::catalog {
namespace {
namespace json=llvm::json;

// Only presentation uses dots. Graph edges retain full MIR identities.
std::string dotted(std::string name) {
    if (name.starts_with("<method:") && name.ends_with('>'))
        name=name.substr(8,name.size()-9);
    for (auto at=name.find("::");at!=name.npos;at=name.find("::",at+1))
        name.replace(at,2,".");
    return name;
}
json::Array strings(const std::set<std::string>& names) {
    json::Array result;
    for (const auto& name:names) result.push_back(name);
    return result;
}

struct Graph {
    const VerifiedModule& module;
    std::map<std::string,const Function*> functions;
    std::map<std::string,std::set<std::string>> callers,callees;
    std::set<std::string> tests;
    bool indirect{};

    Graph(const SourceProject& project,const VerifiedModule& input):module(input) {
        for (const auto& test:project.tests()) tests.insert(project.name_for_command(test));
        for (const auto& fn:input.get().functions) {
            functions.emplace(dotted(fn.name),&fn);
            for (const auto& block:fn.blocks) for (const auto& inst:block.instructions) {
                if (inst.op==Op::CallIndirect) indirect=true;
                if (inst.op!=Op::Call) continue;
                callers[inst.callee].insert(fn.name);
                callees[fn.name].insert(inst.callee);
            }
        }
    }

    json::Object analyze(const Function& fn,const std::set<std::string>& exports) const {
        json::Array effects;
        for (auto name:{"identity","mutate","io","suspend"})
            if (fn.inferred_effects & *effect_named(name)) effects.push_back(name);
        std::set<std::string> direct,related,covering;
        if (auto it=callers.find(fn.name);it!=callers.end())
            for (const auto& name:it->second) direct.insert(dotted(name));
        if (auto it=callees.find(fn.name);it!=callees.end())
            for (const auto& name:it->second)
                if (exports.contains(dotted(name))) related.insert(dotted(name));
        std::set<std::string> seen{fn.name};
        std::vector<std::string> pending{fn.name};
        while (!pending.empty()) {
            auto current=std::move(pending.back());
            pending.pop_back();
            if (tests.contains(current)) covering.insert(dotted(current));
            if (auto it=callers.find(current);it!=callers.end())
                for (const auto& parent:it->second)
                    if (seen.insert(parent).second) pending.push_back(parent);
        }
        // Use the same transitive guarantees as check --no-*. A failed
        // proof is not evidence that a particular execution will copy.
        json::Object costs;
        for (const auto& check:detail::data_checks) {
            const std::string key=check.option+2;
            try {
                detail::check_data_bound(module,fn,check);
                costs[key]="proved";
            } catch (const Diagnostic& d) {
                if (d.code!=check.code) throw;
                costs[key]="unproven";
            }
        }
        return json::Object{{"effects",std::move(effects)},{"callers",strings(direct)},
            {"tests",strings(covering)},{"uses_std",strings(related)},{"data_checks",std::move(costs)}};
    }
};
}

void find_json(std::ostream& out,const std::vector<std::string>& terms,SourceProject& project,const std::string& path) {
    std::vector<Match> entries;
    find(out,terms,false,false,&entries);
    std::set<std::string> exports;
    std::map<std::string,std::set<std::string>> by_name;
    for (const auto& entry:entries) if (entry.kind!="profile") {
        exports.insert(entry.name);
        by_name[entry.name.substr(entry.name.rfind('.')+1)].insert(entry.name);
    }
    std::optional<VerifiedModule> module;
    std::optional<Graph> graph;
    json::Object response;
    json::Array results;
    if (!path.empty()) {
        const auto limits=frontend::local_input;
        auto program=project.load(path,limits);
        module=hir::compile(program,{limits.numeric,limits.nesting});
        graph.emplace(project,*module);
        response["source"]=path;
        response["graph"]="direct_calls";
        response["has_indirect_calls"]=graph->indirect;
        std::map<std::string,std::vector<Span>> sites;
        for (const auto& def:program.functions)
            if (!def.span.file.empty() && def.span.file.front()!='<' && !def.name.starts_with('<'))
                sites[def.span.file].push_back(def.span);
        std::map<std::string,std::map<std::size_t,std::string>> signatures;
        for (const auto& [file,spans]:sites)
            signatures.emplace(file,frontend::describe_functions(project.source(file),spans));
        for (const auto& def:program.functions) {
            if (def.name.starts_with('<') || !signatures.contains(def.span.file)) continue;
            const auto name=dotted(def.name);
            const auto& declaration=signatures.at(def.span.file).at(def.span.begin);
            if (!matches(terms,fold(name+" "+declaration))) continue;
            json::Object row{{"kind","project"},{"name",name},{"declaration",declaration},
                             {"file",def.span.file},{"byte",def.span.begin}};
            if (auto it=graph->functions.find(name);it!=graph->functions.end())
                row["analysis"]=graph->analyze(*it->second,exports);
            if (auto it=by_name.find(name.substr(name.rfind('.')+1));it!=by_name.end())
                row["same_name_std"]=strings(it->second);
            results.push_back(std::move(row));
        }
    }
    for (const auto& entry:entries) if (entry.selected) {
        json::Object row{{"kind",entry.kind},{"name",entry.name}};
        if (entry.kind=="profile") {
            row["path"]=entry.use;
            row["scope"]=entry.declaration;
            row["limitations"]=entry.note;
        } else {
            if (!entry.use.empty()) row["import"]=entry.use;
            row["declaration"]=entry.declaration;
            if (!entry.note.empty()) row["note"]=entry.note;
            if (entry.recipe) row["example"]=std::string(entry.recipe->body);
            if (graph) {
                auto it=graph->functions.find(entry.name);
                if (it!=graph->functions.end()) row["analysis"]=graph->analyze(*it->second,exports);
            }
        }
        results.push_back(std::move(row));
    }
    response["matches"]=std::move(results);
    std::string text;
    llvm::raw_string_ostream(text)<<json::Value(std::move(response));
    out<<text<<'\n';
}
}
