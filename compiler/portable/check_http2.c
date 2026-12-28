#include <lang/native_abi.h>

/* RFC 9113 DATA, HEADERS and CONTINUATION field sizes before the payload. */
int main(void) {
    const uint8_t kinds[] = {0, 1, 9};
    for (unsigned i = 0; i < sizeof kinds; ++i) {
        for (unsigned flags = 0; flags < 256; ++flags) {
            uint8_t input[] = {kinds[i], (uint8_t)flags};
            uint8_t output[8];
            uint32_t site = 1;
            if (syntrel_entry(input, 2, output, 8, 100, 10, &site) != SYNTREL_OK || site)
                return 1;
            unsigned expected = kinds[i] != 9 && (flags & 8);
            if (kinds[i] == 1 && (flags & 32)) expected += 5;
            if (output[0] != expected) return 2;
            for (unsigned j = 1; j < sizeof output; ++j)
                if (output[j]) return 3;
        }
    }
    return 0;
}
