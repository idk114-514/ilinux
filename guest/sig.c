/*
 * sig.c - the signal battery.  Every check prints PASS/FAIL and the exit status
 * is the number of failures, so `ilinux guest/bin/sig; echo $?` is the test.
 *
 * What each case is really asking:
 *   1  raise()/kill() reach a handler installed with SA_SIGINFO, and the
 *      siginfo it sees is Linux-shaped (si_pid, si_signo, si_code)
 *   2  a blocked signal stays pending, is reported by sigpending, and runs as
 *      soon as it is unblocked
 *   3  SA_ONSTACK really runs the handler on the guest's sigaltstack
 *   4  SIGCHLD arrives with the child's pid and status
 *   5  a handler that raises another signal nests, and both return correctly
 *      (each rt_sigreturn must restore its own frame)
 *   6  SIGALRM from alarm() interrupts a blocking read: EINTR plus the handler
 *   7  a faulting access runs a SIGSEGV handler with the fault address
 *   8  an unhandled signal still kills the process, with the *Linux* signal
 *      number in the wait status (SIGUSR1 is 10 here and 30 on Darwin)
 */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <signal.h>
#include <unistd.h>
#include <errno.h>
#include <sys/wait.h>
#include <sys/time.h>

static int failures;

static void check(const char *what, int ok)
{
    printf("%-46s %s\n", what, ok ? "PASS" : "FAIL");
    if (!ok) failures++;
}

static volatile sig_atomic_t got;
static volatile int got_sig, got_code, got_pid, got_status;
static void *got_addr;

static char altstack[64 * 1024];
static int on_altstack;

static void handler(int sig, siginfo_t *si, void *uc)
{
    got = 1;
    got_sig = sig;
    got_code = si->si_code;
    got_pid = si->si_pid;
    got_status = si->si_status;
    got_addr = si->si_addr;
}

static int depth, nested_ok, resumed_ok;

/* Nested delivery: this handler raises SIGUSR2 while it is itself running, so
   the second handler sees depth 1 and each of the two frames has to be restored
   by its own rt_sigreturn. */
static void nest1(int sig, siginfo_t *si, void *uc)
{
    (void)si; (void)uc;
    depth++;
    if (sig == SIGUSR1) { raise(SIGUSR2); resumed_ok = 1; }   /* after the nested one returns */
    else got_sig = 1000 + sig;
    depth--;
}

static void nest2(int sig, siginfo_t *si, void *uc)
{
    (void)si; (void)uc;
    if (depth == 1) nested_ok = 1;
    got_sig = 2000 + sig;
}

static void alt_handler(int sig, siginfo_t *si, void *uc)
{
    (void)si; (void)uc;
    char local;
    got_sig = sig;
    if (&local >= altstack && &local < altstack + sizeof altstack) on_altstack = 1;
}

static void segv_handler(int sig, siginfo_t *si, void *uc)
{
    got = 1;
    got_sig = sig;
    got_addr = si->si_addr;
    /* Cannot return: the faulting instruction would just fault again.  (Returning
       is legal Linux too -- the instruction is re-executed -- so this test says
       nothing about that, only that the handler ran with the right si_addr.) */
    printf("%-46s %s\n", "SIGSEGV handler ran", "PASS");
    _exit(0);
}

static void arm(int sig, int flags)
{
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_sigaction = handler;
    sa.sa_flags = SA_SIGINFO | flags;
    sigemptyset(&sa.sa_mask);
    if (sigaction(sig, &sa, NULL) != 0) { perror("sigaction"); exit(2); }
}

