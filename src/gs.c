/*
 * gs.c - the %gs (TLS) plumbing.
 *
 * 64-bit macOS gives userland no way to set the %fs base, but %gs is fair game:
 *
 *   set:  machdep syscall `thread_fast_set_cthread_self64` = class 3, number 3
 *   get:  thread_info(THREAD_IDENTIFIER_INFO).thread_handle
 *
 * (Same pair Wine uses; the private libSystem wrapper `_thread_set_tsd_base`
 * only exists from 10.12 on, so 10.8 must go through the raw syscall.)
 *
 * So a Linux guest gets its TLS by pointing %gs at the guest's thread pointer
 * and rewriting the FS prefix (0x64) of its instructions to the GS prefix
 * (0x65).  While guest code runs, %gs is the guest's; whenever our runtime needs
 * Darwin libc it swaps back to this thread's Darwin TCB first.
 */
#include "ilx.h"
#include "dbt_arm64.h"

#include <mach/mach.h>
#include <mach/thread_act.h>
#include <mach/thread_info.h>
#include <pthread.h>
#include <sys/mman.h>
#include <mach/mach.h>

#define ILX_MACHDEP_thread_fast_set_cthread_self64 3

static uint64_t g_host_tcb;     /* this thread's Darwin TCB (gs base) */

/*
 * NOTE: this is a Mach RPC, and it must never be called from a signal handler.
 * libSystem keeps MIG's reply port in the thread's TSD, so a MIG call made while
 * another one is in flight spins forever in _mig_get_reply_port -- which is
 * exactly what happened when this was called (just to log %gs) from ilx_fault
 * while it was nested inside ilx_trap's own mach_vm_region call.  Handlers use
 * the cached ilx_gs_host() instead.
 */
uint64_t ilx_gs_base_get(void)
{
#ifdef __aarch64__
    uint64_t v = 0;
    __asm__ volatile("mrs %0, tpidrro_el0" : "=r"(v));
    return v & ~7ULL;
#else
    struct thread_identifier_info ti;
    mach_msg_type_number_t cnt = THREAD_IDENTIFIER_INFO_COUNT;
    mach_port_t self = mach_thread_self();
    kern_return_t kr = thread_info(self, THREAD_IDENTIFIER_INFO, (thread_info_t)&ti, &cnt);
    mach_port_deallocate(mach_task_self(), self);
    return kr == KERN_SUCCESS ? (uint64_t)ti.thread_handle : 0;
#endif
}

/*
 * A short history of the %gs base, kept in memory rather than printed.
 *
 * Printing it changes the timing, and the bug this is for -- a fork child that
 * sometimes comes up with %gs = 0 and dies on its own stack canary at address
 * 0x28 -- goes away when the timing changes.  So the last few values are kept in
 * a ring and dumped by the fault reporter, which runs after the fact.
 */
#define ILX_GS_LOG 64
typedef struct { uint64_t base; uint64_t extra; uint64_t pid; int what; int ret; } gs_rec;
static gs_rec  g_gslog[ILX_GS_LOG];
static unsigned g_gslog_n;

/* what: 1 = ilx_gs_base_set, 2 = the trap epilogue's chosen value */
void ilx_gs_note(int what, uint64_t base, uint64_t extra, int ret)
{
    unsigned i = __sync_fetch_and_add(&g_gslog_n, 1) % ILX_GS_LOG;
    g_gslog[i].base = base;
    g_gslog[i].extra = extra;
    g_gslog[i].pid = 0;          /* not getpid(): this runs on every trap */
    g_gslog[i].what = what;
    g_gslog[i].ret = ret;
}

void ilx_gs_dump(void)
{
    ilx_rt_puts("[ilx] last %gs settings (what: 1=set 2=epilogue):\n");
    unsigned n = g_gslog_n < ILX_GS_LOG ? g_gslog_n : ILX_GS_LOG;
    for (unsigned k = 1; k <= n; k++) {
        gs_rec *r = &g_gslog[(g_gslog_n - k) % ILX_GS_LOG];
        ilx_rt_puts("    pid "); ilx_rt_dec((long)r->pid);
        ilx_rt_puts(r->what == 2 ? " epilogue chosen=" : " set=");
        ilx_rt_hex(r->base);
        if (r->what == 2) { ilx_rt_puts(" rsp="); ilx_rt_hex(r->extra); }
        else {
            ilx_rt_puts(" ret="); ilx_rt_dec(r->ret);
            if (r->extra) { ilx_rt_puts(" caller="); ilx_rt_hex(r->extra); }
        }
        ilx_rt_puts("\n");
    }
}

