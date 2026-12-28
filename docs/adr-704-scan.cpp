#include "lang/utf8.hpp"
#include <chrono>
#include <cstdio>

[[gnu::noinline]] std::size_t run(std::string_view text) {
    auto result=lang::utf8::scan(text);
    return result.error.value_or(result.scalars)+result.missing;
}

int main() {
    for (std::string unit:{"x","alpha.test","GET","abcdefghijklmnopqrstuvwxyz","Привет","漢字","🌍","тест abc 💡"}) {
        std::string input=unit;
        if (unit.size()>10 || unit=="漢字" || unit=="🌍")
            while (input.size()<4096) input+=unit;
        auto n=1+50000000/input.size();
        std::size_t sum=0;
        auto start=std::chrono::steady_clock::now();
        for (std::size_t i=0;i<n;++i) {
            // Prevent the compiler from hoisting the scan of the same input.
            asm volatile("":::"memory");
            sum+=run(input);
        }
        auto elapsed=std::chrono::steady_clock::now()-start;
        if (sum!=n*lang::utf8::scalar_count(input).value()) return 1;
        std::printf("%s %zu %zu %.3f\n",unit.c_str(),input.size(),sum,
                    std::chrono::duration<double,std::nano>(elapsed).count()/n);
    }
}
