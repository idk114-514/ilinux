/*
 * ptrace.c - Linux's ptrace, emulated between two ilinux processes.
 *
 * The platform does not give us a real one.  macOS 10.8's kernel has no
 * PT_GETREGS at all ("None for the i386 at this time", bsd/i386/ptrace.h), and
 * task_for_pid() on a PT_TRACE_ME child returns KERN_FAILURE for an
 * unprivileged, unsigned parent -- measured with a probe on this machine.  So
 * neither Darwin ptrace nor Mach task ports can hand a debugger its victim's
 * registers or memory.
 *
 * Both sides of Linux ptrace are *our* runtime, though, and that is enough:
 *
 *  - the tracee, at a stop point, has its own address space and its own
 *    ucontext.  It can answer "read this address", "write that word", "here are
 *    the registers" itself,
 *  - the tracer is another ilinux process that knows the tracee's pid.
 *
 * The channel is a pair of named FIFOs in the guest's /tmp, one per tracee:
 *
 *      /tmp/.ilx-ptrace-<pid>.evt   tracee -> tracer (stop events, replies)
 *      /tmp/.ilx-ptrace-<pid>.req   tracer -> tracee (requests, resume)
 *
 * A stop is: the tracee writes a stop record, then loops reading requests until
 * a resume.  wait4() in the tracer learns about it by reading the event FIFO
 * instead of the OS wait state, and synthesises Linux's stop status.  When the
 * tracee really exits, the event says so and the tracer falls through to the
 * real wait4 to reap.
 *
 * What this buys is exactly what gdb and strace use: syscall-entry/exit stops,
 * register access, arbitrary memory access, single-step, signal stops.
 */
#include "ilx.h"

#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <dirent.h>
#include <sys/wait.h>

#ifdef __aarch64__
#define PT_NREGS       34          /* struct user_pt_regs: x0..x30, sp, pc, pstate */
#define PT_REG_PC      32
#define PT_REG_SP      31
#define PT_REG_RET     0           /* x0 */
#define PT_AUDIT_ARCH  0xc00000b7U /* AUDIT_ARCH_AARCH64 */
#define PT_NR_EXECVE   221
typedef arm_thread_state64_t pt_regs_ctx;
#else
#define PT_NREGS       27          /* struct user_regs_struct */
#define PT_REG_PC      16
#define PT_REG_SP      19
#define PT_REG_RET     10          /* rax */
#define PT_AUDIT_ARCH  0xc000003eU /* AUDIT_ARCH_X86_64 */
#define PT_NR_EXECVE   59
typedef x86_thread_state64_t pt_regs_ctx;
#endif

/* Linux request numbers (x86-64). */
#define PTRACE_TRACEME      0
#define PTRACE_PEEKTEXT     1
#define PTRACE_PEEKDATA     2
#define PTRACE_PEEKUSER     3
#define PTRACE_POKETEXT     4
#define PTRACE_POKEDATA     5
#define PTRACE_POKEUSER     6
#define PTRACE_CONT         7
#define PTRACE_KILL         8
#define PTRACE_SINGLESTEP   9
#define PTRACE_GETREGS      12
#define PTRACE_SETREGS      13
#define PTRACE_GETFPREGS    14
#define PTRACE_SETFPREGS    15
#define PTRACE_ATTACH       16
#define PTRACE_DETACH       17
#define PTRACE_GETFPXREGS   18
#define PTRACE_SETFPXREGS   19
#define PTRACE_SYSCALL      24
#define PTRACE_GETREGSET     0x4204
#define PTRACE_SETREGSET     0x4205
#define PTRACE_SETOPTIONS   0x4200
#define PTRACE_GET_SYSCALL_INFO 0x420e
#define PTRACE_GETEVENTMSG  0x4201
#define PTRACE_GETSIGINFO   0x4202
#define PTRACE_SETSIGINFO   0x4203

#define PTRACE_O_TRACESYSGOOD 0x00000001
#define PTRACE_O_TRACEEXEC     0x00000010
#define PTRACE_O_TRACEEXIT     0x00000040

#define MX_STOP 0x53544f50     /* 'STOP' */
#define MX_CMD  0x434d4421     /* 'CMD!' */
#define MX_RPL  0x52504c21     /* 'RPL!' */

/* Stop reasons. */
#define R_ENTRY  1
#define R_EXIT   2
#define R_SIGNAL 3
#define R_EXEC   4
#define R_QUIT   5
#define R_STEP   6
#define R_EVENT_EXIT 7

/* Commands. */
#define C_PEEK   1
#define C_POKE   2
#define C_GETREG 3
#define C_SETREG 4
#define C_RESUME 5
#define C_KILL   6
#define C_DETACH 7
#define C_INFO   8
#define C_OPTS   9     /* fire-and-forget: the tracer's SETOPTIONS value */

/* Resume modes. */
#define M_CONT   0
#define M_SYSCALL 1
#define M_STEP   2

struct pt_stop {
    uint32_t magic;
    uint32_t reason;
    int32_t  sig;
    int32_t  status;
    uint64_t nr;
    uint64_t regs[PT_NREGS];
};

struct pt_cmd {
    uint32_t magic;
    uint32_t op;
    int32_t  sig;
    uint32_t mode;
    uint64_t addr;
    uint64_t value;
    uint64_t regs[PT_NREGS];
};

struct pt_rpl {
    uint32_t magic;
    int32_t  err;
    uint64_t value;
    uint64_t regs[PT_NREGS];
};

/* ------------------------------------------------------------- per process */

static int g_pt_traced;              /* this process is being traced */
static int g_pt_req = -1, g_pt_evt = -1;
static int g_pt_mode = M_CONT;       /* resume mode for syscall stops */
static int g_pt_options;             /* TRACESYSGOOD etc. */
static int g_pt_debug;
static int g_pt_entry_stopped;   /* an entry stop was reported for the current syscall */
static uint64_t g_pt_pending_regs[PT_NREGS];
static int g_pt_have_pending;
static uint64_t g_pt_last_nr;     /* syscall number, entry -> exit */
static int g_pt_exec_exit_pending; /* execve's entry stop was reported; the new
                                      image owes the tracer its exit stop */
static int g_pt_resume_sig;       /* the signal the tracer attached to its last
                                     resume; whoever owns the stop delivers it */
static void pt_deliver_resume_sig(void);

/* The last stop a tracee reported: GETSIGINFO rebuilds the siginfo from it. */
struct pt_last {
    uint32_t reason;
    int32_t  sig;
    uint64_t nr;
    uint64_t rip;
    int32_t  status;
};

/* The tracer's view: one open channel per tracee. */
#define PT_MAX_CHILDREN 8
static struct {
    int pid;
    int req, evt;                     /* -1: the channel is not open yet */
    int options;
    struct pt_last last;
} g_pt_children[PT_MAX_CHILDREN];

static char *pt_base(int pid, const char *ext, char *out, size_t n)
{
    char guest[128];
    snprintf(guest, sizeof guest, "/tmp/.ilx-ptrace-%d.%s", pid, ext);
    if (ilx_fs_path(guest, out, n) != 0) return NULL;
    return out;
}

/* ------------------------------------------------------ register mapping */

/*
 * Linux's struct user_regs_struct, in order: the layout a guest debugger reads
 * with PTRACE_GETREGS.
 */
#ifdef __aarch64__
/* Linux aarch64 struct user_pt_regs: x0..x30, sp, pc, pstate (34 * 8 = 272 bytes). */
static void regs_from_uc(const arm_thread_state64_t *r, uint64_t g[PT_NREGS], uint64_t tp)
{
    (void)tp;
    for (int i = 0; i < 29; i++) g[i] = r->__x[i];
    g[29] = r->__fp;
    g[30] = r->__lr;
    g[31] = r->__sp;
    g[32] = r->__pc;
    g[33] = (uint64_t)r->__cpsr;
}

