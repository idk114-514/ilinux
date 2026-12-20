/*
 * probe4.c - who owns %fs and %gs on Darwin?
 *
 * Linux x86_64 TLS lives at %fs; Darwin's TCB lives at %gs.  To run Linux
 * binaries we must be able to point %fs at the guest's TLS block.  Test every
 * mechanism that could do that:
 *   [1] what does the kernel report for fs/gs right now
 *   [2] set __fs in a signal handler's ucontext, then read %fs:0
 *   [3] set __gs in a signal handler's ucontext, then read %gs:0
 *   [4] create a Mach thread, set __fs BEFORE resuming it, then read %fs:0
 *   [5] same but setting __gs
 *   [6] syscall 372 (thread_fast_set_cthread_self in the old i386 tables)
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <signal.h>
#include <ucontext.h>
#include <unistd.h>
#include <pthread.h>
#include <mach/mach.h>
#include <mach/thread_act.h>
#include <sys/mman.h>
#include <sys/wait.h>

#define MARKER 0xfeedfacecafebabeULL

static uint64_t *g_page;              /* page whose word 0 holds MARKER */
static volatile uint64_t g_fs_val, g_gs_val;
static volatile int g_body_ran;

static void report_child(const char *what, int st)
{
    if (WIFSIGNALED(st)) printf("    %-32s -> SIGNAL %d\n", what, WTERMSIG(st));
    else                 printf("    %-32s -> exit %d\n", what, WEXITSTATUS(st));
}

static void segv_in_child(int sig)
{
    (void)sig;
    /* raw write() so we don't touch anything that needs a sane %fs/%gs */
    const char msg[] = "      (child died: SIGSEGV)\n";
    __asm__ volatile("syscall" : : "a"(4L), "D"(2L), "S"(msg), "d"(sizeof msg - 1) : "rcx", "r11");
    _exit(9);
}

/* ---------- [1] what the kernel reports ---------- */
static void t_report(void)
{
    printf("[1] current thread state\n");
    x86_thread_state64_t st; mach_msg_type_number_t c = x86_THREAD_STATE64_COUNT;
    kern_return_t kr = thread_get_state(pthread_mach_thread_np(pthread_self()),
                                        x86_THREAD_STATE64, (thread_state_t)&st, &c);
    printf("    thread_get_state kr=%d  fs=0x%llx gs=0x%llx cs=0x%llx\n",
           kr, (unsigned long long)st.__fs, (unsigned long long)st.__gs,
           (unsigned long long)st.__cs);
    uint64_t gs0 = 0, fs0 = 0;
    __asm__ volatile("movq %%gs:0, %0" : "=r"(gs0));
    printf("    %%gs:0 = 0x%llx (Darwin TCB self-pointer)\n", (unsigned long long)gs0);
    (void)fs0;
}

/* ---------- [2]/[3] signal ucontext ---------- */
static int g_which;   /* 0 = set fs, 1 = set gs */
static void setseg_handler(int sig, siginfo_t *si, void *uctx)
{
    (void)sig; (void)si;
    ucontext_t *u = (ucontext_t *)uctx;
    if (g_which == 0) u->uc_mcontext->__ss.__fs = (uint64_t)g_page;
    else              u->uc_mcontext->__ss.__gs = (uint64_t)g_page;
}

static void t_ucontext(int which)
{
    printf("[%d] set __%s in a signal ucontext, then read %%%s:0\n",
           which == 0 ? 2 : 3, which == 0 ? "fs" : "gs", which == 0 ? "fs" : "gs");
    g_which = which;
    struct sigaction sa; memset(&sa, 0, sizeof sa);
    sa.sa_sigaction = setseg_handler; sa.sa_flags = SA_SIGINFO;
    sigaction(SIGUSR1, &sa, NULL);

    pid_t p = fork();
    if (p == 0) {
        signal(SIGSEGV, segv_in_child);
        raise(SIGUSR1);
        uint64_t v = 0;
        if (which == 0) __asm__ volatile("movq %%fs:0, %0" : "=r"(v));
        else            __asm__ volatile("movq %%gs:0, %0" : "=r"(v));
        printf("      read = 0x%llx -> %s\n", (unsigned long long)v,
               v == MARKER ? "*** WORKS ***" : "wrong value");
        fflush(stdout);
        _exit(v == MARKER ? 42 : 1);
    }
    int st; waitpid(p, &st, 0);
    report_child(which == 0 ? "ucontext __fs" : "ucontext __gs", st);
}

