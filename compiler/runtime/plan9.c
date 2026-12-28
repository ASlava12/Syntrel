/* Freestanding Plan 9 startup. The kernel reads exits' argument one
 * word above SP. Keep the LLVM C calling convention inside this image. */
#include <lang/native_abi.h>

#if defined(__x86_64__)
__asm__(".section .start,\"ax\"\n"
        ".globl _start\n_start:\n"
        "andq $-16, %rsp\n"
        "subq $64, %rsp\nmovq %rsp, %rdi\n"
        "call run_entry\n"
        "pushq %rax\n"
        "pushq $0\n"
        "movq $8, %rbp\n"
        "syscall\n"
        "ud2\n");
#elif defined(__i386__)
__asm__(".section .start,\"ax\"\n"
        ".globl _start\n_start:\n"
        "andl $-16, %esp\n"
        "subl $64, %esp\nleal 16(%esp), %eax\nmovl %eax, (%esp)\n"
        "call run_entry\n"
        "pushl %eax\n"
        "pushl $0\n"
        "movl $8, %eax\n"
        "int $64\n"
        "ud2\n");
#elif defined(__arm__)
__asm__(".section .start,\"ax\"\n"
        ".arm\n.globl _start\n_start:\n"
        "bic sp, sp, #7\n"
        "sub sp, sp, #64\nmov r0, sp\n"
        "bl run_entry\n"
        "sub sp, sp, #8\n"
        "str r0, [sp, #4]\n"
        "mov r0, #8\n"
        "svc #0\n"
        "udf #0\n");
#else
#error unknown Plan 9 architecture
#endif

/* Plan 9 exit status is a string. Store numeric exits above the caller's
 * stack pointer so the status survives the return from run_entry. */
const char *run_entry(char *digits) {
    uint8_t input = 0, output = 0;
    uint32_t site = 0;
    int32_t status = syntrel_entry(&input, 0, &output, 1, SYN_STEPS, SYN_DEPTH, &site);
    if (status == SYNTREL_STEP_LIMIT) return "step limit";
    if (status == SYNTREL_DEPTH_LIMIT) return "depth limit";
    if (status == SYNTREL_OVERFLOW) return "overflow";
    if (status) return "syntrel error";
    if (!output) return "";
    char *end = digits + 3;
    *end = 0;
    do {
        *--end = '0' + output % 10;
        output /= 10;
    } while (output);
    return end;
}
