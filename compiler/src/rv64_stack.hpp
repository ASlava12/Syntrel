#pragma once
#include <llvm/Object/ELFObjectFile.h>
#include <llvm/Support/Endian.h>
#include <llvm/Support/MathExtras.h>
#include <llvm/Support/LEB128.h>
#include <algorithm>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace lang::detail {
struct StackPath {
    uint64_t depth{};
    uint64_t bytes{};
    std::vector<std::string> symbols{};
    std::string_view issue{};
    static StackPath unknown(std::string_view reason) { return {0,0,{},reason}; }
};
struct StackFrames {
    std::unordered_map<std::string,uint64_t> sizes;
    uint64_t largest{};
    uint64_t size(const std::string& name) const {
        // LLVM may omit zero-sized frames. Never infer zero from silence.
        auto it=sizes.find(name);
        return it==sizes.end()?largest:it->second;
    }
};

// Iterative postorder. The deepest path and the heaviest path can differ.
// An unresolved edge, cycle or overflow invalidates the entire estimate.
template<class Key,class Edges,class Symbol>
StackPath stack_path(Key root,Edges edges,Symbol symbol) {
    struct Path {
        std::vector<Key> pending;
        uint64_t frame{};
        uint64_t depth=1;
        uint64_t bytes{};
        std::optional<Key> next;
    };
    std::unordered_map<Key,Path> paths;
    std::vector<Key> work{root};
    auto failure=[&](std::string_view reason) {
        auto result=StackPath::unknown(reason);
        for (const auto& node:work) result.symbols.push_back(symbol(node));
        return result;
    };
    while (!work.empty()) {
        auto [it,fresh]=paths.try_emplace(work.back());
        auto& path=it->second;
        if (fresh) {
            auto reason=edges(work.back(),path.pending,path.frame);
            if (!reason.empty()) return failure(reason);
        }
        if (path.pending.empty()) {
            if (path.frame>UINT64_MAX-path.bytes) return failure("stack size overflow");
            path.bytes+=path.frame;
            if (work.size()==1) {
                // Keep one successor per node. Materialize only the winning
                // chain, even for long paths with many shared callees.
                StackPath result{path.depth,path.bytes};
                for (std::optional<Key> key=root;key;key=paths.at(*key).next)
                    result.symbols.push_back(symbol(*key));
                return result;
            }
            work.pop_back();
            continue;
        }
        auto child=path.pending.back();
        auto found=paths.find(child);
        if (found==paths.end()) {
            work.push_back(child);
            continue;
        }
        if (!found->second.pending.empty()) {
            work.push_back(child); // Include the edge closing the cycle.
            return failure("recursive call");
        }
        path.depth=std::max(path.depth,found->second.depth+1);
        // Edges are popped in reverse. Prefer the first call on equal cost.
        if (found->second.bytes>=path.bytes) {
            path.bytes=found->second.bytes;
            path.next=child;
        }
        path.pending.pop_back();
    }
    return {};
}

