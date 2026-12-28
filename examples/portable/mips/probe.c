/* Freestanding Linux O32 probe. No libc or router-specific SDK required. */
#include <lang/native_abi.h>

#ifdef MIXED
static int probe(void) {
    uint8_t input[] = {0xff,0x12,0x34, 0x56,0x78};
    uint8_t result[5] = {0};
    uint32_t site = 9;
    if (syntrel_entry(input, 5, result, 5, 100, 10, &site) != SYNTREL_OK || site) return 7;
    /* UInt[16] followed by UInt[24], including a carry into its second byte. */
    return result[0]!=0x56 || result[1]!=0x78 || result[2]!=0 ||
        result[3]!=0x13 || result[4]!=0x34 ? 8 : 0;
}
#else
static int probe(void) {
    uint8_t input[10] = {0, 0x78,0x56,0x34,0x12, 0x11,0x22,0x33,0x44, 0};
    uint8_t result[6] = {9,0,0,0,0,9};
    uint32_t site = 9;
    if (syntrel_entry(input+1, 8, result+1, 4, 100, 10, &site) != SYNTREL_OK || site) return 1;
    if (result[0]!=9 || result[1]!=0x89 || result[2]!=0x78 ||
        result[3]!=0x67 || result[4]!=0x56 || result[5]!=9) return 2;
    input[4] = 0x7f;
    if (syntrel_entry(input+1, 8, result+1, 4, 100, 10, &site) != SYNTREL_OVERFLOW ||
        site != 1) return 3;
    if (syntrel_entry(input+1, (1ULL<<32)+8, result+1, 4, 100, 10, &site) != SYNTREL_BAD_ARGUMENT ||
        site) return 4;
    if (syntrel_entry(input+1, 8, result+1, (1ULL<<32)+4, 100, 10, &site) != SYNTREL_BAD_ARGUMENT ||
        site) return 5;
    return result[0]!=9 || result[1]!=0x89 || result[2]!=0x78 ||
        result[3]!=0x67 || result[4]!=0x56 || result[5]!=9 ? 6 : 0;
}

#endif

void _start(void) {
    register int status __asm__("$4") = probe();
    register int call __asm__("$2") = 4001; /* Linux MIPS O32 exit */
    __asm__ volatile("syscall" : : "r"(status), "r"(call) : "memory");
    __builtin_unreachable();
}
