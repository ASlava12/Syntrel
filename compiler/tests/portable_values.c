#include <lang/native_abi.h>
#include <stdio.h>
#include <string.h>

int main(void) {
    uint32_t site = 0;
#ifdef BYTE_BLOCKS
    uint8_t out = 99;
    int32_t code = syntrel_entry_values(NULL, 0, &out, 1, 10000000, 64, 256, 65536,
                                        65536, 1048576, NULL, NULL, &site);
    int mismatch = out != 0;
#else
    const uint8_t input[] = {7,0,0,0,0,0,0,0,'1','1','9','3','0','4','6'};
    /* 0x123456, its successor, then three values with stride 0x200. */
    const uint8_t expected[] = {5,0,0,0,0,0,0,0, 0x56,0x34,0x12, 0x57,0x34,0x12,
                                0x56,0x34,0x12, 0x56,0x36,0x12, 0x56,0x38,0x12};
    uint8_t out[sizeof expected] = {0};
    int32_t code = syntrel_entry_lists(input, sizeof input, out, sizeof out, 100000, 64,
        256, 65536, 8192, 8192, 128, 65536, 65536, NULL, NULL, NULL, NULL, &site);
    int mismatch = memcmp(out, expected, sizeof expected) != 0;
#endif
    if (code || site || mismatch) {
        fprintf(stderr, "status=%d site=%u mismatch=%d\n", (int)code, (unsigned)site, mismatch);
        return 1;
    }
    return 0;
}
