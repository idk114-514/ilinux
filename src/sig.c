/*
 * sig.c - Linux signals for the guest.
 *
 * A guest process *is* a Darwin process, so its signals are real Darwin
 * signals; what has to be translated is the interface around them.  Two things
 * differ:
 *
 *   - the numbers.  Linux 10 is SIGUSR1, Darwin 10 is SIGBUS; Linux 17 is
 *     SIGCHLD, Darwin 17 is SIGSTOP.  Both tables are below, and they are the
 *     part of this file that is easiest to get wrong (the first version of the
 *     kill() table mapped Linux SIGUSR1 onto Darwin SIGBUS, i.e. "raise(USR1)"
 *     killed the process).
 *
 *   - the frame a handler sees.  Linux passes (signum, siginfo, ucontext) with
 *     the return address of the signal frame pointing at a *restorer* that
 *     issues rt_sigreturn.  We build exactly that frame on the guest stack and
 *     rewrite the Darwin ucontext so that returning from our own handler lands
 *     in the guest's handler -- see ilx_sig_deliver().
 *
 *      guest code --- signal arrives ---> our Darwin handler
 *                                            | builds a Linux rt_sigframe on
 *                                            | the guest stack, points the
 *                                            | Darwin ucontext at the handler
 *                                            v
 *      guest handler runs, returns to __restore_rt, which is `int3;nop` after
 *      rewriting, so it traps -> rt_sigreturn (15) -> ilx_sig_return() puts the
 *      interrupted state back into the ucontext -> the guest resumes where it
 *      was.
 *
 * The mask and the pending set are ours, not Darwin's: the guest's view of
 * blocked signals has to survive the fact that Darwin renumbers them and has
 * its own opinion about which ones are pending.  Every async signal that
 * arrives while the guest has it blocked is remembered here and delivered at
 * the end of the next trap (or when the guest unblocks it).
 *
 * Like trap.c, this runs with the guest's %gs installed, so it may not call
 * Darwin libc except where it has first switched back to the Darwin TCB.
 */
#include "ilx.h"
#include "dbt_arm64.h"

#include <signal.h>
#include <setjmp.h>
#include <ucontext.h>
#include <errno.h>
#include <string.h>
#include <stdio.h>
#include <poll.h>
#include <sys/time.h>
#include <sys/mman.h>

/* ------------------------------------------------------- number translation */

/* Index = Linux signal number (asm-generic/signal.h).  Entries 33..64 are the
   realtime signals; they stay zero (Darwin has none) and are accepted and
   remembered in g_act so that runtimes which install handlers for all 64
   signals -- Go does exactly this -- do not die at startup. */
static const int lx2darwin[65] = {
    /*  0 */ 0,
    /*  1 HUP    */  1,
    /*  2 INT    */  2,
    /*  3 QUIT   */  3,
    /*  4 ILL    */  4,
    /*  5 TRAP   */  5,
    /*  6 ABRT   */  6,
    /*  7 BUS    */ 10,   /* Darwin 7 is EMT */
    /*  8 FPE    */  8,
    /*  9 KILL   */  9,
    /* 10 USR1   */ 30,
    /* 11 SEGV   */ 11,
    /* 12 USR2   */ 31,
    /* 13 PIPE   */ 13,
    /* 14 ALRM   */ 14,
    /* 15 TERM   */ 15,
    /* 16 STKFLT */  0,   /* no Darwin equivalent */
    /* 17 CHLD   */ 20,
    /* 18 CONT   */ 19,
    /* 19 STOP   */ 17,
    /* 20 TSTP   */ 18,
    /* 21 TTIN   */ 21,
    /* 22 TTOU   */ 22,
    /* 23 URG    */ 16,
    /* 24 XCPU   */ 24,
    /* 25 XFSZ   */ 25,
    /* 26 VTALRM */ 26,
    /* 27 PROF   */ 27,
    /* 28 WINCH  */ 28,
    /* 29 IO     */ 23,
    /* 30 PWR    */  0,   /* Darwin has no SIGPWR.  It must not borrow a
                            number: 30 is Darwin's SIGUSR1, and "arming" a
                            no-op SIGPWR while a program changes its mask
                            then resets the real SIGUSR1 disposition to
                            SIG_DFL -- so an unrelated block/unblock could
                            turn a later SIGUSR1 into the default (fatal)
                            action.  No Darwin signal, no disposition. */
    /* 31 SYS    */ 12,
    /* 32       */  0,   /* Linux 32+ are the realtime signals */
};

/* Index = Darwin signal number (sys/signal.h). */
static const int darwin2lx[32] = {
    /*  0 */ 0,
    /*  1 HUP   */  1,
    /*  2 INT   */  2,
    /*  3 QUIT  */  3,
    /*  4 ILL   */  4,
    /*  5 TRAP  */  5,
    /*  6 ABRT  */  6,
    /*  7 EMT   */  0,   /* no Linux equivalent */
    /*  8 FPE   */  8,
    /*  9 KILL  */  9,
    /* 10 BUS   */  7,
    /* 11 SEGV  */ 11,
    /* 12 SYS   */ 31,   /* Linux has SIGSYS at 31 (and at 12, which is USR2) */
    /* 13 PIPE  */ 13,
    /* 14 ALRM  */ 14,
    /* 15 TERM  */ 15,
    /* 16 URG   */ 23,
    /* 17 STOP  */ 19,
    /* 18 TSTP  */ 20,
    /* 19 CONT  */ 18,
    /* 20 CHLD  */ 17,
    /* 21 TTIN  */ 21,
    /* 22 TTOU  */ 22,
    /* 23 IO    */ 29,
    /* 24 XCPU  */ 24,
    /* 25 XFSZ  */ 25,
    /* 26 VTALRM*/ 26,
    /* 27 PROF  */ 27,
    /* 28 WINCH */ 28,
    /* 29 INFO  */  0,   /* Darwin-only */
    /* 30 USR1  */ 10,
    /* 31 USR2  */ 12,
};

int ilx_sig_lx_to_darwin(int l)  { return (l >= 1 && l <= 64) ? lx2darwin[l] : 0; }
int ilx_sig_darwin_to_lx(int d)  { return (d >= 0 && d < 32) ? darwin2lx[d] : 0; }

/* ---------------------------------------------------- guarded memory access
 *
 * PTRACE_PEEKDATA/POKEDATA take an address from the *tracer*.  Linux answers
 * EIO when it is not readable; here the read happens in the tracee's own
 * address space, so a bad address would fault the runtime itself -- which is
 * exactly what killed gdb: it probed an unrelocated breakpoint address
 * (0x776f0), the dereference faulted, and the fault reporter took the whole
 * process down.  These two helpers do the access under a sigsetjmp guard; the
 * fault handler longjmps back here when the probe is active. */
static sigjmp_buf g_probe_jb;
static volatile sig_atomic_t g_probe_on;
static volatile uint64_t g_probe_tid;

int ilx_probe_fault(int sig)
{
    if (!g_probe_on) return 0;
    uint64_t tid = g_probe_tid;
    if (tid && tid != (uint64_t)ilx_raw0(ILX_CLASS_UNIX | 372 /* thread_selfid */))
        return 0;
    g_probe_on = 0;
    g_probe_tid = 0;
    siglongjmp(g_probe_jb, sig ? sig : 1);
}

int ilx_mem_read(uint64_t addr, uint64_t *out)
{
    int r = sigsetjmp(g_probe_jb, 1);
    if (r) return -1;
    g_probe_tid = (uint64_t)ilx_raw0(ILX_CLASS_UNIX | 372 /* thread_selfid */);
    g_probe_on = 1;
    *out = *(volatile uint64_t *)(uintptr_t)addr;
    g_probe_on = 0;
    g_probe_tid = 0;
    return 0;
}

int ilx_mem_write(uint64_t addr, uint64_t val)
{
    int r = sigsetjmp(g_probe_jb, 1);
    if (r) return -1;
    g_probe_tid = (uint64_t)ilx_raw0(ILX_CLASS_UNIX | 372 /* thread_selfid */);
    g_probe_on = 1;
    *(volatile uint64_t *)(uintptr_t)addr = val;
    g_probe_on = 0;
    g_probe_tid = 0;
    return 0;
}

#if defined(__aarch64__) && defined(ILX_IOS)
/* Fault-guarded runtime self-test of genuine RWX code execution and in-place
   rewriting on iOS.  Returns 1 only if writing + executing + rewriting without
   mprotect succeeds with zero faults; returns 0 if PPL/W^X traps. */
int ilx_probe_rwx_page(void *page)
{
    uint32_t *code = (uint32_t *)page;
    if (sigsetjmp(g_probe_jb, 1) != 0) {
        g_probe_on = 0;
        g_probe_tid = 0;
        return 0;
    }
    g_probe_tid = (uint64_t)ilx_raw0(ILX_CLASS_UNIX | 372 /* thread_selfid */);
    g_probe_on = 1;
    code[0] = 0x52800540u; /* mov w0, #42 */
    code[1] = 0xd65f03c0u; /* ret */
    __builtin___clear_cache((char *)code, (char *)(code + 2));
    int (*fn)(void) = (int (*)(void))(void *)code;
    int r1 = fn();
    code[0] = 0x52800c60u; /* mov w0, #99 */
    __builtin___clear_cache((char *)code, (char *)(code + 2));
    int r2 = fn();
    g_probe_on = 0;
    g_probe_tid = 0;
    return (r1 == 42 && r2 == 99) ? 1 : 0;
}
#endif

