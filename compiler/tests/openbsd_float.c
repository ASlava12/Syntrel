#include <lang/float_runtime.h>
#include <errno.h>
#include <fenv.h>
#include <locale.h>
#include <stdio.h>
#include <string.h>

int main(void) {
    locale_t caller = newlocale(LC_ALL_MASK, "C", NULL);
    if (!caller) return 1;
    locale_t old = uselocale(caller);
    if (!old || fesetround(FE_UPWARD)) return 2;
    /* Halfway between 1 and its successor. Round-to-nearest must pick 1. */
    const uint8_t input[16] = {0,0,0,0,0,0,0xf0,0x3f, 1,0,0,0,0,0,0xf0,0x3f};
    uint8_t out[8] = {0};
    uint32_t site = 0;
    int32_t code = syntrel_entry(input, sizeof input, out, sizeof out, 100000, 64, &site);
    if (code || site || memcmp(out, input, sizeof out) || fegetround() != FE_UPWARD) return 3;
    uint64_t bits = 0;
    uint8_t text[SYNTREL_FLOAT_TEXT_CAPACITY];
    errno = EDOM;
    if (syntrel_float_parse((const uint8_t *)"16777217", 8, 32, &bits) ||
        bits != 0x4b800000 || errno != EDOM) return 4;
    if (syntrel_float_format(bits, 32, text) != 10 ||
        memcmp(text, "16777216.0", 10) || errno != EDOM) return 5;
    if (fegetround() != FE_UPWARD || uselocale(NULL) != caller) return 6;
    if (!uselocale(old)) return 7;
    freelocale(caller);
    puts("Float ABI, rounding and thread locale OK");
    return 0;
}
