#include <lang/native_abi.h>
#include <stdio.h>
#include <string.h>

/* The packed ABI stays little-endian even on a big-endian target. */
int main(void) {
    const uint8_t input[16] = {0,0,0,0,0,0,0xf4,0x3f, 0,0,0,0,0,0,4,0x40}; /* 1.25, 2.5 */
    const uint8_t expected[8] = {0,0,0,0,0,0,0xfe,0x3f}; /* 1.875 */
    uint8_t out[8] = {0};
    uint32_t site = 0;
    int32_t code = syntrel_entry(input, sizeof input, out, sizeof out, 100000, 64, &site);
    if (code || site || memcmp(out, expected, sizeof out)) {
        fprintf(stderr, "average status=%d site=%u\n", (int)code, (unsigned)site);
        return 1;
    }
    return 0;
}
