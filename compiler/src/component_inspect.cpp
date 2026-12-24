#include "lang/component.hpp"
#include "component_internal.hpp"
#include "native_call.hpp"

#include <llvm/BinaryFormat/Magic.h>
#include <llvm/Object/ELFObjectFile.h>
#include <llvm/Object/MachO.h>
#include <llvm/Support/Endian.h>
#include <filesystem>
#include <fstream>

namespace lang {
namespace {
using namespace detail;
using namespace llvm::object;

[[noreturn]] void invalid(std::string reason) {
    throw Diagnostic("E_COMPONENT_ABI",std::move(reason));
}

template<class T> T checked(llvm::Expected<T> value) {
    if (!value) invalid("invalid component image: "+llvm::toString(value.takeError()));
    return std::move(*value);
}

std::string read_image(const std::string& path) {
    std::error_code ec;
    if (!std::filesystem::is_regular_file(path,ec))
        throw Diagnostic("E_IO","cannot open component '"+path+"'");
    const auto size=std::filesystem::file_size(path,ec);
    if (ec) throw Diagnostic("E_IO","cannot size component '"+path+"'");
    if (size>256ull*1024*1024) throw Diagnostic("E_LIMIT","component inspection exceeds 256 MiB");
    std::string bytes(size,'\0');
    std::ifstream input(path,std::ios::binary);
    if (!input.read(bytes.data(),size) || input.peek()!=std::char_traits<char>::eof() || input.bad())
        throw Diagnostic("E_IO","cannot read stable component image '"+path+"'");
    return bytes;
}

// Addresses from the image are virtual addresses, never host pointers.
std::string_view bytes_at(const ObjectFile& image,uint64_t address,uint64_t size) {
    if (!address || !size || address>UINT64_MAX-size) invalid("invalid component data range");
    for (auto section:image.sections()) {
        if (section.isVirtual() || section.isBSS() || address<section.getAddress()) continue;
        if (llvm::isa<ELFObjectFileBase>(image) && !(ELFSectionRef(section).getFlags()&llvm::ELF::SHF_ALLOC)) continue;
        const auto offset=address-section.getAddress();
        if (offset>=section.getSize() || size>section.getSize()-offset) continue;
        auto contents=checked(section.getContents());
        if (offset>=contents.size() || size>contents.size()-offset) break;
        return {contents.data()+offset,static_cast<size_t>(size)};
    }
    invalid("component data outside file-backed sections");
}

uint64_t exported(const ObjectFile& image,llvm::StringRef name) {
    if (auto* mach=llvm::dyn_cast<MachOObjectFile>(&image)) {
        llvm::Error error=llvm::Error::success();
        uint64_t address=0;
        for (const auto& symbol:mach->exports(error)) {
            auto spelling=symbol.name();
            if (spelling.consume_front("_") && spelling==name &&
                !(symbol.flags()&(llvm::MachO::EXPORT_SYMBOL_FLAGS_REEXPORT|llvm::MachO::EXPORT_SYMBOL_FLAGS_KIND_MASK))) {
                address=symbol.address();
                break;
            }
        }
        if (error) invalid("invalid component exports: "+llvm::toString(std::move(error)));
        if (address) return address;
    } else {
        const auto& file=llvm::cast<ELF64LEObjectFile>(image).getELFFile();
        const auto sections=checked(file.sections());
        for (const auto& section:sections) {
            if (section.sh_type!=llvm::ELF::SHT_DYNSYM) continue;
            const auto names=checked(file.getStringTableForSymtab(section));
            const auto symbols=checked(file.symbols(&section));
            for (const auto& symbol:symbols) {
                if (symbol.isUndefined() || checked(symbol.getName(names))!=name) continue;
                const auto visibility=symbol.getVisibility();
                const auto binding=symbol.getBinding();
                if ((visibility==llvm::ELF::STV_DEFAULT || visibility==llvm::ELF::STV_PROTECTED) &&
                    (binding==llvm::ELF::STB_GLOBAL || binding==llvm::ELF::STB_WEAK))
                    return symbol.st_value;
            }
        }
    }
    invalid("missing component export '"+name.str()+"'");
}

uint64_t pointer_at(ObjectFile& image,uint64_t location,uint64_t raw) {
    if (auto* mach=llvm::dyn_cast<MachOObjectFile>(&image)) {
        llvm::Error error=llvm::Error::success();
        uint64_t target=0;
        if (checked(mach->getChainedFixupsHeader())) {
            for (const auto& fixup:mach->fixupTable(error)) {
                if (fixup.address()==location && fixup.isRebase()) {
                    target=fixup.pointerValue();
                    break;
                }
            }
        } else {
            for (const auto& fixup:mach->rebaseTable(error)) {
                if (fixup.address()==location) { target=raw; break; }
            }
        }
        if (error) invalid("invalid component fixups: "+llvm::toString(std::move(error)));
        if (target) return target;
    } else {
        const auto relative=image.getArch()==llvm::Triple::x86_64?
            unsigned(llvm::ELF::R_X86_64_RELATIVE):unsigned(llvm::ELF::R_AARCH64_RELATIVE);
        const auto& file=llvm::cast<ELF64LEObjectFile>(image).getELFFile();
        const auto sections=checked(file.sections());
        for (const auto& section:sections) {
            if (!(section.sh_flags&llvm::ELF::SHF_ALLOC)) continue;
            if (section.sh_type==llvm::ELF::SHT_RELA) {
                const auto relocations=checked(file.relas(section));
                for (const auto& relocation:relocations) {
                    if (relocation.r_offset!=location) continue;
                    if (relocation.getType(false)!=relative || relocation.getSymbol(false))
                        invalid("unsupported component pointer relocation");
                    return relocation.r_addend;
                }
            } else if (section.sh_type==llvm::ELF::SHT_RELR) {
                // A direct offset is followed by zero or more 63-word bitmaps.
                // Match one slot without expanding the whole relocation table.
                uint64_t base=0;
                const auto offsets=checked(file.relrs(section));
                for (uint64_t word:offsets) {
                    if (!(word&1)) {
                        if (word>UINT64_MAX-8) invalid("invalid component RELR address");
                        if (word==location) return raw;
                        base=word+8;
                    } else {
                        if (!base || base>UINT64_MAX-63*8) invalid("invalid component RELR bitmap");
                        if (location>=base && location-base<63*8 && (location-base)%8==0 &&
                            (word&(uint64_t{2}<<((location-base)/8)))) return raw;
                        base+=63*8;
                    }
                }
            }
        }
    }
    invalid("missing component pointer relocation");
}
}

void check_component(const Function& expected,const std::string& path) {
    using namespace llvm::support::endian;
    ComponentAbi abi(expected);
    const auto storage=read_image(path);
    auto magic=llvm::identify_magic(storage);
    if (magic!=llvm::file_magic::macho_dynamically_linked_shared_lib && magic!=llvm::file_magic::elf_shared_object)
        invalid("expected a Mach-O or ELF shared library");
    auto image=checked(ObjectFile::createObjectFile(llvm::MemoryBufferRef(storage,path)));
    if ((!llvm::isa<MachOObjectFile,ELF64LEObjectFile>(*image)) || image->getBytesInAddress()!=8 ||
        !image->isLittleEndian() || (image->getArch()!=llvm::Triple::aarch64 && image->getArch()!=llvm::Triple::x86_64))
        invalid("unsupported component image architecture");

    const auto address=exported(*image,component_symbol);
    const auto header=bytes_at(*image,address,sizeof(ComponentMetadata));
    const auto* data=header.data();
    const auto flags=read32le(data+offsetof(ComponentMetadata,flags));
    const auto count=read32le(data+offsetof(ComponentMetadata,site_count));
    constexpr auto contract=offsetof(ComponentMetadata,contract);
    const auto size=read64le(data+contract+offsetof(new_lang_process_text,size));
    if (!valid_component_header(read32le(data),flags,count,read32le(data+offsetof(ComponentMetadata,reserved)),size))
        invalid("invalid component v1 descriptor");
    const auto target=pointer_at(*image,address+contract,read64le(data+contract));
    if (!abi.accepts(read64le(data+offsetof(ComponentMetadata,args_bytes)),
                     read64le(data+offsetof(ComponentMetadata,result_bytes)),bytes_at(*image,target,size)))
        throw Diagnostic("E_COMPONENT_ABI","component signature does not match '"+abi.entry.name+"'",abi.entry.span);
    if (count) {
        constexpr auto sites=offsetof(ComponentMetadata,sites);
        bytes_at(*image,pointer_at(*image,address+sites,read64le(data+sites)),count*sizeof(new_lang_process_site));
    }
    apply_component_flags(abi.entry,flags);
    exported(*image,native_entry_symbol(abi.entry));
    if (flags&ComponentTrace) exported(*image,trace_exchange_symbol);
}
}
