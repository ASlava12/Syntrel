#include "lang/sequence.hpp"
#include <iostream>
int main(int argc,char** argv) {
    if (argc!=2) return 2;
    std::string input="GET / HTTP/1.1\r\n";
    std::string_view pattern=argv[1];
    size_t matches=0;
    for (unsigned i=0;i<5000000;++i) {
        input[13]='0'+(i&1);
        auto hit=lang::sequence::find_range(input,pattern,6,14,(i&2)!=0);
        matches+=hit.value_or(0);
    }
    std::cout<<matches<<'\n';
}
