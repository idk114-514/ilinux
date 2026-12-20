/* Does an interactive shell's prompt cross our pty pair?  This is what mc's
   subshell needs: open the master, fork, put the child on the slave, exec a
   shell, and read the prompt from the master. */
#define _XOPEN_SOURCE 600
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <termios.h>
#include <sys/ioctl.h>
#include <sys/select.h>
#include <sys/wait.h>

int main(void)
{
    int m = posix_openpt(O_RDWR | O_NOCTTY);
    if (m < 0) { perror("posix_openpt"); return 1; }
    if (grantpt(m) || unlockpt(m)) { perror("grantpt/unlockpt"); return 1; }
    const char *sname = ptsname(m);
    printf("master %d, slave %s\n", m, sname);

    pid_t p = fork();
    if (p == 0) {
        setsid();
        int s = open(sname, O_RDWR);           /* becomes the controlling tty */
        if (s < 0) _exit(111);
        ioctl(s, TIOCSCTTY, 0);
        dup2(s, 0); dup2(s, 1); dup2(s, 2);
        if (s > 2) close(s);
        execl("/bin/bash", "bash", "--norc", "-i", (char *)0);
        _exit(112);
    }

    char buf[512];
    fd_set r; FD_ZERO(&r); FD_SET(m, &r);
    struct timeval tv = { 3, 0 };
    int n = select(m + 1, &r, 0, 0, &tv);
    if (n <= 0) { printf("no prompt after 3s (select=%d)\n", n); kill(p, 9); return 1; }
    ssize_t k = read(m, buf, sizeof buf - 1);
    if (k < 0) { perror("read"); kill(p, 9); return 1; }
    buf[k] = 0;
    printf("got %zd bytes from the shell: ", k);
    for (ssize_t i = 0; i < k; i++) {
        unsigned char c = (unsigned char)buf[i];
        if (c == '\r' || c == '\n') putchar('|'); else if (c < 32) printf("^%c", c + 64); else putchar(c);
    }
    printf("\n");

    write(m, "echo shell-ok\n", 14);
    tv.tv_sec = 3; tv.tv_usec = 0; FD_ZERO(&r); FD_SET(m, &r);
    if (select(m + 1, &r, 0, 0, &tv) > 0) {
        k = read(m, buf, sizeof buf - 1);
        if (k > 0) { buf[k] = 0; printf("after a command: %.*s\n", (int)k, buf); }
    } else printf("no reply to a command\n");
    kill(p, 9); waitpid(p, NULL, 0);
    return 0;
}