void ilx_gs_base_set(uint64_t base)
{
#ifdef __aarch64__
    /* In non-PIE DBT mode, guest TPIDR_EL0 is virtualized inside dbt_ctx->tpidr
       and translated code calls Darwin libsystem_pthread / libc directly via
       ilx_dbt_lookup_c / ilx_dbt_syscall_c. Hardware tpidrro_el0 MUST remain
       Darwin's real host TCB at all times! */
    if (ilx_dbt_active()) return;
#endif
    /*
     * A base of 0 is never right, and applying it is fatal: the guest's next
     * stack-canary read lands on address 0x28 and the process dies a long way
     * from whatever passed it.  Every caller here means "point this thread at a
     * thread-control block", so a zero is a bug in the caller -- say so and
     * leave the thread alone.  (A lookup that fails is the usual source; the
     * callers that can fail now fall back to the process-wide value instead.)
     */
    if (base == 0) {
        ilx_gs_note(1, 0, (uint64_t)(uintptr_t)__builtin_return_address(0), 0);
        return;
    }
#ifdef __aarch64__
    register uint64_t r0 __asm__("x0") = base;
    register uint64_t r3 __asm__("x3") = 2; /* thread_set_tsd_base */
    register uint64_t r16 __asm__("x16") = 0x80000000ULL;
    __asm__ volatile("svc #0x80" : "+r"(r0) : "r"(r3), "r"(r16) : "memory", "cc");
    ilx_gs_note(1, base, 0, (int)r0);
#else
    long r = ilx_raw1(ILX_CLASS_MACHDEP | ILX_MACHDEP_thread_fast_set_cthread_self64, (long)base);
    ilx_gs_note(1, base, 0, (int)r);
#endif
}

/*
 * A scratch TLS block for the guest, installed before it sets up its own.
 *
 * NOT ENABLED by default (ILX_SCRATCH_TLS=1 turns it on): with it on, the
 * dynamic-program crash it was written for moves further along but *fork*
 * stops working -- `echo hi | cat` in the busybox shell hangs -- so whatever it
 * fixes, it breaks more.  The underlying finding is real and worth keeping:
 * before the guest installs its thread pointer, its %fs-relative accesses have
 * been rewritten to %gs and land in Darwin's TCB, corrupting it (that is why
 * xz died with a lock pointer of 0x10 inside OSSpinLockLock).  On Linux those
 * accesses would fault against %fs=0.  The fix has to come without disturbing
 * fork -- most likely by giving each *thread* (not the process) a scratch block
 * whose self pointer is itself, see below.
 *
 * Until ld.so (or a static program's startup) calls arch_prctl(SET_FS), the
 * guest has no thread pointer -- on Linux %fs is 0 and any %fs-relative access
 * faults, but here the FS prefixes were rewritten to GS, so those accesses
 * would land in *Darwin's* TCB and quietly corrupt it.  That is what killed
 * every dynamically linked program that used threads: xz made two syscalls
 * (brk, access) and then died inside Darwin's fprintf with a NULL dereference,
 * because the guest had written over the TCB our own libc calls depend on.
 *
 * Pointing %gs at a zeroed block of our own gives those early accesses harmless
 * memory to hit, and the real thread pointer replaces it a moment later.
 */
static char *g_scratch_tls;

uint64_t ilx_gs_scratch_tls(void)
{
    if (!g_scratch_tls) {
        g_scratch_tls = mmap(NULL, 64 * 1024, PROT_READ | PROT_WRITE,
                             MAP_PRIVATE | MAP_ANON, -1, 0);
        if (g_scratch_tls == MAP_FAILED) { g_scratch_tls = 0; return 0; }
    }
    uint64_t tp = (uint64_t)(uintptr_t)(g_scratch_tls + 32 * 1024);  /* room either way */
    /* It has to *look* like a thread control block.  glibc reads the self
       pointer out of %fs:0x10 and uses it as the base for its own fields
       (`mov %fs:0x10,%rdx; mov %rcx,0x2c0(%rdx)` is the instruction pair that
       found this), so a zeroed block turns into a NULL dereference at 0x2c0. */
    *(uint64_t *)(uintptr_t)(tp + 0x00) = tp;      /* tcb  */
    *(uint64_t *)(uintptr_t)(tp + 0x10) = tp;      /* self */
    *(uint64_t *)(uintptr_t)(tp + 0x28) = 0;       /* stack guard: any value */
    return tp;
}

void ilx_gs_cache_host(void) { g_host_tcb = ilx_gs_base_get(); }
uint64_t ilx_gs_host(void)   { return g_host_tcb; }

void ilx_gs_to_host(void)  { if (g_host_tcb) ilx_gs_base_set(g_host_tcb); }
void ilx_gs_to_guest(void) { }
