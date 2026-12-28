/*
 * thread.c - guest threads, and the futex that makes them useful.
 *
 * A guest thread is a Darwin thread.  glibc's pthread_create ends up in
 * clone(CLONE_VM|CLONE_FS|CLONE_FILES|CLONE_SIGHAND|CLONE_THREAD|CLONE_SETTLS|
 * CLONE_CHILD_CLEARTID, ...) with a stack and a thread pointer, so a new thread
 * is a real pthread whose %gs is switched to the guest's thread pointer before
 * it runs guest code -- %gs is per-thread on Darwin, which is what makes this
 * work at all (see gs.c).
 *
 * The one hard part is that the trap handler has to find *its own* thread in
 * order to swap %gs back to that thread's Darwin TCB, and it cannot read %gs to
 * do it (that is exactly what is in question) nor call into libSystem (MIG in a
 * signal handler spins: see the note in gs.c).  So each thread registers the
 * range its guest stack lives in -- discovered with mach_vm_region when the
 * thread starts, where calling out is still safe -- and the handler identifies
 * the thread by the interrupted stack pointer.  A handful of ranges, one
 * compare each, and the handler needs no TLS of its own.
 *
 * futex: single-threaded, FUTEX_WAIT could only ever return EAGAIN, which is
 * what glibc's lock fast paths see.  With threads it has to actually block and
 * actually wake, so there is a small hash table of wait queues, each waiter
 * parked on a pthread condition variable (a BSD psynch syscall underneath, not
 * a Mach RPC, so it is safe to block there from inside the runtime).
 */
#include "ilx.h"
static int ilx_next_guest_tid(void);

#include <pthread.h>
#include <setjmp.h>
#include <string.h>
#include <stdlib.h>
#include <unistd.h>
#include <errno.h>
#include <time.h>
#include <sys/time.h>
#include <mach/mach.h>
#include "ios_compat.h"
#include "dbt_arm64.h"

#define ILX_MAX_THREADS ILX_THREAD_SLOTS

/* Darwin's per-thread id (syscall 372, a plain BSD call: no TLS, so it is safe
   while the guest's %gs is installed, unlike pthread_self/thread_info). */
static uint64_t host_thread_id(void)
{
    return (uint64_t)ilx_raw0(ILX_CLASS_UNIX | 372 /* thread_selfid */);
}

struct ilx_thread {
    int       used;
    int       is_main;
    int       tid;              /* the Linux tid we report                  */
    pthread_t self;             /* the Darwin thread                        */
    uint64_t  host_tcb;         /* this Darwin thread's TCB (%gs when in us)*/
    uint64_t  host_tid;         /* thread_selfid: the identity, see below    */
    uint64_t  guest_tp;         /* the Linux thread pointer (why we are here)*/
    uint64_t  sigmask;          /* the guest's Linux blocked-signal mask    */
    struct ilx_altstack alt;    /* the guest's sigaltstack, per thread      */
    int       in_trap;          /* this thread is translating a syscall     */
    int       delivering;       /* ... or building a guest signal frame     */
    uint64_t  stack_lo, stack_hi;
    int      *clear_child_tid;  /* CLONE_CHILD_CLEARTID: zero it and wake   */
    uint64_t  resume_rip;       /* where the new thread starts executing    */
    uint64_t  resume_rsp;
    uint64_t  resume_rax;
    /* clone() copies the *whole* register state into the child, and glibc's
       clone wrapper depends on it: it keeps the start routine and its argument
       in r8/r9 across the syscall.  A new Darwin thread starts with its own
       registers, so they are carried across by hand. */
#ifdef __aarch64__
    uint64_t  regs[32];         /* x0..x30, cpsr */
#else
    uint64_t  regs[16];         /* rbx rbp r12 r13 r14 r15 rdi rsi rdx rcx
                                   r8 r9 r10 r11 rflags */
#endif
    /* Guest exit(2) sends the thread back to thread_main's own frame, so that
       it ends on the Darwin stack pthread_create gave it (see the stub below). */
    jmp_buf   exit_jmp;
    int       exit_status;
    int       rt_slot;          /* g_rt_ranges slot for this thread's altstack */
    void     *rt_base;
    size_t    rt_len;
    uint64_t  host_sp;          /* Darwin pthread stack pointer for hostcalls */
    ilx_fault_tls fault;        /* per-thread fault / demand-W^X state */
};

static ilx_thread g_threads[ILX_MAX_THREADS];
static pthread_mutex_t g_threads_lock = PTHREAD_MUTEX_INITIALIZER;
/* Fast-path counters: when g_active_threads <= 1, every lookup is O(1) on
   g_threads[0] with zero thread_selfid syscalls.  When multithreaded, scans
   stop at g_threads_hi instead of walking all 1024 slots. */
static volatile int g_active_threads = 0;
static volatile int g_threads_hi = 1;

/* ------------------------------------------------------------- the table */

