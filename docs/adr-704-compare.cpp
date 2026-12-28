// Build with the previous utf8.hpp under namespace prior (see ADR 704).
#include "prior.hpp"
#include "lang/utf8.hpp"
#include <cstdio>
#include <cstdlib>

int main() {
    std::size_t tested=0;
    auto compare=[&](std::string_view input) {
        auto a=prior::scan(input);
        auto b=lang::utf8::scan(input);
        if (a.error!=b.error || a.missing!=b.missing || a.scalars!=b.scalars) {
            for (unsigned char byte:input) std::fprintf(stderr,"%02x ",unsigned(byte));
            std::abort();
        }
        ++tested;
    };
    for (unsigned n=0;n<=3;++n) {
        for (unsigned w=0;w<(1u<<(8*n));++w) {
            char bytes[]={char(w),char(w>>8),char(w>>16)};
            compare({bytes,n});
        }
    }
    for (unsigned first=0xf0;first<=0xf4;++first)
        for (unsigned b=0;b<256;++b)
            for (unsigned c=0;c<256;++c)
                for (unsigned d=0;d<256;++d) {
                    char bytes[]={char(first),char(b),char(c),char(d)};
                    compare({bytes,4});
                }
    std::printf("%zu passed\n",tested);
}
