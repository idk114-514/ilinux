/*
 * timerfd: a one-shot timer that wakes poll(), and a periodic one whose read
 * reports how many expirations were missed.
 */
#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include <unistd.h>
#include <poll.h>
#include <sys/timerfd.h>

int main(void)
{
    int fd = timerfd_create(CLOCK_MONOTONIC, 0);
    if (fd < 0) { perror("timerfd_create"); return 1; }

    struct itimerspec it;
    memset(&it, 0, sizeof it);
    it.it_value.tv_nsec = 200 * 1000 * 1000;        /* 200 ms, once */
    if (timerfd_settime(fd, 0, &it, NULL) != 0) { perror("settime"); return 1; }

    struct pollfd p = { fd, POLLIN, 0 };
    int r = poll(&p, 1, 2000);
    uint64_t exp = 0;
    ssize_t n = read(fd, &exp, 8);
    printf("one-shot: poll=%d revents=%#x read=%zd expirations=%llu\n",
           r, p.revents, n, (unsigned long long)exp);
    if (r != 1 || !(p.revents & POLLIN) || exp < 1) { printf("FAIL\n"); return 1; }

    memset(&it, 0, sizeof it);
    it.it_value.tv_nsec    = 100 * 1000 * 1000;     /* every 100 ms */
    it.it_interval.tv_nsec = 100 * 1000 * 1000;
    if (timerfd_settime(fd, 0, &it, NULL) != 0) { perror("settime"); return 1; }
    usleep(350 * 1000);
    exp = 0;
    n = read(fd, &exp, 8);
    printf("periodic: read=%zd expirations=%llu\n", n, (unsigned long long)exp);
    if (n != 8 || exp < 2) { printf("FAIL\n"); return 1; }

    close(fd);
    printf("timerfd: PASS\n");
    return 0;
}
