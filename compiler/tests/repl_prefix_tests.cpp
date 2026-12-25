#include "lang/frontend.hpp"
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>

using namespace lang;

// A user can request completion or submit a cell after any prefix. Also
// exercise cuts inside UTF-8 sequences, as can occur with a partial read.
int main(int argc, char** argv) {
    if (argc != 2) return 2;
    std::size_t files=0, prefixes=0;
    for (const auto& entry:std::filesystem::directory_iterator(argv[1])) {
        if (entry.path().extension()!=".lsyn" || !entry.is_regular_file()) continue;
        std::ifstream input(entry.path(), std::ios::binary);
        if (!input) return 2;
        std::string source(std::istreambuf_iterator<char>(input), {});
        if (input.bad()) return 2;
        ++files;
        for (std::size_t end=0;end<=source.size();++end) {
            std::string_view prefix(source.data(),end);
            try {
                (void)frontend::parse_cell(prefix,"cell.lsyn");
            } catch (const Diagnostic&) {
                // Incomplete tokens can also be syntactically invalid.
            }
            std::vector<std::string> locals;
            std::vector<std::size_t> readers;
            std::string_view receiver;
            if (frontend::completion_site(prefix,locals,readers,{},&receiver)) {
                for (auto index:readers) if (index>=locals.size()) {
                    std::cerr<<entry.path()<<" at byte "<<end<<": invalid reader index\n";
                    return 1;
                }
                if (locals.size()>prefix.size() || receiver.size()>prefix.size()) {
                    std::cerr<<entry.path()<<" at byte "<<end<<": invalid completion bounds\n";
                    return 1;
                }
            }
            ++prefixes;
        }
    }
    std::cout<<files<<" examples, "<<prefixes<<" prefixes checked\n";
    return files ? 0 : 1;
}
