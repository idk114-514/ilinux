/*
 * probe7.c - after probe6 we know %gs is ours to command.  Two loose ends:
 *
 *   [A] the gs base is NOT what [gs:0] contains (that is the pthread_t).  Is there
 *       a machdep call that RETURNS the current tsd base, so a swap can be undone?
 *   [B] is FSGSBASE (rdgsbase/wrgsbase) enabled?  That would make switching free.
 *
 * Every risky call runs in its own forked child, and children report through raw
 * Darwin syscalls only (a child whose %gs got clobbered must not touch libc).
 */
#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <signal.h>
#include <unistd.h>
#include <pthread.h>
#include <sys/mman.h>
#include <sys/wait.h>

#define CLASS_UNIX 0x2000000L

static inline long raw(long nr, long a1, long a2, long a3)
{
    long ret;
    __asm__ volatile("syscall" : "=a"(ret) : "a"(nr), "D"(a1), "S"(a2), "d"(a3) : "rcx", "r11", "memory");
    return ret;
}
static inline uint64_t gs0(void) { uint64_t v; __asm__ volatile("movq %%gs:0, %0" : "=r"(v)); return v; }

/* --- tiny libc-free printing for children --- */
static void emit(const char *s, int len) { raw(CLASS_UNIX | 4, 1, (long)s, len); }
static void emit_str(const char *s) { int n = 0; while (s[n]) n++; emit(s, n); }
static void emit_hex(uint64_t v)
{
    char b[19]; b[0] = '0'; b[1] = 'x';
    for (int i = 0; i < 16; i++) {
        int d = (v >> ((15 - i) * 4)) & 0xf;
        b[2 + i] = d < 10 ? '0' + d : 'a' + d - 10;
    }
    b[18] = 0;
    emit(b, 18);
}
static void emit_dec(long v)
{
    char b[24]; int i = 23; b[i] = 0; int neg = v < 0; unsigned long u = neg ? -(unsigned long)v : (unsigned long)v;
    if (!u) b[--i] = '0';
    while (u) { b[--i] = '0' + u % 10; u /= 10; }
    if (neg) b[--i] = '-';
    emit_str(&b[i]);
}

int main(void)
{
    setvbuf(stdout, NULL, _IONBF, 0);
    printf("=== ilinux probe7 ===\n");
    printf("[A] what does [gs:0] look like vs a real base?\n");
    uint64_t first = gs0();
    printf("    [gs:0] = 0x%llx   pthread_self() = %p   same: %s\n",
           (unsigned long long)first, (void *)pthread_self(),
           first == (uint64_t)pthread_self() ? "yes" : "no");
    printf("    stack (top) = %p\n", pthread_get_stackaddr_np(pthread_self()));
    /* if [gs:0] is the pthread_t and the TCB is elsewhere, the TCB's first word
       points back at the pthread struct: look for a qword == pthread_self() near
       the top of this thread's stack. */
    {
        uint64_t P = (uint64_t)pthread_self();
        char *top = pthread_get_stackaddr_np(pthread_self());
        int found = 0;
        for (char *p = top - 0x4000; p < top; p += 8) {
            if (*(uint64_t *)p == P && (uint64_t)p != P) {
                printf("    candidate TCB base at %p  (top - 0x%lx)\n", (void *)p,
                       (unsigned long)(top - p));
                if (++found > 3) break;
            }
        }
        if (!found) printf("    no self-referential candidate near stack top\n");
    }

    printf("[A2] machdep calls 0..5 (class 3), each in its own child:\n");
    for (long n = 0; n <= 5; n++) {
        pid_t p = fork();
        if (p == 0) {
            uint64_t before = gs0();
            long r = raw(0x3000000L | n, 0, 0, 0);
            uint64_t after = gs0();
            emit_str("    call 0x300000"); emit_dec(n); emit_str(" -> ret "); emit_dec(r);
            emit_str("  [gs:0] "); emit_hex(before); emit_str(" -> "); emit_hex(after);
            emit_str(before == after ? "  (unchanged)\n" : "  (CHANGED gs!)\n");
            raw(CLASS_UNIX | 1, 0, 0, 0);
        }
        int st; waitpid(p, &st, 0);
        if (WIFSIGNALED(st)) printf("    call 0x300000%ld -> child SIGNAL %d\n", n, WTERMSIG(st));
    }

    printf("[B] FSGSBASE instructions:\n");
    pid_t p = fork();
    if (p == 0) {
        uint64_t got = 0xdeadbeef;
        __asm__ volatile(".byte 0xf3,0x48,0x0f,0xae,0xc0" : "=a"(got));   /* rdgsbase %rax */
        emit_str("    rdgsbase = "); emit_hex(got); emit_str("\n");
        __asm__ volatile(".byte 0xf3,0x48,0x0f,0xae,0xd8" :: "a"(got));    /* wrgsbase %rax (same value) */
        emit_str("    wrgsbase survived\n");
        raw(CLASS_UNIX | 1, 0, 0, 0);
    }
    int st; waitpid(p, &st, 0);
    if (WIFSIGNALED(st)) printf("    -> SIGNAL %d: FSGSBASE is off in CR4 (must use the syscall)\n", WTERMSIG(st));
    else                 printf("    -> exit %d: FSGSBASE usable\n", WEXITSTATUS(st));

    printf("=== done ===\n");
    return 0;
}
