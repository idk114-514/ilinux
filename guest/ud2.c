/* Is our SIGILL handler effective in a fork child and in a clone-vfork child? */
#define _GNU_SOURCE
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
#include <sys/wait.h>
#include <signal.h>
#include <string.h>

static void handler(int s, siginfo_t *si, void *uc) {
    (void)si; (void)uc;
    char b[32]; int n = snprintf(b, sizeof b, "  SIGILL handler ran (%d)\n", s);
    write(1, b, n);
    _exit(42);
}

static int child_fn(void *arg) {
    (void)arg;
    write(1, "  clone child: about to execute ud2\n", 36);
    __asm__ volatile ("ud2");
    return 0;
}

int main(void) {
    struct sigaction sa; memset(&sa, 0, sizeof sa);
    sa.sa_sigaction = handler; sa.sa_flags = SA_SIGINFO;
    sigaction(SIGILL, &sa, NULL);

    size_t sz = 1 << 16; char *stack = malloc(sz);
    int st = 0;
    printf("fork child doing ud2:\n");
    pid_t p = fork();
    if (p == 0) { __asm__ volatile ("ud2"); _exit(9); }
    waitpid(p, &st, 0);
    printf("  fork:  exited=%d code=%d sig=%d\n", WIFEXITED(st), WEXITSTATUS(st), WTERMSIG(st));

    printf("clone(CLONE_VM|CLONE_VFORK) child doing ud2:\n");
    p = clone(child_fn, stack + sz, CLONE_VM | CLONE_VFORK | SIGCHLD, NULL);
    if (p > 0) {
        waitpid(p, &st, 0);
        printf("  clone: exited=%d code=%d sig=%d\n", WIFEXITED(st), WEXITSTATUS(st), WTERMSIG(st));
    }
    return 0;
}
