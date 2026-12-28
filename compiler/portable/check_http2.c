#include <lang/native_abi.h>

/* RFC 9113 DATA, HEADERS and CONTINUATION field sizes before the payload. */
static int check_kind(uint8_t kind) {
    for (unsigned flags = 0; flags < 256; ++flags) {
        uint8_t input[] = {kind, (uint8_t)flags};
        uint8_t output[8];
        uint32_t site = 1;
        if (syntrel_entry(input, 2, output, 8, 100, 10, &site) != SYNTREL_OK || site)
            return 1;
        unsigned expected = kind != 9 && (flags & 8);
        if (kind == 1 && (flags & 32)) expected += 5;
        if (output[0] != expected) return 2;
        for (unsigned j = 1; j < sizeof output; ++j)
            if (output[j]) return 3;
    }
    return 0;
}

int main(void) {
    return check_kind(0) || check_kind(1) || check_kind(9);
}