static void uc_from_regs(const uint64_t g[PT_NREGS], arm_thread_state64_t *r)
{
    for (int i = 0; i < 29; i++) r->__x[i] = g[i];
    r->__fp   = g[29];
    r->__lr   = g[30];
    r->__sp   = g[31];
    r->__pc   = g[32];
    r->__cpsr = (uint32_t)g[33];
}
#else
static void regs_from_uc(const x86_thread_state64_t *r, uint64_t g[PT_NREGS], uint64_t fsbase)
{
    g[0]  = r->__r15;  g[1]  = r->__r14;  g[2]  = r->__r13;  g[3]  = r->__r12;
    g[4]  = r->__rbp;  g[5]  = r->__rbx;  g[6]  = r->__r11;  g[7]  = r->__r10;
    g[8]  = r->__r9;   g[9]  = r->__r8;   g[10] = r->__rax;  g[11] = r->__rcx;
    g[12] = r->__rdx;  g[13] = r->__rsi;  g[14] = r->__rdi;  g[15] = 0; /* orig_rax */
    g[16] = r->__rip;  g[17] = r->__cs;   g[18] = r->__rflags; g[19] = r->__rsp;
    g[20] = 0x2b;      g[21] = fsbase;    g[22] = 0;          g[23] = 0;
    g[24] = 0;         g[25] = 0;         g[26] = 0;
}

static void uc_from_regs(const uint64_t g[PT_NREGS], x86_thread_state64_t *r)
{
    r->__r15 = g[0];  r->__r14 = g[1];  r->__r13 = g[2];  r->__r12 = g[3];
    r->__rbp = g[4];  r->__rbx = g[5];  r->__r11 = g[6];  r->__r10 = g[7];
    r->__r9  = g[8];  r->__r8  = g[9];  r->__rax = g[10]; r->__rcx = g[11];
    r->__rdx = g[12]; r->__rsi = g[13]; r->__rdi = g[14];
    r->__rip = g[16]; r->__cs  = g[17]; r->__rflags = g[18]; r->__rsp = g[19];
}
#endif

/* ------------------------------------------------------------ tracee side */

static long pt_read_full(int fd, void *buf, size_t n)
{
    char *p = buf;
    size_t got = 0;
    while (got < n) {
        long r = ilx_raw3(ILX_CLASS_UNIX | ILX_SYS_read, fd, (long)(uintptr_t)(p + got),
                          (long)(n - got));
        if (r == -4 /*EINTR*/) continue;
        if (r < 0) return r;
        if (r == 0) return -5 /* EIO: channel closed */;
        got += (size_t)r;
    }
    return 0;
}

static long pt_write_full(int fd, const void *buf, size_t n)
{
    const char *p = buf;
    size_t put = 0;
    while (put < n) {
        long r = ilx_raw3(ILX_CLASS_UNIX | ILX_SYS_write, fd, (long)(uintptr_t)(p + put),
                          (long)(n - put));
        if (r == -4) continue;
        if (r < 0) return r;
        put += (size_t)r;
    }
    return 0;
}

void ilx_ptrace_init_from_env(void)
{
    { extern char **environ; for (char **e = environ; e && *e; e++)
        if (strncmp(*e, "ILX_PTRACE_DEBUG=", 17) == 0) g_pt_debug = 1; }
    extern char **environ;
    const char *req = NULL, *evt = NULL;
    for (char **e = environ; e && *e; e++) {
        if (strncmp(*e, "ILX_PTRACE_REQ=", 15) == 0) req = *e + 15;
        if (strncmp(*e, "ILX_PTRACE_EVT=", 15) == 0) evt = *e + 15;
    }
    /* The execve this process is the result of was traced at its entry stop;
       Linux still owes the tracer the syscall's exit stop, which no longer
       exists anywhere in this fresh address space.  main() reports it before
       entering the guest (see ilx_ptrace_exec_exit_stop). */
    if (getenv("ILX_PTRACE_EXEC_ENTRY")) {
        g_pt_exec_exit_pending = 1;
        unsetenv("ILX_PTRACE_EXEC_ENTRY");
    }
    /* SETOPTIONS was called on the pre-exec process; the new image needs its
       own copy (TRACEEXIT decides whether it reports the exit event). */
    { const char *o = getenv("ILX_PTRACE_OPTS");
      if (o) { g_pt_options = atoi(o); unsetenv("ILX_PTRACE_OPTS"); } }
    if (!req || !evt) return;
    g_pt_req = atoi(req);
    g_pt_evt = atoi(evt);
    g_pt_traced = 1;
    g_pt_mode = M_CONT;
}

int ilx_ptrace_exec_entry_pending(void) { return g_pt_exec_exit_pending; }

/* A forked child of a tracee is a new process with no tracer (Linux only
   follows it when PTRACE_O_TRACEFORK is set, which is not emulated).  It must
   not inherit the parent's channel: two processes writing stop records into
   one FIFO is chaos, and the inherited request-end descriptor would keep the
   dead parent's channel looking alive. */
void ilx_ptrace_fork_child(void)
{
    if (g_pt_req >= 0) ilx_raw1(ILX_CLASS_UNIX | ILX_SYS_close, g_pt_req);
    if (g_pt_evt >= 0) ilx_raw1(ILX_CLASS_UNIX | ILX_SYS_close, g_pt_evt);
    g_pt_req = g_pt_evt = -1;
    g_pt_traced = 0;
    g_pt_options = 0;
    g_pt_entry_stopped = 0;
    g_pt_exec_exit_pending = 0;
    unsetenv("ILX_PTRACE_REQ");
    unsetenv("ILX_PTRACE_EVT");
}

int ilx_ptrace_traced(void) { return g_pt_traced; }
int ilx_ptrace_entry_stopped(void) { return g_pt_entry_stopped; }
void ilx_ptrace_note_nr(uint64_t nr) { g_pt_last_nr = nr; }
int ilx_ptrace_mode(void) { return g_pt_mode; }

/*
 * Stop here and serve the tracer until it resumes us.  Called from the trap
 * handler with the guest's ucontext.  `entry` is 1 at syscall entry, 0 at
 * return; `is_signal`/`sig` report a signal-delivery stop.
 */
/* Serve the tracer until it resumes us.  uc is NULL for the exec stop (there
   is no interrupted context yet); register updates are then dropped. */