static void stack_range_of(uint64_t near, uint64_t *lo, uint64_t *hi)
{
    mach_vm_address_t a = near & ~ILX_PAGE_MASK;
    mach_vm_size_t size = 0;
    vm_region_basic_info_data_64_t info;
    mach_msg_type_number_t cnt = VM_REGION_BASIC_INFO_COUNT_64;
    mach_port_t obj = MACH_PORT_NULL;
    if (mach_vm_region(mach_task_self(), &a, &size, VM_REGION_BASIC_INFO_64,
                       (vm_region_info_t)&info, &cnt, &obj) == KERN_SUCCESS) {
        *lo = (uint64_t)a;
        *hi = (uint64_t)(a + size);
    } else {
        *lo = 0;
        *hi = 0;
    }
}

static ilx_thread *self_by_hosttid(uint64_t id)
{
    int hi = g_threads_hi;
    if (hi > ILX_MAX_THREADS) hi = ILX_MAX_THREADS;
    for (int i = 0; i < hi; i++)
        if (g_threads[i].used && g_threads[i].host_tid == id)
            return &g_threads[i];
    return NULL;
}

ilx_thread *ilx_thread_self_by_rsp(uint64_t rsp)
{
    if (g_active_threads <= 1 && g_threads[0].used)
        return &g_threads[0];
    /* The stack pointer is not a reliable identity.  Go allocates every M's
       g0 stack inside one arena, and a thread may be running on a goroutine
       stack anywhere in it, so the range lookup returns whichever thread
       registered the mapping first -- and the trap handler then installs
       *that* thread's Darwin TCB and guest TLS in %gs.  thread_selfid is
       stable per kernel thread and needs no TLS, so it is the primary key;
       the ranges remain as a fallback for the window before a new thread has
       recorded its id. */
    ilx_thread *t = self_by_hosttid(host_thread_id());
    if (t) return t;
    int hi = g_threads_hi;
    if (hi > ILX_MAX_THREADS) hi = ILX_MAX_THREADS;
    for (int i = 0; i < hi; i++) {
        ilx_thread *u = &g_threads[i];
        if (!u->used || !u->stack_lo) continue;
        if (rsp >= u->stack_lo && rsp < u->stack_hi) return u;
    }
    return NULL;
}

ilx_thread *ilx_thread_current(uint64_t rsp) { return ilx_thread_self_by_rsp(rsp); }
uint64_t ilx_thread_get_host_tcb(ilx_thread *t) { return (t && t->host_tcb) ? t->host_tcb : ilx_gs_host(); }
uint64_t ilx_thread_get_host_sp(ilx_thread *t)  { return t ? t->host_sp : 0; }
uint64_t ilx_thread_get_guest_tp(ilx_thread *t) { return t ? t->guest_tp : 0; }
int      ilx_thread_get_tid(ilx_thread *t)      { return t ? t->tid : 0; }
void     ilx_thread_set_in_trap(ilx_thread *t, int v)
{
    if (t) t->in_trap = v;
}

ilx_thread *ilx_thread_main(void) { return &g_threads[0]; }

/* sig.c asks for the calling thread's guest altstack (see ilx.h). */
struct ilx_altstack *ilx_thread_altstack(uint64_t rsp)
{
    ilx_thread *t = ilx_thread_self_by_rsp(rsp);
    if (!t || t->is_main) return NULL;      /* the main thread's lives in sig.c */
    return &t->alt;
}

static void futex_fork_reset(void);

/* fork keeps exactly one thread: the caller.  If a worker thread called fork(),
   promote its guest_tp, stack bounds, host_tcb, and signal/altstack state into
   g_threads[0] BEFORE clearing dead siblings -- otherwise returning from fork()
   restores the parent's main-thread TPIDR_EL0 and musl's fork() infinite-loops
   walking the circular pthread list. */
void ilx_thread_fork_child(uint64_t caller_rsp)
{
    ilx_thread *me = caller_rsp ? ilx_thread_self_by_rsp(caller_rsp) : NULL;
    if (!me) me = self_by_hosttid(host_thread_id());
    ilx_thread saved;
    int has_saved = 0;
    if (me && me != &g_threads[0]) {
        saved = *me;
        has_saved = 1;
    }

    int hi = g_threads_hi;
    if (hi > ILX_MAX_THREADS) hi = ILX_MAX_THREADS;
    for (int i = 1; i < hi; i++) g_threads[i].used = 0;

    if (has_saved) {
        g_threads[0] = saved;
        g_threads[0].used = 1;
        g_threads[0].is_main = 1;
        g_threads[0].in_trap = 1;
        if (g_threads[0].guest_tp) ilx_guest_tp = g_threads[0].guest_tp;
    }
    /* Refresh Darwin host TCB cache to the surviving thread's TCB. */
    ilx_gs_cache_host();
    g_threads[0].host_tcb = ilx_gs_host();
    g_threads[0].host_tid = host_thread_id();
    g_threads[0].self = pthread_self();
    g_threads[0].tid = (int)ilx_raw0(ILX_CLASS_UNIX | 20 /* getpid */);
    memset(&g_threads[0].fault, 0, sizeof g_threads[0].fault);
    g_active_threads = 1;
    g_threads_hi = 1;
    pthread_mutex_init(&g_threads_lock, NULL);
    futex_fork_reset();
}

