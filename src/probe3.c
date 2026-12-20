/*
 * probe3.c - the three open questions:
 *   [G] how low can we map? (mmap MAP_FIXED sweep + Mach vm_allocate)
 *   [H] can we set the %fs base by writing __fs in a signal handler's ucontext?
 *       (this is exactly how the syscall trap will implement arch_prctl(ARCH_SET_FS))
 *   [I] what does an unpatched Darwin `syscall` nr=1 (= Linux write) do?
 *   [J] clean int3 trap test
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
#include <mach/vm_map.h>
#include <mach/mach_vm.h>
#include <sys/mman.h>
#include <sys/wait.h>

static void report_child(const char *what, int st)
{
    if (WIFSIGNALED(st)) printf("    %-34s -> SIGNAL %d\n", what, WTERMSIG(st));
    else                 printf("    %-34s -> exit %d\n", what, WEXITSTATUS(st));
}

/* ---------- [G] low address mapping ---------- */
static void t_lowmem(void)
{
    printf("[G] low address mapping\n");
    uintptr_t addrs[] = { 0x400000UL, 0x1000000UL, 0x40000000UL, 0x80000000UL,
                          0xC0000000UL, 0x100000000UL, 0x200000000UL };
    for (unsigned i = 0; i < sizeof addrs / sizeof addrs[0]; i++) {
        errno = 0;
        void *p = mmap((void *)addrs[i], 0x1000, PROT_READ | PROT_WRITE,
                       MAP_PRIVATE | MAP_ANON | MAP_FIXED, -1, 0);
        printf("    mmap MAP_FIXED 0x%010lx -> %s\n", (unsigned long)addrs[i],
               p == MAP_FAILED ? strerror(errno) : "OK");

        mach_vm_address_t a = addrs[i];
        kern_return_t kr = mach_vm_allocate(mach_task_self(), &a, 0x1000, VM_FLAGS_FIXED);
        printf("    mach_vm_allocate   0x%010lx -> %s (0x%llx)\n",
               (unsigned long)addrs[i],
               kr == KERN_SUCCESS ? "OK" : mach_error_string(kr), (unsigned long long)a);
    }
}

/* ---------- [H] %fs base through a signal handler's ucontext ---------- */
static uint64_t *g_tls_page;
static volatile int g_fs_handler_ran;

static void sigusr1(int sig, siginfo_t *si, void *uctx)
{
    (void)sig; (void)si;
    ucontext_t *u = (ucontext_t *)uctx;
    g_fs_handler_ran++;
    u->uc_mcontext->__ss.__fs = (uint64_t)g_tls_page;   /* <-- the whole idea */
}

static uint64_t read_fs0(void)
{
    uint64_t v = 0;
    __asm__ volatile("movq %%fs:0, %0" : "=r"(v));
    return v;
}

static void t_fs_ucontext(void)
{
    printf("[H] %%fs base set from a signal handler's ucontext\n");
    g_tls_page = mmap(NULL, 0x1000, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    g_tls_page[0] = 0x1122334455667788ULL;   /* "TLS" data at offset 0 */
    g_tls_page[1] = 0xaabbccddULL;

    struct sigaction sa; memset(&sa, 0, sizeof sa);
    sa.sa_sigaction = sigusr1; sa.sa_flags = SA_SIGINFO;
    sigaction(SIGUSR1, &sa, NULL);

    pid_t p = fork();
    if (p == 0) {
        /* SIGSEGV/SIGBUS here means %fs:0 pointed somewhere wrong */
        signal(SIGSEGV, SIG_DFL);
        raise(SIGUSR1);
        printf("      handler ran %d time(s)\n", g_fs_handler_ran);
        uint64_t v = read_fs0();
        printf("      read %%fs:0 = 0x%llx  -> %s\n", (unsigned long long)v,
               v == 0x1122334455667788ULL ? "*** FS BASE SET VIA UCONTEXT WORKS ***" : "wrong value");
        fflush(stdout);
        _exit(v == 0x1122334455667788ULL ? 42 : 1);
    }
    int st; waitpid(p, &st, 0);
    report_child("fs base via ucontext", st);
}

/* ---------- [I] unpatched Darwin syscall nr=1 (Linux: write) ---------- */
static void t_syscall_danger(void)
{
    printf("[I] unpatched Darwin `syscall` with nr=1 (Linux write / Darwin exit)\n");
    pid_t p = fork();
    if (p == 0) {
        long ret;
        __asm__ volatile("syscall" : "=a"(ret) : "a"(1L), "D"(0L), "S"(0L), "d"(0L)
                         : "rcx", "r11", "memory");
        printf("      survived syscall(1), rax=%ld  (=> it did NOT exit)\n", ret);
        fflush(stdout);
        _exit(7);
    }
    int st; waitpid(p, &st, 0);
    report_child("syscall(nr=1)", st);
    printf("      (exit 0 would mean Darwin ran its own exit(0))\n");
}

/* ---------- [J] int3 trap, cleanly ---------- */
static volatile int g_traps;
static void trap_handler(int sig, siginfo_t *si, void *uctx)
{
    (void)sig; (void)si;
    ucontext_t *u = (ucontext_t *)uctx;
    g_traps++;
    u->uc_mcontext->__ss.__rip += 1;          /* skip int3 */
    u->uc_mcontext->__ss.__rax = 0x1234;      /* fake a syscall result */
}

static void t_int3(void)
{
    printf("[J] int3 trap -> register rewrite -> resume\n");
    struct sigaction sa; memset(&sa, 0, sizeof sa);
    sa.sa_sigaction = trap_handler; sa.sa_flags = SA_SIGINFO;
    sigaction(SIGTRAP, &sa, NULL);
    g_traps = 0;
    unsigned long long got = 0;
    __asm__ volatile("movq $0, %%rax\n\t"
                     "int3\n\t"
                     "movq %%rax, %0\n\t"
                     : "=m"(got) : : "rax");
    printf("    traps=%d rax=0x%llx -> %s\n", g_traps, got,
           (g_traps == 1 && got == 0x1234) ? "TRAP+REWRITE WORKS" : "FAILED");
}

int main(void)
{
    setvbuf(stdout, NULL, _IONBF, 0);
    printf("=== ilinux probe3 ===\n");
    t_lowmem();
    t_fs_ucontext();
    t_syscall_danger();
    t_int3();
    printf("=== done ===\n");
    return 0;
}
