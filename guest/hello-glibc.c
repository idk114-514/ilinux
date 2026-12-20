/*
 * hello-glibc.c - the second milestone guest: a real glibc program.
 *
 * It exercises the parts that a raw-syscall assembly guest does not:
 *   - glibc startup itself (self-relocation, TLS setup via arch_prctl)
 *   - %fs-relative TLS access (errno, and a __thread variable)
 *   - stdio (buffered write), malloc (brk/mmap), snprintf
 *
 * Built with `-static-pie` because macOS cannot map Linux's usual non-PIE base
 * of 0x400000; a static PIE is ET_DYN and loads at 0x555555554000 like any PIE.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <unistd.h>

static __thread int tls_var = 7;      /* lives in the TLS block -> %fs on Linux */

int main(int argc, char **argv)
{
    printf("hello from glibc, running on macOS\n");
    printf("  argc=%d argv[0]=%s\n", argc, argv[0]);

    tls_var += 35;                     /* %fs-relative load and store */
    printf("  __thread variable = %d (want 42)\n", tls_var);

    errno = 0;
    printf("  &errno = %p, errno = %d\n", (void *)&errno, errno);

    char *p = malloc(64);
    if (p) {
        strcpy(p, "malloc works");
        printf("  %s at %p\n", p, (void *)p);
    }

    int n = snprintf(p, 64, "snprintf %d %s", 123, "ok");
    printf("  %s (len %d)\n", p, n);

    fflush(stdout);
    return 42;                         /* distinctive exit status */
}