/* The current thread's runtime state (see ilx.h).  thread_selfid is a plain
   syscall and needs no TLS, so these are safe from a signal handler. */
static int g_in_trap_fb, g_deliver_fb;      /* unregistered-thread fallback */
static ilx_fault_tls g_fault_fb;

static inline ilx_thread *self_fast_no_rsp(void)
{
    if (g_active_threads <= 1 && g_threads[0].used) return &g_threads[0];
    return self_by_hosttid(host_thread_id());
}

ilx_fault_tls *ilx_thread_fault_tls(uint64_t rsp)
{
    ilx_thread *t = ilx_thread_self_by_rsp(rsp);
    return t ? &t->fault : &g_fault_fb;
}

void ilx_thread_enter_trap(void)
{
    ilx_thread *t = self_fast_no_rsp();
    if (t) t->in_trap = 1; else g_in_trap_fb = 1;
}
void ilx_thread_leave_trap(void)
{
    ilx_thread *t = self_fast_no_rsp();
    if (t) t->in_trap = 0; else g_in_trap_fb = 0;
}
int ilx_thread_in_trap(void)
{
    ilx_thread *t = self_fast_no_rsp();
    return t ? t->in_trap : g_in_trap_fb;
}
void ilx_thread_deliver_inc(void)
{
    ilx_thread *t = self_fast_no_rsp();
    if (t) t->delivering++; else g_deliver_fb++;
}
void ilx_thread_deliver_dec(void)
{
    ilx_thread *t = self_fast_no_rsp();
    if (t) { if (t->delivering > 0) t->delivering--; }
    else if (g_deliver_fb > 0) g_deliver_fb--;
}
int ilx_thread_delivering(void)
{
    ilx_thread *t = self_fast_no_rsp();
    return t ? t->delivering : g_deliver_fb;
}

/* The trap handler's two questions, answered by the interrupted stack pointer. */
uint64_t ilx_thread_host_tcb(uint64_t rsp)
{
    ilx_thread *t = ilx_thread_self_by_rsp(rsp);
    return t ? t->host_tcb : ilx_gs_host();
}

uint64_t ilx_thread_guest_tp(uint64_t rsp)
{
    ilx_thread *t = ilx_thread_self_by_rsp(rsp);
    return t ? t->guest_tp : 0;
}

/*
 * The guest's signal mask is per thread (Linux's rt_sigprocmask affects the
 * calling thread only).  sig.c keeps the *main* thread's mask in its own
 * g_mask; these two give it the others.
 *
 * A single global mask is wrong in a way gdb shows directly: its worker thread
 * temporarily blocks SIGINT/SIGALRM/SIGTERM/SIGCHLD/SIGWINCH (gdb::block_signals)
 * around setting up the event pipe, and while that write was visible process-wide
 * the main thread's SIGCHLD looked blocked too -- the async handler never ran,
 * and gdb slept in select with the inferior already a zombie.
 */
uint64_t *ilx_thread_mask_slot(uint64_t rsp)
{
    ilx_thread *t = ilx_thread_self_by_rsp(rsp);
    if (!t || t->is_main) return NULL;     /* the main thread's is g_mask */
    return &t->sigmask;
}

/* Would some *other* guest thread take a signal in this pending set?  Linux
   delivers a process-directed signal to any thread that does not block it. */
int ilx_thread_mask_any_allows(uint64_t pending)
{
    for (int i = 1; i < ILX_MAX_THREADS; i++)
        if (g_threads[i].used && (pending & ~g_threads[i].sigmask)) return 1;
    return 0;
}

/* Does any guest thread block one of these signals?  The Darwin disposition is
   process-wide, so interception is needed if *some* thread blocks a signal we
   may have to queue for it. */
int ilx_thread_mask_any_blocks(uint64_t pending)
{
    for (int i = 1; i < ILX_MAX_THREADS; i++)
        if (g_threads[i].used && (pending & g_threads[i].sigmask)) return 1;
    return 0;
}

void ilx_thread_range(int i, uint64_t *lo, uint64_t *hi)
{
    if (i < 0 || i >= ILX_MAX_THREADS) { *lo = *hi = 0; return; }
    *lo = g_threads[i].stack_lo; *hi = g_threads[i].stack_hi;
}
uint64_t ilx_thread_tp_of(int i)
{
    if (i < 0 || i >= ILX_MAX_THREADS) return 0;
    return g_threads[i].guest_tp;
}

int ilx_thread_count(void)
{
    int n = 0;
    for (int i = 0; i < ILX_MAX_THREADS; i++) if (g_threads[i].used) n++;
    return n;
}

