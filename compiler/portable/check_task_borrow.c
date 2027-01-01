/* Packed ABI for task_borrow.lsyn:trial(Bool). The function asserts both
 * successful and early-error joins, then consumes the original message. */
#include <lang/native_abi.h>
#include <inttypes.h>
#include <stdio.h>

static int check(uint8_t fail, uint64_t budget, int32_t expected) {
    uint8_t output = 0xa5;
    uint32_t site = 0;
    uint64_t peak = 0;
    int32_t status = syntrel_entry_values(&fail, 1, &output, 1, 100000, 64,
        256, 65536, 8192, budget, NULL, &peak, &site);
    if (status != expected || peak > budget ||
        (budget == 4 && peak != 0) ||
        (budget == 13 && peak != 5) ||
        ((budget == 14 || budget == 24) && peak < 10) ||
        (expected == SYNTREL_OK && (output != 0 || site || !peak)) ||
        (expected != SYNTREL_OK && output != 0xa5) ||
        (expected == SYNTREL_BLOB_MEMORY && !site)) {
        fprintf(stderr, "input=%u budget=%" PRIu64 " expected=%d status=%d site=%u output=%u peak=%" PRIu64 "\n",
                (unsigned)fail, budget, (int)expected, (int)status, (unsigned)site, (unsigned)output, peak);
        return 1;
    }
    return 0;
}

int main(void) {
    if (check(2, 65536, SYNTREL_BAD_ARGUMENT)) return 1;
    for (uint8_t fail = 0; fail <= 1; ++fail) {
        /* At 14 and 24, join(first)? can return Err before the second
         * worker's memory failure is observed. */
        int32_t joined = fail ? SYNTREL_OK : SYNTREL_BLOB_MEMORY;
        if (check(fail, 65536, SYNTREL_OK) ||
            check(fail, 4, SYNTREL_BLOB_MEMORY) ||
            check(fail, 13, SYNTREL_BLOB_MEMORY) ||
            check(fail, 14, joined) ||
            check(fail, 24, joined) ||
            check(fail, 25, SYNTREL_OK) ||
            check(fail, 65536, SYNTREL_OK)) return 1;
    }
    return 0;
}
