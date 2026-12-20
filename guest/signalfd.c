/*
 * signalfd: block two signals, read them as records instead of handlers.
 *
 * Both halves matter: the descriptor has to become readable through poll()
 * (that is how event loops use it), and read() has to hand back Linux's
 * 128-byte struct signalfd_siginfo.  The second half also checks a blocking
 * read woken by a signal from another process.
 */
#include <stdio.h>
#include <string.h>
#include <signal.h>
#include <unistd.h>
#include <poll.h>
#include <sys/wait.h>
#include <sys/signalfd.h>

int main(void)
{
    sigset_t m;
    sigemptyset(&m);
    sigaddset(&m, SIGUSR1);
    sigaddset(&m, SIGUSR2);
    if (sigprocmask(SIG_BLOCK, &m, NULL) != 0) { perror("sigprocmask"); return 1; }

    int fd = signalfd(-1, &m, 0);
    if (fd < 0) { perror("signalfd"); return 1; }

    /* Blocked signal to ourselves: it must become a record, not a handler. */
    kill(getpid(), SIGUSR1);
    struct pollfd p = { fd, POLLIN, 0 };
    int r = poll(&p, 1, 1000);
    struct signalfd_siginfo si;
    memset(&si, 0, sizeof si);
    ssize_t n = read(fd, &si, sizeof si);
    printf("poll=%d revents=%#x read=%zd signo=%u code=%d pid=%u\n",
           r, p.revents, n, si.ssi_signo, si.ssi_code, si.ssi_pid);
    if (r != 1 || !(p.revents & POLLIN) || n != (ssize_t)sizeof si ||
        si.ssi_signo != SIGUSR1)
        { printf("FAIL one\n"); return 1; }

    /* Blocking read: a child sends SIGUSR2 after a moment. */
    pid_t c = fork();
    if (c == 0) {
        usleep(150 * 1000);
        kill(getppid(), SIGUSR2);
        _exit(0);
    }
    memset(&si, 0, sizeof si);
    n = read(fd, &si, sizeof si);
    printf("blocking read=%zd signo=%u\n", n, si.ssi_signo);
    waitpid(c, NULL, 0);
    if (n != (ssize_t)sizeof si || si.ssi_signo != SIGUSR2)
        { printf("FAIL two\n"); return 1; }

    close(fd);
    printf("signalfd: PASS\n");
    return 0;
}
