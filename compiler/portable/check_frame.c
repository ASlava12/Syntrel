#include <lang/native_abi.h>
#include <stdio.h>
#include <string.h>

static int check(uint8_t *input, size_t length, uint64_t capacity, uint64_t memory,
                 int32_t expected, uint8_t kind, const char *payload) {
    uint8_t out[16], want[16];
    uint32_t site = 0;
    uint64_t peak = 0;
    memset(out, 0xa5, sizeof out);
    memset(want, 0xa5, sizeof want);
    int32_t status = syntrel_entry_lists(input, length, out, capacity, 100000, 64,
        256, 65536, 8192, memory, 128, 65536, 65536, NULL, &peak, NULL, NULL, &site);
    if (expected == SYNTREL_OK) {
        size_t n = strlen(payload);
        want[0] = kind;
        memset(want + 1, 0, 8);
        want[1] = (uint8_t)n;
        memcpy(want + 9, payload, n);
    }
    if (status != expected || memcmp(out, want, sizeof out) ||
        (expected == SYNTREL_OK && (site || !peak || peak > memory))) {
        fprintf(stderr, "length=%zu expected=%d status=%d site=%u kind=%u\n",
                length, (int)expected, (int)status, (unsigned)site, (unsigned)out[0]);
        return 1;
    }
    return 0;
}

int main(void) {
    /* Packed Bytes length followed by a masked text frame. */
    uint8_t data[] = {11,0,0,0,0,0,0,0, 0x81,0x85,0x37,0xfa,0x21,0x3d,0x7f,0x9f,0x4d,0x51,0x58};
    for (uint8_t n = 0; n < 11; ++n) {
        data[0] = n;
        if (check(data, 8+n, 16, 8192, SYNTREL_OK, 0, "")) return 1;
    }
    data[0] = 11;
    if (check(data, sizeof data, 14, 8192, SYNTREL_OK, 1, "Hello")) return 2;
    if (check(data, sizeof data, 13, 8192, SYNTREL_OUTPUT_SIZE, 0, "")) return 3;
    if (check(data, sizeof data, 16, 8, SYNTREL_BLOB_MEMORY, 0, "")) return 4;
    if (check(data, sizeof data - 1, 16, 8192, SYNTREL_BAD_ARGUMENT, 0, "")) return 5;
    data[8] |= 0x40; /* Reserved bit. */
    if (check(data, sizeof data, 16, 8192, SYNTREL_OK, 2, "")) return 6;
    puts("Edge WebSocket: Hello, truncation, invalid frame, limits OK");
    return 0;
}
