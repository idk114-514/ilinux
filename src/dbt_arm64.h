/*
 * dbt_arm64.h - Lightweight ARM64-to-ARM64 Low-4GB-Window Dynamic Binary
 *               Translator (DBT) for running non-PIE ET_EXEC Linux aarch64
 *               binaries (e.g. Debian python3.13, cpp, claude) on arm64
 *               Darwin / iOS where XNU enforces a 4 GB __PAGEZERO.
 *
 * Normal PIE (ET_DYN) processes never activate the DBT and run 100% natively.
 * Only when loader.c encounters a non-PIE ET_EXEC mapped below 0x100000000
 * does the process enter DBT mode:
 *   - Low-4GB guest virtual addresses [0x10000 .. 0x100000000) are backed by
 *     a shadow host window at [g_dbt_low_base .. g_dbt_low_base + 0x100000000).
 *   - High guest addresses (>= 0x100000000: ld.so, libc.so, mmap, stack) are
 *     1:1 identity-mapped.
 *   - All ALU, FP, NEON/SIMD, and [sp, #imm] stack instructions are copied 1:1
 *     verbatim; non-SP memory ops get a 4-instruction flag-preserving address
 *     check; branches and syscalls run via an 8192-entry inline hash cache.
 */
#ifndef ILX_DBT_ARM64_H
#define ILX_DBT_ARM64_H

#include <stdint.h>
#include <stddef.h>

#ifdef __aarch64__

/* Shadow window base used for backing guest addresses < 4 GB.
   - iOS:   0xe00000000 (4 GB window 0xe00000000..0xf00000000, right below 60 GB,
                         leaving 0x2c0000000..0xde0000000 = 44.5 GB contiguous VA
                         around 0x800000000 for 32 GB-aligned JS heaps like Bun/claude!)
   - macOS: 0x500000000000 (4 GB window 0x500000000000..0x500100000000, safely above
                            Apple Silicon's GPU carveout and below ILX_PIE_BASE) */
#ifdef ILX_IOS
#define ILX_DBT_LOW_BASE_DEFAULT 0xe00000000ULL
#else
#define ILX_DBT_LOW_BASE_DEFAULT 0x400000000000ULL
#endif

/* Returns non-zero if this process is running in non-PIE DBT mode. */
int ilx_dbt_active(void);

/* Enable DBT mode and return the shadow base (maps a PROT_NONE guard at
   [low_base, low_base + 0x10000) so NULL derefs still fault). */
uint64_t ilx_dbt_enable(void);

/* Current shadow base (0 when DBT is inactive). */
uint64_t ilx_dbt_low_base(void);

/* Translate a guest VA to a host pointer/address (identity if >= 4 GB or NULL page). */
static inline uint64_t ilx_dbt_va_to_host(uint64_t va)
{
    uint64_t base = ilx_dbt_low_base();
    if (base && va >= 0x10000ULL && va < 0x100000000ULL)
        return va + base;
    return va;
}

/* Invalidate cached translated blocks overlapping [lo, hi) (called on munmap/mprotect). */
void ilx_dbt_invalidate(uint64_t lo, uint64_t hi);

/* Notify DBT that a guest stack pointer < 4 GB (e.g. .bss sigaltstack) is in use,
   switching [sp, #imm] translation from 1:1 native fast-path to full window translation. */
void ilx_dbt_note_low_sp(uint64_t sp);

/* Reset DBT mutexes in a forked child process. */
void ilx_dbt_fork_child(void);

/* Enter DBT execution for the main thread (never returns). */
void ilx_dbt_run(uint64_t guest_entry, uint64_t guest_sp, uint64_t guest_x0, uint64_t guest_tp);

/* Enter DBT execution for a cloned worker thread (never returns). */
void ilx_dbt_run_thread(const uint64_t *regs, uint64_t guest_pc, uint64_t guest_sp,
                        uint64_t guest_x0, uint64_t guest_tp);

/* Signal/fault integration helpers (lock-free, signal-handler safe). */
int      ilx_dbt_in_code_cache(uint64_t host_pc);
uint64_t ilx_dbt_indirect_stub(void);
uint64_t ilx_dbt_host_pc_to_guest(uint64_t host_pc);
void     ilx_dbt_ctx_read_gx(uint64_t ctx_ptr, uint64_t gx_out[3]);
void     ilx_dbt_ctx_write_gx(uint64_t ctx_ptr, const uint64_t gx_in[3]);
int      ilx_dbt_wx_race_recover(uint64_t host_pc);

/* Implemented in trap.c: execute a Linux syscall on behalf of DBT. */
long ilx_trap_dispatch_dbt(uint64_t nr, uint64_t *a, uint64_t guest_pc,
                           uint64_t *regs_x, uint64_t *vregs, uint64_t *nzcv_io,
                           uint64_t *sp_io, uint64_t *pc_io, uint64_t *tpidr_io,
                           int *exited_out, int *exit_code_out);

#else /* !__aarch64__ */

static inline int ilx_dbt_active(void) { return 0; }
static inline uint64_t ilx_dbt_low_base(void) { return 0; }
static inline uint64_t ilx_dbt_va_to_host(uint64_t va) { return va; }
static inline void ilx_dbt_invalidate(uint64_t lo, uint64_t hi) { (void)lo; (void)hi; }
static inline void ilx_dbt_note_low_sp(uint64_t sp) { (void)sp; }
static inline int ilx_dbt_in_code_cache(uint64_t host_pc) { (void)host_pc; return 0; }
static inline uint64_t ilx_dbt_indirect_stub(void) { return 0; }
static inline uint64_t ilx_dbt_host_pc_to_guest(uint64_t host_pc) { return host_pc; }
static inline void ilx_dbt_ctx_read_gx(uint64_t c, uint64_t o[3]) { (void)c; o[0]=o[1]=o[2]=0; }
static inline void ilx_dbt_ctx_write_gx(uint64_t c, const uint64_t i[3]) { (void)c; (void)i; }
static inline int  ilx_dbt_wx_race_recover(uint64_t host_pc) { (void)host_pc; return 0; }

#endif /* __aarch64__ */

#endif /* ILX_DBT_ARM64_H */