/* The first thread: it never went through clone, so it registers itself here. */
extern int ilx_trace_on(void);
static void trace_range(const char *what, uint64_t lo, uint64_t hi)
{
    if (!ilx_trace_on()) return;
    ilx_rt_puts("[ilx] thread "); ilx_rt_puts(what); ilx_rt_puts(" stack ");
    ilx_rt_hex(lo); ilx_rt_puts(" .. "); ilx_rt_hex(hi); ilx_rt_puts("\n");
}

void ilx_thread_init_main(uint64_t rsp, uint64_t guest_tp)
{
    ilx_thread *t = &g_threads[0];
    memset(t, 0, sizeof *t);
    t->used = 1;
    t->is_main = 1;
    g_active_threads = 1;
    g_threads_hi = 1;
    t->tid = (int)getpid();
    t->self = pthread_self();
    t->host_tid = host_thread_id();
    /* NOT ilx_gs_base_get(): by the time this runs, %gs has already been pointed
       at the guest's scratch TLS (main.c installs it before the trap handlers),
       and the kernel would faithfully report *that* as this thread's handle.  It
       was believed for a long time -- the trap handler then put %gs back on the
       scratch block instead of Darwin's TCB, and every libc call the runtime
       made from a handler misbehaved, which is a hang in getgroups() and in
       pthread_cond_wait().  ilx_gs_host() is the value ilx_gs_cache_host()
       captured *before* the switch. */
    t->host_tcb = ilx_gs_host();
    t->guest_tp = guest_tp;
    stack_range_of(rsp, &t->stack_lo, &t->stack_hi);
    if (!t->stack_lo) {                    /* fall back to a wide guess */
        t->stack_lo = rsp & ~0xffffffULL;
        t->stack_hi = t->stack_lo + 0x1000000ULL;
    }
    trace_range("main", t->stack_lo, t->stack_hi);
}

/* --------------------------------------------------------------- spawn -- */

static void *thread_main(void *arg)
{
    ilx_thread *t = arg;

    /* Still on this thread's own Darwin TCB: safe to call out.
       Do NOT call ilx_gs_cache_host() here -- that overwrites the main
       thread's global fallback TCB with this worker thread's TCB. */
    t->host_tcb = ilx_gs_base_get();
    t->host_tid = host_thread_id();
#ifdef __aarch64__
    { uint64_t hsp = 0; __asm__ volatile("mov %0, sp" : "=r"(hsp)); t->host_sp = (hsp - 256) & ~15ULL; }
#endif

    /* Our model keeps the Darwin mask empty and emulates the guest's mask in
       software (g_mask): every guest signal must reach ilx_sig_async so it can
       be queued/delivered against the guest's own dispositions.  A Darwin
       thread inherits the creator's mask, and a creator running inside a guest
       signal handler has this runtime's sigfillset installed -- the new thread
       would then never intercept anything.  Start from the empty mask. */
    {   sigset_t empty;
        sigemptyset(&empty);
        sigprocmask(SIG_SETMASK, &empty, NULL);
    }
    /* The guest mask was inherited from the creator (Linux semantics), and the
       tty layer reads TTIN/TTOU from the Darwin mask -- see
       ilx_sig_apply_tty_ucontext_mask.  This is not signal-handler context,
       so the change persists. */
    ilx_sig_apply_tty_mask_now(t->sigmask);

    /* Our signal handlers want a stack of their own, and a new Darwin thread
       does not inherit the sigaltstack.  One per thread: Go's Ms trap
       concurrently, and a shared stack would have them overwrite each other. */
    t->rt_slot = ilx_sig_install_new_altstack(&t->rt_base, &t->rt_len);

    /* Capture exit_jmp while %gs is still this thread's Darwin TCB: macOS 10.14+
       XOR-mangles jmp_buf registers with a per-thread guard in %gs:0x38, so
       setjmp() and longjmp() (in ilx_thread_exit_stub, which restores host_tcb
       first) MUST run under the same %gs base.
       ilx_thread_resume() never returns: it switches to the guest's stack and
       jumps into guest code.  So this frame stays intact underneath, and the
       guest's exit(2) comes back to it with a longjmp -- on the stack Darwin
       gave this thread, which is where pthread_exit() expects to be. */
    if (setjmp(t->exit_jmp) == 0) {
#ifdef __aarch64__
        if (ilx_dbt_active()) {
            ilx_dbt_run_thread(t->regs, t->resume_rip, t->resume_rsp, t->resume_rax, t->guest_tp);
        }
#endif
        ilx_gs_base_set(t->guest_tp);
        ilx_thread_resume(t->regs, t->resume_rip, t->resume_rsp, t->resume_rax);
    }
    ilx_thread_finish(t, t->exit_status);
    return NULL;                            /* not reached */
}

