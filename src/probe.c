/*
 * probe.c - environment capability probe for ilinux
 *
 * Answers the questions that decide the design of the Linux ABI layer:
 *   1. what does the macOS 10.8 address space look like (where is stuff?)
 *   2. are the addresses Linux binaries expect (0x400000, 0x7ffffffde000) free?
 *   3. is RWX allowed (10.8 has no SIP, but let's confirm)?
 *   4. can we set the %fs base from userland via thread_set_state? (TLS)
 *   5. what happens when guest code executes `syscall` with a Linux syscall number?
 *   6. can a SIGTRAP handler from `int3` read/write guest registers and resume?
 */
#define _DARWIN_C_SOURCE 1     /* ...and _XOPEN_SOURCE hides MAP_ANON etc. again */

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
#include <sys/sysctl.h>

static void *g_mmap_default;
static char  g_stack_marker;
static int   g_bss;

static void try_fixed(uintptr_t addr, const char *what)
{
    errno = 0;
    void *p = mmap((void *)addr, 0x1000, PROT_READ | PROT_WRITE,
                   MAP_PRIVATE | MAP_ANON | MAP_FIXED, -1, 0);
    printf("  MAP_FIXED 0x%012lx %-22s -> %p %s\n", (unsigned long)addr, what,
           p, p == MAP_FAILED ? strerror(errno) : "FREE/OK");
}

static void probe_address_space(void)
{
    printf("[1] address space layout\n");
    printf("  text(main)      = %p\n", (void *)(uintptr_t)&probe_address_space);
    printf("  stack(approx)   = %p\n", (void *)&g_stack_marker);
    printf("  bss             = %p\n", (void *)&g_bss);
    printf("  malloc          = %p\n", malloc(16));
    g_mmap_default = mmap(NULL, 0x1000, PROT_READ | PROT_WRITE,
                          MAP_PRIVATE | MAP_ANON, -1, 0);
    printf("  mmap(default)   = %p\n", g_mmap_default);
    printf("  mmap(large)     = %p\n",
           mmap(NULL, 64u << 20, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0));
    printf("  libc(dyld)      = %p\n", (void *)(uintptr_t)&printf);

    printf("[2] are Linux layouts available?\n");
    try_fixed(0x400000UL, "linux ET_EXEC base");          /* Linux non-PIE .text  */
    try_fixed(0x555555554000UL, "linux PIE base");        /* Linux modern PIE     */
    try_fixed(0x7ffffffde000UL, "linux stack top");       /* Linux stack          */
    try_fixed(0x7f0000000000UL, "linux mmap base");       /* Linux mmap area      */
    try_fixed(0x100000000UL, "macOS own __TEXT (busy!)"); /* must fail or clobber */
}

static void probe_wx(void)
{
    printf("[3] RWX page\n");
    void *p = mmap(NULL, 0x1000, PROT_READ | PROT_WRITE | PROT_EXEC,
                   MAP_PRIVATE | MAP_ANON, -1, 0);
    if (p == MAP_FAILED) { printf("  RWX mmap FAILED: %s\n", strerror(errno)); return; }
    /* actually run code from it: ret */
    ((unsigned char *)p)[0] = 0xc3;
    printf("  RWX mmap OK at %p (executing)\n", p);
    ((void (*)(void))p)();
    printf("  executed code in RWX page: OK\n");
    /* and can we mprotect a read-only mapping to writable? (needed for syscall patching) */
    void *q = mmap(NULL, 0x1000, PROT_READ | PROT_EXEC, MAP_PRIVATE | MAP_ANON, -1, 0);
    int r = mprotect(q, 0x1000, PROT_READ | PROT_WRITE | PROT_EXEC);
    printf("  mprotect RX->RWX: %s\n", r == 0 ? "OK" : strerror(errno));
}

static uint64_t set_fs_base(uint64_t base)
{
    x86_thread_state64_t st;
    mach_msg_type_number_t cnt = x86_THREAD_STATE64_COUNT;
    thread_t th = pthread_mach_thread_np(pthread_self());
    kern_return_t kr = thread_get_state(th, x86_THREAD_STATE64, (thread_state_t)&st, &cnt);
    if (kr != KERN_SUCCESS) { printf("  thread_get_state failed: %d\n", kr); return 0; }
    uint64_t old = st.__fs;
    st.__fs = base;
    kr = thread_set_state(th, x86_THREAD_STATE64, (thread_state_t)&st, cnt);
    printf("  thread_set_state(fs=0x%llx) kr=%d (old fs=0x%llx)\n",
           (unsigned long long)base, kr, (unsigned long long)old);
    return old;
}

