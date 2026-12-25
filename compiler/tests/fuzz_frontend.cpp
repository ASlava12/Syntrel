#include "lang/frontend.hpp"
#include <cstdint>
#include <cstdlib>
#include <string_view>

// Invalid source is expected. Other exceptions, sanitizer reports and crashes
// must reach the driver so it can retain the reproducer.
template<class F> static void probe(F action) {
    try { action(); }
    catch (const lang::Diagnostic& diagnostic) {
        if (diagnostic.code=="E_INTERNAL" || diagnostic.code=="E_MIR") throw;
    }
}

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size) {
    using namespace lang;
    std::string_view input(reinterpret_cast<const char*>(data), size);
    probe([&] { (void)frontend::parse_cell(input, "cell.lsyn"); });
    probe([&] {
        std::vector<std::string> locals;
        std::vector<std::size_t> readers;
        std::string_view receiver;
        if (frontend::completion_site(input, locals, readers, {}, &receiver)) {
            if (locals.size()>size || receiver.size()>size) std::abort();
            for (auto index:readers) if (index>=locals.size()) std::abort();
        }
    });
    probe([&] {
        auto unit = frontend::parse_source_unit(input, "source.lsyn");
        if (unit.imports.empty()) (void)hir::compile(unit.program);
    });
    return 0;
}