long ilx_thread_spawn(uint64_t flags, uint64_t stack, uint64_t guest_tp,
                      uint64_t sigmask,
                      uint64_t resume_rip, uint64_t resume_rax,
                      const uint64_t *regs,
                      int *clear_tid, int *parent_tid, int *child_tid, uint64_t tls)
{
    int slot = -1;
    pthread_mutex_lock(&g_threads_lock);
    for (int i = 1; i < ILX_MAX_THREADS; i++)
        if (!g_threads[i].used) { slot = i; break; }
    if (slot < 0) { pthread_mutex_unlock(&g_threads_lock); return -11 /* EAGAIN */; }

    ilx_thread *t = &g_threads[slot];
    memset(t, 0, sizeof *t);
    t->used = 1;
    (void)slot;
    t->tid = ilx_next_guest_tid();          /* monotonic, never reused */
    /* 0x00080000 is CLONE_SETTLS.  0x00040000 -- which this tested for a long
       time -- is CLONE_SYSVSEM, so every guest thread silently inherited the
       *parent's* thread pointer and glibc's pthread_self() answered the same
       for all of them (python: "_PyThreadState_Attach: non-NULL old thread
       state", and before that, anything that kept per-thread state). */
    t->guest_tp = (flags & 0x00080000 /*CLONE_SETTLS*/) && tls ? tls : guest_tp;
    /* A new thread inherits the creator's signal mask (Linux semantics; the
       caller looked it up with the interrupted rsp). */
    t->sigmask = sigmask;
    t->resume_rip = resume_rip;
    t->resume_rsp = stack;
    t->resume_rax = resume_rax;
    if (regs) memcpy(t->regs, regs, sizeof t->regs);
    t->clear_child_tid = (flags & 0x00200000 /* CLONE_CHILD_CLEARTID */) ? clear_tid : NULL;
    stack_range_of(stack, &t->stack_lo, &t->stack_hi);
    if (!t->stack_lo) { t->stack_lo = (stack & ~0xffffffULL); t->stack_hi = t->stack_lo + 0x1000000ULL; }
    trace_range("new", t->stack_lo, t->stack_hi);

    /* Publish the tid before the thread exists: glibc reads it from the child
       memory the moment the new thread starts running. */
    if ((flags & 0x00100000 /*CLONE_PARENT_SETTID*/) && parent_tid) *parent_tid = t->tid;
    if ((flags & 0x01000000 /*CLONE_CHILD_SETTID*/) && child_tid) *child_tid = t->tid;

    if (slot + 1 > g_threads_hi) g_threads_hi = slot + 1;
    __sync_fetch_and_add(&g_active_threads, 1);

    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, 512 * 1024);   /* our runtime's stack, not the guest's */
    int rc = pthread_create(&t->self, &attr, thread_main, t);
    pthread_attr_destroy(&attr);
    if (rc != 0) {
        __sync_fetch_and_sub(&g_active_threads, 1);
        t->used = 0;
        pthread_mutex_unlock(&g_threads_lock);
        return -(long)rc;
    }
    pthread_mutex_unlock(&g_threads_lock);
    return t->tid;
}

/* Called when a guest thread ends: clear the word pthread_join is waiting on,
   then let the Darwin thread go.  Runs with the guest's %gs still installed if
   the guest called exit(2), so switch back before touching libc. */
void ilx_thread_finish(ilx_thread *t, long status)
{
    if (t->host_tcb) ilx_gs_base_set(t->host_tcb);

    if (t->clear_child_tid) {
        *t->clear_child_tid = 0;
        ilx_futex_wake((uint32_t *)t->clear_child_tid, 1, 0xffffffffU);
    }
    if (t->rt_base || t->rt_slot > 0) {
        ilx_sig_release_altstack(t->rt_slot, t->rt_base, t->rt_len);
        t->rt_slot = -1; t->rt_base = NULL; t->rt_len = 0;
    }
    pthread_mutex_lock(&g_threads_lock);
    t->used = 0;
    __sync_fetch_and_sub(&g_active_threads, 1);
    pthread_mutex_unlock(&g_threads_lock);
    (void)status;
    /* Nothing more: ending the thread is the caller's job.  thread_main just
       returns from the start routine (which is how Darwin expects a thread to
       finish, and is what the guest's exit(2) is routed back to); only the
       fallback path below still needs pthread_exit(). */
}

/*
 * Where a guest thread goes when it calls exit(2).
 *
 * The trap epilogue points the thread's context here, so this runs *outside* the
 * signal handler, on the guest thread's own stack, with the guest's %gs still
 * installed.  All it has to do is put the Darwin TCB back -- a raw machdep
 * syscall, which needs no TLS -- and then end the thread the ordinary way.
 * The stack pointer identifies the thread exactly as it does in the handler.
 */
void ilx_thread_exit_stub(long status)
{
    uint64_t rsp;
#ifdef __aarch64__
    __asm__ volatile ("mov %0, sp" : "=r"(rsp));
#else
    __asm__ volatile ("movq %%rsp, %0" : "=r"(rsp));
#endif
    ilx_thread *t = ilx_thread_self_by_rsp(rsp);
    ilx_gs_base_set(t ? t->host_tcb : ilx_gs_host());   /* libc is usable again */
    if (t) {
        t->exit_status = (int)status;
        longjmp(t->exit_jmp, 1);      /* back to thread_main, on its own stack */
    }
    ilx_thread_exit_current((int)status);   /* no thread record: best effort */
    for (;;) { }
}

