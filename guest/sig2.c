/* sigsuspend: the classic "wait for a signal atomically" idiom. */
#define _GNU_SOURCE
#include <stdio.h>
#include <string.h>
#include <signal.h>
#include <unistd.h>
#include <errno.h>
#include <sys/wait.h>

static volatile sig_atomic_t got;
static void h(int s) { (void)s; got = 1; }

int main(void)
{
    setvbuf(stdout, NULL, _IONBF, 0);
    int fails = 0;
    struct sigaction sa; memset(&sa, 0, sizeof sa);
    sa.sa_handler = h; sigemptyset(&sa.sa_mask);
    sigaction(SIGUSR1, &sa, NULL);

    sigset_t block, empty;
    sigemptyset(&block); sigaddset(&block, SIGUSR1);
    sigemptyset(&empty);

    /* 1. blocked, then sigsuspend(empty) must run the handler and return EINTR */
    sigprocmask(SIG_BLOCK, &block, NULL);
    pid_t p = fork();
    if (p == 0) { usleep(200000); kill(getppid(), SIGUSR1); _exit(0); }
    errno = 0;
    int r = sigsuspend(&empty);
    printf("sigsuspend returned %d errno=%d (EINTR=%d)\n", r, errno, EINTR);
    if (!(r == -1 && errno == EINTR)) { printf("  FAIL: expected EINTR\n"); fails++; }
    if (!got) { printf("  FAIL: handler did not run\n"); fails++; }
    /* the mask must be back to what it was before sigsuspend */
    sigset_t cur; sigprocmask(SIG_SETMASK, NULL, &cur);
    if (!sigismember(&cur, SIGUSR1)) { printf("  FAIL: mask not restored\n"); fails++; }
    waitpid(p, NULL, 0);
    sigprocmask(SIG_UNBLOCK, &block, NULL);

    /* 2. and a signal that is already pending runs immediately */
    got = 0;
    sigprocmask(SIG_BLOCK, &block, NULL);
    raise(SIGUSR1);
    sigsuspend(&empty);
    if (!got) { printf("  FAIL: pending signal not delivered by sigsuspend\n"); fails++; }
    sigprocmask(SIG_UNBLOCK, &block, NULL);

    printf("sigsuspend: %d failure(s)\n", fails);
    return fails;
}