/* The five signals whose Darwin disposition belongs to the runtime, not to the
   guest: they are how the guest's traps and faults reach us at all.  A guest
   handler for one of them is delivered by ilx_fault()/ilx_trap() instead. */
static int is_runtime_signal(int d)
{
    return d == SIGTRAP || d == SIGSEGV || d == SIGBUS || d == SIGILL || d == SIGFPE;
}

/* --------------------------------------------------------------- Linux ABI */

#define LX_SIG_DFL 0
#define LX_SIG_IGN 1

#define LX_SA_NOCLDSTOP 0x00000001
#define LX_SA_NOCLDWAIT 0x00000002
#define LX_SA_SIGINFO   0x00000004
#define LX_SA_RESTORER  0x04000000
#define LX_SA_ONSTACK   0x08000000
#define LX_SA_RESTART   0x10000000
#define LX_SA_NODEFER   0x40000000
#define LX_SA_RESETHAND 0x80000000

#define LX_SS_ONSTACK 1
#define LX_SS_DISABLE 2

#define LX_SIG_BLOCK   0
#define LX_SIG_UNBLOCK 1
#define LX_SIG_SETMASK 2

#define LX_SI_USER  0
#define LX_SI_TKILL (-6)

/* Linux signal numbers we name here. */
#define LX_SIGKILL 9
#define LX_SIGSTOP 19
#define LX_SIGCHLD 17
#define LX_SIGURG  23
#define LX_SIGTTIN 21
#define LX_SIGTTOU 22
#define LX_SIGSEGV 11
#define LX_SIGBUS  7
#define LX_SIGILL  4
#define LX_SIGFPE  8
#define LX_SIGTRAP 5

/*
 * The kernel's rt_sigframe, measured against a real Linux/x86_64 kernel (see
 * the frame probe in scripts/): `pretcode` first, then ucontext, then siginfo,
 * then the 64-byte-aligned fpstate.  The handler is entered with %rsp pointing
 * at pretcode, which is why the frame must be 8 mod 16.
 */
#ifdef __aarch64__
/*
 * Linux aarch64 rt_sigframe layout (arch/arm64/kernel/signal.c):
 *   +0    siginfo_t info       (128 bytes)
 *   +128  ucontext_t uc:
 *           +0    uc_flags     (8)
 *           +8    uc_link      (8)
 *           +16   uc_stack     (24: ss_sp +0, ss_flags +8, ss_size +16)
 *           +40   uc_sigmask   (128)
 *           +176  uc_mcontext  (16-byte aligned: fault_addr +0, regs[31] +8,
 *                               sp +256, pc +264, pstate +272, __reserved +288)
 */
#define F_INFO       0
#define F_UC         128
#define F_UC_FLAGS   (F_UC + 0)
#define F_UC_LINK    (F_UC + 8)
#define F_UC_STACK   (F_UC + 16)
#define F_UC_SIGMASK (F_UC + 40)
#define F_UC_MCTX    (F_UC + 176)
#define F_END        (F_UC_MCTX + 288 + 544)   /* room for fpsimd_context + end */
#else
#define F_PRETCODE   0
#define F_UC         8
#define F_UC_FLAGS   (F_UC + 0)
#define F_UC_LINK    (F_UC + 8)
#define F_UC_STACK   (F_UC + 16)     /* stack_t: sp, flags, size */
#define F_UC_MCTX    (F_UC + 40)     /* 23 gregs, in sigcontext order */
#define F_UC_FPSTATE (F_UC_MCTX + 184)
#define F_UC_SIGMASK (F_UC + 296)
#define F_INFO       (F_UC + 304)
#define F_FPSTATE    (F_UC + 448)
#define F_END        (F_FPSTATE + 512 + 64)
#endif

/* gregs[] order, from <asm/sigcontext.h>. */
#define G_R8 0
#define G_RDI 8
#define G_RBP 10
#define G_RBX 11
#define G_RDX 12
#define G_RAX 13
#define G_RCX 14
#define G_RSP 15
#define G_RIP 16
#define G_EFL 17
#define G_CSGSFS 18
#define G_ERR 19
#define G_TRAPNO 20
#define G_CR2 22
#define G_N 23

/* ------------------------------------------------------------- guest state */

typedef struct {
    uint64_t handler;    /* user handler, SIG_DFL (0) or SIG_IGN (1)          */
    uint64_t flags;
    uint64_t restorer;   /* SA_RESTORER: where the handler returns to         */
    uint64_t mask;       /* signals blocked while the handler runs            */
} ilx_sigact;

static ilx_sigact g_act[65];          /* 1..64, realtime signals included */
static uint64_t   g_mask;             /* blocked, Linux numbering -- main thread */

/* Linux signal masks are per thread.  The main thread's lives in g_mask; a
   guest thread's in its ilx_thread record, found by the interrupted stack
   pointer (the same lookup the %gs switching uses).  An unknown stack (the
   runtime's own, a guest on its own sigaltstack) falls back to the main
   thread's mask. */
static uint64_t *mask_slot(uint64_t rsp)
{
    uint64_t *s = ilx_thread_mask_slot(rsp);
    return s ? s : &g_mask;
}

/* Would any thread take a signal in this pending set?  For process-directed
   signals Linux answers yes if at least one thread does not block it. */
static int process_allows(uint64_t pending)
{
    if (pending & ~g_mask) return 1;
    return ilx_thread_mask_any_allows(pending);
}
static uint64_t   g_pending;          /* arrived while blocked / in a handler */
/* Signals that must be delivered even though the guest has them blocked: this
   is how sigsuspend's "run the handler, then return with the old mask" is
   honoured, since our delivery point is the trap exit, after the mask is back. */
static uint64_t   g_force;
static ilx_siginfo g_pend_info[65];

/* The guest's sigaltstack is per thread (see ilx.h); this is the main one. */
static struct ilx_altstack g_alt_main;
static struct ilx_altstack *alt_for(uint64_t rsp)
{
    struct ilx_altstack *a = ilx_thread_altstack(rsp);
    return a ? a : &g_alt_main;
}

/*
 * The runtime's own signal stack: every handler runs on it, so a guest that
 * faults with a wrecked %rsp (stack overflow, wild pointer) still has a valid
 * stack to be reported from, or to run the guest's own handler on.
 *
 * It is mapped rather than a .bss array so that a guard page can sit under it.
 * That matters: this stack lives inside ilinux's own image, so overrunning it
 * silently corrupts the runtime's globals -- which is exactly what a stray
 * "signal delivered while the runtime was running" looked like (garbage
 * syscall numbers, a trace buffer writing 100 KB of memory to stderr).  With
 * the guard page an overrun is an immediate, attributable fault instead.
 */
#define RT_STACK_SIZE (256 * 1024)
static char  *g_rt_stack;               /* the main thread's */
static size_t g_rt_stack_size;
static uint64_t g_rt_stack_lo, g_rt_stack_hi;

/* Every guest thread needs its own Darwin signal stack: two threads trapping
   at once on one stack would build their frames over each other.  The main
   thread's is g_rt_stack; thread_main allocates one per guest thread. */
#define RT_MAX ILX_THREAD_SLOTS
static struct { uint64_t lo, hi; } g_rt_ranges[RT_MAX];
static int g_rt_n;                      /* high-water mark; main range is slot 0 */

static int rt_range_add(uint64_t lo, uint64_t hi)
{
    for (int i = 1; i < RT_MAX; i++) {
        if (__sync_bool_compare_and_swap(&g_rt_ranges[i].hi, 0, hi)) {
            g_rt_ranges[i].lo = lo;
            if (i + 1 > g_rt_n) g_rt_n = i + 1;
            return i;
        }
    }
    return -1;
}
static uint64_t g_self_lo, g_self_hi;      /* ilinux's own image */

/* ------------------------------------------------------------------ output */

static void st(const char *s) { ilx_rt_puts(s); }
static void sx(uint64_t v)    { ilx_rt_hex(v); }
static void sd(long v)        { ilx_rt_dec(v); }

/* ILX_SIGTRACE=1: trace only the signal layer.  The full ILX_TRACE prints a
   line per syscall, which changes the very timing this is used to measure. */
static int g_sigtrace;
void ilx_sig_set_trace(int v) { g_sigtrace = v; }

/* ILX_SIGCHLD_DEBUG=1: log only SIGCHLD arrivals and deferrals.  Few lines, so
   it does not change the timing the way ILX_TRACE does. */
static int g_chld_dbg;
void ilx_sig_set_chld_debug(int v) { g_chld_dbg = v; }

/* Lines must reach stderr in one write: several guest threads run trap
   handlers at once, and a line assembled from many write() calls interleaves
   with theirs and becomes unreadable. */
static char *dbg_s(char *p, const char *s) { while (*s) *p++ = *s++; return p; }
static char *dbg_x(char *p, uint64_t v)
{
    p = dbg_s(p, "0x");
    for (int i = 0; i < 16; i++) {
        int d = (int)((v >> ((15 - i) * 4)) & 0xf);
        *p++ = (char)(d < 10 ? '0' + d : 'a' + d - 10);
    }
    return p;
}
static char *dbg_d(char *p, long v)
{
    char t[24]; int i = 23; t[i] = 0;
    int neg = v < 0; unsigned long u = neg ? (unsigned long)-v : (unsigned long)v;
    if (!u) t[--i] = '0';
    while (u) { t[--i] = (char)('0' + (u % 10)); u /= 10; }
    if (neg) t[--i] = '-';
    while (t[i]) *p++ = t[i++];
    return p;
}
static void dbg_flush(char *b, char *p)
{
    ilx_raw3(ILX_CLASS_UNIX | ILX_SYS_write, 2, (long)(uintptr_t)b, (long)(p - b));
}

