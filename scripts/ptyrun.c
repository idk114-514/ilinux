/*
 * ptyrun - run a command on a real pty, feed it scripted input, show what comes
 * back.  Build it on the Mac and use it to test anything that needs a terminal:
 *
 *     clang -o ptyrun scripts/ptyrun.c        # (with the 10.8 SDK)
 *     printf 'sleep 5\n\\032\njobs\nfg\n\\003\nexit\n' > /tmp/in.txt
 *     ./ptyrun 20 /tmp/in.txt ./build/ilinux ./busybox sh -i
 *
 * Usage: ptyrun <seconds> <input-file> <cmd> [args...].  Input lines are sent
 * with a delay; \003 is Ctrl-C and \032 is Ctrl-Z, which is how the job control
 * cases are driven.  Without a pty, isatty() is false and a shell silently
 * disables job control, so none of this can be tested at all.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <util.h>
#include <sys/ioctl.h>
#include <sys/wait.h>
#include <sys/select.h>
#include <sys/time.h>
#include <signal.h>

static double now(void) { struct timeval tv; gettimeofday(&tv, NULL); return tv.tv_sec + tv.tv_usec/1e6; }

int main(int argc, char **argv)
{
    if (argc < 4) { fprintf(stderr, "usage: ptyrun <seconds> <input> <cmd> [args...]\n"); return 2; }
    double limit = atof(argv[1]);
    int m, s;
    if (openpty(&m, &s, NULL, NULL, NULL) != 0) { perror("openpty"); return 1; }

    pid_t p = fork();
    if (p == 0) {
        setsid();
        ioctl(s, TIOCSCTTY, 0);
        dup2(s, 0); dup2(s, 1); dup2(s, 2);
        if (m > 2) close(m);
        if (s > 2) close(s);
        setvbuf(stdout, NULL, _IONBF, 0);
        execv(argv[3], argv + 3);
        perror("execv");
        _exit(127);
    }
    {   /* a plausible window size, so TIOCGWINSZ has something to report */
        struct winsize ws; ws.ws_row = 24; ws.ws_col = 80; ws.ws_xpixel = 0; ws.ws_ypixel = 0;
        ioctl(m, TIOCSWINSZ, &ws);
    }
    close(s);

    FILE *in = strcmp(argv[2], "-") ? fopen(argv[2], "r") : NULL;
    char line[512];
    double t0 = now(), next = t0 + 0.6, deadline = t0 + limit;
    int done_input = (in == NULL);

    for (;;) {
        double t = now();
        if (t > deadline) { printf("\n[ptyrun: timeout after %.0fs]\n", limit); break; }
        fd_set r; FD_ZERO(&r); FD_SET(m, &r);
        struct timeval tv = { 0, 100000 };       /* 100 ms */
        int n = select(m + 1, &r, NULL, NULL, &tv);
        if (n > 0 && FD_ISSET(m, &r)) {
            char buf[4096];
            ssize_t k = read(m, buf, sizeof buf);
            if (k <= 0) break;
            fwrite(buf, 1, (size_t)k, stdout);
            fflush(stdout);
        }
        if (!done_input && t >= next) {
            if (fgets(line, sizeof line, in) == NULL) { done_input = 1; continue; }
            for (char *q = line; *q; q++) {                 /* escapes */
                if (q[0] == '\\' && q[1] == '0' && q[2] == '0' && q[3] == '3') { *q = 3; memmove(q+1, q+4, strlen(q+4)+1); }
                else if (q[0] == '\\' && q[1] == '0' && q[2] == '3' && q[3] == '2') { *q = 26; memmove(q+1, q+4, strlen(q+4)+1); }
            }
            write(m, line, strlen(line));
            printf("\n<<< sent: %s", line[0] && line[strlen(line)-1] == '\n' ? line : line);
            fflush(stdout);
            next = t + 0.7;
        }
        int st;
        if (waitpid(p, &st, WNOHANG) == p) {
            /* drain what is left */
            for (;;) { char buf[4096]; ssize_t k = read(m, buf, sizeof buf); if (k <= 0) break; fwrite(buf, 1, (size_t)k, stdout); }
            printf("\n[ptyrun: child exited, status=0x%x]\n", st);
            return 0;
        }
    }
    kill(p, SIGKILL);
    waitpid(p, NULL, 0);
    return 1;
}