/* ---------------------------------------------------------------- exit -- */

/* Linux: exit(2) ends the calling thread, exit_group(2) ends the process. */
int ilx_thread_is_main(void)
{
    pthread_t me = pthread_self();
    for (int i = 0; i < ILX_MAX_THREADS; i++)
        if (g_threads[i].used && pthread_equal(g_threads[i].self, me)) return g_threads[i].is_main;
    return 1;
}

int ilx_thread_owns_tid(int tid)
{
    for (int i = 0; i < ILX_MAX_THREADS; i++)
        if (g_threads[i].used && g_threads[i].tid == tid) return 1;
    return 0;
}

void ilx_thread_set_clear_tid(int *p)
{
    pthread_t me = pthread_self();
    pthread_mutex_lock(&g_threads_lock);
    for (int i = 0; i < ILX_MAX_THREADS; i++)
        if (g_threads[i].used && pthread_equal(g_threads[i].self, me)) {
            g_threads[i].clear_child_tid = p;
            break;
        }
    pthread_mutex_unlock(&g_threads_lock);
}

/* /proc/self/task wants the set of tids. */
int ilx_thread_tid_at(int i)
{
    if (i < 0 || i >= ILX_MAX_THREADS || !g_threads[i].used) return 0;
    return g_threads[i].tid;
}

/* The guest signal mask of thread slot i; the main thread's lives in sig.c.
   An invalid slot reports "blocks everything", the safe answer for sig.c's
   choice of which thread should receive a pending process-directed signal. */
uint64_t ilx_thread_mask_at(int i)
{
    if (i < 0 || i >= ILX_MAX_THREADS || !g_threads[i].used) return ~0ULL;
    return g_threads[i].sigmask;
}

void ilx_thread_set_main_tp(uint64_t tp)
{
    if (tp) g_threads[0].guest_tp = tp;
}

void ilx_thread_set_tp(ilx_thread *t, uint64_t tp)
{
    if (t && tp) t->guest_tp = tp;
}

uint64_t ilx_thread_exit_stack(ilx_thread *t)
{
    if (t && t->rt_base && t->rt_len > 4096)
        return ((uint64_t)(uintptr_t)t->rt_base + (uint64_t)t->rt_len - 256) & ~15ULL;
    return 0;
}

/* Guest tids must look like Linux's: a per-process monotonic sequence that
 * does not get reused just because an earlier thread exited. (Reusing a slot
 * number made pthread_join'd threads collide: two threads in one process could
 * report the same gettid().) */
static int g_next_guest_tid;
static int ilx_next_guest_tid(void) {
    if (!g_next_guest_tid) g_next_guest_tid = (int)getpid() + 1;
    for (;;) {
        int cand = g_next_guest_tid++;
        if (g_next_guest_tid <= 0 || (uint32_t)g_next_guest_tid >= 0x3fffffffu)
            g_next_guest_tid = (int)getpid() + 1;
        if (cand <= 0 || cand == (int)getpid()) continue;
        int clash = 0;
        for (int i = 0; i < ILX_MAX_THREADS; i++)
            if (g_threads[i].used && g_threads[i].tid == cand) { clash = 1; break; }
        if (!clash) return cand;
    }
}

int ilx_thread_tid_of_self(void)
{
    pthread_t me = pthread_self();
    for (int i = 0; i < ILX_MAX_THREADS; i++) {
        if (!g_threads[i].used || !pthread_equal(g_threads[i].self, me)) continue;
        /* The main thread's tid is its pid, and a fork child inherits the
           parent's record -- so it must be read live.  Returning the recorded
           value made a forked child believe it was its parent, which is exactly
           the bug the shell's job bookkeeping cannot survive. */
        if (g_threads[i].is_main) return (int)getpid();
        return g_threads[i].tid;
    }
    return (int)getpid();
}

/* A thread that calls exit() stops being a thread: same clearing, no process. */
void ilx_thread_exit_current(int status)
{
    pthread_t me = pthread_self();
    ilx_thread *t = NULL;
    pthread_mutex_lock(&g_threads_lock);
    for (int i = 0; i < ILX_MAX_THREADS; i++)
        if (g_threads[i].used && pthread_equal(g_threads[i].self, me)) { t = &g_threads[i]; break; }
    pthread_mutex_unlock(&g_threads_lock);
    if (!t) pthread_exit(NULL);
    ilx_thread_finish(t, status);
    pthread_exit(NULL);          /* the only path that still needs it */
}

/* --------------------------------------------------------------- futex -- */

#define FUTEX_BUCKETS 256

