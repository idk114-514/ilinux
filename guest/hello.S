/*
 * hello.S - the smallest possible Linux guest: raw syscalls, no libc, no TLS.
 *
 *   write(1, "hello from a Linux binary, on macOS\n", 35);
 *   exit(0);
 *
 * Built on Linux with:  cc -nostdlib -no-pie ... (see scripts/build-guest.sh)
 * It is linked as a PIE because macOS refuses to map anything below 4 GB, and
 * a classic 0x400000 image cannot be loaded at its link address.
 */
    .text
    .globl _start
_start:
    movq    $1, %rax                /* __NR_write */
    movq    $1, %rdi                /* stdout     */
    leaq    message(%rip), %rsi
    movq    $msglen, %rdx
    syscall                         /* rewritten to int3 by the loader */

    movq    $60, %rax               /* __NR_exit  */
    xorl    %edi, %edi
    syscall

    /* not reached */
    hlt

    .section .rodata
message:
    .ascii  "hello from a Linux binary, running on macOS\n"
    .set    msglen, . - message
