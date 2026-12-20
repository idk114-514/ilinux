/*
 * probe5.c - the decisive experiment.
 *
 * Finding: on 64-bit macOS the %fs base cannot be changed from userland, but the
 * %gs base can, via the machdep syscall `thread_fast_set_cthread_self64`
 * (class 3, number 3 -> 0x3000003).  Wine and Darling both rely on this.
 *
 * So the plan is: rewrite the 0x64 (FS) prefix in guest code to 0x65 (GS), and
 * point %gs at the Linux TLS block while guest code runs.  This probe checks:
 *   [1] can we set the gs base at all, and is the value taken literally?
 *   [2] do gs-relative accesses then work like Linux TLS accesses?
 *   [3] can we save/restore the host's gs base ([gs:0] holds it)?
 *   [4] is the FSGSBASE instruction pair (rd/wrgsbase) usable? (fast path)
 *   [5] what happens to Darwin libc if we forget to swap back (the danger)
 */
#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <signal.h>
#include <ucontext.h>
#include <unistd.h>
#include <sys/mman.h>
#include <sys/wait.h>

#define MARKER 0xfeedfacecafebabeULL

/* raw Darwin syscall: number in rax, args in rdi/rsi/rdx, carry = error */
static inline long darwin_syscall3(long nr, long a1, long a2, long a3)
{
    long ret;
    __asm__ volatile("syscall" : "=a"(ret) : "a"(nr), "D"(a1), "S"(a2), "d"(a3) : "rcx", "r11", "memory");
    return ret;
}
#define SYS_thread_fast_set_cthread_self64 0x3000003L

static inline uint64_t gs_read0(void)   { uint64_t v; __asm__ volatile("movq %%gs:0, %0" : "=r"(v)); return v; }
static inline uint64_t gs_read(long off) { uint64_t v; __asm__ volatile("movq %%gs:(%1), %0" : "=r"(v) : "r"(off)); return v; }
static inline void     gs_write(long off, uint64_t v) { __asm__ volatile("movq %1, %%gs:(%0)" :: "r"(off), "r"(v) : "memory"); }
static inline void     gs_write0(uint64_t v){ __asm__ volatile("movq %0, %%gs:0" :: "r"(v) : "memory"); }

/* host TCB base == the self pointer at [gs:0] (Darwin puts pthread_t there) */
static inline uint64_t gs_base_get(void) { return gs_read0(); }
static inline long     gs_base_set(uint64_t base) { return darwin_syscall3(SYS_thread_fast_set_cthread_self64, (long)base, 0, 0); }

int main(void)
{
    setvbuf(stdout, NULL, _IONBF, 0);
    printf("=== ilinux probe5: thread_fast_set_cthread_self64 ===\n");

    uint64_t host = gs_base_get();
    printf("[3] host gs base (from [gs:0]) = 0x%llx\n", (unsigned long long)host);

    uint64_t *page = mmap(NULL, 0x1000, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    printf("    our pretend TLS block          = %p\n", (void *)page);

    printf("[1] calling syscall(0x3000003, 0x%llx)\n", (unsigned long long)page);
    long r = gs_base_set((uint64_t)page);
    printf("    returned %ld\n", r);
    uint64_t now0 = gs_read0();
    printf("    now %%gs:0 = 0x%llx  (expect 0x%llx if the base is taken literally)\n",
           (unsigned long long)now0, (unsigned long long)page);

    if (now0 == (uint64_t)page) {
        printf("    *** GS BASE CONTROL WORKS ***\n");
        printf("[2] Linux-style TLS access through %%gs\n");
        /* offset 0x28 is where glibc keeps the stack canary; -8 is a TLS variable */
        gs_write0(MARKER);                       /* self pointer slot */
        gs_write(0x28, 0x1234567890abcdefULL);
        gs_write(-8, 0x9999ULL);
        printf("    %%gs:0    = 0x%llx\n", (unsigned long long)gs_read0());
        printf("    %%gs:0x28 = 0x%llx (wrote 0x1234567890abcdef)\n",
               (unsigned long long)gs_read(0x28));
        printf("    %%gs:-8   = 0x%llx\n", (unsigned long long)gs_read((uint64_t)-8));
    }

    printf("[5] Darwin libc while %%gs points at OUR block (this is the trap handler's problem)\n");
    pid_t p = fork();
    if (p == 0) {
        gs_base_set((uint64_t)page);
        gs_write0(MARKER);
        printf("    child: calling printf/malloc/mmap with a foreign %%gs ...\n");
        fflush(stdout);
        void *q = malloc(64);
        snprintf((char *)q, 64, "hello");
        printf("    child: survived?! malloc=%p q=\"%s\" errno=%d\n", q, (char *)q, 42);
        fflush(stdout);
        _exit(0);
    }
    int st; waitpid(p, &st, 0);
    if (WIFSIGNALED(st)) printf("    child -> SIGNAL %d (libc breaks without the TCB: expected)\n", WTERMSIG(st));
    else                 printf("    child -> exit %d\n", WEXITSTATUS(st));

    printf("[3] restoring host gs base 0x%llx\n", (unsigned long long)host);
    gs_base_set(host);
    printf("    after restore, %%gs:0 = 0x%llx, and printf still works: %s\n",
           (unsigned long long)gs_read0(), host == gs_read0() ? "yes" : "NO");

    printf("[4] FSGSBASE instructions (rdgsbase/wrgsbase)\n");
    p = fork();
    if (p == 0) {
        uint64_t got = 0;
        /* wrgsbase needs CR4.FSGSBASE; if not enabled this is #UD -> SIGILL */
        signal(SIGILL, SIG_DFL);
        __asm__ volatile(".byte 0xf3, 0x48, 0x0f, 0xae, 0xd8" : "=r"(got) : "0"(got));  /* rdgsbase %rax */
        printf("    rdgsbase works: gs = 0x%llx\n", (unsigned long long)got);
        __asm__ volatile("wrgsbase %0" :: "r"((uint64_t)page));
        printf("    wrgsbase worked, %%gs:0 now = 0x%llx\n", (unsigned long long)gs_read0());
        fflush(stdout);
        _exit(0);
    }
    waitpid(p, &st, 0);
    if (WIFSIGNALED(st)) printf("    -> SIGNAL %d: FSGSBASE not enabled by this kernel (use the syscall)\n", WTERMSIG(st));
    else                 printf("    -> exit %d\n", WEXITSTATUS(st));

    printf("=== done ===\n");
    return 0;
}
