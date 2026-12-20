/* dlopen a library ilinux has never seen, and call into it. */
#include <stdio.h>
#include <dlfcn.h>

int main(void)
{
    void *h = dlopen("./guest/bin/libilxtest.so", RTLD_NOW);
    if (!h) { printf("dlopen failed: %s\n", dlerror()); return 1; }
    int (*w)(const char *) = dlsym(h, "ilx_test_write");
    int (*t)(void) = dlsym(h, "ilx_test_tls");
    if (!w || !t) { printf("dlsym failed\n"); return 1; }
    int r = w("hello from a library patched at mmap time\n");
    printf("  write() returned %d, tls now %d\n", r, t());
    return 0;
}