static long pt_serve(struct pt_stop *st, ucontext_t *uc)
{
    pt_regs_ctx *r = uc ? &uc->uc_mcontext->__ss : NULL;

    if (g_pt_debug)
        fprintf(stderr, "[ptrace] stop pid=%d reason=%u sig=%d nr=%llu pc=%#llx sp=%#llx\n",
                (int)ilx_raw0(ILX_CLASS_UNIX | 20), st->reason, st->sig,
                (unsigned long long)st->nr,
                (unsigned long long)st->regs[PT_REG_PC], (unsigned long long)st->regs[PT_REG_SP]);
    g_pt_resume_sig = 0;
    if (pt_write_full(g_pt_evt, st, sizeof *st) < 0) { g_pt_traced = 0; return 0; }
    /* Linux sends SIGCHLD to the tracer at every ptrace stop.  A tracer that
       waits with sigsuspend instead of a blocking wait4 -- gdb does -- never
       wakes up without it, because a synthetic stop is not a kernel state
       change.  Darwin's SIGCHLD is 20 (Linux's is 17); the tracer is our
       parent, as TRACEME requires. */
    ilx_raw3(ILX_CLASS_UNIX | 37 /* kill */,
             ilx_raw0(ILX_CLASS_UNIX | 39 /* getppid */), 20, 0);

    for (;;) {
        struct pt_cmd c;
        long rl = pt_read_full(g_pt_req, &c, sizeof c);
        if (rl < 0) { g_pt_traced = 0; return 0; }
        if (c.magic != MX_CMD) continue;

        if (g_pt_debug)
            fprintf(stderr, "[ptrace] cmd pid=%d op=%u mode=%u sig=%d\n",
                    (int)ilx_raw0(ILX_CLASS_UNIX | 20), c.op, c.mode, c.sig);
        switch (c.op) {
        case C_PEEK: {
            struct pt_rpl rp;
            memset(&rp, 0, sizeof rp);
            rp.magic = MX_RPL;
            if (ilx_mem_read(c.addr, &rp.value) != 0)
                rp.err = 5 /* EIO, as Linux answers for a bad address */;
            if (g_pt_debug) {
                static int shown;
                if (shown++ < 16)
                    fprintf(stderr, "[ptrace] peek addr=%#llx val=%#llx\n",
                            (unsigned long long)c.addr, (unsigned long long)rp.value);
            }
            pt_write_full(g_pt_evt, &rp, sizeof rp);
            break;
        }
        case C_POKE: {
            struct pt_rpl rp;
            memset(&rp, 0, sizeof rp);
            rp.magic = MX_RPL;
            if (ilx_mem_write(c.addr, c.value) != 0) rp.err = 5 /* EIO */;
            pt_write_full(g_pt_evt, &rp, sizeof rp);
            break;
        }
        case C_GETREG: {
            struct pt_rpl rp;
            memset(&rp, 0, sizeof rp);
            rp.magic = MX_RPL;
            memcpy(rp.regs, st->regs, sizeof rp.regs);
            pt_write_full(g_pt_evt, &rp, sizeof rp);
            break;
        }
        case C_INFO: {
            struct pt_rpl rp;
            memset(&rp, 0, sizeof rp);
            rp.magic = MX_RPL;
            rp.value = ((uint64_t)st->reason << 32) | (uint32_t)st->nr;
            memcpy(rp.regs, st->regs, sizeof rp.regs);
            pt_write_full(g_pt_evt, &rp, sizeof rp);
            break;
        }
        case C_OPTS:
            /* SETOPTIONS does not need an answer, and often arrives while we
               are stopped anyway -- apply it before the next resume. */
            g_pt_options = (int)c.value;
            break;
        case C_SETREG:
            if (r) {
                memcpy(g_pt_pending_regs, c.regs, sizeof g_pt_pending_regs);
                g_pt_have_pending = 1;
                /* Linux applies PTRACE_SETREGS at once: a following
                   PTRACE_GETREGS must show the new values.  Keeping them only
                   in the pending buffer made the two views diverge -- gdb
                   read back the stale stop PC and resumed its breakpoint
                   step-over at an address it had seen several stops ago. */
                memcpy(st->regs, c.regs, sizeof st->regs);
                if (g_pt_debug)
                    fprintf(stderr, "[ptrace] setregs pc=%#llx sp=%#llx ret=%#llx\n",
                            (unsigned long long)c.regs[PT_REG_PC], (unsigned long long)c.regs[PT_REG_SP],
                            (unsigned long long)c.regs[PT_REG_RET]);
            }
            { struct pt_rpl rp; memset(&rp, 0, sizeof rp); rp.magic = MX_RPL;
              pt_write_full(g_pt_evt, &rp, sizeof rp); }
            break;
        case C_RESUME:
            if (r) {
                if (g_pt_have_pending) {
                    uc_from_regs(g_pt_pending_regs, r);
                    g_pt_have_pending = 0;
                }
#ifndef __aarch64__
                if (c.mode == M_STEP) r->__rflags |= 0x100;      /* trap flag */
#endif
                if (c.sig > 0) {
                    g_pt_resume_sig = (int)c.sig;
                }
            }
            if (g_pt_debug && r)
                fprintf(stderr, "[ptrace] resume pid=%d mode=%u\n",
                        (int)ilx_raw0(ILX_CLASS_UNIX | 20), c.mode);
            /* The resume mode matters even with no context to write back (the
               exec stop has none): the new image decides whether it still owes
               the tracer execve's syscall-exit stop from exactly this. */
            g_pt_mode = (int)c.mode;
            return 0;
        case C_DETACH:
            if (r && g_pt_have_pending) { uc_from_regs(g_pt_pending_regs, r); g_pt_have_pending = 0; }
            g_pt_traced = 0;
            { char a[2048], b[2048]; int pid = (int)ilx_raw0(ILX_CLASS_UNIX | 20);
              if (pt_base(pid, "req", a, sizeof a)) unlink(a);
              if (pt_base(pid, "evt", b, sizeof b)) unlink(b);
              snprintf(a, sizeof a, "/tmp/.ilx-ptrace-%d.par", pid);
              if (ilx_fs_path(a, b, sizeof b) == 0) unlink(b); }
            return 0;
        case C_KILL:
            if (ilx_ptrace_traced()) ilx_ptrace_exit_stop(137 /* SIGKILL */);
            ilx_raw1(ILX_CLASS_UNIX | ILX_SYS_exit, 137);
            for (;;) { }
        default:
            break;
        }
    }
}

long ilx_ptrace_stop(ucontext_t *uc, int reason, int sig, long status)
{
    if (!g_pt_traced || g_pt_req < 0) return 0;
    pt_regs_ctx *r = &uc->uc_mcontext->__ss;

    struct pt_stop st;
    memset(&st, 0, sizeof st);
    st.magic = MX_STOP;
    st.reason = (uint32_t)reason;
    st.sig = sig;
    st.status = (int32_t)status;
#ifdef __aarch64__
    uint64_t tp = (uint64_t)(uintptr_t)ilx_thread_guest_tp(r->__sp);
    if (!tp) tp = (uint64_t)(uintptr_t)ilx_guest_tp;
    regs_from_uc(r, st.regs, tp);
    if (reason == R_ENTRY) {
        g_pt_entry_stopped = 1;
        g_pt_last_nr = r->__x[8];
        st.nr = r->__x[8];
    } else {
        g_pt_entry_stopped = 0;
        st.nr = g_pt_last_nr;
    }
#else
    uint64_t fsbase = (uint64_t)(uintptr_t)ilx_thread_guest_tp(r->__rsp);
    if (!fsbase) fsbase = (uint64_t)(uintptr_t)ilx_guest_tp;
    regs_from_uc(r, st.regs, fsbase);
    if (reason == R_ENTRY) {
        g_pt_entry_stopped = 1;
        g_pt_last_nr = r->__rax;
        st.nr = r->__rax;
        st.regs[15] = r->__rax;            /* orig_rax */
    } else {
        g_pt_entry_stopped = 0;            /* the exit stop completes the pair */
        st.nr = g_pt_last_nr;
        st.regs[15] = g_pt_last_nr;
    }
#endif
    long rv = pt_serve(&st, uc);
    pt_deliver_resume_sig();
    return rv;
}

/* A traced child stops right after exec, before the new image runs (Linux
   delivers SIGTRAP there, and strace's first wait is for exactly that). */
void ilx_ptrace_exec_stop(uint64_t entry, uint64_t sp)
{
    if (!g_pt_traced || g_pt_evt < 0) return;
    struct pt_stop st;
    memset(&st, 0, sizeof st);
    st.magic = MX_STOP;
    st.reason = R_EXEC;
    st.sig = 5 /* SIGTRAP */;
#ifdef __aarch64__
    st.regs[PT_REG_SP] = sp;
    st.regs[PT_REG_PC] = entry;
#else
    st.regs[16] = entry;      /* rip */
    st.regs[17] = 0x33;       /* cs  */
    st.regs[18] = 0x202;      /* rflags */
    st.regs[19] = sp;         /* rsp */
    st.regs[20] = 0x2b;       /* ss  */
#endif
    pt_serve(&st, NULL);
    pt_deliver_resume_sig();
}