static void chld_dbg(const char *what, uint64_t rsp)
{
    if (!g_chld_dbg) return;
    char b[192], *p = b;
    p = dbg_s(p, "[ilx] chld "); p = dbg_s(p, what);
    p = dbg_s(p, " rsp="); p = dbg_x(p, rsp);
    p = dbg_s(p, " in_trap="); p = dbg_d(p, ilx_in_trap());
    p = dbg_s(p, " delivering="); p = dbg_d(p, ilx_thread_delivering());
    p = dbg_s(p, " pending="); p = dbg_x(p, g_pending);
    p = dbg_s(p, " mask="); p = dbg_x(p, g_mask);
    p = dbg_s(p, " nr="); p = dbg_d(p, ilx_trap_current_nr());
    p = dbg_s(p, "\n");
    dbg_flush(b, p);
}

static void sig_trace(const char *what, int lx)
{
    if (!g_sigtrace && !ilx_trace_on()) return;
    st("[ilx] sig "); st(what); st(" ");
    sd(lx); st("\n");
}

/* Linux does not queue a second instance of a standard signal that is already
   pending: the first one keeps its siginfo. */
static void queue_signal(const ilx_siginfo *info, uint64_t mask)
{
    int lx = info->lx_sig;
    if (lx < 1 || lx > 64) return;
    /* A signalfd that covers a signal the guest has blocked consumes it: the
       record goes to the descriptor and the signal never becomes pending for
       a handler.  (Unblocked signals are delivered normally, as on Linux.) */
    if ((mask & (1ULL << (lx - 1))) && ilx_signalfd_push(lx, info)) {
        sig_trace("signalfd", lx);
        return;
    }
    if (!(g_pending & (1ULL << (lx - 1)))) g_pend_info[lx] = *info;
    g_pending |= 1ULL << (lx - 1);
}

/* --------------------------------------------------------------- the frame */

#ifndef __aarch64__
static void gregs_from_darwin(uint64_t *g, const x86_thread_state64_t *r)
{
    memset(g, 0, sizeof(uint64_t) * G_N);
    g[0]  = r->__r8;  g[1]  = r->__r9;  g[2]  = r->__r10; g[3]  = r->__r11;
    g[4]  = r->__r12; g[5]  = r->__r13; g[6]  = r->__r14; g[7]  = r->__r15;
    g[8]  = r->__rdi; g[9]  = r->__rsi;
    g[G_RBP] = r->__rbp; g[G_RBX] = r->__rbx;
    g[G_RDX] = r->__rdx; g[G_RAX] = r->__rax; g[G_RCX] = r->__rcx;
    g[G_RSP] = r->__rsp; g[G_RIP] = r->__rip; g[G_EFL] = r->__rflags;
    g[G_CSGSFS] = 0x33;             /* what Linux puts there; nothing reads it */
}

static void gregs_to_darwin(x86_thread_state64_t *r, const uint64_t *g)
{
    r->__r8 = g[0];  r->__r9 = g[1];  r->__r10 = g[2]; r->__r11 = g[3];
    r->__r12 = g[4]; r->__r13 = g[5]; r->__r14 = g[6]; r->__r15 = g[7];
    r->__rdi = g[8]; r->__rsi = g[9];
    r->__rbp = g[G_RBP]; r->__rbx = g[G_RBX];
    r->__rdx = g[G_RDX]; r->__rax = g[G_RAX]; r->__rcx = g[G_RCX];
    r->__rsp = g[G_RSP]; r->__rip = g[G_RIP]; r->__rflags = g[G_EFL];
}
#endif

/* Plausible guest address for a signal frame?  Anything in ilinux's own image
   is not: a garbage %rsp would otherwise have us write the frame over our own
   text, our globals, or the very stack we are standing on. */
static int plausible(uint64_t a)
{
    if (a < 0x10000 || a >= 0x800000000000ULL) return 0;
    if (g_self_hi && a >= g_self_lo && a < g_self_hi) return 0;
    for (int i = 0; i < g_rt_n && i < RT_MAX; i++)
        if (g_rt_ranges[i].hi && a >= g_rt_ranges[i].lo && a < g_rt_ranges[i].hi) return 0;
    return 1;
}

static void bad_frame(const char *what, uint64_t a)
{
    if (!ilx_trace_on()) return;
    st("[ilx] sig: "); st(what); st(" at "); sx(a); st(" -- refused\n");
}

/*
 * Build the Linux rt_sigframe on the guest stack and point the Darwin
 * ucontext at the guest's handler.  Returns 0 when the signal was delivered
 * (or queued because the guest has it blocked), -1 when there is no handler
 * and the caller must fall back to the default action.
 */