namespace rv64 {
// Only scan control transfers in our own fixed-frame RV64IMAC output.
// A jump within a function is local. Charge inter-function tail jumps
// like calls, and require every callee to start at a function symbol.
inline std::string_view calls(llvm::StringRef code,uint64_t start,std::vector<uint64_t>& out) {
    using namespace llvm::support::endian;
    if (code.empty() || code.size()%2) return "unsupported instruction encoding";
    uint32_t previous=0;
    for (size_t i=0;i<code.size();) {
        auto half=read16le(code.data()+i);
        auto jump=[&](int64_t delta,bool link) {
            uint64_t offset=i+delta;
            if (link || offset>=code.size()) out.push_back(start+offset);
        };
        if ((half&3)!=3) {
            if ((half&0xe07f)==0x8002 && half!=0x8082 && half!=0x9002)
                return "indirect jump or call"; // C.JR or C.JALR, except RET and EBREAK
            if ((half&0xe003)==0xa001) { // C.J
                unsigned imm=((half>>12&1)<<11)|((half>>11&1)<<4)|((half>>9&3)<<8)|
                    ((half>>8&1)<<10)|((half>>7&1)<<6)|((half>>6&1)<<7)|
                    ((half>>3&7)<<1)|((half>>2&1)<<5);
                jump(llvm::SignExtend64<12>(imm),false);
            } else if ((half&0xc003)==0xc001) { // C.BEQZ / C.BNEZ
                unsigned imm=((half>>12&1)<<8)|((half>>10&3)<<3)|((half>>5&3)<<6)|
                    ((half>>3&3)<<1)|((half>>2&1)<<5);
                if (i+llvm::SignExtend64<9>(imm)>=code.size()) return "branch outside function";
            }
            previous=0;
            i+=2;
            continue;
        }
        if (code.size()-i<4 || (half&31)==31) return "unsupported instruction encoding";
        uint32_t word=read32le(code.data()+i);
        auto rd=word>>7&31;
        switch (word&127) {
        case 0x63: { // Conditional branches stay within the function.
            unsigned imm=((word>>31)<<12)|((word>>7&1)<<11)|((word>>25&63)<<5)|((word>>8&15)<<1);
            if (i+llvm::SignExtend64<13>(imm)>=code.size()) return "branch outside function";
            break;
        }
        case 0x6f: { // JAL
            unsigned imm=((word>>31)<<20)|(word&0xff000)|((word>>20&1)<<11)|((word>>21&1023)<<1);
            jump(llvm::SignExtend64<21>(imm),rd!=0);
            break;
        }
        case 0x67: { // RET or an adjacent AUIPC + JALR pair
            if (word==0x8067) break;
            auto base=word>>15&31;
            if (!base || (word&0x7000) || (previous&0xfff)!=(base<<7|0x17)) return "unresolved JALR";
            auto delta=llvm::SignExtend64<32>(previous&0xfffff000)+llvm::SignExtend64<12>(word>>20);
            jump((delta&~int64_t{1})-4,rd!=0);
            break;
        }
        }
        previous=word;
        i+=4;
    }
    return {};
}

// LLVM's stack warning omits zero-byte frames. In an RV64 relocatable
// object the address slot is a placeholder, not a function address.
inline std::optional<uint64_t> read_stack_size(llvm::StringRef& data) {
    if (data.size()<9 || llvm::support::endian::read64le(data.data())) return {};
    auto* begin=reinterpret_cast<const uint8_t*>(data.data());
    unsigned length=0;
    const char* error=nullptr;
    auto size=llvm::decodeULEB128(begin+8,&length,begin+data.size(),&error);
    if (error || length!=llvm::getULEB128Size(size) || size%16) return {};
    data=data.drop_front(8+length);
    return size;
}

using FrameTable=std::unordered_map<uint64_t,uint64_t>;
inline bool stack_table(const llvm::object::ObjectFile& file,llvm::object::section_iterator text,
                        const llvm::object::SectionRef& relocations,FrameTable& table) {
    using namespace llvm::object;
    auto target=relocations.getRelocatedSection();
    if (!target) { llvm::consumeError(target.takeError()); return false; }
    if (*target==file.section_end()) return false;
    auto name=(*target)->getName();
    if (!name) { llvm::consumeError(name.takeError()); return false; }
    if (*name!=".stack_sizes" || (*target)->isText()) return false;
    auto contents=(*target)->getContents();
    if (!contents) { llvm::consumeError(contents.takeError()); return false; }
    auto remaining=*contents;
    for (auto reloc:relocations.relocations()) {
        if (reloc.getOffset()!=contents->size()-remaining.size() ||
            reloc.getType()!=llvm::ELF::R_RISCV_64) return false;
        auto addend=ELFRelocationRef(reloc).getAddend();
        if (!addend) { llvm::consumeError(addend.takeError()); return false; }
        auto symbol=reloc.getSymbol();
        if (*addend || symbol==file.symbol_end()) return false;
        auto section=symbol->getSection();
        if (!section) { llvm::consumeError(section.takeError()); return false; }
        if (*section!=text) return false;
        auto address=symbol->getAddress();
        if (!address) { llvm::consumeError(address.takeError()); return false; }
        auto size=read_stack_size(remaining);
        if (!size || !table.emplace(*address,*size).second) return false;
    }
    return remaining.empty();
}

inline StackPath machine_path(const llvm::object::ObjectFile& file,StackFrames& frames) {
    using namespace llvm::object;
    if (!llvm::isa<ELFObjectFileBase>(file) || file.getArch()!=llvm::Triple::riscv64) return StackPath::unknown("unsupported ELF layout");
    auto text=file.section_end();
    for (auto it=file.section_begin();it!=file.section_end();++it) {
        if (it->isText() && it->getSize()) {
            if (text!=file.section_end()) return StackPath::unknown("unsupported ELF layout");
            text=it;
        }
    }
    if (text==file.section_end()) return StackPath::unknown("unsupported ELF layout");
    FrameTable table;
    for (auto it=file.section_begin();it!=file.section_end();++it) {
        if (ELFSectionRef(*it).getType()==llvm::ELF::SHT_RELA) {
            auto name=it->getName();
            if (!name) { llvm::consumeError(name.takeError()); return StackPath::unknown("unsupported ELF layout"); }
            if (*name==".rela.stack_sizes") {
                if (!stack_table(file,text,*it,table)) return StackPath::unknown("invalid stack size table");
                continue;
            }
        }
        // Only PC-relative data references may still need linker fixups.
        for (auto reloc:it->relocations()) switch (reloc.getType()) {
        case llvm::ELF::R_RISCV_PCREL_HI20:
        case llvm::ELF::R_RISCV_PCREL_LO12_I:
        case llvm::ELF::R_RISCV_PCREL_LO12_S: break;
        default: return StackPath::unknown("unsupported relocation");
        }
    }
    auto bytes=text->getContents();
    if (!bytes) { llvm::consumeError(bytes.takeError()); return StackPath::unknown("unsupported ELF layout"); }
    struct Function { llvm::StringRef code,name; uint64_t frame; };
    std::unordered_map<uint64_t,Function> functions;
    uint64_t root=UINT64_MAX;
    for (auto symbol:file.symbols()) {
        ELFSymbolRef elf(symbol);
        if (elf.getELFType()!=llvm::ELF::STT_FUNC) continue;
        auto section=symbol.getSection();
        if (!section) { llvm::consumeError(section.takeError()); return StackPath::unknown("unsupported ELF layout"); }
        if (*section!=text) return StackPath::unknown("unsupported ELF layout");
        auto address=symbol.getAddress();
        if (!address) { llvm::consumeError(address.takeError()); return StackPath::unknown("unsupported ELF layout"); }
        if (*address>bytes->size() || elf.getSize()>bytes->size()-*address) return StackPath::unknown("unsupported ELF layout");
        auto name=symbol.getName();
        if (!name) { llvm::consumeError(name.takeError()); return StackPath::unknown("unsupported ELF layout"); }
        auto key=name->str();
        if (auto row=table.find(*address);row!=table.end()) {
            // Never reduce a reported size or exceed the runtime guard.
            auto [entry,fresh]=frames.sizes.emplace(key,row->second);
            if ((!fresh && entry->second!=row->second) || row->second>frames.largest)
                return StackPath::unknown("inconsistent stack frame size");
            table.erase(row);
        }
        Function fn{bytes->substr(*address,elf.getSize()),*name,frames.size(key)};
        if (!functions.emplace(*address,fn).second) return StackPath::unknown("unsupported ELF layout");
        if (*name=="lang.stack.body") root=*address;
    }
    if (!table.empty()) return StackPath::unknown("stack size without a function");
    if (root==UINT64_MAX) return StackPath::unknown("missing ABI wrapper");
    return stack_path(root,[&](uint64_t start,auto& out,uint64_t& frame) -> std::string_view {
        auto it=functions.find(start);
        if (it==functions.end()) return "unresolved call target";
        frame=it->second.frame;
        return calls(it->second.code,start,out);
    },[&](uint64_t start) {
        auto it=functions.find(start);
        return it==functions.end()?"<unknown>":it->second.name.str();
    });
}
} // namespace rv64
} // namespace lang::detail