typedef struct waiter {
    struct waiter     *next;
    uint32_t          *addr;
    unsigned           bucket;      /* kept here: requeue moves it between buckets */
    pthread_cond_t     cv;
    uint32_t           bitset;
    int                woken;
} waiter;

static pthread_mutex_t g_futex_lock = PTHREAD_MUTEX_INITIALIZER;
static waiter *g_futex_buckets[FUTEX_BUCKETS];

static void futex_fork_reset(void)
{
    pthread_mutex_init(&g_futex_lock, NULL);
    memset(g_futex_buckets, 0, sizeof g_futex_buckets);
}

static unsigned bucket_of(const uint32_t *addr)
{
    uintptr_t v = (uintptr_t)addr;
    return (unsigned)((v >> 4) ^ (v >> 12)) & (FUTEX_BUCKETS - 1);
}

/* EAGAIN (Darwin's 35) when the value moved; 0 when woken; ETIMEDOUT (60). */
long ilx_futex_wait(uint32_t *addr, uint32_t val, const int64_t *abs_mono, uint32_t bitset,
                    int realtime)
{
    if (!addr) return -ILX_EFAULT;
    if (bitset == 0) bitset = 0xffffffffU;

    pthread_mutex_lock(&g_futex_lock);
    if (*addr != val) { pthread_mutex_unlock(&g_futex_lock); return -35; }

    waiter w;
    memset(&w, 0, sizeof w);
    w.addr = addr;
    w.bitset = bitset;
    pthread_cond_init(&w.cv, NULL);
    unsigned b = bucket_of(addr);
    w.bucket = b;
    w.next = g_futex_buckets[b];
    g_futex_buckets[b] = &w;

    int rc = 0;
    if (abs_mono) {
        /*
         * The absolute time is on CLOCK_MONOTONIC by default, or on
         * CLOCK_REALTIME when the caller set FUTEX_CLOCK_REALTIME (0x100) --
         * which is what glibc's pthread_cond_timedwait uses by default.  The
         * first version converted both as if they were monotonic, so a
         * REALTIME deadline became ~1.7e9 seconds away and every timed wait
         * sat there for decades instead of timing out.
         */
        struct timeval tv;
        gettimeofday(&tv, NULL);
        int64_t target = abs_mono[0] * 1000000000LL + abs_mono[1];
        int64_t now_ns;
        if (realtime) {
            now_ns = (int64_t)tv.tv_sec * 1000000000LL + (int64_t)tv.tv_usec * 1000LL;
        } else {
            int64_t ms, mns;
            ilx_clock_monotonic(&ms, &mns);
            now_ns = ms * 1000000000LL + mns;
        }
        int64_t delta = target - now_ns;
        struct timespec ts;
        int64_t base_ns = (int64_t)tv.tv_sec * 1000000000LL + (int64_t)tv.tv_usec * 1000LL
                          + delta;
        ts.tv_sec = (time_t)(base_ns / 1000000000LL);
        ts.tv_nsec = (long)(base_ns % 1000000000LL);
        if (ts.tv_nsec < 0) { ts.tv_nsec += 1000000000L; ts.tv_sec--; }
        while (!w.woken && rc == 0) rc = pthread_cond_timedwait(&w.cv, &g_futex_lock, &ts);
        if (rc == ETIMEDOUT) rc = -60;
        else rc = 0;
    } else {
        while (!w.woken) pthread_cond_wait(&w.cv, &g_futex_lock);
    }

    /* unlink */
    waiter **pp = &g_futex_buckets[w.bucket];
    while (*pp && *pp != &w) pp = &(*pp)->next;
    if (*pp) *pp = w.next;
    pthread_cond_destroy(&w.cv);
    pthread_mutex_unlock(&g_futex_lock);
    return rc;
}

long ilx_futex_wake(uint32_t *addr, int n, uint32_t bitset)
{
    if (!addr) return -ILX_EFAULT;
    if (bitset == 0) bitset = 0xffffffffU;
    if (n == 0) return 0;              /* Linux: val 0 means "wake nobody" */
    int woke = 0;
    pthread_mutex_lock(&g_futex_lock);
    waiter **pp = &g_futex_buckets[bucket_of(addr)];
    while (*pp && (n < 0 || woke < n)) {
        waiter *w = *pp;
        if (w->woken || w->addr != addr || !(w->bitset & bitset)) {
            pp = &w->next;
            continue;
        }
        w->woken = 1;
        *pp = w->next;
        w->next = NULL;
        pthread_cond_signal(&w->cv);
        woke++;
    }
    pthread_mutex_unlock(&g_futex_lock);
    return woke;
}

/*
 * FUTEX_REQUEUE / CMP_REQUEUE: wake a few waiters and move the rest to another
 * address (glibc's pthread_cond_signal/broadcast use this to hand waiters
 * straight to the mutex's futex).  The old code returned 0 without touching
 * anyone: the waiters stayed queued on the condition variable and the mutex
 * unlock that should have woken them looked at the other address, so both
 * sides waited forever.
 */
