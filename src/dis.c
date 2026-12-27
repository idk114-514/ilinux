/*
 * dis.c - the instruction decoder.
 *
 * A rewriter needs three things from a disassembler and nothing else: how long
 * each instruction is (so the walk cannot lose sync), whether it is a `syscall`
 * (to turn it into `int3;nop`), and where its FS prefix is (to turn that into a
 * GS prefix).  HDE64 does exactly that -- a few hundred table-driven lines that
 * live in our own image, which is what makes it useful.
 *
 * Capstone did this job and cannot any more.  It is a 6 MB dylib that dyld parks
 * right above this executable (0xbc000), and a non-PIE guest is mapped from
 * 0x400000 over the top of it: once the guest's image is in place there is no
 * disassembler left in the process.  That was survivable while every rewrite
 * happened before the mapping -- but the next thing we want is to patch a
 * *shared library* at the moment the guest's own ld.so maps it, which is long
 * after, and by then capstone is gone (this is what ilx_capstone_dead recorded).
 *
 * HDE64 is MinHook's copy (src/hde/, BSD-2-Clause, Vyacheslav Patkov's engine);
 * its only change here is including <stdint.h> instead of the bundled pstdint.h.
 */
#include "ilx.h"

#include <string.h>

#ifdef __aarch64__
/* ARM64 instructions are fixed 32-bit; loader.c scans 4-byte words directly. */
int ilx_is_prefix_byte(unsigned char b) { (void)b; return 0; }
int ilx_decode(const unsigned char *p, size_t n, unsigned *len, int *is_syscall, int *fs_prefix_at)
{
    if (n < 4) return -1;
    uint32_t w;
    memcpy(&w, p, 4);
    *len = 4;
    *is_syscall = (w == 0xd4000001u);
    *fs_prefix_at = ((w & 0xffffffe0u) == 0xd53bd040u) ? 0 : -1;
    return 0;
}
#else
#include "hde/hde64.h"

/* Every prefix byte an instruction may start with.  Used to find the FS prefix
   without decoding the whole instruction: it can only sit in the prefix run. */
int ilx_is_prefix_byte(unsigned char b)
{
    switch (b) {
    case 0xf0: case 0xf2: case 0xf3:                 /* lock, repnz, rep */
    case 0x2e: case 0x36: case 0x3e: case 0x26:      /* segment overrides */
    case 0x64: case 0x65:
    case 0x66: case 0x67:                            /* operand/address size */
        return 1;
    default:
        return b >= 0x40 && b <= 0x4f;               /* REX */
    }
}

/*
 * One instruction at `p`, of which `n` bytes are known to be readable.
 *
 * HDE64 has no length limit of its own -- it will look at up to 15 bytes -- so
 * near the end of a segment the tail is copied into a scratch buffer padded with
 * 0xcc: an int3 is a valid one-byte instruction, and the length check below then
 * rejects anything that ran into the padding, which leaves the caller to
 * resynchronise one byte at a time exactly as it did before.
 */
int ilx_decode(const unsigned char *p, size_t n, unsigned *len, int *is_syscall, int *fs_prefix_at)
{
    unsigned char scratch[16];
    const unsigned char *src = p;

    if (n == 0) return -1;
    if (n < sizeof scratch) {
        memcpy(scratch, p, n);
        memset(scratch + n, 0xcc, sizeof scratch - n);
        src = scratch;
    }

    hde64s hs;
    unsigned l = hde64_disasm(src, &hs);
    if (l == 0 || (hs.flags & F_ERROR) || l > n) return -1;

    *len = l;
    *is_syscall = (hs.opcode == 0x0f && hs.opcode2 == 0x05);
    *fs_prefix_at = -1;
    for (unsigned k = 0; k < l && k < 6; k++) {
        if (p[k] == 0x64) { *fs_prefix_at = (int)k; break; }
        if (!ilx_is_prefix_byte(p[k])) break;
    }
    return 0;
}
#endif
