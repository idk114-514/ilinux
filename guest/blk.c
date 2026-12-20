/* Does a signal handler run while the guest is blocked in a syscall, and does
   the syscall come back EINTR?  Prints with a timestamp the host can poll. */
#define _GNU_SOURCE
#include <stdio.h>
#include <string.h>
#include <signal.h>
#include <unistd.h>
#include <errno.h>
#include <time.h>
#include <sys/wait.h>
#include <stdlib.h>

static void h(int sig, siginfo_t *si, void *uc) { (void)si; (void)uc; printf("HANDLER %d\n", sig); fflush(NULL); }
static double now(void) { struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts); return ts.tv_sec + ts.tv_nsec/1e9; }

int main(int argc, char **argv)
{
    setvbuf(stdout, NULL, _IONBF, 0);
    struct sigaction sa; memset(&sa, 0, sizeof sa);
    sa.sa_sigaction = h; sa.sa_flags = SA_SIGINFO;
    sigaction(SIGUSR1, &sa, NULL);
    double t0 = now();
    printf("start %.2f mode=%s\n", t0, argv[1] ? argv[1] : "read");
    if (argc > 1 && argv[1][0] == 'w') {                 /* wait4 */
        pid_t p = fork();
        if (p == 0) { sleep(10); _exit(0); }
        int st; pid_t r = waitpid(p, &st, 0);
        printf("WAIT returned %d errno=%d at %.2f\n", (int)r, errno, now() - t0);
    } else if (argc > 1 && argv[1][0] == 'n') {          /* nanosleep */
        struct timespec ts = { 10, 0 };
        int r = nanosleep(&ts, NULL);
        printf("NANOSLEEP returned %d errno=%d at %.2f\n", r, errno, now() - t0);
    } else {                                             /* read on an empty pipe */
        int fds[2]; pipe(fds);
        char c;
        ssize_t n = read(fds[0], &c, 1);
        printf("READ returned %zd errno=%d at %.2f\n", n, errno, now() - t0);
    }
    return 0;
}
