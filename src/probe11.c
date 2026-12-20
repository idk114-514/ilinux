/*
 * probe11.c - dump the real address space with mach_vm_region.
 *
 * probe10 showed that mmap'ing low addresses depends on *how the process itself
 * was linked*, which means the limit is not a kernel constant but a reservation
 * inside the process.  Walk the map and see what actually holds the low 4 GB.
 *
 * Build low to compare:
 *   clang -o build/probe11    src/probe11.c
 *   clang -o build/probe11low src/probe11.c -Wl,-image_base,0x100000 -Wl,-pagezero_size,0x1000
 */
#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <errno.h>
#include <mach/mach.h>
#include <mach/mach_vm.h>
#include <sys/mman.h>

static const char *prot_str(vm_prot_t p)
{
    static char b[4];
    b[0] = (p & VM_PROT_READ)    ? 'r' : '-';
    b[1] = (p & VM_PROT_WRITE)   ? 'w' : '-';
    b[2] = (p & VM_PROT_EXECUTE) ? 'x' : '-';
    b[3] = 0;
    return b;
}

int main(void)
{
    setvbuf(stdout, NULL, _IONBF, 0);
    printf("main at %p\n", (void *)(uintptr_t)&main);
    printf("regions below 0x100000000:\n");

    mach_vm_address_t addr = 0;
    while (addr < 0x120000000ULL) {
        mach_vm_size_t size = 0;
        vm_region_basic_info_data_64_t info;
        mach_msg_type_number_t count = VM_REGION_BASIC_INFO_COUNT_64;
        mach_port_t obj = MACH_PORT_NULL;
        kern_return_t kr = mach_vm_region(mach_task_self(), &addr, &size,
                                          VM_REGION_BASIC_INFO_64,
                                          (vm_region_info_t)&info, &count, &obj);
        if (kr != KERN_SUCCESS) { printf("  (walk stopped at 0x%llx: %s)\n",
                                         (unsigned long long)addr, mach_error_string(kr)); break; }
        printf("  %012llx - %012llx  %s  %8llu KB\n",
               (unsigned long long)addr, (unsigned long long)(addr + size),
               prot_str(info.protection), (unsigned long long)(size / 1024));
        addr += size;
        if (size == 0) break;
    }

    printf("MAP_FIXED sweep:\n");
    for (uintptr_t a = 0x100000; a <= 0x80000000UL; a <<= 2) {
        errno = 0;
        void *p = mmap((void *)a, 0x1000, PROT_READ | PROT_WRITE,
                       MAP_PRIVATE | MAP_ANON | MAP_FIXED, -1, 0);
        printf("  0x%09lx -> %s\n", (unsigned long)a,
               p == MAP_FAILED ? strerror(errno) : "OK");
        if (p != MAP_FAILED) munmap(p, 0x1000);
    }
    return 0;
}
