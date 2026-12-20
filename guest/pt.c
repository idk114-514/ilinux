#include <stdio.h>
#include <unistd.h>
#include <sys/ptrace.h>
#include <sys/wait.h>
#include <sys/user.h>
#include <signal.h>
#include <string.h>
int main(void) {
    pid_t c = fork();
    if (c == 0) {
        ptrace(PTRACE_TRACEME, 0, 0, 0);
        raise(SIGSTOP);
        write(1, "child says hi\n", 14);
        _exit(42);
    }
    int st;
    if (waitpid(c, &st, 0) != c) { perror("wait1"); return 1; }
    printf("stop1: stopped=%d sig=%d\n", WIFSTOPPED(st), WIFSTOPPED(st)?WSTOPSIG(st):-1);
    if (!WIFSTOPPED(st) || WSTOPSIG(st) != SIGSTOP) { printf("FAIL stop1\n"); return 1; }

    ptrace(PTRACE_SYSCALL, c, 0, 0);
    if (waitpid(c, &st, 0) != c) { perror("wait2"); return 1; }
    printf("stop2: stopped=%d sig=%d\n", WIFSTOPPED(st), WIFSTOPPED(st)?WSTOPSIG(st):-1);
    if (!WIFSTOPPED(st)) { printf("FAIL stop2\n"); return 1; }

    struct user_regs_struct regs;
    memset(&regs, 0, sizeof regs);
    if (ptrace(PTRACE_GETREGS, c, 0, &regs) != 0) { perror("getregs"); return 1; }
    printf("regs: orig_rax=%llu rax=%llu rip=%llx rsp=%llx\n",
           (unsigned long long)regs.orig_rax, (unsigned long long)regs.rax,
           (unsigned long long)regs.rip, (unsigned long long)regs.rsp);
    if (regs.orig_rax == 0) { printf("FAIL orig_rax\n"); return 1; }

    ptrace(PTRACE_CONT, c, 0, 0);
    for (;;) {
        if (waitpid(c, &st, 0) != c) { perror("wait3"); return 1; }
        if (WIFEXITED(st)) { printf("exit=%d\n", WEXITSTATUS(st)); break; }
        if (WIFSTOPPED(st)) { printf("extra stop sig=%d\n", WSTOPSIG(st)); ptrace(PTRACE_CONT, c, 0, 0); }
    }
    printf("ptrace: PASS\n");
    return 0;
}