int ilx_sig_deliver(const ilx_siginfo *si, ucontext_t *uc, int force)
{
    int lx = si->lx_sig;
    if (lx < 1 || lx > 64) return -1;

#ifdef __aarch64__
    arm_thread_state64_t *r = &uc->uc_mcontext->__ss;
    uint64_t cur_sp = r->__sp;
    uint64_t cur_pc = r->__pc;
#else
    x86_thread_state64_t *r = &uc->uc_mcontext->__ss;
    uint64_t cur_sp = r->__rsp;
    uint64_t cur_pc = r->__rip;
#endif
    ilx_sigact *act = &g_act[lx];
    uint64_t *slot = mask_slot(cur_sp);      /* the interrupted thread's */

    if (!force && (*slot & (1ULL << (lx - 1)))) {
        queue_signal(si, *slot);
        sig_trace("queued (blocked)", lx);
        return 0;
    }

    if (lx == LX_SIGCHLD && g_chld_dbg) chld_dbg("delivering", cur_sp);
    if (act->handler <= LX_SIG_IGN) return -1;          /* DFL or IGN */

    int on_alt = 0;
    struct ilx_altstack *alt = alt_for(cur_sp);
    uint64_t top = cur_sp;
    if ((act->flags & LX_SA_ONSTACK) && alt->size && alt->active == 0) {
        top = alt->sp + alt->size;
        on_alt = 1;
        alt->active = 1;
    } else {
        top -= 128;                    /* red zone / safety margin */
    }
    if (!plausible(top)) {
        if (ilx_trace_on()) {
            st("[ilx] sig: frame top "); sx(top);
            st(" sig "); sd(lx);
            st(" flags "); sx(act->flags);
            st(" sp "); sx(cur_sp);
            st(" alt "); sx(alt->sp); st("+"); sx(alt->size);
            st(" self "); sx(g_self_lo); st(".."); sx(g_self_hi);
            st(" rt "); sx(g_rt_stack_lo); st(".."); sx(g_rt_stack_hi);
            st("\n");
        }
        bad_frame("frame top", top);
        return -1;
    }
#ifdef __aarch64__
    uint64_t frame = (top - F_END) & ~15ULL;          /* 16-byte aligned */
#else
    uint64_t frame = ((top - F_END) & ~15ULL) - 8;    /* 8 mod 16, like Linux */
#endif
    if (!plausible(frame)) { bad_frame("frame", frame); return -1; }
    if (g_sigtrace) {
        char b[240], *p = b;
        p = dbg_s(p, "[ilx] frame tid="); p = dbg_d(p, (int)ilx_raw0(ILX_CLASS_UNIX | 372));
        p = dbg_s(p, " sig="); p = dbg_d(p, lx);
        p = dbg_s(p, " f="); p = dbg_x(p, frame);
        p = dbg_s(p, " ipc="); p = dbg_x(p, cur_pc);
        p = dbg_s(p, " isp="); p = dbg_x(p, cur_sp);
        p = dbg_s(p, " alt="); p = dbg_d(p, on_alt);
        p = dbg_s(p, "\n"); dbg_flush(b, p);
    }

    uint64_t restorer = act->restorer;
    if (!(act->flags & LX_SA_RESTORER) || !restorer) restorer = (uint64_t)(uintptr_t)ilx_sig_restorer;

    if (on_alt && frame < 0x100000000ULL)
        ilx_dbt_note_low_sp(frame);
    ilx_thread_deliver_inc();
    unsigned char *f = (unsigned char *)(uintptr_t)ilx_dbt_va_to_host(frame);
    memset(f, 0, F_END);

#ifdef __aarch64__
    *(uint64_t *)(f + F_UC_FLAGS) = 0;
    *(uint64_t *)(f + F_UC_LINK)  = 0;
    *(uint64_t *)(f + F_UC_STACK + 0)  = on_alt ? alt->sp : 0;
    *(uint32_t *)(f + F_UC_STACK + 8)  = on_alt ? LX_SS_ONSTACK : 0;
    *(uint64_t *)(f + F_UC_STACK + 16) = on_alt ? alt->size : 0;
    *(uint64_t *)(f + F_UC_SIGMASK)    = *slot;

    unsigned char *mc = f + F_UC_MCTX;
    *(uint64_t *)(mc + 0) = (uint64_t)(uintptr_t)si->addr;
    for (int i = 0; i < 29; i++) *(uint64_t *)(mc + 8 + i * 8) = r->__x[i];
    *(uint64_t *)(mc + 8 + 29 * 8) = r->__fp;
    *(uint64_t *)(mc + 8 + 30 * 8) = r->__lr;
    *(uint64_t *)(mc + 256) = r->__sp;
    *(uint64_t *)(mc + 264) = r->__pc;
    *(uint64_t *)(mc + 272) = (uint64_t)r->__cpsr;
    /* FPSIMD context record inside __reserved (+288) */
    unsigned char *fp = mc + 288;
    *(uint32_t *)(fp + 0) = 0x46508001u; /* FPSIMD_MAGIC */
    *(uint32_t *)(fp + 4) = 528;
    *(uint32_t *)(fp + 8) = uc->uc_mcontext->__ns.__fpsr;
    *(uint32_t *)(fp + 12) = uc->uc_mcontext->__ns.__fpcr;
    memcpy(fp + 16, uc->uc_mcontext->__ns.__v, 512);
    *(uint64_t *)(fp + 528) = 0;         /* end marker */
#else
    *(uint64_t *)(f + F_PRETCODE) = restorer;
    *(uint64_t *)(f + F_UC_FLAGS) = 0;
    *(uint64_t *)(f + F_UC_LINK)  = 0;
    *(uint64_t *)(f + F_UC_STACK + 0)  = on_alt ? alt->sp : 0;
    *(uint32_t *)(f + F_UC_STACK + 8)  = on_alt ? LX_SS_ONSTACK : 0;
    *(uint64_t *)(f + F_UC_STACK + 16) = on_alt ? alt->size : 0;

    uint64_t g[G_N];
    gregs_from_darwin(g, r);
    if (si->addr && (lx == LX_SIGSEGV || lx == LX_SIGBUS)) g[G_CR2] = (uint64_t)(uintptr_t)si->addr;
    if (lx == LX_SIGSEGV) g[G_TRAPNO] = 14;
    for (int i = 0; i < G_N; i++) *(uint64_t *)(f + F_UC_MCTX + i * 8) = g[i];
    *(uint64_t *)(f + F_UC_SIGMASK) = *slot;

    uint64_t fp = (frame + F_FPSTATE + 63) & ~63ULL;
    memset((void *)(uintptr_t)fp, 0, 512);
    *(uint16_t *)(uintptr_t)(fp + 0)  = 0x037f;      /* fcw   */
    *(uint32_t *)(uintptr_t)(fp + 24) = 0x1f80;      /* mxcsr */
    *(uint32_t *)(uintptr_t)(fp + 28) = 0xffff;      /* mxcsr_mask */
    *(uint64_t *)(f + F_UC_FPSTATE) = fp;
#endif

    /* siginfo_t, Linux layout. */
    unsigned char *info = f + F_INFO;
    *(int32_t *)(info + 0)  = lx;
    *(int32_t *)(info + 4)  = 0;
    *(int32_t *)(info + 8)  = si->code;
    if (lx == LX_SIGCHLD) {
        *(int32_t *)(info + 16) = si->from_pid;
        *(uint32_t *)(info + 20) = (uint32_t)si->uid;
        *(int32_t *)(info + 24) = si->status;
        *(int64_t *)(info + 32) = 0;                 /* si_utime */
        *(int64_t *)(info + 40) = 0;                 /* si_stime */
    } else if (si->code <= 0) {                      /* SI_USER/SI_TKILL */
        *(int32_t *)(info + 16) = si->from_pid;
        *(uint32_t *)(info + 20) = (uint32_t)si->uid;
        *(int64_t *)(info + 24) = si->value;
    } else {                                         /* fault */
        *(uint64_t *)(info + 16) = (uint64_t)(uintptr_t)si->addr;
    }

    uint64_t newmask = *slot | act->mask;
    if (!(act->flags & LX_SA_NODEFER)) newmask |= 1ULL << (lx - 1);
    *slot = newmask;
    if (act->flags & LX_SA_RESETHAND) { act->handler = LX_SIG_DFL; ilx_sig_arm(lx, *slot); }

#ifdef __aarch64__
    r->__pc   = act->handler;
    r->__sp   = frame;
    r->__lr   = restorer;
    r->__x[0] = (uint64_t)lx;
    r->__x[1] = frame + F_INFO;
    r->__x[2] = frame + F_UC;
#else
    r->__rip = act->handler;
    r->__rsp = frame;
    r->__rdi = (uint64_t)lx;
    r->__rsi = frame + F_INFO;
    r->__rdx = frame + F_UC;
#endif

    ilx_thread_deliver_dec();
    sig_trace("delivered", lx);
    return 0;
}

int ilx_sig_in_delivery(void) { return ilx_thread_delivering(); }

/* Is there a signal the guest would take right now (pending, not blocked)?
   A blocking wait must not sleep through it: the queue is ours, so the kernel
   cannot wake the call, and the guest's handler only runs at the next trap
   boundary.  The waits return EINTR instead, and the trap exit delivers it --
   exactly what a real signal arriving a few instructions later would have
   caused. */
int ilx_sig_pending_ready(void)
{
    int r = g_pending && process_allows(g_pending);
    if (r && g_chld_dbg) chld_dbg("pending-ready", 0);
    return r;
}

/* The guest's masks by thread.  ilx_sig_blocked() is what /proc/self/status
   reports (the main thread); the _for forms are what the syscalls use. */
uint64_t ilx_sig_blocked(void) { return g_mask; }
uint64_t ilx_sig_mask_for_rsp(uint64_t rsp) { return *mask_slot(rsp); }
uint64_t ilx_sig_blocked_for(uint64_t rsp) { return *mask_slot(rsp); }

/*
 * The kernel's tty layer consults the *thread's Darwin signal mask* directly:
 * with SIGTTOU blocked, tcsetpgrp from a background process group proceeds;
 * with SIGTTIN blocked, a background read fails with EIO.  Linux's tty layer
 * checks the same mask.  Our guest masks normally live in software only (every
 * signal must reach ilx_sig_async so it can be queued against the guest's own
 * dispositions), but these two must be visible to the kernel or job-control
 * shells cannot take the terminal back after a foreground job: bash blocks
 * SIGTTOU around tcsetpgrp, Darwin did not see the block, sent SIGTTOU
 * instead, returned EINTR; the terminal's foreground group stayed on the dead
 * child, the next read returned EIO, and bash reported it as EOF -- "exit"
 * without Ctrl-D.
 *
 * A sigprocmask() done inside the SIGTRAP handler does not survive the
 * handler's return (sigreturn restores the mask saved at entry).  The mask
 * saved in the trap's ucontext *is* what sigreturn applies, so these two bits
 * are written there at every trap exit.  A new thread applies its inherited
 * mask directly in thread_main, where it is not inside a signal handler.
 */
void ilx_sig_apply_tty_ucontext_mask(ucontext_t *uc)
{
    uint32_t bits = 0, want = 0;
    uint64_t lxmask = ilx_sig_mask_for_rsp(0);
    for (int lx = LX_SIGTTIN; lx <= LX_SIGTTOU; lx++) {
        int d = lx2darwin[lx];
        if (!d || d > 31) continue;
        uint32_t b = 1u << (d - 1);
        bits |= b;
        if (lxmask & (1ULL << (lx - 1))) want |= b;
    }
    uint32_t cur;                       /* Darwin's sigset_t is 32 bits */
    memcpy(&cur, &uc->uc_sigmask, sizeof cur);
    cur = (cur & ~bits) | want;
    memcpy(&uc->uc_sigmask, &cur, sizeof cur);
}

/* The same two bits applied directly to this thread's Darwin mask.  Only safe
   outside a signal handler -- thread_main is the one such place (a new thread
   inherits the guest mask from its creator). */
void ilx_sig_apply_tty_mask_now(uint64_t lxmask)
{
    static const int sigs[2] = { LX_SIGTTIN, LX_SIGTTOU };
    for (int i = 0; i < 2; i++) {
        int d = lx2darwin[sigs[i]];
        if (!d) continue;
        sigset_t s;
        sigemptyset(&s);
        sigaddset(&s, d);
        sigprocmask((lxmask & (1ULL << (sigs[i] - 1))) ? SIG_BLOCK : SIG_UNBLOCK, &s, NULL);
    }
}

void ilx_sig_set_blocked_for(uint64_t rsp, uint64_t m)
{
    *mask_slot(rsp) = m;
}

/* For the fault report: does the guest have somewhere for this signal to go? */
uint64_t ilx_sig_handler_for(int lx) { return (lx >= 1 && lx <= 64) ? g_act[lx].handler : 0; }
void ilx_sig_set_blocked(uint64_t m) { g_mask = m; }
void ilx_sig_force_pending(uint64_t m) { g_force |= m & g_pending; }
int  ilx_sig_has_pending(uint64_t unblocked_by) { return (g_pending & ~unblocked_by) != 0; }
uint64_t ilx_sig_ignored(void)
{
    uint64_t m = 0;
    for (int i = 1; i <= 64; i++) if (g_act[i].handler == LX_SIG_IGN) m |= 1ULL << (i - 1);
    return m;
}
uint64_t ilx_sig_caught(void)
{
    uint64_t m = 0;
    for (int i = 1; i <= 64; i++) if (g_act[i].handler > LX_SIG_IGN) m |= 1ULL << (i - 1);
    return m;
}

/*
 * rt_sigreturn: the guest handler returned to __restore_rt, which is a
 * `syscall` we rewrote into `int3;nop`, so it arrives here.  Put the
 * interrupted context back.  The frame address is derived exactly as the Linux
 * kernel derives it: the restorer is reached by `ret`, so %rsp is one word
 * above the frame.
 */
