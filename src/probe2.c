/*
 * probe2.c - second round: TLS (fs base), low-address mapping, trap behaviour.
 * Risky experiments run in forked children so the probe survives crashes.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <signal.h>
#include <ucontext.h>
#include <unistd.h>
#include <pthread.h>
#include <mach/mach.h>
#include <mach/thread_act.h>
#include <sys/mman.h>
#include <sys/wait.h>

static uint64_t fs_get(void)
{
    x86_thread_state64_t st;
    mach_msg_type_number_t cnt = x86_THREAD_STATE64_COUNT;
    if (thread_get_state(pthread_mach_thread_np(pthread_self()), x86_THREAD_STATE64,
                         (thread_state_t)&st, &cnt) != KERN_SUCCESS)
        return (uint64_t)-1;
    return st.__fs;
}

static kern_return_t fs_set(uint64_t base)
{
    x86_thread_state64_t st;
    mach_msg_type_number_t cnt = x86_THREAD_STATE64_COUNT;
    thread_t th = pthread_mach_thread_np(pthread_self());
    if (thread_get_state(th, x86_THREAD_STATE64, (thread_state_t)&st, &cnt) != KERN_SUCCESS)
        return -1;
    st.__fs = base;
    return thread_set_state(th, x86_THREAD_STATE64, (thread_state_t)&st, cnt);
}

static uint64_t read_fs0(void)
{
    uint64_t v = 0;
    __asm__ volatile("movq %%fs:0, %0" : "=r"(v));
    return v;
}

static void report_child(const char *what, int st)
{
    if (WIFSIGNALED(st)) printf("  %-28s -> killed by signal %d\n", what, WTERMSIG(st));
    else                 printf("  %-28s -> exit %d\n", what, WEXITSTATUS(st));
}

/* --- 1. what is %fs right now? --- */
static void t_fs_read(void)
{
    printf("[A] initial %%fs value = 0x%llx\n", (unsigned long long)fs_get());
}

/* --- 2. set fs base and read through it --- */
static void t_fs_set(void)
{
    printf("[B] set %%fs base via thread_set_state, then read %%fs:0\n");
    uint64_t *page = mmap(NULL, 0x1000, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    page[0] = 0xdeadbeefcafe1234ULL;
    uint64_t saved = fs_get();

    pid_t p = fork();
    if (p == 0) {
        kern_return_t kr = fs_set((uint64_t)page);
        printf("    child: thread_set_state -> kr=%d, readback fs=0x%llx\n",
               kr, (unsigned long long)fs_get());
        fflush(stdout);
        uint64_t v = read_fs0();
        printf("    child: read %%fs:0 = 0x%llx %s\n", (unsigned long long)v,
               v == 0xdeadbeefcafe1234ULL ? "<<< FS BASE WORKS" : "<<< wrong value");
        fflush(stdout);
        _exit(v == 0xdeadbeefcafe1234ULL ? 42 : 1);
    }
    int st; waitpid(p, &st, 0);
    report_child("fs-base readback", st);
    printf("    (parent fs untouched: 0x%llx, saved 0x%llx)\n",
           (unsigned long long)fs_get(), (unsigned long long)saved);
}

/* --- 3. raw syscall with a Linux number on Darwin --- */
static void t_raw_syscall(void)
{
    printf("[C] raw `syscall` instruction with Linux syscall numbers\n");
    struct { long nr, a1, a2, a3; const char *what; } cases[] = {
        { 999, 0, 0, 0, "nr=999 (expect ENOSYS)" },
        {  39, 0, 0, 0, "nr=39  (linux getpid / darwin getppid)" },
        { 102, 0, 0, 0, "nr=102 (linux getuid / darwin ???)" },
    };
    for (unsigned i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        pid_t p = fork();
        if (p == 0) {
            long ret;
            __asm__ volatile("syscall" : "=a"(ret)
                             : "a"(cases[i].nr), "D"(cases[i].a1), "S"(cases[i].a2), "d"(cases[i].a3)
                             : "rcx", "r11", "memory");
            printf("    %-38s -> %ld (errno-ish)\n", cases[i].what, ret);
            fflush(stdout);
            _exit(0);
        }
        int st; waitpid(p, &st, 0);
        if (WIFSIGNALED(st)) printf("    %-38s -> SIGNAL %d\n", cases[i].what, WTERMSIG(st));
    }
}

/* --- 4. int3 trap with register rewrite --- */
static volatile int g_traps;
static void trap_handler(int sig, siginfo_t *si, void *uctx)
{
    (void)sig; (void)si;
    ucontext_t *u = (ucontext_t *)uctx;
    g_traps++;
    u->uc_mcontext->__ss.__rip += 1;      /* skip the int3 */
    u->uc_mcontext->__ss.__rax = 0x1234;  /* and write a register */
}
static void t_int3(void)
{
    printf("[D] int3 -> SIGTRAP -> rewrite rip+rax, resume\n");
    struct sigaction sa; memset(&sa, 0, sizeof sa);
    sa.sa_sigaction = trap_handler; sa.sa_flags = SA_SIGINFO;
    sigaction(SIGTRAP, &sa, NULL);
    unsigned long long got = 0;
    __asm__ volatile("movq $0, %%rax\n\t"
                     "int3\n\t"
                     "movq %%rax, %0\n\t"
                     "movq $0, %1" : "=m"(got), "=m"(g_traps) : : "rax");
    printf("    traps=%d rax_after_trap=0x%llx -> %s\n", g_traps, got,
           (g_traps >= 1 && got == 0x1234) ? "REGISTER REWRITE WORKS" : "no");
}

/* --- 5. low address mapping with a shrunken __PAGEZERO --- */
static void t_low_mem(void)
{
    printf("[E] low-address mappings (this binary's __PAGEZERO size matters)\n");
    uintptr_t addrs[] = { 0x1000, 0x10000, 0x400000, 0x1000000 };
    for (unsigned i = 0; i < sizeof addrs / sizeof addrs[0]; i++) {
        errno = 0;
        void *p = mmap((void *)addrs[i], 0x1000, PROT_READ | PROT_WRITE,
                       MAP_PRIVATE | MAP_ANON | MAP_FIXED, -1, 0);
        printf("    MAP_FIXED 0x%08lx -> %s\n", (unsigned long)addrs[i],
               p == MAP_FAILED ? strerror(errno) : "OK");
    }
    /* and how high can we go? */
    uintptr_t highs[] = { 0x7f0000000000UL, 0x7ffe00000000UL, 0x7ffffe000000UL, 0x7ffffffde000UL };
    for (unsigned i = 0; i < sizeof highs / sizeof highs[0]; i++) {
        errno = 0;
        void *p = mmap((void *)highs[i], 0x1000, PROT_READ | PROT_WRITE,
                       MAP_PRIVATE | MAP_ANON | MAP_FIXED, -1, 0);
        printf("    MAP_FIXED 0x%012lx -> %s\n", (unsigned long)highs[i],
               p == MAP_FAILED ? strerror(errno) : "OK");
    }
    printf("    main-thread stack pointer is around %p\n", (void *)&addrs);
}

int main(void)
{
    setvbuf(stdout, NULL, _IONBF, 0);
    printf("=== ilinux probe2 (__PAGEZERO and TLS) ===\n");
    t_fs_read();
    t_fs_set();
    t_raw_syscall();
    t_int3();
    t_low_mem();
    printf("=== done ===\n");
    return 0;
}
