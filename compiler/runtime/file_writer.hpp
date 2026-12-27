#pragma once
#include "lang/files.hpp"
#include <sys/types.h>

namespace lang::files::detail {
// Keep the fault injection seam private to the file runtime and its tests.
using WriteCall=ssize_t (*)(int,const void*,std::size_t);
using SyncCall=int (*)(int);
syntrel_file_status write_using(std::string_view path,std::string_view bytes,uint64_t& remaining,WriteCall,
                                 SyncCall sync_data=nullptr,int locked=-1);
}