/* ---------- [4]/[5] Mach thread created with a preset segment base ---------- */
static void thread_body(void)
{
    uint64_t v;
    __asm__ volatile("movq %%fs:0, %0" : "=r"(v));
    g_fs_val = v;
    __asm__ volatile("movq %%gs:0, %0" : "=r"(v));
    g_gs_val = v;
    g_body_ran = 1;
    for (;;) __asm__ volatile("pause");      /* never return: no libc here */
}

static void t_mach_thread(int which)
{
    printf("[%d] Mach thread with __%s preset before thread_resume\n",
           which == 0 ? 4 : 5, which == 0 ? "fs" : "gs");
    pid_t p = fork();
    if (p == 0) {
        signal(SIGSEGV, segv_in_child);
        g_body_ran = 0; g_fs_val = 0; g_gs_val = 0;

        mach_port_t th;
        if (thread_create(mach_task_self(), &th) != KERN_SUCCESS) { printf("thread_create failed\n"); _exit(2); }

        /* template from the current thread, then override */
        x86_thread_state64_t st; mach_msg_type_number_t c = x86_THREAD_STATE64_COUNT;
        thread_get_state(pthread_mach_thread_np(pthread_self()), x86_THREAD_STATE64, (thread_state_t)&st, &c);
        void *stk = mmap(NULL, 1 << 20, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
        uint64_t top = ((uint64_t)stk + (1 << 20)) & ~0xFULL;
        st.__rip = (uint64_t)&thread_body;
        st.__rsp = top - 0x100;
        st.__rbp = top - 0x100;
        if (which == 0) { st.__fs = (uint64_t)g_page; printf("      setting __fs = %p\n", (void *)g_page); }
        else            { st.__gs = (uint64_t)g_page; printf("      setting __gs = %p\n", (void *)g_page); }
        kern_return_t kr = thread_set_state(th, x86_THREAD_STATE64, (thread_state_t)&st, c);
        printf("      thread_set_state kr=%d\n", kr);
        fflush(stdout);
        thread_resume(th);

        for (long i = 0; i < 200000000L && !g_body_ran; i++) __asm__ volatile("pause");
        printf("      body ran=%d  fs_val=0x%llx  gs_val=0x%llx\n", g_body_ran,
               (unsigned long long)g_fs_val, (unsigned long long)g_gs_val);
        fflush(stdout);
        _exit(g_body_ran && (which == 0 ? g_fs_val : g_gs_val) == MARKER ? 42 : 1);
    }
    int st; waitpid(p, &st, 0);
    report_child(which == 0 ? "mach thread __fs" : "mach thread __gs", st);
}

/* ---------- [6] private syscall 372 ---------- */
static void t_syscall372(void)
{
    printf("[6] syscall(372, page) — thread_fast_set_cthread_self?\n");
    pid_t p = fork();
    if (p == 0) {
        long ret;
        __asm__ volatile("syscall" : "=a"(ret) : "a"(372L), "D"((long)g_page), "S"(0L), "d"(0L)
                         : "rcx", "r11", "memory");
        printf("      returned %ld\n", ret);
        uint64_t v = 0;
        __asm__ volatile("movq %%gs:0, %0" : "=r"(v));
        printf("      after: %%gs:0 = 0x%llx -> %s\n", (unsigned long long)v,
               v == MARKER ? "*** SET THE GS BASE ***" : "not a tsd setter");
        fflush(stdout);
        _exit(0);
    }
    int st; waitpid(p, &st, 0);
    report_child("syscall 372", st);
}

int main(void)
{
    setvbuf(stdout, NULL, _IONBF, 0);
    printf("=== ilinux probe4: who owns %%fs / %%gs ===\n");
    g_page = mmap(NULL, 0x1000, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    g_page[0] = MARKER;
    t_report();
    t_ucontext(0);
    t_ucontext(1);
    t_mach_thread(0);
    t_mach_thread(1);
    t_syscall372();
    printf("=== done ===\n");
    return 0;
}
