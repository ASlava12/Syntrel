#pragma once
#include "lang/blob_runtime.h"
#include "lang/tcp.hpp"
#include <string>
#include <memory>
namespace lang::child_process { struct Registry; }
namespace lang::files { struct Readers; }
#include <utility>

namespace lang::detail {
syntrel_blob* fail_blob(syntrel_blob_context*,int32_t);
std::shared_ptr<child_process::Registry>& children(syntrel_blob_context*);
tcp::Context& sockets(syntrel_blob_context*);
std::shared_ptr<files::Readers>& streams(syntrel_blob_context*);
// Internal runtime handoff. The reader has already validated UTF-8 for
// Text. Keep the public byte-pointer ABI independent of the C++ library.
syntrel_blob* adopt_blob(syntrel_blob_context*,std::string&&,uint64_t scalars=UINT64_MAX);
}
