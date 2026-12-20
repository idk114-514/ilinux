/*
 * A shared library that has never been through --patch.  Two things in it need
 * rewriting before it can run here: the raw syscall below (as written, Darwin
 * would see Linux's write(1) as its own exit(1) and the process would vanish),
 * and the %fs-relative access to the thread-local, which has to become a %gs one.
 *
 * If the runtime patcher works, dlopening this and calling it just works.
 */
#include <stdio.h>

__thread int tls_counter;

int ilx_test_write(const char *s)
{
    long n = 0, r;
    while (s[n]) n++;
    __asm__ volatile ("syscall"
                      : "=a"(r)
                      : "a"(1L), "D"(1L), "S"(s), "d"(n)
                      : "rcx", "r11", "memory");
    tls_counter++;
    return (int)r;
}

int ilx_test_tls(void)
{
    tls_counter += 100;
    return tls_counter;
}
