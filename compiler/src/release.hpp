#pragma once
#include "source_project.hpp"
#include "public_api.hpp"

namespace lang {
struct ReleaseChecks;
void verify_release_modules(const PackageGraph&,SourceProject&,const ReleaseChecks&);
using ApiDiagnostic=void (*)(const Diagnostic&,const SourceProject&);
using ReleaseClients=std::map<std::string,std::vector<std::string>>;
void compare_clients(const SourceProject&,const SourceProject&,const std::vector<std::string>&,
                     hir::ApiComparison&,SourceProject&,ApiDiagnostic);
int check_release(const std::string& baseline,const std::string& candidate,const ReleaseClients&,
                  SourceProject&,ApiDiagnostic);
}
