#define _GNU_SOURCE
#include <stdio.h>
#include <string.h>
#include <sys/select.h>
#include <sys/time.h>
#include <sys/syscall.h>
#include <unistd.h>
#include <errno.h>
static double now(void) { struct timeval tv; gettimeofday(&tv, NULL); return tv.tv_sec + tv.tv_usec/1e6; }
int main(void)
{
    setvbuf(stdout, NULL, _IONBF, 0);
    int fds[2]; pipe(fds);
    fd_set r; FD_ZERO(&r); FD_SET(fds[0], &r);
    struct timespec ts = { 0, 200 * 1000 * 1000 };      /* 200 ms */
    double t0 = now();
    int n = syscall(SYS_pselect6, fds[0] + 1, &r, NULL, NULL, &ts, NULL);
    double d = now() - t0;
    printf("pselect6 timeout: n=%d after %.3fs (want 0 and ~0.2)\n", n, d);

    FD_ZERO(&r); FD_SET(fds[0], &r);
    struct timeval tv = { 0, 200 * 1000 };
    t0 = now();
    n = select(fds[0] + 1, &r, NULL, NULL, &tv);
    d = now() - t0;
    printf("select timeout:   n=%d after %.3fs (want 0 and ~0.2)\n", n, d);

    write(fds[1], "x", 1);
    FD_ZERO(&r); FD_SET(fds[0], &r);
    t0 = now();
    n = select(fds[0] + 1, &r, NULL, NULL, NULL);
    printf("select ready:     n=%d after %.3fs (want 1)\n", n, now()-t0);

    FD_ZERO(&r); FD_SET(fds[0], &r);
    ts.tv_nsec = 0; ts.tv_sec = 0;                       /* poll, do not wait */
    t0 = now();
    n = syscall(SYS_pselect6, fds[0] + 1, &r, NULL, NULL, &ts, NULL);
    printf("pselect6 zero:    n=%d after %.3fs (want 1, instant)\n", n, now()-t0);
    return 0;
}
