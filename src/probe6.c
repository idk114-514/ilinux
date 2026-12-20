/*
 * probe6.c - clean version of the %gs-base experiment (probe5 was the dirty one).
 *
 * Rule learned the hard way: while %gs points at the guest's TLS block, NOTHING
 * may call into Darwin libc (printf, malloc, ... all live off the TCB in %gs).
 * So the switch is bracketed: no libc calls between gs_base_set(guest) and
 * gs_base_set(host).
 *
 *   syscall class 3 = machdep; number 3 = thread_fast_set_cthread_self64
 */
#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <signal.h>
#include <unistd.h>
#include <sys/mman.h>
#include <sys/wait.h>

#define MARKER 0xfeedfacecafebabeULL
#define CLASS_UNIX 0x2000000L
#define SYS_thread_fast_set_cthread_self64 0x3000003L

static inline long raw(long nr, long a1, long a2, long a3, int *cf)
{
    long ret, flags;
    __asm__ volatile("syscall\n\tpushfq\n\tpopq %2"
                     : "=a"(ret), "=r"(flags)
                     : "a"(nr), "D"(a1), "S"(a2), "d"(a3)
                     : "rcx", "r11", "memory");
    if (cf) *cf = flags & 1;              /* Darwin: carry set == error in rax */
    return ret;
}

static inline uint64_t gs0(void)              { uint64_t v; __asm__ volatile("movq %%gs:0, %0" : "=r"(v)); return v; }
static inline uint64_t gs_at(long o)          { uint64_t v; __asm__ volatile("movq %%gs:(%1), %0" : "=r"(v) : "r"(o)); return v; }
static inline void     gs_put(long o, uint64_t v) { __asm__ volatile("movq %1, %%gs:(%0)" :: "r"(o), "r"(v) : "memory"); }

static long gs_set(uint64_t base, int *cf) { return raw(SYS_thread_fast_set_cthread_self64, (long)base, 0, 0, cf); }

int main(void)
{
    setvbuf(stdout, NULL, _IONBF, 0);
    printf("=== ilinux probe6: %%gs base control, done cleanly ===\n");

    uint64_t host = gs0();                     /* Darwin TCB self-pointer == host base */
    /* Linux TLS lives at negative offsets from the thread pointer, so the guest
       block gets a guard page below it: base = second page of a 2-page mapping. */
    void *raw2 = mmap(NULL, 0x2000, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    uint64_t *page = (uint64_t *)((char *)raw2 + 0x1000);
    printf("host gs base = 0x%llx   guest TLS block = %p\n",
           (unsigned long long)host, (void *)page);

    int cf = 0;
    long r = gs_set((uint64_t)page, &cf);

    /* ---- from here to the restore: raw syscalls only, no libc ---- */
    gs_put(0x00, 0x1111222233334444ULL);       /* "self pointer" slot   */
    gs_put(0x28, 0x1234567890abcdefULL);       /* glibc stack canary    */
    gs_put(-8,  0x9999888877776666ULL);        /* a TLS variable (below tp) */
    uint64_t v0 = gs_at(0), v28 = gs_at(0x28), vneg = gs_at(-8);

    int cf2 = 0;
    gs_set(host, &cf2);
    /* ---- libc is safe again ---- */

    printf("syscall(0x3000003, page) -> ret=%ld carry=%d\n", r, cf);
    printf("after the switch, reads through %%gs: [0]=0x%llx [0x28]=0x%llx [-8]=0x%llx\n",
           (unsigned long long)v0, (unsigned long long)v28, (unsigned long long)vneg);
    printf("and the same slots seen through a normal pointer: [0]=0x%llx [0x28]=0x%llx [-8]=0x%llx\n",
           (unsigned long long)page[0], (unsigned long long)page[0x28 / 8],
           (unsigned long long)*((uint64_t *)page - 1));
    printf("restore -> ret=%ld carry=%d, %%gs:0 back to 0x%llx (%s)\n", r, cf2,
           (unsigned long long)gs0(), gs0() == host ? "HOST TCB RESTORED" : "STILL SWAPPED");

    printf("\n[conclusion] %s\n",
           (v28 == 0x1234567890abcdefULL && page[0x28 / 8] == 0x1234567890abcdefULL)
               ? "*** gs base is fully controllable and gs-relative reads/writes hit our block ***"
               : "*** something is off ***");

    /* the danger, demonstrated in a child so we survive it */
    printf("\n[danger] calling Darwin libc while %%gs is swapped:\n");
    pid_t p = fork();
    if (p == 0) {
        gs_set((uint64_t)page, NULL);
        raw(CLASS_UNIX | 4, 2, (long)"    child: about to call printf() with a foreign %gs ...\n", 63, NULL);
        printf("    child: printf returned\n");
        fflush(stdout);
        raw(CLASS_UNIX | 1, 0, 0, 0, NULL);
    }
    int st; waitpid(p, &st, 0);
    if (WIFSIGNALED(st)) printf("    -> child killed by signal %d  (libc cannot run without its TCB)\n", WTERMSIG(st));
    else                 printf("    -> child exit %d\n", WEXITSTATUS(st));

    /* is FSGSBASE available for a faster swap? */
    printf("\n[fsgsbase] rdgsbase/wrgsbase instructions:\n");
    p = fork();
    if (p == 0) {
        uint64_t got;
        __asm__ volatile(".byte 0xf3,0x48,0x0f,0xae,0xc0" : "=a"(got));   /* rdgsbase %rax */
        raw(CLASS_UNIX | 4, 1, (long)"    rdgsbase OK\n", 16, NULL);
        __asm__ volatile(".byte 0xf3,0x48,0x0f,0xae,0xd8" :: "a"((uint64_t)page)); /* wrgsbase %rax */
        uint64_t after = gs0();
        raw(CLASS_UNIX | 4, 1, (long)"    wrgsbase OK\n", 16, NULL);
        (void)after; (void)got;
        raw(CLASS_UNIX | 1, 0, 0, 0, NULL);
    }
    waitpid(p, &st, 0);
    if (WIFSIGNALED(st)) printf("    -> signal %d: FSGSBASE disabled (CR4 bit off) => must use the syscall\n", WTERMSIG(st));
    else                 printf("    -> exit %d: FSGSBASE usable (cheaper swap possible)\n", WEXITSTATUS(st));

    printf("=== done ===\n");
    return 0;
}
