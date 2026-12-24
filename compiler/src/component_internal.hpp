#pragma once
#include "lang/native.hpp"

namespace lang::detail {
inline constexpr char component_symbol[]="new_lang_component_v1";
inline constexpr std::size_t component_contract_limit=4*1024*1024;
inline constexpr std::uint32_t component_site_limit=1024*1024;
enum ComponentFlag : std::uint32_t { ComponentBigint=1, ComponentBlob=2, ComponentList=4, ComponentIO=8, ComponentFloat=16, ComponentTrace=32 };
struct ComponentMetadata {
    std::uint32_t size,flags,site_count,reserved;
    new_lang_process_text contract;
    std::uint64_t args_bytes,result_bytes;
    const new_lang_process_site* sites;
    new_lang_process_site entry;
};
static_assert(sizeof(void*)!=8 || (sizeof(ComponentMetadata)==128 && offsetof(ComponentMetadata,entry)==56));
std::string component_contract(const Function&,bool process=false);
std::uint32_t component_flags(const NativeEntry&);
inline bool valid_component_header(std::uint32_t size,std::uint32_t flags,std::uint32_t sites,
                                   std::uint32_t reserved,std::uint64_t contract_size) {
    constexpr std::uint32_t known=ComponentBigint|ComponentBlob|ComponentList|ComponentIO|ComponentFloat|ComponentTrace;
    return size==sizeof(ComponentMetadata) && !reserved && !(flags&~known)
        && sites<=component_site_limit && contract_size<=component_contract_limit;
}
inline void apply_component_flags(NativeEntry& entry,std::uint32_t flags) {
    entry.bigint_runtime=flags&ComponentBigint;
    entry.blob_runtime=flags&ComponentBlob;
    entry.list_runtime=flags&ComponentList;
    entry.io_runtime=flags&ComponentIO;
    entry.float_runtime=flags&ComponentFloat;
}

// The descriptor and the offline source comparison use the same test.
struct ComponentAbi {
    NativeEntry entry;
    std::string contract;
    explicit ComponentAbi(const Function&);
    bool accepts(std::uint64_t args_bytes,std::uint64_t result_bytes,std::string_view bytes) const;
};
}