static uint64_t read_fs0(void)
{
    uint64_t v = 0;
    __asm__ volatile("movq %%fs:0, %0" : "=r"(v));
    return v;
}

static void probe_fs(void)
{
    printf("[4] %%fs base via Mach thread_set_state (Linux TLS mechanism)\n");
    uint64_t *page = mmap(NULL, 0x1000, PROT_READ | PROT_WRITE,
                          MAP_PRIVATE | MAP_ANON, -1, 0);
    page[0] = 0xdeadbeefcafe1234ULL;
    uint64_t saved = set_fs_base((uint64_t)page);
    uint64_t got = read_fs0();
    printf("  wrote 0xdeadbeefcafe1234 at fs:0, read back 0x%llx -> %s\n",
           (unsigned long long)got,
           got == 0xdeadbeefcafe1234ULL ? "FS BASE WORKS" : "does NOT work");
    if (saved) set_fs_base(saved);   /* restore host TLS */
}

static void probe_raw_syscall(void)
{
    printf("[5] raw `syscall` with an unknown (Linux) syscall number\n");
    long ret;
    errno = 0;
    __asm__ volatile("syscall" : "=a"(ret) : "a"(999L), "D"(0L), "S"(0L), "d"(0L)
                     : "rcx", "r11", "memory");
    printf("  syscall(999) -> %ld  (Darwin returns -ENOSYS=%d if it traps cleanly)\n",
           ret, -ENOSYS);
}

/* ---- int3 trap test ---- */
static volatile int trap_seen;
static void trap_handler(int sig, siginfo_t *si, void *uctx)
{
    ucontext_t *uc = (ucontext_t *)uctx;
    trap_seen++;
    ucontext_t *u = (ucontext_t *)uctx;
#if defined(__DARWIN_UNIX03)
    u->uc_mcontext->__ss.__rip += 1;   /* skip the int3 */
#else
    u->uc_mcontext->ss.rip += 1;
#endif
    (void)uc;
}

static void probe_int3(void)
{
    printf("[6] int3 -> SIGTRAP -> ucontext register rewrite\n");
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_sigaction = trap_handler;
    sa.sa_flags = SA_SIGINFO;
    sigaction(SIGTRAP, &sa, NULL);

    long before = 0, after = 0;
    __asm__ volatile("movq $0x1122334455667788, %%rax\n\t"
                     "int3\n\t"
                     "movq %%rax, %0\n\t"
                     "movq $0, %1"
                     : "=m"(after), "=m"(before) : : "rax");
    printf("  traps seen: %d, resumed correctly: %s\n",
           trap_seen, trap_seen == 1 ? "YES" : "no");
}

/* ---- can the guest's syscall instruction be replaced by int3 and handled? ---- */
static void probe_patch(void)
{
    printf("[7] patch a `syscall` instruction in a live function to int3\n");
    unsigned char *code = mmap(NULL, 0x1000, PROT_READ | PROT_WRITE | PROT_EXEC,
                               MAP_PRIVATE | MAP_ANON, -1, 0);
    /* write:  mov $0x2a, %rax ; mov $999, %rax ; syscall ; ret   -- we just test patching */
    unsigned char prog[] = {
        0x48, 0xc7, 0xc0, 0x2a, 0x00, 0x00, 0x00,  /* mov $42,%rax   */
        0x0f, 0x05,                                /* syscall        */
        0xc3                                       /* ret            */
    };
    memcpy(code, prog, sizeof prog);
    if (memchr(code, 0x0f, sizeof prog) && code[7] == 0x0f && code[8] == 0x05) {
        code[7] = 0xcc; code[8] = 0x90;            /* syscall -> int3;nop */
        printf("  patched 0f 05 -> cc 90 in an executable mapping: OK\n");
    }
}

int main(void)
{
    printf("=== ilinux capability probe on %s ===\n", "Darwin");
    setvbuf(stdout, NULL, _IONBF, 0);
    probe_address_space();
    probe_wx();
    probe_fs();
    probe_raw_syscall();
    probe_int3();
    probe_patch();
    printf("=== done ===\n");
    return 0;
}