int ilx_sig_return(ucontext_t *uc)
{
#ifdef __aarch64__
    arm_thread_state64_t *r = &uc->uc_mcontext->__ss;
    uint64_t cur_sp = r->__sp;
    uint64_t frame = cur_sp;
    if (!plausible(frame)) { st("[ilx] rt_sigreturn with a wild frame\n"); return -1; }
    const unsigned char *f = (const unsigned char *)(uintptr_t)ilx_dbt_va_to_host(frame);
    const unsigned char *mc = f + F_UC_MCTX;
    uint64_t new_sp = *(const uint64_t *)(mc + 256);
    uint64_t new_pc = *(const uint64_t *)(mc + 264);
    if (!plausible(new_pc) || !plausible(new_sp)) {
        st("[ilx] rt_sigreturn frame at "); sx(frame); st(" is not sane\n");
        return -1;
    }
    uint64_t *slot = mask_slot(cur_sp);
    uint64_t mask = *(const uint64_t *)(f + F_UC_SIGMASK);
    if (*(const uint32_t *)(f + F_UC_STACK + 8) & LX_SS_ONSTACK) {
        struct ilx_altstack *alt = alt_for(cur_sp);
        if (alt->active > 0) alt->active--;
    }
    for (int i = 0; i < 29; i++) r->__x[i] = *(const uint64_t *)(mc + 8 + i * 8);
    r->__fp   = *(const uint64_t *)(mc + 8 + 29 * 8);
    r->__lr   = *(const uint64_t *)(mc + 8 + 30 * 8);
    r->__sp   = new_sp;
    r->__pc   = new_pc;
    r->__cpsr = (uint32_t)*(const uint64_t *)(mc + 272);
    const unsigned char *fp = mc + 288;
    if (*(const uint32_t *)(fp + 0) == 0x46508001u) {
        uc->uc_mcontext->__ns.__fpsr = *(const uint32_t *)(fp + 8);
        uc->uc_mcontext->__ns.__fpcr = *(const uint32_t *)(fp + 12);
        memcpy(uc->uc_mcontext->__ns.__v, fp + 16, 512);
    }
    *slot = mask;
    sig_trace("return", 0);
    return 0;
#else
    x86_thread_state64_t *r = &uc->uc_mcontext->__ss;
    uint64_t frame = r->__rsp - 8;
    if (!plausible(frame)) { st("[ilx] rt_sigreturn with a wild frame\n"); return -1; }

    const unsigned char *f = (const unsigned char *)(uintptr_t)frame;
    uint64_t g[G_N];
    for (int i = 0; i < G_N; i++) g[i] = *(const uint64_t *)(f + F_UC_MCTX + i * 8);
    if (!plausible(g[G_RIP]) || !plausible(g[G_RSP])) {
        st("[ilx] rt_sigreturn frame at "); sx(frame); st(" is not sane\n");
        return -1;
    }
    if (g_sigtrace) {
        char b[280], *p = b;
        p = dbg_s(p, "[ilx] sigret tid="); p = dbg_d(p, (int)ilx_raw0(ILX_CLASS_UNIX | 372));
        p = dbg_s(p, " f="); p = dbg_x(p, frame);
        p = dbg_s(p, " rsp="); p = dbg_x(p, r->__rsp);
        p = dbg_s(p, " rip="); p = dbg_x(p, g[G_RIP]);
        p = dbg_s(p, " rsp2="); p = dbg_x(p, g[G_RSP]);
        p = dbg_s(p, " ucstk="); p = dbg_d(p, (int)*(const uint32_t *)(f + F_UC_STACK + 8));
        p = dbg_s(p, " active="); p = dbg_d(p, alt_for(r->__rsp)->active);
        p = dbg_s(p, "\n"); dbg_flush(b, p);
    }
    uint64_t *slot = mask_slot(r->__rsp);   /* before the context is replaced */
    uint64_t mask = *(const uint64_t *)(f + F_UC_SIGMASK);
    /* The handler we are returning from ran on the altstack: leave it, so the
       next SA_ONSTACK signal can use the top again. */
    if (*(const uint32_t *)(f + F_UC_STACK + 8) & LX_SS_ONSTACK) {
        struct ilx_altstack *alt = alt_for(r->__rsp);
        if (alt->active > 0) alt->active--;
    }
    gregs_to_darwin(r, g);
    *slot = mask;
    sig_trace("return", 0);
    return 0;
#endif
}

/* ------------------------------------------------------- the Darwin side */

/* Linux's default action is "terminate" for these; the rest ignore, stop or
   continue, and Darwin's own default already does the right thing for them. */
static int lx_default_terminates(int lx)
{
    if (lx >= 32) return 1;         /* the realtime signals terminate */
    switch (lx) {
    case 1: case 2: case 3: case 4: case 5: case 6: case 7: case 8: case 9:
    case 10: case 11: case 12: case 13: case 14: case 15: case 16:
    case 24: case 25: case 26: case 27: case 29: case 30: case 31:
        return 1;
    default:
        return 0;
    }
}

/*
 * Linux distinguishes kill() (SI_USER) from tgkill() (SI_TKILL) in si_code, and
 * glibc's raise() uses tgkill, so a guest checking si_code sees SI_TKILL there.
 * Darwin has one kill and reports SI_USER for both, so remember the last
 * tgkill we translated and restore the distinction for it.  A stray kill() from
 * the same pid between the tgkill and its delivery would be mislabelled; that
 * window is a syscall long.
 */
static int g_tkill_sig;      /* Linux signal number of the last tgkill */
static int g_tkill_pid;      /* and its target, 0 = none */
/* Signals whose most recent sender was tgkill/tkill, sticky.  The pair above
   marks only the *next* Darwin delivery and is consumed there; concurrent
   tgkills of the same signal (Go's async preemption sends many SIGURGs at
   once) left later deliveries labelled SI_USER, so the cross-thread fallback
   treated a thread-directed signal as process-directed.  This bit has no such
   race.  A kill() aimed at this process clears it, so a truly process-directed
   signal is labelled SI_USER again. */
static uint64_t g_thread_directed;

/* Darwin's siginfo into the Linux view of it.  No libc, no %gs: this also runs
   nested inside the trap handler. */
static void info_from_darwin(int dsig, siginfo_t *si, ilx_siginfo *out)
{
    out->lx_sig   = (dsig > 0 && dsig < 32) ? darwin2lx[dsig] : 0;
    out->code     = si->si_code;
    if (out->code == 0 /* SI_USER */ && g_tkill_pid && out->lx_sig == g_tkill_sig &&
        (int)si->si_pid == g_tkill_pid) {
        out->code = -6 /* SI_TKILL */;
        g_tkill_pid = 0;
    }
    /* The tgkill path that goes through ilx_thread_kill's pthread_kill never
       touches the pair above, and the pair can already have been consumed by
       a sibling delivery -- the sticky bit covers both. */
    if (out->code == 0 /* SI_USER */ && out->lx_sig > 0 &&
        (g_thread_directed & (1ULL << (out->lx_sig - 1))))
        out->code = LX_SI_TKILL;
    out->from_pid = (int)si->si_pid;
    out->uid      = (int)si->si_uid;
    out->status   = si->si_status;
    /* For SIGCHLD, si_status carries the signal that killed/stopped the child,
       again in Darwin's numbering (CLD_KILLED 2, CLD_DUMPED 3, CLD_TRAPPED 4,
       CLD_STOPPED 5; CLD_EXITED 1 is an exit code and stays as it is). */
    if (out->lx_sig == LX_SIGCHLD && out->status > 0 && out->status < 32 &&
        out->code >= 2 && out->code <= 5) {
        int lx = darwin2lx[out->status];
        if (lx) out->status = lx;
    }
    out->addr     = si->si_addr;
    out->value    = (long)si->si_value.sival_ptr;
}

