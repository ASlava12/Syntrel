#include <lang/native_abi.h>
#if __STDC_HOSTED__
#include <stdio.h>
#endif
int main(void) {
    uint8_t input[8] = {20,0,0,0,22,0,0,0}, output[4] = {0};
    uint32_t site = 9;
    if (syntrel_entry(input,8,output,4,100,10,&site) != SYNTREL_OK ||
        site || output[0]!=42 || output[1] || output[2] || output[3]) return 1;
    input[0]=input[1]=input[2]=255;
    input[3]=127;
    if (syntrel_entry(input,8,output,4,100,10,&site) != SYNTREL_OVERFLOW ||
        !site || output[0]!=42 || output[1] || output[2] || output[3]) return 2;
#if __STDC_HOSTED__
    puts("42, checked overflow");
#endif
    return 0;
}
