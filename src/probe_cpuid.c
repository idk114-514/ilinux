/* probe_cpuid - is the cpuid instruction usable from userland on 10.8, and
 * does what it returns agree with Darwin's machdep.cpu.* sysctls?  (It does:
 * leaf 7 EBX here is 0x281 = fsgsbase|smep|erms, exactly
 * machdep.cpu.leaf7_feature_bits.  The runtime reads the sysctls -- Darwin has
 * already decoded CPUID -- so this probe is only the evidence that a direct
 * parser would see the same bits.  Build on the Mac:
 *   clang -isysroot $SDK -mmacosx-version-min=10.8 -o /tmp/probe_cpuid src/probe_cpuid.c
 */
#include <stdint.h>
static void cpuid(uint32_t leaf, uint32_t sub, uint32_t r[4]) {
    __asm__ volatile("cpuid" : "=a"(r[0]), "=b"(r[1]), "=c"(r[2]), "=d"(r[3])
                     : "a"(leaf), "c"(sub));
}
int main(void) {
    uint32_t r[4];
    cpuid(0, 0, r);
    printf("max leaf=%08x vendor=%.4s%.4s%.4s\n", r[0],
           (char*)&r[1], (char*)&r[3], (char*)&r[2]);
    cpuid(1, 0, r);
    printf("leaf1 eax=%08x ebx=%08x ecx=%08x edx=%08x\n", r[0],r[1],r[2],r[3]);
    cpuid(7, 0, r);
    printf("leaf7 eax=%08x ebx=%08x ecx=%08x edx=%08x\n", r[0],r[1],r[2],r[3]);
    cpuid(0x80000000u, 0, r);
    printf("max ext=%08x\n", r[0]);
    cpuid(0x80000001u, 0, r);
    printf("ext1 ecx=%08x edx=%08x\n", r[2], r[3]);
    cpuid(0x80000008u, 0, r);
    printf("ext8 eax=%08x (phys=%u virt=%u)\n", r[0], r[0]&0xff, (r[0]>>8)&0xff);
    return 0;
}