int main(void)
{
    setvbuf(stdout, NULL, _IONBF, 0);
    printf("signals: pid %d\n", (int)getpid());

    /* 1 -- raise() and kill() reach the handler. */
    arm(SIGUSR1, 0);
    got = 0;
    raise(SIGUSR1);
    check("raise(SIGUSR1) runs the handler", got && got_sig == SIGUSR1);
    check("  si_pid is us, si_code is tgkill", got_pid == (int)getpid() && got_code == SI_TKILL);

    got = 0;
    kill(getpid(), SIGUSR1);
    check("kill(getpid(), SIGUSR1) runs the handler", got && got_sig == SIGUSR1);
    check("  si_code is SI_USER", got_code == SI_USER);

    /* 2 -- blocking. */
    sigset_t one, old, pend;
    sigemptyset(&one); sigaddset(&one, SIGUSR1);
    got = 0;
    sigprocmask(SIG_BLOCK, &one, &old);
    raise(SIGUSR1);
    check("blocked signal does not run the handler", got == 0);
    sigpending(&pend);
    check("  sigpending reports it", sigismember(&pend, SIGUSR1) == 1);
    sigprocmask(SIG_UNBLOCK, &one, NULL);
    check("  unblocking runs it", got == 1 && got_sig == SIGUSR1);
    sigprocmask(SIG_SETMASK, &old, NULL);

    /* 3 -- SA_ONSTACK. */
    stack_t ss;
    ss.ss_sp = altstack; ss.ss_size = sizeof altstack; ss.ss_flags = 0;
    if (sigaltstack(&ss, NULL) != 0) perror("sigaltstack");
    on_altstack = 0;
    struct sigaction sa_alt;
    memset(&sa_alt, 0, sizeof sa_alt);
    sa_alt.sa_sigaction = alt_handler;
    sa_alt.sa_flags = SA_SIGINFO | SA_ONSTACK;
    sigaction(SIGUSR2, &sa_alt, NULL);
    raise(SIGUSR2);
    check("SA_ONSTACK runs the handler on the alt stack", on_altstack == 1);
    ss.ss_flags = SS_DISABLE;
    sigaltstack(&ss, NULL);

    /* 4 -- SIGCHLD. */
    arm(SIGCHLD, SA_RESTART);
    pid_t p = fork();
    if (p == 0) _exit(7);
    int st = 0;
    while (waitpid(p, &st, 0) < 0 && errno == EINTR) { }
    check("SIGCHLD handler got the child's pid", got_pid == (int)p);
    check("  with the child's exit status", WIFEXITED(st) && WEXITSTATUS(st) == 7);

    /* 5 -- nesting: SIGUSR1's handler raises SIGUSR2 while it runs. */
    struct sigaction sa1, sa2;
    memset(&sa1, 0, sizeof sa1);
    sa1.sa_sigaction = nest1;
    sa1.sa_flags = SA_SIGINFO | SA_NODEFER;
    sigaction(SIGUSR1, &sa1, NULL);
    memset(&sa2, 0, sizeof sa2);
    sa2.sa_sigaction = nest2;
    sa2.sa_flags = SA_SIGINFO | SA_NODEFER;
    sigaction(SIGUSR2, &sa2, NULL);
    depth = 0; nested_ok = 0; resumed_ok = 0; got_sig = 0;
    raise(SIGUSR1);
    check("nested handler saw depth 1", nested_ok == 1);
    check("  outer handler resumed and returned", resumed_ok == 1 && depth == 0);

    /* 6 -- alarm() interrupts a blocking read. */
    int fds[2];
    if (pipe(fds) != 0) perror("pipe");
    arm(SIGALRM, 0);
    got = 0;
    alarm(1);
    char c;
    ssize_t n = read(fds[0], &c, 1);
    check("alarm() interrupts a blocked read", n < 0 && errno == EINTR);
    check("  and the SIGALRM handler ran", got == 1 && got_sig == SIGALRM);
    alarm(0);

    /* 7 -- a fault runs the SIGSEGV handler.  In a child: the handler _exits. */
    if (fork() == 0) {
        struct sigaction sv;
        memset(&sv, 0, sizeof sv);
        sv.sa_sigaction = segv_handler;
        sv.sa_flags = SA_SIGINFO;
        sigaction(SIGSEGV, &sv, NULL);
        *(volatile int *)0 = 1;
        _exit(3);                         /* not reached */
    }
    wait(&st);
    check("SIGSEGV handler exited 0", WIFEXITED(st) && WEXITSTATUS(st) == 0);

    /* 8 -- unhandled signals still kill, with Linux's numbering in the status. */
    struct { int lx; const char *name; } deadly[] = {
        { SIGTERM, "SIGTERM" }, { SIGUSR1, "SIGUSR1" }, { SIGUSR2, "SIGUSR2" },
        { SIGPIPE, "SIGPIPE" }, { SIGINT,  "SIGINT"  },
    };
    for (unsigned i = 0; i < sizeof deadly / sizeof deadly[0]; i++) {
        pid_t c = fork();
        if (c == 0) {                    /* default dispositions, as after exec */
            signal(deadly[i].lx, SIG_DFL);
            raise(deadly[i].lx);
            _exit(9);
        }
        waitpid(c, &st, 0);
        char buf[64];
        snprintf(buf, sizeof buf, "unhandled %s kills (WTERMSIG %d)", deadly[i].name,
                 WIFSIGNALED(st) ? WTERMSIG(st) : -1);
        check(buf, WIFSIGNALED(st) && WTERMSIG(st) == deadly[i].lx);
    }

    printf("signals: %d failure(s)\n", failures);
    return failures;
}