static void ilx_sig_async(int dsig, siginfo_t *si, void *vctx)
{
    ucontext_t *uc = (ucontext_t *)vctx;
    /* The interrupted stack pointer identifies the thread whose %gs is
       installed -- see the note in thread.c.  The globals describe the main
       thread, and using them here moved a guest thread's TLS onto the main
       thread's block the first time a signal was delivered to it. */
#ifdef __aarch64__
    uint64_t guest_rsp = uc->uc_mcontext->__ss.__sp;
#else
    uint64_t guest_rsp = uc->uc_mcontext->__ss.__rsp;
#endif

    ilx_siginfo info;
    info_from_darwin(dsig, si, &info);
    if (info.lx_sig <= 0) return;                  /* no Linux equivalent */
    if (ilx_trace_on()) {
        st("[ilx] async pid="); sd((int)ilx_raw0(ILX_CLASS_UNIX | 20));
        st(" dsig="); sd(dsig); st(" lx="); sd(info.lx_sig);
        st(" in_trap="); sd(ilx_in_trap()); st(" delivering="); sd(ilx_thread_delivering());
        st(" rsp="); sx(guest_rsp); st("\n");
    }
    if (info.lx_sig == LX_SIGCHLD) chld_dbg("arrived", guest_rsp);

    /*
     * A signal delivered *while we are translating a syscall* must not be
     * delivered here: the frame would be built out of our own C context, and
     * the guest's handler would eventually resume into the middle of the
     * runtime.  It is remembered instead, and the trap exit path
     * (ilx_sig_deliver_ready) hands it over with the guest's post-syscall
     * context.  The blocking call that was interrupted returns EINTR, so a
     * program sitting in read() or nanosleep() still gets its handler promptly.
     *
     * Returning here without touching %gs is deliberate: the trap already runs
     * with the Darwin TCB, and swapping it back would break invariant 8.
     */
    if (ilx_in_trap() || ilx_thread_delivering()) {
        sig_trace(ilx_in_trap() ? "arrived in trap -> queued" : "arrived delivering -> queued", info.lx_sig);
        queue_signal(&info, ilx_sig_mask_for_rsp(guest_rsp));
        return;
    }

#ifdef __aarch64__
    /* In non-PIE DBT mode, NEVER rewrite a live host Darwin ucontext to jump
       directly to a raw guest handler PC (< 4 GB -> __PAGEZERO SIGSEGV!).
       Queue the async signal here; ilx_trap_dispatch_dbt() delivers it cleanly
       onto the translated guest context at the next syscall boundary. */
    if (ilx_dbt_active()) {
        sig_trace("dbt async -> queued", info.lx_sig);
        queue_signal(&info, ilx_sig_mask_for_rsp(guest_rsp));
        return;
    }
#endif

    /*
     * plausible() says where a guest frame may be built.  The interrupted
     * context can be our own: this handler can be entered in the few
     * instructions between ilx_runtime_leave() at the end of a trap handler
     * and the sigreturn that restores the guest context, when the thread still
     * stands on the runtime's signal stack.  Dropping the signal there was a
     * real loss: gdb's SIGCHLD for its exiting inferior arrived in exactly that
     * window, bad_frame() refused, and gdb slept in pselect6 forever with a
     * zombie child.
     *
     * The kernel cannot be asked to try again later: a signal raised inside a
     * handler is delivered *before* sigreturn restores the context, still on
     * the handler's stack (measured on 10.8), so a re-send lands in the same
     * window.  Remember it instead.  The trap-exit path (ilx_sig_deliver_ready)
     * hands it over at the next syscall boundary, and the event waits check
     * ilx_sig_pending_ready(): a blocking wait must not sleep through a signal
     * the guest would take, or the handler would never get its chance to run --
     * which is precisely how gdb's event loop hung.
     */
    if (!plausible(guest_rsp)) {
        sig_trace("context is the runtime -> queue", info.lx_sig);
        if (info.lx_sig == LX_SIGCHLD) chld_dbg("QUEUED (runtime context)", guest_rsp);
        queue_signal(&info, g_mask);       /* thread unknown: main's mask */
        return;
    }
    if (info.lx_sig == LX_SIGCHLD) chld_dbg("deliver-now", guest_rsp);

    /* The same rule as the trap epilogue: the lookup can come up empty -- a
       thread whose stack pointer is not in the table, a child on a stack its
       parent allocated -- and the process-wide value is the right answer then.
       This used to pass the raw lookup result straight in, so a miss became
       %gs = 0, and the guest died on its own stack canary at address 0x28 the
       next time it read one. */
    {   uint64_t host = ilx_thread_host_tcb(guest_rsp);
        if (!host) host = ilx_gs_host();
        ilx_gs_base_set(host);
    }

    if (ilx_sig_deliver(&info, uc, 0) == 0) {
        uint64_t back = ilx_thread_guest_tp(guest_rsp);
        if (!back) back = ilx_guest_tp;
        ilx_gs_base_set(back);
        return;
    }

    /* No handler any more (the guest reset it between arming and delivery).
       Apply the Linux default for the ones that terminate. */
    {   uint64_t back = ilx_thread_guest_tp(guest_rsp);
        if (!back) back = ilx_guest_tp;
        ilx_gs_base_set(back);
    }
    if (g_act[info.lx_sig].handler == LX_SIG_DFL && lx_default_terminates(info.lx_sig)) {
        ilx_raw1(ILX_CLASS_UNIX | ILX_SYS_exit, 128 + info.lx_sig);
        for (;;) { }
    }
}

/*
 * Point Darwin's disposition for one Linux signal at whatever the guest has.
 * For the five runtime signals we keep our own handlers: a guest handler for
 * those is reached through ilx_fault()/ilx_trap(), which know the fault address
 * and the offending instruction.
 */
void ilx_sig_arm(int lx, uint64_t mask)
{
    if (lx < 1 || lx > 64) return;
    int d = lx2darwin[lx];          /* 0 for the realtime signals: no arm */
    if (!d || is_runtime_signal(d)) return;

    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    uint64_t h = g_act[lx].handler;
    /* We must see a signal ourselves when the guest has blocked it -- in the
       calling thread or any other, since the Darwin disposition is
       process-wide -- or a signalfd covers it.  This matters even for SIG_DFL:
       its Darwin default action would otherwise fire before we could queue it
       for the blocked thread. */
    uint64_t bit = 1ULL << (lx - 1);
    int intercept = (mask & bit) || (g_mask & bit) ||
                    ilx_thread_mask_any_blocks(bit) || ilx_signalfd_covers(lx);
    if (h == LX_SIG_IGN && !intercept) {
        sa.sa_handler = SIG_IGN;
    } else if (h == LX_SIG_DFL && !intercept) {
        sa.sa_handler = SIG_DFL;
    } else {
        sa.sa_sigaction = ilx_sig_async;
        sa.sa_flags = SA_SIGINFO | SA_ONSTACK;
        sigfillset(&sa.sa_mask);   /* the guest's mask is applied by us */
    }
    sigaction(d, &sa, NULL);
}

/* ------------------------------------------------------------ syscalls */

long ilx_sig_sigaction(const uint64_t *a, uint64_t rsp)
{
    int lx = (int)a[0];
    const uint64_t *act = (const uint64_t *)(uintptr_t)a[1];
    uint64_t *old = (uint64_t *)(uintptr_t)a[2];

    if (a[3] != 8) return -ILX_EINVAL;         /* sigsetsize, in bytes */
    /* 1..64: the realtime range is accepted and remembered even though Darwin
       has no matching signal.  Go's runtime installs handlers for all 64 during
       startup and aborts the process on EINVAL. */
    if (lx < 1 || lx > 64) return -ILX_EINVAL;
    if (lx == LX_SIGKILL || lx == LX_SIGSTOP) return -ILX_EINVAL;   /* as Linux */

    if (old) {
        old[0] = g_act[lx].handler;
        old[1] = g_act[lx].flags;
        old[2] = g_act[lx].restorer;
        old[3] = g_act[lx].mask;
    }
    if (act) {
        g_act[lx].handler  = act[0];
        g_act[lx].flags    = act[1];
        g_act[lx].restorer = act[2];
        g_act[lx].mask     = act[3];
        ilx_sig_arm(lx, *mask_slot(rsp));
        if (ilx_trace_on()) {
            st("[ilx] sigaction("); sd(lx); st(", handler="); sx(act[0]);
            st(", flags="); sx(act[1]); st(")\n");
        }
    }
    return 0;
}

long ilx_sig_procmask(const uint64_t *a, uint64_t rsp)
{
    int how = (int)a[0];
    const uint64_t *set = (const uint64_t *)(uintptr_t)a[1];
    uint64_t *oldp = (uint64_t *)(uintptr_t)a[2];

    if (a[3] != 8) return -ILX_EINVAL;
    /* rt_sigprocmask changes the *calling thread's* mask only.  A single
       process-wide mask let gdb's worker thread's temporary blocks leak into
       the main thread and parked its event loop with SIGCHLD blocked. */
    uint64_t *slot = mask_slot(rsp);
    uint64_t old = *slot;
    if (set) {
        if (how == LX_SIG_BLOCK)        *slot = old | *set;
        else if (how == LX_SIG_UNBLOCK) *slot = old & ~*set;
        else if (how == LX_SIG_SETMASK) *slot = *set;
        else return -ILX_EINVAL;
        /* Blocking or unblocking changes whether we have to intercept the
           signal ourselves (see ilx_sig_arm). */
        uint64_t diff = old ^ *slot;
        for (int i = 1; i <= 31; i++)
            if (diff & (1ULL << (i - 1))) ilx_sig_arm(i, *slot);
        if (g_sigtrace) {
            st("[ilx] sig mask how="); sd(how); st(" ");
            sx(old); st(" -> "); sx(*slot); st("\n");
        }
        if (g_chld_dbg && ((old ^ *slot) & (1ULL << (LX_SIGCHLD - 1)))) {
            char b[160], *p = b;
            p = dbg_s(p, "[ilx] chld mask-set how="); p = dbg_d(p, how);
            p = dbg_s(p, " "); p = dbg_x(p, old); p = dbg_s(p, " -> "); p = dbg_x(p, *slot);
            p = dbg_s(p, " by rsp="); p = dbg_x(p, ilx_trap_guest_rsp);
            p = dbg_s(p, " nr="); p = dbg_d(p, ilx_trap_current_nr());
            p = dbg_s(p, "\n");
            dbg_flush(b, p);
        }
    }
    if (oldp) *oldp = old;
    return 0;
}

long ilx_sig_pending(const uint64_t *a)
{
    if (a[1] != 8) return -ILX_EINVAL;
    if (a[0]) *(uint64_t *)(uintptr_t)a[0] = g_pending;
    return 0;
}

