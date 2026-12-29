#pragma once
#include "lang/hir.hpp"
#include <iosfwd>

namespace lang::hir {
// In-memory source contracts. No target ABI or serialized compiler data.
struct PublicApi {
    struct Item {
        std::string kind;
        Signature signature{};
        std::vector<std::string> attributes{};
        std::map<std::string,Expr> defaults{};
        std::map<std::string,Type> parents{};
        std::set<std::string> module_fields{};
    };
    std::string module;
    std::set<std::string> exports;
    std::map<std::string,Item> items;
    std::set<std::string> exercised;
    std::size_t instances{};
    std::set<std::string> client_modules;
};
struct ApiComparison {
    bool invalid{},breaking{},review{},added{};
    std::set<std::string> exercised;
    void compare_client(const PublicApi& before,const PublicApi& after,std::ostream& out);
    int finish(const PublicApi& before,const PublicApi& after,std::ostream& out);
private:
    void compare_items(const PublicApi& before,const PublicApi& after,std::ostream& out,bool instances);
};
struct InspectedModule {
    PublicApi api;
    VerifiedModule verified;
};
InspectedModule inspect_module(const Program&,std::string module,Limits,std::set<std::string> client_modules={});
PublicApi public_api(const Program& program,std::string module,Limits limits={},
                     std::set<std::string> client_modules={});
}
