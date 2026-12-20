/* epoll and eventfd: the shape every event loop is built from. */
#define _GNU_SOURCE
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <unistd.h>
#include <errno.h>
#include <fcntl.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/socket.h>

static int failures;
static void check(const char *what, int ok, const char *extra)
{
    printf("%-46s %s%s%s\n", what, ok ? "PASS" : "FAIL",
           (!ok && extra && *extra) ? "  " : "", (!ok && extra) ? extra : "");
    if (!ok) failures++;
}

int main(void)
{
    setvbuf(stdout, NULL, _IONBF, 0);

    int ep = epoll_create1(0);
    check("epoll_create1", ep >= 0, strerror(errno));

    int fds[2];
    pipe(fds);
    struct epoll_event ev;
    memset(&ev, 0, sizeof ev);
    ev.events = EPOLLIN;
    ev.data.u64 = 0x1234;
    check("epoll_ctl(ADD)", epoll_ctl(ep, EPOLL_CTL_ADD, fds[0], &ev) == 0, strerror(errno));

    struct epoll_event out[4];
    memset(out, 0, sizeof out);
    check("epoll_wait times out on an idle fd", epoll_wait(ep, out, 4, 100) == 0, "");

    write(fds[1], "x", 1);
    int n = epoll_wait(ep, out, 4, 1000);
    check("epoll_wait reports EPOLLIN", n == 1 && (out[0].events & EPOLLIN), "");
    check("  and the data field comes back", out[0].data.u64 == 0x1234, "");
    char b; read(fds[0], &b, 1);

    /* level-triggered: still ready until drained; edge: not reported again */
    memset(&ev, 0, sizeof ev);
    ev.events = EPOLLIN | EPOLLET;
    ev.data.u64 = 7;
    epoll_ctl(ep, EPOLL_CTL_MOD, fds[0], &ev);
    write(fds[1], "yz", 2);
    n = epoll_wait(ep, out, 4, 500);
    check("EPOLLET reports the transition", n == 1 && out[0].data.u64 == 7, "");
    n = epoll_wait(ep, out, 4, 200);
    check("  and stays quiet while it is still readable", n == 0, "");
    read(fds[0], &b, 1); read(fds[0], &b, 1);

    /* eventfd: counter semantics plus pollability */
    int efd = eventfd(0, EFD_NONBLOCK);
    check("eventfd", efd >= 0, strerror(errno));
    uint64_t v = 0;
    errno = 0;
    check("a fresh eventfd reads EAGAIN", read(efd, &v, 8) < 0 && errno == EAGAIN, strerror(errno));
    v = 5;
    check("eventfd write", write(efd, &v, 8) == 8, "");
    v = 3;
    write(efd, &v, 8);
    v = 0;
    check("eventfd accumulates", read(efd, &v, 8) == 8 && v == 8, "");
    errno = 0;
    check("  and zeroes", read(efd, &v, 8) < 0 && errno == EAGAIN, "");

    /* the point of eventfd: it is pollable */
    memset(&ev, 0, sizeof ev);
    ev.events = EPOLLIN;
    ev.data.u64 = 99;
    epoll_ctl(ep, EPOLL_CTL_ADD, efd, &ev);
    n = epoll_wait(ep, out, 4, 200);
    check("epoll_wait does not see an empty eventfd", n == 0, "");
    v = 1;
    write(efd, &v, 8);
    n = epoll_wait(ep, out, 4, 500);
    check("  and sees it after a write", n == 1 && out[0].data.u64 == 99, "");

    /* EFD_SEMAPHORE: each read takes one */
    int sfd = eventfd(0, EFD_SEMAPHORE | EFD_NONBLOCK);
    v = 3; write(sfd, &v, 8);
    v = 0; read(sfd, &v, 8);
    uint64_t v2 = 0; read(sfd, &v2, 8);
    check("EFD_SEMAPHORE reads one at a time", v == 1 && v2 == 1, "");

    close(efd); close(sfd); close(fds[0]); close(fds[1]); close(ep);
    printf("epoll: %d failure(s)\n", failures);
    return failures;
}