/*
 * rt_sigtimedwait(set, info, timeout, sigsetsize) -- sigwaitinfo()/sigwait().
 * The caller normally blocks the signals in `set`, so they sit in g_pending.
 * poll(NULL, 0, ms) is the wait: when one arrives, our Darwin handler queues it
 * (the trap is running), poll returns EINTR, and the loop finds it.  The guest
 * gets the siginfo in the same layout the handler frame uses.
 */
long ilx_sig_timedwait(const uint64_t *a)
{
    if (a[3] != 8) return -ILX_EINVAL;
    uint64_t set = *(const uint64_t *)(uintptr_t)a[0];
    unsigned char *out = (unsigned char *)(uintptr_t)a[1];
    const int64_t *to = (const int64_t *)(uintptr_t)a[2];
    int64_t deadline = -1;                          /* microseconds */
    if (to) {
        if (to[0] < 0 || to[1] < 0 || to[1] >= 1000000000) return -ILX_EINVAL;
        struct timeval now;
        gettimeofday(&now, NULL);
        deadline = (int64_t)now.tv_sec * 1000000 + now.tv_usec
                 + to[0] * 1000000 + to[1] / 1000;
    }
    for (;;) {
        uint64_t ready = g_pending & set;
        if (ready) {
            int lx = 0;
            for (int i = 1; i <= 64; i++)
                if (ready & (1ULL << (i - 1))) { lx = i; break; }
            g_pending &= ~(1ULL << (lx - 1));
            const ilx_siginfo *si = &g_pend_info[lx];
            if (out) {
                memset(out, 0, 128);
                *(int32_t *)(out + 0) = lx;
                *(int32_t *)(out + 4) = 0;
                *(int32_t *)(out + 8) = si->code;
                if (lx == LX_SIGCHLD) {
                    *(int32_t *)(out + 16) = si->from_pid;
                    *(uint32_t *)(out + 20) = (uint32_t)si->uid;
                    *(int32_t *)(out + 24) = si->status;
                    *(int64_t *)(out + 32) = 0;
                    *(int64_t *)(out + 40) = 0;
                } else if (si->code <= 0) {         /* SI_USER/SI_TKILL/SI_QUEUE */
                    *(int32_t *)(out + 16) = si->from_pid;
                    *(uint32_t *)(out + 20) = (uint32_t)si->uid;
                    *(int64_t *)(out + 24) = si->value;
                } else {                             /* fault */
                    *(uint64_t *)(out + 16) = (uint64_t)(uintptr_t)si->addr;
                }
            }
            sig_trace("sigtimedwait took", lx);
            return lx;
        }
        int ms = -1;
        if (to) {
            struct timeval now;
            gettimeofday(&now, NULL);
            int64_t left = deadline - ((int64_t)now.tv_sec * 1000000 + now.tv_usec);
            if (left <= 0) return -EAGAIN;
            left = (left + 999) / 1000;
            ms = left > 0x7fffffff ? 0x7fffffff : (int)left;
        }
        int r = poll(NULL, 0, ms);
        if (r < 0 && errno != EINTR) return -(long)errno;
    }
}

/*
 * A POSIX timer expired (src/posixtimer.c).  Queue the signal for the normal
 * trap-exit delivery; si_code is SI_TIMER and the timer id/overrun occupy the
 * si_pid/si_uid slots of the union, exactly as Linux lays them out.
 */
void ilx_sig_queue_self(int lx, int timerid, int overrun, long value)
{
    if (lx < 1 || lx > 64) return;
    ilx_siginfo info;
    memset(&info, 0, sizeof info);
    info.lx_sig = lx;
    info.code = -2;                 /* SI_TIMER */
    info.from_pid = timerid;        /* union: si_timerid */
    info.uid = overrun;             /* union: si_overrun */
    info.value = value;
    queue_signal(&info, g_mask);
    sig_trace("timer queued", lx);
}

/* Linux stack_t {void *ss_sp; int ss_flags; size_t ss_size} -- the same field
   order as the guest expects.  The stack belongs to the *calling thread*:
   Go installs a separate gsignal stack on every M, and sharing one here built
   signal frames on another thread's stack. */
long ilx_sig_altstack(const uint64_t *a, uint64_t rsp)
{
    const unsigned char *in = a[0] ? (const unsigned char *)(uintptr_t)ilx_dbt_va_to_host(a[0]) : NULL;
    unsigned char *out = a[1] ? (unsigned char *)(uintptr_t)ilx_dbt_va_to_host(a[1]) : NULL;
    struct ilx_altstack *alt = alt_for(rsp);

    if (out) {
        *(uint64_t *)(out + 0)  = alt->sp;
        *(uint32_t *)(out + 8)  =
            (uint32_t)(alt->flags | (alt->active ? LX_SS_ONSTACK : 0));
        *(uint64_t *)(out + 16) = alt->size;
    }
    if (in) {
        uint64_t sp = *(const uint64_t *)(in + 0);
        int flags = *(const int32_t *)(in + 8);
        uint64_t size = *(const uint64_t *)(in + 16);
        if (flags & LX_SS_DISABLE) {
            alt->sp = 0; alt->size = 0; alt->flags = LX_SS_DISABLE;
        } else {
            if (size < 2048) return -ILX_ENOMEM;      /* MINSIGSTKSZ */
            alt->sp = sp; alt->size = size; alt->flags = 0;
        }
    }
    return 0;
}

long ilx_sig_kill(const uint64_t *a, int is_tgkill)
{
    int sig = (int)(is_tgkill ? a[2] : a[1]);
    int pid = (int)a[0];
    /* kill(pid, 0) is the standard "is that process still there?" probe, and it
       has to give the real answer: vim reads a pid out of a swap file and asks
       exactly this before deciding whether another editor is running.  Answering
       "yes" unconditionally made it show the swap dialog -- with the message
       "... (STILL RUNNING)" -- for a process that had been dead for hours, which
       looks like a hang: the dialog is waiting for a keystroke that the user is
       sending to the editor underneath. */
    if (sig == 0) {
        long r = ilx_raw3(ILX_CLASS_UNIX | 37 /* kill */, pid, 0, 0);
        return r < 0 ? r : 0;
    }
    if (sig >= 32 && sig <= 64) {
        /* Realtime signals have no Darwin counterpart.  32/33 are glibc's
           SIGCANCEL/SIGSETXID: accept and drop (the runtime's own emulation
           of setuid and cancellation does not need the wakeup).  The rest are
           queued for the next trap exit when they target this process; Go's
           startup installs handlers for 34..64 and a panic on EINVAL was the
           reason `go version` died. */
        if (sig >= 34 && pid == (int)ilx_raw0(ILX_CLASS_UNIX | 20 /* getpid */)) {
            ilx_siginfo info;
            memset(&info, 0, sizeof info);
            info.lx_sig = sig;
            info.code = is_tgkill ? -6 /* SI_TKILL */ : 0 /* SI_USER */;
            info.from_pid = (int)ilx_raw0(ILX_CLASS_UNIX | 20);
            queue_signal(&info, g_mask);
        }
        return 0;
    }
    if (sig < 1 || sig > 32) return -ILX_EINVAL;
    int d = lx2darwin[sig];
    if (!d) return 0;                             /* nothing to send */
    long self = ilx_raw0(ILX_CLASS_UNIX | 20 /* getpid */);
    /* Self-targeted runtime signals (SIGSEGV/SIGBUS/SIGILL/SIGFPE/SIGTRAP, e.g.
       Blender's crash handler calling raise(SIGSEGV) or HotSpot/Chromium):
       sending raw Darwin kill(self, SIGSEGV) synchronously fires ilx_fault inside
       _ilx_rawcall with was_in_runtime=1! Handle cleanly in software instead. */
    if (is_runtime_signal(d) && (pid == (int)self || pid == 0)) {
        uint64_t h = g_act[sig].handler;
        if (h == LX_SIG_IGN) return 0;
        if (h > LX_SIG_IGN) {
            ilx_siginfo info;
            memset(&info, 0, sizeof info);
            info.lx_sig   = sig;
            info.code     = is_tgkill ? LX_SI_TKILL : LX_SI_USER;
            info.from_pid = (int)self;
            queue_signal(&info, g_mask);
            return 0;
        }
        /* SIG_DFL for fatal runtime signal: terminate cleanly with 128 + sig. */
        ilx_raw1(ILX_CLASS_UNIX | ILX_SYS_exit, 128 + sig);
        for (;;) { }
    }
    if (is_tgkill && pid == (int)self) {
        g_tkill_sig = sig;
        g_tkill_pid = pid;
        g_thread_directed |= 1ULL << (sig - 1);
    } else if (!is_tgkill && pid == (int)self) {
        g_thread_directed &= ~(1ULL << (sig - 1));   /* kill(): process-directed */
    }
    long r = ilx_raw3(ILX_CLASS_UNIX | 37 /* kill */, pid, d, 0);
    return r < 0 ? r : 0;
}

/* tgkill/tkill to a known guest thread is delivered with pthread_kill (see
   ilx_thread_kill), which has no siginfo of ours to carry SI_TKILL.  Record
   the direction before the signal is sent, so the Darwin handler labels it
   correctly even if it runs before this syscall returns. */
void ilx_sig_mark_thread_directed(int lx)
{
    if (lx >= 1 && lx <= 64) g_thread_directed |= 1ULL << (lx - 1);
}

