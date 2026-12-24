#pragma once
#include "lang/blob_runtime.h"
#include <string>
#include <memory>
namespace lang::files { struct Readers; }
#include <utility>

namespace lang::detail {
std::shared_ptr<files::Readers>& streams(new_lang_blob_context*);
// Internal runtime handoff. The reader has already validated UTF-8 for
// Text. Keep the public byte-pointer ABI independent of the C++ library.
new_lang_blob* adopt_blob(new_lang_blob_context*,std::string&&);
}