/* Linux serves a tracee's auxv through /proc/<pid>/auxv, and gdb reads it to
   relocate a PIE (AT_ENTRY - e_entry).  A process cannot read another one's
   memory here, so a traced process publishes its auxv under the guest's /tmp
   at startup; the tracer's /proc layer reads that file. */
void ilx_ptrace_publish_auxv(void)
{
    uint64_t *a;
    int n;
    ilx_guest_auxv(&a, &n);
    if (n <= 0) return;
    char g[128], h[2048];
    int pid = (int)ilx_raw0(ILX_CLASS_UNIX | 20);
    snprintf(g, sizeof g, "/tmp/.ilx-auxv-%d", pid);
    if (ilx_fs_path(g, h, sizeof h) != 0) return;
    int fd = open(h, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (fd < 0) return;
    size_t want = (size_t)n * sizeof(uint64_t), off = 0;
    while (off < want) {
        ssize_t k = write(fd, (char *)a + off, want - off);
        if (k <= 0) break;
        off += (size_t)k;
    }
    close(fd);
}

/* Called when the tracee is about to exit for real. */
void ilx_ptrace_exit_stop(int status)
{
    if (!g_pt_traced || g_pt_evt < 0) return;
    struct pt_stop st;
    memset(&st, 0, sizeof st);
    st.magic = MX_STOP;
    st.reason = R_QUIT;
    st.status = status;
    pt_write_full(g_pt_evt, &st, sizeof st);
    /* The channel dies with the process.  A tracer that already holds the
       event fd still reads the record; one that has not opened it yet must not
       find a stale FIFO later (a pid from a previous run would then surface in
       an unrelated tracer's wait4 as "unknown pid"). */
    { char a[2048], b[2048]; int pid = (int)ilx_raw0(ILX_CLASS_UNIX | 20);
      if (pt_base(pid, "req", a, sizeof a)) unlink(a);
      if (pt_base(pid, "evt", b, sizeof b)) unlink(b);
      snprintf(a, sizeof a, "/tmp/.ilx-ptrace-%d.par", pid);
      if (ilx_fs_path(a, b, sizeof b) == 0) unlink(b);
      snprintf(a, sizeof a, "/tmp/.ilx-auxv-%d", pid);
      if (ilx_fs_path(a, b, sizeof b) == 0) unlink(b); }
}

/* PTRACE_EVENT_EXIT: Linux reports it before the process really goes away, so
   the tracer can still inspect the victim (strace prints the pending syscall's
   "= ?" from exactly this stop).  Whether the tracer asked for it is known
   from SETOPTIONS, which the tracer forwards as C_OPTS. */
void ilx_ptrace_exit_event(int status)
{
    if (!g_pt_traced || g_pt_evt < 0) return;
    if (!(g_pt_options & PTRACE_O_TRACEEXIT)) return;
    struct pt_stop st;
    memset(&st, 0, sizeof st);
    st.magic = MX_STOP;
    st.reason = R_EVENT_EXIT;
    st.sig = 5;                /* SIGTRAP */
    st.status = status;
    pt_serve(&st, NULL);
}

int ilx_ptrace_options(void) { return g_pt_options; }

/* The signal the tracer attached to its last resume, or 0. */
int ilx_ptrace_take_resume_sig(void)
{
    int s = g_pt_resume_sig;
    g_pt_resume_sig = 0;
    return s;
}

static void pt_deliver_resume_sig(void)
{
    int s = ilx_ptrace_take_resume_sig();
    if (!s) return;
    int d = ilx_sig_lx_to_darwin(s);
    if (d)
        ilx_raw3(ILX_CLASS_UNIX | 37 /* kill */,
                 ilx_raw0(ILX_CLASS_UNIX | 20), (long)d, 0);
}

/* A synchronous fault in a traced process: Linux turns it into a signal stop
   (the faulting instruction stays pending) and the tracer decides whether the
   signal is delivered.  gdb's NX self-test is built on exactly this stop; the
   old code handed the signal straight to the guest's own handler, so gdb's
   fatal-signal handler ran in the forked probe child and printed
   "Fatal signal: Bus error" during startup.  Returns the signal the tracer
   attached to its resume (0 = suppressed, retry the instruction). */
int ilx_ptrace_fault_stop(ucontext_t *uc, int sig)
{
    if (!g_pt_traced || g_pt_req < 0) return 0;
    struct pt_stop st;
    memset(&st, 0, sizeof st);
    st.magic = MX_STOP;
    st.reason = R_SIGNAL;
    st.sig = sig;
    pt_regs_ctx *r = &uc->uc_mcontext->__ss;
#ifdef __aarch64__
    uint64_t tp = (uint64_t)(uintptr_t)ilx_thread_guest_tp(r->__sp);
    if (!tp) tp = (uint64_t)(uintptr_t)ilx_guest_tp;
    regs_from_uc(r, st.regs, tp);
#else
    uint64_t fsbase = (uint64_t)(uintptr_t)ilx_thread_guest_tp(r->__rsp);
    if (!fsbase) fsbase = (uint64_t)(uintptr_t)ilx_guest_tp;
    regs_from_uc(r, st.regs, fsbase);
    st.regs[15] = 0;                  /* not inside a syscall */
#endif
    pt_serve(&st, uc);
    return ilx_ptrace_take_resume_sig();
}

void ilx_ptrace_exec_exit_stop(uint64_t entry, uint64_t sp)
{
    g_pt_exec_exit_pending = 0;
    if (!g_pt_traced || g_pt_evt < 0 || g_pt_mode != M_SYSCALL) return;
    struct pt_stop st;
    memset(&st, 0, sizeof st);
    st.magic = MX_STOP;
    st.reason = R_EXIT;
    st.nr = PT_NR_EXECVE;
#ifdef __aarch64__
    st.regs[PT_REG_RET] = 0;
    st.regs[8] = PT_NR_EXECVE;
    st.regs[PT_REG_SP] = sp;
    st.regs[PT_REG_PC] = entry;
#else
    st.regs[10] = 0;           /* rax: the exec succeeded */
    st.regs[15] = 59;          /* orig_rax */
    st.regs[16] = entry;
    st.regs[17] = 0x33;
    st.regs[18] = 0x202;
    st.regs[19] = sp;
    st.regs[20] = 0x2b;
#endif
    pt_serve(&st, NULL);
    pt_deliver_resume_sig();
}

/* ------------------------------------------------------------ tracer side */

static int pt_child_slot(int pid, int create)
{
    for (int i = 0; i < PT_MAX_CHILDREN; i++)
        if (g_pt_children[i].pid == pid) return i;
    if (!create) return -1;
    for (int i = 0; i < PT_MAX_CHILDREN; i++)
        if (g_pt_children[i].pid == 0) {
            /* A slot must not look "open" just because zeroed memory says fd 0.
               SETOPTIONS often arrives before the channel exists, and the old
               code then wrote every command to stdin and read the reply from
               it (or reset the options when the channel was finally opened). */
            g_pt_children[i].pid = pid;
            g_pt_children[i].req = -1;
            g_pt_children[i].evt = -1;
            g_pt_children[i].options = 0;
            return i;
        }
    return -1;
}

/* Is the tracee behind this channel still alive?  It holds the request FIFO
   open for reading; when it dies, an O_WRONLY|O_NONBLOCK open fails with
   ENXIO.  This is what tells a live tracee from the stale FIFOs a SIGKILLed
   one leaves behind. */
static int pt_channel_alive(int pid)
{
    char a[2048];
    if (!pt_base(pid, "req", a, sizeof a)) return 0;
    int fd = open(a, O_WRONLY | O_NONBLOCK);
    if (fd < 0) return 0;
    close(fd);
    return 1;
}

static int pt_child_open(int pid, int *req, int *evt)
{
    int slot = pt_child_slot(pid, 0);
    if (slot >= 0 && g_pt_children[slot].req >= 0) {
        *req = g_pt_children[slot].req;
        *evt = g_pt_children[slot].evt;
        return 0;
    }
    char a[2048], b[2048];
    if (!pt_base(pid, "req", a, sizeof a) || !pt_base(pid, "evt", b, sizeof b)) return -1;
    /* Directions matter: the tracee holds both ends O_RDWR, so the tracer can
       open its ends without blocking, and if the tracee dies the event FIFO
       really reports EOF (an O_RDWR tracer would keep its own writer alive and
       wait forever).
       Non-blocking opens on purpose: if the tracee is already dead, blocking
       opens on both FIFOs wait for a peer that will never come. */
    int r = open(a, O_WRONLY | O_NONBLOCK);
    int e = open(b, O_RDONLY | O_NONBLOCK);
    if (r < 0 || e < 0) {
        if (r >= 0) close(r);
        if (e >= 0) close(e);
        return -1;
    }
    int fl = fcntl(e, F_GETFL, 0);
    fcntl(e, F_SETFL, fl & ~O_NONBLOCK);
    slot = pt_child_slot(pid, 1);
    if (slot < 0) { close(r); close(e); return -1; }
    g_pt_children[slot].req = r;
    g_pt_children[slot].evt = e;
    /* Options stay: SETOPTIONS may have created this slot before the channel
       existed, and that is the only place they are set. */
    *req = r; *evt = e;
    return 0;
}

/* Every channel records who its tracer is.  wait4(-1) has to scan a shared
   directory -- a *different* ilinux process's leftover channels must not be
   read as this tracer's events (that is exactly how one gdb run poisoned the
   next: an orphaned probe child still held a stop record, the new gdb read it,
   and waited forever for a pid that was not its child). */
static int pt_owner_is_me(int pid)
{
    char g[128], h[2048];
    snprintf(g, sizeof g, "/tmp/.ilx-ptrace-%d.par", pid);
    if (ilx_fs_path(g, h, sizeof h) != 0) return 0;
    int fd = open(h, O_RDONLY);
    if (fd < 0) return 0;
    char b[32];
    long n = read(fd, b, sizeof b - 1);
    close(fd);
    if (n <= 0) return 0;
    b[n] = 0;
    return atoi(b) == (int)ilx_raw0(ILX_CLASS_UNIX | 20 /* getpid */);
}

/* Is this pid a live tracee of ours (has a channel with a reader on it)? */
int ilx_ptrace_is_child(int pid)
{
    int slot = pt_child_slot(pid, 0);
    if (slot >= 0 && g_pt_children[slot].req >= 0) return 1;
    char a[2048];
    if (!pt_base(pid, "evt", a, sizeof a)) return 0;
    int alive = access(a, F_OK) == 0 && pt_owner_is_me(pid) && pt_channel_alive(pid);
    if (g_pt_debug && !alive)
        fprintf(stderr, "[ptrace] is_child pid=%d: channel=%s live=%d\n",
                pid, access(a, F_OK) == 0 ? "yes" : "no", alive);
    return alive;
}

static long pt_reply(int evt, struct pt_rpl *rp)
{
    long r = pt_read_full(evt, rp, sizeof *rp);
    if (r < 0) return r;
    return rp->magic == MX_RPL ? 0 : -5;
}

static void pt_note_stop(int pid, const struct pt_stop *st)
{
    int slot = pt_child_slot(pid, 0);
    if (slot < 0) return;
    g_pt_children[slot].last.reason = st->reason;
    g_pt_children[slot].last.sig = st->sig;
    g_pt_children[slot].last.nr = st->nr;
    g_pt_children[slot].last.rip = st->regs[PT_REG_PC];
    g_pt_children[slot].last.status = st->status;
}

static int pt_slot_options(int pid)
{
    int slot = pt_child_slot(pid, 0);
    return slot >= 0 ? g_pt_children[slot].options : 0;
}

/* Linux's wait status for one stop record. */
static int pt_status_for(int pid, const struct pt_stop *st)
{
    int opts = pt_slot_options(pid);
    int sig = st->sig;
    if (st->reason == R_ENTRY || st->reason == R_EXIT)
        sig = (opts & PTRACE_O_TRACESYSGOOD) ? 0x85 : 5;
    if (st->reason == R_EXEC && (opts & PTRACE_O_TRACEEXEC))
        return (5 << 8) | (4 /*PTRACE_EVENT_EXEC*/ << 16) | 0x7f;
    if (st->reason == R_EVENT_EXIT && (opts & PTRACE_O_TRACEEXIT))
        return (5 << 8) | (6 /*PTRACE_EVENT_EXIT*/ << 16) | 0x7f;
    return (sig << 8) | 0x7f;
}

static long pt_cmd(int pid, struct pt_cmd *c);

/* A stop the tracer never asked to see (an exit event without TRACEEXIT):
   let the tracee run on instead of leaving it blocked in pt_serve. */
static void pt_auto_resume(int pid)
{
    struct pt_cmd c;
    memset(&c, 0, sizeof c);
    c.op = C_RESUME;
    c.mode = M_CONT;
    pt_cmd(pid, &c);
}

/*
 * wait4(-1, ..., __WALL): which of our tracees has an event?  The tracer often
 * does not know (or care) which child stops next -- strace uses exactly this
 * wait.  Look through the channels in the guest's /tmp.
 */
long ilx_ptrace_wait_any(int options, int *status, int *out_pid, int *real, int *from_kernel)
{
    *real = 0;
    *from_kernel = 0;
    int nohang = (options & 1) != 0;
    int want_cont = (options & 8) != 0;
    int want_stops = (options & (2 /*WUNTRACED*/ | 0x40000000 /*__WALL*/ | 0x80000000 /*__WCLONE*/)) != 0;
    int want_wall  = (options & (0x40000000 /*__WALL*/ | 0x80000000 /*__WCLONE*/)) != 0;
    long dw_opts = (long)options & ~0xe0000000L;
    if (dw_opts & 8) dw_opts = (dw_opts & ~8L) | 0x10;

    char dir[2048];
    if (ilx_fs_path("/tmp", dir, sizeof dir) != 0) return -1;

    int idle_iters = 0;
    for (;;) {
        int found_tracee = 0;
        DIR *d = opendir(dir);
        if (g_pt_debug) {
            static int shown;
            if (shown++ < 3)
                fprintf(stderr, "[ptrace] scan dir=%s d=%p\n", dir, (void *)d);
        }
        if (!d) return -1;
        struct dirent *de;
        while ((de = readdir(d)) != NULL) {
            if (strncmp(de->d_name, ".ilx-ptrace-", 12) != 0) continue;
            int pid = atoi(de->d_name + 12);
            if (pid <= 0) continue;
            /* Somebody else's tracee (another ilinux's channel in the same
               /tmp) is not an event source for *this* wait4. */
            if (!pt_owner_is_me(pid)) continue;
            /* A FIFO whose tracee died (SIGKILL leaves them behind) must never
               count as an event source: an unrelated tracer would read its
               leftovers and then wait for a child it does not have. */
            if (!pt_channel_alive(pid)) {
                if (g_pt_debug) {
                    static int skipped;
                    if (skipped++ < 5)
                        fprintf(stderr, "[ptrace] scan skip pid=%d (no reader)\n", pid);
                }
                continue;
            }
            found_tracee = 1;
            char a[2048];
            if (!pt_base(pid, "evt", a, sizeof a)) continue;
            int fd = open(a, O_RDONLY | O_NONBLOCK);
            if (fd < 0) continue;
            struct pt_stop st;
            long r = pt_read_full(fd, &st, sizeof st);
            close(fd);
            if (g_pt_debug)
                fprintf(stderr, "[ptrace] scan pid=%d r=%ld magic=%#x reason=%u\n",
                        pid, r, r >= 0 ? st.magic : 0, r >= 0 ? st.reason : 0);
            if (r < 0 || st.magic != MX_STOP) continue;   /* EAGAIN etc. */
            closedir(d);
            if (st.reason == R_QUIT) {
                if (g_pt_debug) fprintf(stderr, "[ptrace] quit event pid=%d\n", pid);
                *real = 1; *out_pid = pid; return -1;
            }
            if (st.reason == R_EVENT_EXIT && !(pt_slot_options(pid) & PTRACE_O_TRACEEXIT)) {
                pt_auto_resume(pid);
                return ilx_ptrace_wait_any(options, status, out_pid, real, from_kernel);
            }
            pt_note_stop(pid, &st);
            *status = pt_status_for(pid, &st);
            *out_pid = pid;
            return pid;
        }
        closedir(d);
        /* Any real exit among our children? */
        long w = ilx_raw4(ILX_CLASS_UNIX | 7, -1, (long)(uintptr_t)status,
                          dw_opts | 1 /*WNOHANG*/, 0);
        if (g_pt_debug)
            fprintf(stderr, "[ptrace] raw wait(-1) = %ld status=%#x\n", w,
                    (unsigned)(status ? *status : 0));
        if (w > 0) {
            int raw = status ? *status : 0;
            int dsig = (raw & 0x7f) == 0x7f ? ((raw >> 8) & 0xff) : -1;
            if ((!want_cont && dsig == 19) || dsig == 0) {
                if (nohang) { *out_pid = 0; return 0; }
                continue;
            }
            *from_kernel = 1; *out_pid = (int)w; return w;
        }
        if (w == -10 /* ECHILD */) { *out_pid = -1; return -10; }
        if (w < 0 && w != -4 /* EINTR */) { *out_pid = -1; return w; }
        if (nohang) { *out_pid = 0; return 0; }

        /* Fast zero-CPU path for ordinary waiters (dbus-run-session, startxfce4,
           sh/bash, sshd) that have no ptrace tracees: block in the real Darwin
           wait4(-1) kernel syscall instead of polling /tmp 2,000 times/sec! */
        if (!found_tracee) {
            if (!want_stops || (!want_wall && ++idle_iters >= 20)) {
                *real = 1;
                *out_pid = -1;
                return -1;
            }
            if (want_wall && ++idle_iters > 20) {
                struct timespec ts = { 0, 5000000 }; /* 5 ms backoff when no tracee yet */
                nanosleep(&ts, NULL);
                continue;
            }
        } else {
            idle_iters = 0;
        }
        struct timespec ts = { 0, 500000 };
        nanosleep(&ts, NULL);
    }
}

/*
 * wait4()'s view of a traced child: block (or poll) for the next stop record
 * and turn it into Linux's wait status.  Returns the pid, or 0 for WNOHANG.
 * Sets *real to 1 when the tracee actually exited and the caller must reap it.
 */
long ilx_ptrace_wait(int pid, int options, int *status, int *real)
{
    *real = 0;
    int req, evt;
    int opened = pt_child_open(pid, &req, &evt);
    if (g_pt_debug)
        fprintf(stderr, "[ptrace] wait pid=%d opts=%#x open=%d\n",
                pid, options, opened);
    if (opened != 0) {
        /* No live tracee behind the pid (never attached, or killed already):
           let the caller's real wait4 handle it. */
        *real = 1;
        return -1;
    }

    int nohang = (options & 1 /*WNOHANG*/) != 0;
    if (nohang) {
        /* Is a stop record pending?  Read its header without losing it. */
        struct pt_stop st;
        int fl = fcntl(evt, F_GETFL, 0);
        fcntl(evt, F_SETFL, fl | O_NONBLOCK);
        long r = pt_read_full(evt, &st, sizeof st);
        fcntl(evt, F_SETFL, fl);
        if (r < 0) {
            if (r == -5) { *real = 1; return -1; }   /* EOF: the tracee is gone */
            return 0;
        }
        if (st.magic != MX_STOP) return 0;
        if (st.reason == R_QUIT) { *real = 1; return -1; }  /* let wait4 reap */
        if (st.reason == R_EVENT_EXIT && !(pt_slot_options(pid) & PTRACE_O_TRACEEXIT)) {
            pt_auto_resume(pid);
            return 0;                 /* nothing to report, poll again */
        }
        pt_note_stop(pid, &st);
        *status = pt_status_for(pid, &st);
        return pid;
    }

    for (;;) {
        struct pt_stop st;
        long r = pt_read_full(evt, &st, sizeof st);
        if (r < 0) { *real = 1; return -1; }   /* EOF: reap it for real */
        if (st.magic != MX_STOP) return -1;
        if (st.reason == R_QUIT) { *real = 1; return -1; }
        if (st.reason == R_EVENT_EXIT && !(pt_slot_options(pid) & PTRACE_O_TRACEEXIT)) {
            pt_auto_resume(pid);
            continue;
        }
        pt_note_stop(pid, &st);
        *status = pt_status_for(pid, &st);
        return pid;
    }
}

/* Send a command and wait for its reply. */
static long pt_cmd(int pid, struct pt_cmd *c)
{
    int req, evt;
    if (pt_child_open(pid, &req, &evt) != 0) return -3 /* ESRCH */;
    c->magic = MX_CMD;
    if (pt_write_full(req, c, sizeof *c) < 0) return -5;
    /* Resume/detach/kill are fire-and-forget: the tracee answers them by
       continuing (the next stop event comes through wait4), not with a reply.
       Waiting for one read the next stop record as if it were a reply. */
    if (c->op == C_RESUME || c->op == C_DETACH || c->op == C_KILL ||
        c->op == C_OPTS) return 0;
    struct pt_rpl rp;
    long r = pt_reply(evt, &rp);
    if (r < 0) return r;
    return rp.err;
}

/* The ptrace syscall itself. */
long ilx_ptrace(int request, int pid, void *addr, void *data)
{
    switch (request) {
    case PTRACE_TRACEME: {
        int me = (int)ilx_raw0(ILX_CLASS_UNIX | 20 /* getpid */);
        char a[2048], b[2048];
        if (!pt_base(me, "req", a, sizeof a) || !pt_base(me, "evt", b, sizeof b))
            return -ILX_ENOSYS; /* no root */
        unlink(a); unlink(b);
        if (mkfifo(a, 0600) != 0 || mkfifo(b, 0600) != 0) return -(long)errno;
        int r = open(a, O_RDWR | O_NONBLOCK);
        int e = open(b, O_RDWR | O_NONBLOCK);
        if (r < 0 || e < 0) return -(long)errno;
        fcntl(r, F_SETFL, fcntl(r, F_GETFL, 0) & ~O_NONBLOCK);
        fcntl(e, F_SETFL, fcntl(e, F_GETFL, 0) & ~O_NONBLOCK);
        /* Who owns this channel: the tracer is our parent (TRACEME's model).
           The scan for wait4(-1) must only ever pick up our own children. */
        { char g[128], h[2048];
          snprintf(g, sizeof g, "/tmp/.ilx-ptrace-%d.par", me);
          if (ilx_fs_path(g, h, sizeof h) == 0) {
              int fd = open(h, O_WRONLY | O_CREAT | O_TRUNC, 0600);
              if (fd >= 0) {
                  char pb[32];
                  int n = snprintf(pb, sizeof pb, "%d\n",
                                   (int)ilx_raw0(ILX_CLASS_UNIX | 39 /*getppid*/));
                  if (n > 0) write(fd, pb, (size_t)n);
                  close(fd);
              }
          } }
        g_pt_req = r;
        g_pt_evt = e;
        g_pt_traced = 1;
        g_pt_mode = M_CONT;
        { char v[32]; snprintf(v, sizeof v, "%d", r); setenv("ILX_PTRACE_REQ", v, 1);
          snprintf(v, sizeof v, "%d", e); setenv("ILX_PTRACE_EVT", v, 1); }
        /* A traced child stops on exec before the new image runs (see main.c). */
        return 0;
    }

    case PTRACE_CONT:
    case PTRACE_SYSCALL:
    case PTRACE_SINGLESTEP:
    case PTRACE_DETACH: {
        struct pt_cmd c;
        memset(&c, 0, sizeof c);
        c.op = (request == PTRACE_DETACH) ? C_DETACH : C_RESUME;
        c.mode = (request == PTRACE_SYSCALL) ? M_SYSCALL
               : (request == PTRACE_SINGLESTEP) ? M_STEP : M_CONT;
        c.sig = (int)(long)data;
        return pt_cmd(pid, &c);
    }

    case PTRACE_KILL: {
        struct pt_cmd c;
        memset(&c, 0, sizeof c);
        c.op = C_KILL;
        pt_cmd(pid, &c);
        return 0;
    }

    case PTRACE_GETREGS:
    case PTRACE_SETREGS: {
        struct pt_cmd c;
        memset(&c, 0, sizeof c);
        c.op = (request == PTRACE_GETREGS) ? C_GETREG : C_SETREG;
        if (request == PTRACE_SETREGS && data) memcpy(c.regs, data, sizeof c.regs);
        int req, evt;
        if (pt_child_open(pid, &req, &evt) != 0) return -3;
        c.magic = MX_CMD;
        if (pt_write_full(req, &c, sizeof c) < 0) return -5;
        struct pt_rpl rp;
        if (pt_reply(evt, &rp) < 0) return -5;
        if (request == PTRACE_GETREGS && data) memcpy(data, rp.regs, sizeof rp.regs);
        return 0;
    }

    case PTRACE_PEEKTEXT:
    case PTRACE_PEEKDATA: {
        struct pt_cmd c;
        memset(&c, 0, sizeof c);
        c.op = C_PEEK;
        c.addr = (uint64_t)(uintptr_t)addr;
        int req, evt;
        if (pt_child_open(pid, &req, &evt) != 0) return -3;
        c.magic = MX_CMD;
        if (pt_write_full(req, &c, sizeof c) < 0) return -5;
        struct pt_rpl rp;
        if (pt_reply(evt, &rp) < 0) return -5;
        if (rp.err) return -5;      /* the tracee could not read that address */
        if (g_pt_debug) {
            static int shown;
            if (shown++ < 16)
                fprintf(stderr, "[ptrace] peek-> addr=%#llx val=%#llx\n",
                        (unsigned long long)c.addr, (unsigned long long)rp.value);
        }
        /* Linux's ABI writes the word through the `data` pointer and returns
           0.  glibc's ptrace() wrapper depends on exactly that: it passes
           &ret as data and returns `ret`.  Returning the word in %rax (the
           historical raw-syscall shape) left every PEEKDATA caller reading
           an uninitialized stack variable -- that is where strace's garbage
           pathnames and argv strings came from. */
        if (data) *(uint64_t *)(uintptr_t)data = rp.value;
        return 0;
    }

    case PTRACE_POKETEXT:
    case PTRACE_POKEDATA: {
        struct pt_cmd c;
        memset(&c, 0, sizeof c);
        c.op = C_POKE;
        c.addr = (uint64_t)(uintptr_t)addr;
        c.value = (uint64_t)(uintptr_t)data;
        return pt_cmd(pid, &c);
    }

    case PTRACE_PEEKUSER:
    case PTRACE_POKEUSER: {
        /* The "user area" of a Linux process: struct user begins with
           user_regs_struct, so an offset below its size is a register.
           gdb reads CS/SS this way ("Couldn't get CS register" was the
           first thing that went wrong after the exec stop). */
        uint64_t off = (uint64_t)(uintptr_t)addr;
        if (off & 7) return -5;             /* Linux: unaligned -> EIO */
        if (off + 8 > 848 + 64) return -5;  /* sizeof(struct user) == 912 */
        if (off >= PT_NREGS * 8) {
            /* The rest of struct user: the i387 image, the segment sizes,
               u_ar0/u_fpstate, u_comm, and u_debugreg[0..7] at 848.  There are
               no hardware debug registers here; answer zero and ignore writes.
               gdb reads u_debugreg after every breakpoint hit and treats a
               nonzero errno as fatal -- "Couldn't read debug register: Input/
               output error" aborted `continue` at the first breakpoint. */
            if (request == PTRACE_PEEKUSER) {
                if (data) *(uint64_t *)(uintptr_t)data = 0;
                return 0;
            }
            return 0;
        }
        int req, evt;
        if (pt_child_open(pid, &req, &evt) != 0) return -3;
        struct pt_cmd c;
        memset(&c, 0, sizeof c);
        c.op = C_GETREG;
        c.magic = MX_CMD;
        if (pt_write_full(req, &c, sizeof c) < 0) return -5;
        struct pt_rpl rp;
        if (pt_reply(evt, &rp) < 0) return -5;
        uint64_t *word = (uint64_t *)((char *)rp.regs + off);
        if (request == PTRACE_PEEKUSER) {
            if (data) *(uint64_t *)(uintptr_t)data = *word;
            return 0;
        }
        *word = (uint64_t)(uintptr_t)data;
        struct pt_cmd sc;
        memset(&sc, 0, sizeof sc);
        sc.op = C_SETREG;
        memcpy(sc.regs, rp.regs, sizeof sc.regs);
        if (pt_write_full(req, &sc, sizeof sc) < 0) return -5;
        struct pt_rpl r2;
        return pt_reply(evt, &r2) < 0 ? -5 : 0;
    }

    case PTRACE_GET_SYSCALL_INFO: {
        /* struct ptrace_syscall_info, 88 bytes.  op 1 = entry, 2 = exit. */
        struct pt_cmd c;
        memset(&c, 0, sizeof c);
        c.op = C_INFO;
        int req, evt;
        if (pt_child_open(pid, &req, &evt) != 0) return -3;
        c.magic = MX_CMD;
        if (pt_write_full(req, &c, sizeof c) < 0) return -5;
        struct pt_rpl rp;
        if (pt_reply(evt, &rp) < 0) return -5;
        unsigned char *o = (unsigned char *)data;
        size_t len = (size_t)(uintptr_t)addr;
        uint32_t reason = (uint32_t)(rp.value >> 32);
        uint32_t nr = (uint32_t)rp.value;
        unsigned char tmp[88];
        memset(tmp, 0, sizeof tmp);
        tmp[0] = (reason == R_ENTRY) ? 1 : (reason == R_EXIT) ? 2 : 0;
        *(uint32_t *)(tmp + 4) = PT_AUDIT_ARCH;
        *(uint64_t *)(tmp + 8) = rp.regs[PT_REG_PC];
        *(uint64_t *)(tmp + 16) = rp.regs[PT_REG_SP];
        if (reason == R_ENTRY) {
            *(uint64_t *)(tmp + 24) = nr;
#ifdef __aarch64__
            for (int i = 0; i < 6; i++)
                *(uint64_t *)(tmp + 32 + i * 8) = rp.regs[i];
#else
            for (int i = 0; i < 6; i++)
                *(uint64_t *)(tmp + 32 + i * 8) =
                    rp.regs[i == 0 ? 14 : i == 1 ? 13 : i == 2 ? 12 :
                            i == 3 ? 7 : i == 4 ? 9 : 8];
#endif
        } else {
            *(int64_t *)(tmp + 24) = (int64_t)rp.regs[PT_REG_RET];
            tmp[32] = (rp.regs[PT_REG_RET] > (uint64_t)-4096 &&
                       (int64_t)rp.regs[PT_REG_RET] < 0) ? 1 : 0;
        }
        if (len > sizeof tmp) len = sizeof tmp;
        if (o && len) memcpy(o, tmp, len);
        return (long)len;
    }
    case PTRACE_GETREGSET:
    case PTRACE_SETREGSET: {
        struct { void *base; size_t len; } *iov = data;
        if (!iov) return -14;
#ifdef __aarch64__
        if ((uintptr_t)addr == 0x404 /* NT_ARM_SYSTEM_CALL */) {
            int req, evt;
            if (pt_child_open(pid, &req, &evt) != 0) return -3;
            struct pt_cmd c;
            memset(&c, 0, sizeof c);
            c.op = C_GETREG; c.magic = MX_CMD;
            if (pt_write_full(req, &c, sizeof c) < 0) return -5;
            struct pt_rpl rp;
            if (pt_reply(evt, &rp) < 0) return -5;
            if (request == PTRACE_GETREGSET && iov->base && iov->len >= 4) {
                int32_t sc = (int32_t)rp.regs[8];
                memcpy(iov->base, &sc, 4);
                iov->len = 4;
            } else if (request == PTRACE_SETREGSET && iov->base && iov->len >= 4) {
                int32_t sc = 0;
                memcpy(&sc, iov->base, 4);
                rp.regs[8] = (uint64_t)(int64_t)sc;
                struct pt_cmd scmd;
                memset(&scmd, 0, sizeof scmd);
                scmd.op = C_SETREG; scmd.magic = MX_CMD;
                memcpy(scmd.regs, rp.regs, sizeof scmd.regs);
                if (pt_write_full(req, &scmd, sizeof scmd) < 0) return -5;
                struct pt_rpl r2;
                if (pt_reply(evt, &r2) < 0) return -5;
            }
            return 0;
        }
        if ((uintptr_t)addr == 0x401 /* NT_ARM_TLS */) {
            if (request == PTRACE_GETREGSET && iov->base && iov->len >= 8) {
                memset(iov->base, 0, 8);
                iov->len = 8;
            }
            return 0;
        }
        if ((uintptr_t)addr == 2 /* NT_FPREGSET: user_fpsimd_state = 528 bytes */) {
            size_t n = iov->len < 528 ? iov->len : 528;
            if (request == PTRACE_GETREGSET && iov->base) memset(iov->base, 0, n);
            iov->len = n;
            return 0;
        }
#else
        if ((uintptr_t)addr == 0x202 /* NT_X86_XSTATE */) {
            if (request == PTRACE_GETREGSET && iov->base) {
                size_t n = iov->len < 576 ? iov->len : 576;
                memset(iov->base, 0, n);
            }
            if (iov->len < 576) iov->len = 576;
            return 0;
        }
        if ((uintptr_t)addr == 2) {
            size_t n = iov->len < 512 ? iov->len : 512;
            if (request == PTRACE_GETREGSET && iov->base) {
                memset(iov->base, 0, n);
                ((unsigned short *)iov->base)[0] = 0x037f;
                ((uint32_t *)iov->base)[6] = 0x1f80;
                ((unsigned int *)iov->base)[7] = 0xffff;
            }
            iov->len = 512;
            return 0;
        }
#endif
        if ((uintptr_t)addr != 1) return -5;    /* only NT_PRSTATUS below */
        struct pt_cmd c;
        memset(&c, 0, sizeof c);
        c.op = (request == PTRACE_GETREGSET) ? C_GETREG : C_SETREG;
        if (request == PTRACE_SETREGSET && iov->base) memcpy(c.regs, iov->base,
            iov->len < sizeof c.regs ? iov->len : sizeof c.regs);
        int req, evt;
        if (pt_child_open(pid, &req, &evt) != 0) return -3;
        c.magic = MX_CMD;
        if (pt_write_full(req, &c, sizeof c) < 0) return -5;
        struct pt_rpl rp;
        if (pt_reply(evt, &rp) < 0) return -5;
        if (request == PTRACE_GETREGSET && iov->base) {
            size_t n = iov->len < sizeof rp.regs ? iov->len : sizeof rp.regs;
            memcpy(iov->base, rp.regs, n);
            iov->len = n;
        }
        return 0;
    }
    case PTRACE_SETOPTIONS: {
        /* SETOPTIONS usually arrives before the tracer has ever waited on the
           child, so the slot may not exist yet -- and dropping the options
           there made every syscall stop report plain SIGTRAP instead of
           SIGTRAP|0x80, which strace takes for a signal stop and forwards,
           killing the tracee.  Create the slot if needed. */
        int slot = pt_child_slot(pid, 1);
        if (slot >= 0) g_pt_children[slot].options = (int)(uintptr_t)data;
        /* The tracee needs the options too: TRACEEXIT decides whether it
           reports PTRACE_EVENT_EXIT before dying. */
        struct pt_cmd c;
        memset(&c, 0, sizeof c);
        c.op = C_OPTS;
        c.value = (uint64_t)(uintptr_t)data;
        pt_cmd(pid, &c);
        return 0;
    }
    case PTRACE_GETEVENTMSG:
        if (data) *(unsigned long *)data = 0;
        return 0;
    case PTRACE_GETSIGINFO: {
        /* The siginfo travels in `data`, not `addr` (the NULL `addr` strace
           passes faulted our memset -- a runtime crash).
           It must be *true*: linux-nat's save_stop_reason reads it to decide
           whether a SIGTRAP is a software breakpoint (si_code TRAP_BRKPT) or a
           completed single-step (TRAP_TRACE), and only then backs the PC up by
           one.  A zeroed siginfo says SI_USER, so gdb "continued" after the
           int3, skipping the instruction under the breakpoint -- the first
           line of `add` -- and the inferior died at a stack address. */
        int slot = pt_child_slot(pid, 0);
        unsigned char *o = data;
        if (!o) return -14 /* EFAULT */;
        memset(o, 0, 128);
        int32_t signo = 5 /* SIGTRAP */, code = 0;   /* SI_USER */
        uint64_t addr = 0;
        if (slot >= 0) {
            const struct pt_last *l = &g_pt_children[slot].last;
            if (l->reason == R_STEP) {
                code = 2 /* TRAP_TRACE */;
                addr = l->rip;
            } else if (l->reason == R_SIGNAL && l->sig == 5) {
#ifdef __aarch64__
                code = 1 /* TRAP_BRKPT */;
                addr = l->rip;
#else
                code = 0x80 /* SI_KERNEL */;
                addr = l->rip ? l->rip - 1 : 0;   /* Darwin rip is after int3 */
#endif
            } else if (l->reason == R_SIGNAL && l->sig > 0) {
                signo = l->sig;
            }
        }
        *(int32_t *)(o + 0) = signo;
        *(int32_t *)(o + 4) = 0;
        *(int32_t *)(o + 8) = code;
        if (code == 1 || code == 2) *(uint64_t *)(o + 16) = addr;  /* si_addr */
        if (g_pt_debug)
            fprintf(stderr, "[ptrace] GETSIGINFO pid=%d reason=%u sig=%d code=%d addr=%#llx\n",
                    pid, slot >= 0 ? g_pt_children[slot].last.reason : 0,
                    signo, code, (unsigned long long)addr);
        return 0;
    }
    case PTRACE_ATTACH:
        return -1 /* EPERM: task_for_pid is denied here */;
    default:
        return -ILX_ENOSYS;
    }
}
