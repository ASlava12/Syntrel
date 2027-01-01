#pragma once
#include "source_project.hpp"
#include <iosfwd>

namespace lang::catalog {
void find_json(std::ostream&,const std::vector<std::string>& terms,SourceProject&,const std::string& path);
}