/*
 * Send signal `lx` to a guest thread whose mask does not block it, the way
 * Linux picks the recipient of a process-directed signal.  That thread's own
 * Darwin handler (or the trap exit it interrupts) then delivers it with its
 * own context.  Returns 1 if some thread was poked.
 *
 * This replaced an older fallback that delivered the signal on the current
 * thread even though it blocked it.  That ran handlers with the wrong mask:
 * a thread inside forkAndExecInChild blocks every signal, and Go treats any
 * handler there as fatal ("signal received during fork") -- first seen with
 * SIGURG async preemption, then with SIGCHLD.  pthread_kill is already used
 * from the trap handler for tgkill, so it is safe in this context.
 */
static int poke_thread_allowing(int lx)
{
    int d = lx2darwin[lx];
    if (!d) return 0;                       /* realtime: no Darwin counterpart */
    uint64_t bit = 1ULL << (lx - 1);
    for (int i = 0; i < ILX_THREAD_SLOTS; i++) {
        int tid = ilx_thread_tid_at(i);
        if (tid == 0) continue;             /* unused slot */
        uint64_t m = (i == 0) ? g_mask : ilx_thread_mask_at(i);
        if (m & bit) continue;              /* this thread blocks it too */
        if (ilx_thread_kill(tid, d) == 0) return 1;
    }
    return 0;
}

/* Deliver whatever has become deliverable.  Called at the end of every trap,
   with the guest's post-syscall context in `uc`, so that a signal arriving
   during a syscall runs the handler with the syscall already complete. */
int ilx_sig_deliver_ready(ucontext_t *uc)
{
    if (!g_pending) return 0;
#ifdef __aarch64__
    uint64_t rsp = uc->uc_mcontext->__ss.__sp;
#else
    uint64_t rsp = uc->uc_mcontext->__ss.__rsp;
#endif
    uint64_t *slot = mask_slot(rsp);
    uint64_t mask = *slot;

    uint64_t ready = g_pending & (~mask | g_force);
    if (!ready && g_pending) {
        /* Nothing here is deliverable on this thread.  Do not deliver a
           signal this thread blocks just because another thread would accept
           it: Linux hands such a signal to the unblocked thread, and running
           the handler here is actively wrong when this thread is inside
           forkAndExecInChild (Go's stackFork check aborts on any handler;
           SIGCHLD during `go run`'s fork was the second way to hit it).
           Poke an eligible thread instead; it takes the signal in its own
           handler or at its next trap exit.  Thread-directed signals
           (tgkill, SI_TKILL) and SIGURG stay pending for their target: the
           target delivers them when it unblocks, exactly as on Linux. */
        uint64_t blocked = g_pending & mask & ~g_force;
        for (int i = 1; i <= 64 && blocked; i++) {
            uint64_t bit = 1ULL << (i - 1);
            if (!(blocked & bit)) continue;
            if (i == LX_SIGURG || g_pend_info[i].code == LX_SI_TKILL) continue;
            /* Clear before the poke: if the target is inside a trap, its
               handler queues the signal again, and clearing afterwards would
               drop it. */
            g_pending &= ~bit;
            if (poke_thread_allowing(i)) {
                sig_trace("poked", i);
            } else {
                g_pending |= bit;           /* nobody can take it: keep it */
            }
        }
    }
    if ((ready & (1ULL << (LX_SIGCHLD - 1))) && g_chld_dbg)
        chld_dbg("deliver-ready", rsp);
    if (!ready) {
        if (g_pending && (g_sigtrace || ilx_trace_on())) {
            st("[ilx] sig pending "); sx(g_pending);
            st(" blocked "); sx(mask);
            st(" force "); sx(g_force); st("\n");
        }
        return 0;
    }
    int lx = 0;
    for (int i = 1; i <= 64; i++) if (ready & (1ULL << (i - 1))) { lx = i; break; }
    g_pending &= ~(1ULL << (lx - 1));
    /* Forced ones must skip deliver()'s own mask check too, or they would just
       be queued again for the same reason. */
    int forced = (g_force >> (lx - 1)) & 1;
    g_force   &= ~(1ULL << (lx - 1));
    int r = ilx_sig_deliver(&g_pend_info[lx], uc, forced);
    if (r == -1 && g_act[lx].handler == LX_SIG_DFL && lx_default_terminates(lx)) {
        /* It stayed pending while blocked; now that it is unblocked its
           default action applies -- which for these signals is death. */
        ilx_raw1(ILX_CLASS_UNIX | ILX_SYS_exit, 128 + lx);
        for (;;) { }
    }
    int ok = r == 0;
    sig_trace(ok ? "ready-delivered" : "ready-refused", lx);
    return ok;
}

/* --------------------------------------------------------------- startup */

/* A new Darwin thread does not inherit the signal stack, and our handlers rely
   on having one (a guest thread that faults with a wrecked %rsp must still be
   reportable).  Called from ilx_sig_init() for the main thread and from every
   guest thread at startup. */
void ilx_sig_install_altstack_for_thread(void)
{
    if (!g_rt_stack) return;
    stack_t ss;
    ss.ss_sp = g_rt_stack;
    ss.ss_size = g_rt_stack_size;
    ss.ss_flags = 0;
    sigaltstack(&ss, NULL);
}

/* A new guest thread: its own Darwin signal stack (see g_rt_ranges). */
int ilx_sig_install_new_altstack(void **base_out, size_t *len_out)
{
    if (base_out) *base_out = NULL;
    if (len_out) *len_out = 0;
    size_t page = (size_t)ILX_PAGE_SIZE;
    size_t total = RT_STACK_SIZE + page;
    char *m = mmap(NULL, total, PROT_READ | PROT_WRITE,
                   MAP_PRIVATE | MAP_ANON, -1, 0);
    if (m == MAP_FAILED) {                 /* degrade: share the main one */
        ilx_sig_install_altstack_for_thread();
        return -1;
    }
    mprotect(m, page, PROT_NONE);
    int slot = rt_range_add((uint64_t)(uintptr_t)m,
                            (uint64_t)(uintptr_t)m + total);
    stack_t ss;
    ss.ss_sp = m + page;
    ss.ss_size = RT_STACK_SIZE;
    ss.ss_flags = 0;
    sigaltstack(&ss, NULL);
    if (base_out) *base_out = m;
    if (len_out) *len_out = total;
    return slot;
}

void ilx_sig_release_altstack(int slot, void *base, size_t len)
{
    stack_t ss;
    memset(&ss, 0, sizeof ss);
    ss.ss_flags = SS_DISABLE;
    sigaltstack(&ss, NULL);
    if (slot > 0 && slot < RT_MAX) {
        g_rt_ranges[slot].lo = 0;
        g_rt_ranges[slot].hi = 0;
    }
    if (base && len) munmap(base, len);
}

void ilx_sig_fork_child(void)
{
    /* One thread survives; its own altstack is the main one in the child's
       view.  Drop the dead threads' ranges so a stale one cannot make a bad
       signal frame look plausible. */
    for (int i = 1; i < RT_MAX; i++) {
        g_rt_ranges[i].lo = 0;
        g_rt_ranges[i].hi = 0;
    }
    g_rt_n = 1;
    g_probe_on = 0;
    g_probe_tid = 0;
    ilx_sig_install_altstack_for_thread();
    /* Linux does not carry pending signals across fork: the child starts with
       an empty set.  Ours is ordinary memory, so without this the child could
       deliver a signal that was queued for its parent -- a pending SIGURG
       landing on Go's fork child (still inside forkAndExecInChild, with
       stackguard0 == stackFork) is exactly the "signal received during fork"
       fatal. */
    g_pending = 0;
    g_force = 0;
}

void ilx_sig_init(void)
{
    ilx_self_extent(&g_self_lo, &g_self_hi);

    /* One extra page below the stack, made inaccessible: overrunning the signal
       stack faults here instead of quietly eating the runtime's globals. */
    size_t page = (size_t)ILX_PAGE_SIZE;
    char *m = mmap(NULL, RT_STACK_SIZE + page, PROT_READ | PROT_WRITE,
                   MAP_PRIVATE | MAP_ANON, -1, 0);
    if (m == MAP_FAILED) {
        ilx_rt_puts("[ilx] cannot map the runtime signal stack\n");
        ilx_raw1(ILX_CLASS_UNIX | ILX_SYS_exit, 1);
    }
    mprotect(m, page, PROT_NONE);
    g_rt_stack = m + page;
    g_rt_stack_size = RT_STACK_SIZE;
    g_rt_stack_lo = (uint64_t)(uintptr_t)m;
    g_rt_stack_hi = (uint64_t)(uintptr_t)m + page + RT_STACK_SIZE;
    g_rt_ranges[0].lo = g_rt_stack_lo;
    g_rt_ranges[0].hi = g_rt_stack_hi;
    g_rt_n = 1;

    ilx_sig_install_altstack_for_thread();
    if (ilx_verbose)
        printf("[ilx] runtime signal stack 0x%llx..0x%llx\n",
               (unsigned long long)g_rt_stack_lo, (unsigned long long)g_rt_stack_hi);

    /* Dispositions survive exec, and Linux keeps SIG_IGN across it too: nohup
       execs with SIGHUP ignored and the new program must still see it ignored. */
    for (int d = 1; d < 32; d++) {
        if (is_runtime_signal(d)) continue;
        struct sigaction sa;
        if (sigaction(d, NULL, &sa) != 0) continue;
        if (sa.sa_handler == SIG_IGN) {
            int l = darwin2lx[d];
            if (l) g_act[l].handler = LX_SIG_IGN;
        }
    }
}
