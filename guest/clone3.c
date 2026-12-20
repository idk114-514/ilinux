/*
 * clone3 exactly as glibc uses it: the function to call in %rdx, its argument in
 * %r8, the stack in the struct -- and no stack preparation at all, because the
 * child's first act is `call *%rdx`.  If this works, the mechanism is fine and
 * whatever posix_spawn does wrong is elsewhere.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/wait.h>

struct clone_args {
    unsigned long long flags, pidfd, child_tid, parent_tid, exit_signal;
    unsigned long long stack, stack_size, tls, set_tid, set_tid_size, cgroup;
};

static int child_fn(void *arg)
{
    (void)arg;
    write(1, "  child ran (called through %rdx)\n", 34);
    _exit(0);
}

int main(void)
{
    size_t sz = 1 << 16;
    char *stack = malloc(sz);
    struct clone_args a;
    memset(&a, 0, sizeof a);
    a.flags = 0x100 /*CLONE_VM*/ | 0x4000 /*CLONE_VFORK*/;
    a.exit_signal = 17 /*SIGCHLD*/;
    a.stack = (unsigned long long)(size_t)stack;
    a.stack_size = sz;

    printf("clone3: func in %%rdx, arg in %%r8, stack %p+%#zx\n", (void *)stack, sz);
    register long rax __asm__("rax") = 435;
    register void *rdi __asm__("rdi") = &a;
    register long rsi __asm__("rsi") = (long)sizeof a;
    register void *rdx __asm__("rdx") = (void *)child_fn;
    register void *rcx __asm__("rcx") = NULL;
    __asm__ volatile ("syscall"
                      : "+r"(rax)
                      : "r"(rdi), "r"(rsi), "r"(rdx), "r"(rcx)
                      : "r11", "memory");
    if (rax == 0) {
        /* The child: a raw write syscall, no libc, no PLT, nothing that could
           need a thread pointer.  If this line does not appear, the child died
           before it could make a single system call. */
        const char *m = "  child ran (raw syscall)\n";
        long r;
        __asm__ volatile ("syscall"
                          : "=a"(r)
                          : "a"(1L), "D"(1L), "S"(m), "d"(23L)
                          : "rcx", "r11", "memory");
        __asm__ volatile ("syscall" : : "a"(60L), "D"(0L));   /* exit(2): end this process */
        for (;;) { }
    }

    printf("  parent got %ld\n", rax);
    if (rax > 0) {
        int st = 0;
        waitpid((pid_t)rax, &st, 0);
        printf("  status exited=%d code=%d sig=%d\n",
               WIFEXITED(st), WEXITSTATUS(st), WTERMSIG(st));
    }
    return 0;
}