long ilx_futex_requeue(uint32_t *addr, int nwake, uint32_t *addr2, int nreq,
                       int cmp, uint32_t cmpval)
{
    if (!addr || !addr2) return -ILX_EFAULT;
    pthread_mutex_lock(&g_futex_lock);
    if (cmp && *addr != cmpval) {
        pthread_mutex_unlock(&g_futex_lock);
        return -35 /* EAGAIN (Darwin): the value moved */;
    }
    unsigned b = bucket_of(addr), b2 = bucket_of(addr2);
    int woke = 0, moved = 0;
    waiter **pp = &g_futex_buckets[b];
    while (*pp) {
        waiter *w = *pp;
        if (w->woken || w->addr != addr) { pp = &w->next; continue; }
        if (nwake < 0 || woke < nwake) {
            w->woken = 1;
            pthread_cond_signal(&w->cv);
            *pp = w->next;
            w->next = NULL;
            woke++;
            continue;
        }
        if (nreq < 0 || moved < nreq) {
            *pp = w->next;
            w->addr = addr2;
            w->bucket = b2;
            w->next = g_futex_buckets[b2];
            g_futex_buckets[b2] = w;
            moved++;
            continue;
        }
        pp = &w->next;
    }
    pthread_mutex_unlock(&g_futex_lock);
    return woke + moved;
}

long ilx_futex_wake_op(uint32_t *addr, int nwake, uint32_t *addr2, int nwake2, uint32_t val3)
{
    if (!addr || !addr2) return -ILX_EFAULT;
    int op    = (int)((val3 >> 28) & 0xf);
    int cmp   = (int)((val3 >> 24) & 0xf);
    int oparg = (int)((int32_t)(val3 << 8) >> 20);   /* sign-extended 12-bit */
    int cmparg = (int)((int32_t)(val3 << 20) >> 20); /* sign-extended 12-bit */
    if (op & 8) { op &= 7; oparg = 1 << (oparg & 31); }

    pthread_mutex_lock(&g_futex_lock);
    uint32_t oldval = *addr2;
    uint32_t newval = oldval;
    switch (op) {
    case 0: newval = (uint32_t)oparg; break;                /* FUTEX_OP_SET */
    case 1: newval = oldval + (uint32_t)oparg; break;       /* FUTEX_OP_ADD */
    case 2: newval = oldval | (uint32_t)oparg; break;       /* FUTEX_OP_OR */
    case 3: newval = oldval & ~(uint32_t)oparg; break;      /* FUTEX_OP_ANDN */
    case 4: newval = oldval ^ (uint32_t)oparg; break;       /* FUTEX_OP_XOR */
    default: pthread_mutex_unlock(&g_futex_lock); return -ILX_ENOSYS;
    }
    *addr2 = newval;

    int woke = 0;
    if (nwake != 0) {
        waiter **pp = &g_futex_buckets[bucket_of(addr)];
        while (*pp && (nwake < 0 || woke < nwake)) {
            waiter *w = *pp;
            if (w->woken || w->addr != addr) { pp = &w->next; continue; }
            w->woken = 1; *pp = w->next; w->next = NULL;
            pthread_cond_signal(&w->cv);
            woke++;
        }
    }
    int cond = 0;
    switch (cmp) {
    case 0: cond = ((int32_t)oldval == cmparg); break;      /* EQ */
    case 1: cond = ((int32_t)oldval != cmparg); break;      /* NE */
    case 2: cond = ((int32_t)oldval <  cmparg); break;      /* LT */
    case 3: cond = ((int32_t)oldval <= cmparg); break;      /* LE */
    case 4: cond = ((int32_t)oldval >  cmparg); break;      /* GT */
    case 5: cond = ((int32_t)oldval >= cmparg); break;      /* GE */
    }
    if (cond && nwake2 != 0) {
        int woke2 = 0;
        waiter **pp = &g_futex_buckets[bucket_of(addr2)];
        while (*pp && (nwake2 < 0 || woke2 < nwake2)) {
            waiter *w = *pp;
            if (w->woken || w->addr != addr2) { pp = &w->next; continue; }
            w->woken = 1; *pp = w->next; w->next = NULL;
            pthread_cond_signal(&w->cv);
            woke2++;
        }
        woke += woke2;
    }
    pthread_mutex_unlock(&g_futex_lock);
    return woke;
}

/* ------------------------------------------------------------- signals -- */

/* tgkill(tgid, tid, sig): route to the thread that owns that tid. */
long ilx_thread_kill(int tid, int dsig)
{
    pthread_t target = (pthread_t)0;
    pthread_mutex_lock(&g_threads_lock);
    for (int i = 0; i < ILX_MAX_THREADS; i++)
        if (g_threads[i].used && g_threads[i].tid == tid) { target = g_threads[i].self; break; }
    pthread_mutex_unlock(&g_threads_lock);
    if (!target) return -3 /* ESRCH */;
    return pthread_kill(target, dsig) == 0 ? 0 : -(long)errno;
}
