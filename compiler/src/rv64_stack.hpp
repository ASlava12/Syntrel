#pragma once
#include <llvm/Object/ELFObjectFile.h>
#include <llvm/Support/Endian.h>
#include <llvm/Support/MathExtras.h>
#include <algorithm>
#include <cstdint>
#include <unordered_map>
#include <vector>

namespace lang::detail {
// Iterative postorder. An edge to an unfinished ancestor means recursion.
// Zero also represents an edge we couldn't resolve.
template<class Key,class Edges>
uint64_t stack_depth(Key root,Edges edges) {
    struct Path {
        std::vector<Key> pending;
        uint64_t depth=1;
    };
    std::unordered_map<Key,Path> paths;
    std::vector<Key> work{root};
    while (!work.empty()) {
        auto [it,fresh]=paths.try_emplace(work.back());
        auto& path=it->second;
        if (fresh && !edges(work.back(),path.pending)) return 0;
        if (path.pending.empty()) {
            if (work.size()==1) return path.depth;
            work.pop_back();
            continue;
        }
        auto child=path.pending.back();
        auto found=paths.find(child);
        if (found==paths.end()) {
            work.push_back(child);
            continue;
        }
        if (!found->second.pending.empty()) return 0;
        path.depth=std::max(path.depth,found->second.depth+1);
        path.pending.pop_back();
    }
    return 0;
}

namespace rv64 {
// Only scan control transfers in our own fixed-frame RV64IMAC output.
// A jump within a function is local. Charge inter-function tail jumps
// like calls, and require every callee to start at a function symbol.
inline bool calls(llvm::StringRef code,uint64_t start,std::vector<uint64_t>& out) {
    using namespace llvm::support::endian;
    if (code.empty() || code.size()%2) return false;
    uint32_t previous=0;
    for (size_t i=0;i<code.size();) {
        auto half=read16le(code.data()+i);
        auto jump=[&](int64_t delta,bool link) {
            uint64_t offset=i+delta;
            if (link || offset>=code.size()) out.push_back(start+offset);
        };
        if ((half&3)!=3) {
            if ((half&0xe07f)==0x8002 && half!=0x8082 && half!=0x9002)
                return false; // C.JR or C.JALR, except RET and EBREAK
            if ((half&0xe003)==0xa001) { // C.J
                unsigned imm=((half>>12&1)<<11)|((half>>11&1)<<4)|((half>>9&3)<<8)|
                    ((half>>8&1)<<10)|((half>>7&1)<<6)|((half>>6&1)<<7)|
                    ((half>>3&7)<<1)|((half>>2&1)<<5);
                jump(llvm::SignExtend64<12>(imm),false);
            } else if ((half&0xc003)==0xc001) { // C.BEQZ / C.BNEZ
                unsigned imm=((half>>12&1)<<8)|((half>>10&3)<<3)|((half>>5&3)<<6)|
                    ((half>>3&3)<<1)|((half>>2&1)<<5);
                if (i+llvm::SignExtend64<9>(imm)>=code.size()) return false;
            }
            previous=0;
            i+=2;
            continue;
        }
        if (code.size()-i<4 || (half&31)==31) return false;
        uint32_t word=read32le(code.data()+i);
        auto rd=word>>7&31;
        switch (word&127) {
        case 0x63: { // Conditional branches stay within the function.
            unsigned imm=((word>>31)<<12)|((word>>7&1)<<11)|((word>>25&63)<<5)|((word>>8&15)<<1);
            if (i+llvm::SignExtend64<13>(imm)>=code.size()) return false;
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
            if (!base || (word&0x7000) || (previous&0xfff)!=(base<<7|0x17)) return false;
            auto delta=llvm::SignExtend64<32>(previous&0xfffff000)+llvm::SignExtend64<12>(word>>20);
            jump((delta&~int64_t{1})-4,rd!=0);
            break;
        }
        }
        previous=word;
        i+=4;
    }
    return true;
}

inline uint64_t machine_depth(const llvm::object::ObjectFile& file) {
    using namespace llvm::object;
    if (!llvm::isa<ELFObjectFileBase>(file) || file.getArch()!=llvm::Triple::riscv64) return 0;
    auto text=file.section_end();
    for (auto it=file.section_begin();it!=file.section_end();++it) {
        if (it->isText() && it->getSize()) {
            if (text!=file.section_end()) return 0;
            text=it;
        }
        // Only PC-relative data references may still need linker fixups.
        for (auto reloc:it->relocations()) switch (reloc.getType()) {
        case llvm::ELF::R_RISCV_PCREL_HI20:
        case llvm::ELF::R_RISCV_PCREL_LO12_I:
        case llvm::ELF::R_RISCV_PCREL_LO12_S: break;
        default: return 0;
        }
    }
    if (text==file.section_end()) return 0;
    auto bytes=text->getContents();
    if (!bytes) { llvm::consumeError(bytes.takeError()); return 0; }
    std::unordered_map<uint64_t,llvm::StringRef> functions;
    uint64_t root=UINT64_MAX;
    for (auto symbol:file.symbols()) {
        ELFSymbolRef elf(symbol);
        if (elf.getELFType()!=llvm::ELF::STT_FUNC) continue;
        auto section=symbol.getSection();
        if (!section) { llvm::consumeError(section.takeError()); return 0; }
        if (*section!=text) return 0;
        auto address=symbol.getAddress();
        if (!address) { llvm::consumeError(address.takeError()); return 0; }
        if (*address>bytes->size() || elf.getSize()>bytes->size()-*address) return 0;
        if (!functions.emplace(*address,bytes->substr(*address,elf.getSize())).second) return 0;
        auto name=symbol.getName();
        if (!name) { llvm::consumeError(name.takeError()); return 0; }
        if (*name=="lang.stack.body") root=*address;
    }
    return stack_depth(root,[&](uint64_t start,auto& out) {
        auto it=functions.find(start);
        return it!=functions.end() && calls(it->second,start,out);
    });
}
} // namespace rv64
} // namespace lang::detail
