/*
 * probe10.c - is the low 4 GB really unmappable, or was our own Mach-O in the way?
 *
 * Every earlier probe was a Mach-O whose __TEXT sits at 0x100000000, and they all
 * failed to mmap 0x400000.  That is also exactly what you would see if the kernel
 * simply reserves everything below the main executable's first mapping.  So build
 * this one low (see scripts) and ask again.
 *
 * Build both ways:
 *   clang -o probe10      probe10.c                      (default: text at 0x100000000)
 *   clang -o probe10low   probe10.c -Wl,-image_base,0x100000 -Wl,-pagezero_size,0x1000
 */
#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <sys/mman.h>

static void try_fixed(uintptr_t a)
{
    errno = 0;
    void *p = mmap((void *)a, 0x1000, PROT_READ | PROT_WRITE,
                   MAP_PRIVATE | MAP_ANON | MAP_FIXED, -1, 0);
    printf("  MAP_FIXED 0x%09lx -> %s\n", (unsigned long)a,
           p == MAP_FAILED ? strerror(errno) : "OK");
    if (p != MAP_FAILED) munmap(p, 0x1000);
}

int main(void)
{
    setvbuf(stdout, NULL, _IONBF, 0);
    printf("my main() is at %p, malloc at %p\n",
           (void *)(uintptr_t)&main, malloc(8));
    printf("linux non-PIE base 0x400000 and neighbours:\n");
    try_fixed(0x10000);
    try_fixed(0x400000);
    try_fixed(0x1000000);
    try_fixed(0x40000000);
    return 0;
}
