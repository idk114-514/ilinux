/* The spawn path in isolation: clone(CLONE_VM|CLONE_VFORK) with a stack, which
   is exactly what glibc's posix_spawn does (via clone3). */
#define _GNU_SOURCE
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
#include <sys/wait.h>
#include <signal.h>

static int child_fn(void *arg)
{
    (void)arg;
    write(1, "  child ran, pid ", 17);
    char b[16]; int n = snprintf(b, sizeof b, "%d\n", (int)getpid());
    write(1, b, n);
    _exit(0);
}

int main(void)
{
    size_t sz = 1 << 16;
    char *stack = malloc(sz);
    int st = 0;
    printf("clone(CLONE_VM|CLONE_VFORK|SIGCHLD) with a %zu-byte stack\n", sz);
    pid_t p = clone(child_fn, stack + sz, CLONE_VM | CLONE_VFORK | SIGCHLD, NULL);
    printf("  clone -> %d\n", (int)p);
    if (p > 0) {
        if (waitpid(p, &st, 0) < 0) perror("  waitpid");
        else printf("  status: exited=%d code=%d sig=%d\n", WIFEXITED(st), WEXITSTATUS(st), WTERMSIG(st));
    }
    return 0;
}
