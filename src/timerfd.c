/*
 * timerfd.c - Linux's timerfd, without a helper thread.
 *
 * The first attempt gave every timer a pthread that slept and wrote to a pipe
 * the way inotify does.  It hung: the thread was created from the SIGTRAP
 * handler (timerfd_create arrives as a trap), and pthread_create runs libc
 * paths that are not safe there -- the manager thread never printed its first
 * line.  The trap handler is on the path of every syscall, so it cannot grow a
 * thread subsystem.
 *
 * This implementation is threadless.  A timer is just a deadline in a table;
 * every wait the guest performs is capped to the nearest deadline and, after
 * the host wait returns, the expired descriptors are marked readable.  read()
 * sleeps to the deadline itself when it has to block.  That covers poll,
 * ppoll, select, pselect6 and epoll_wait (epoll_wait is built on poll here),
 * which is every way a program waits for a timerfd.
 *
 * The descriptor the guest sees is a pipe whose write end we keep open (an
 * open write end is what stops the read end reporting a permanent HUP); the
 * guest's read() never reaches it because the trap layer intercepts the
 * timerfd before the generic read path.
 */
#include "ilx.h"

#include <poll.h>
#include <time.h>
#include <sys/time.h>
#include <errno.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <mach/mach_time.h>

/* Linux's timerfd flags (x86-64). */
#define TFD_NONBLOCK 0x800
#define TFD_CLOEXEC  0x80000
#define TFD_TIMER_ABSTIME       1
#define TFD_TIMER_CANCEL_ON_SET 2

#define TFD_MAX 64

typedef struct {
    int      used;
    int      fd;            /* what the guest sees (pipe read end) */
    int      wfd;           /* kept open so the pipe never says HUP */
    int      clockid;       /* 0 REALTIME, 1 MONOTONIC */
    int      nonblock;
    uint64_t next;          /* absolute deadline in ns on that clock; 0 = disarmed */
    uint64_t interval;      /* ns; 0 = one shot */
    uint64_t ticks;         /* expirations accumulated but not read */
} tfd;

static tfd g_tfd[TFD_MAX];

static uint64_t mono_ns(void)
{
    static mach_timebase_info_data_t tb;
    if (!tb.denom) mach_timebase_info(&tb);
    return mach_absolute_time() * (uint64_t)tb.numer / (uint64_t)tb.denom;
}

static uint64_t tfd_now(int clockid)
{
    if (clockid == 0) {                 /* CLOCK_REALTIME */
        struct timeval tv;
        gettimeofday(&tv, NULL);
        return (uint64_t)tv.tv_sec * 1000000000ULL + (uint64_t)tv.tv_usec * 1000ULL;
    }
    return mono_ns();
}

static tfd *tfd_of(int fd)
{
    for (int i = 0; i < TFD_MAX; i++)
        if (g_tfd[i].used && g_tfd[i].fd == fd) return &g_tfd[i];
    return NULL;
}

int ilx_timerfd_is(int fd) { return tfd_of(fd) != NULL; }

/* Account every expiration that has happened since the last look. */
static void tfd_reap(tfd *t)
{
    if (!t->next) return;
    uint64_t now = tfd_now(t->clockid);
    if (now < t->next) return;
    if (t->interval) {
        uint64_t n = (now - t->next) / t->interval + 1;
        t->next += n * t->interval;
        t->ticks += n;
    } else {
        t->next = 0;
        t->ticks++;
    }
}

long ilx_timerfd_create(int clockid, int flags)
{
    int slot = -1;
    for (int i = 0; i < TFD_MAX; i++) if (!g_tfd[i].used) { slot = i; break; }
    if (slot < 0) return -24 /* EMFILE */;
    if (clockid != 0 && clockid != 1 && clockid != 4 && clockid != 6)
        return -22 /* EINVAL: only the clocks we can read */;

    int fds[2];
    if (pipe(fds) != 0) return -(long)errno;
    if (flags & TFD_CLOEXEC) { fcntl(fds[0], F_SETFD, FD_CLOEXEC); fcntl(fds[1], F_SETFD, FD_CLOEXEC); }
    int fl = fcntl(fds[0], F_GETFL, 0);
    if (flags & TFD_NONBLOCK) fcntl(fds[0], F_SETFL, fl | O_NONBLOCK);

    tfd *t = &g_tfd[slot];
    memset(t, 0, sizeof *t);
    t->used = 1;
    t->fd = fds[0];
    t->wfd = fds[1];
    t->clockid = clockid;
    t->nonblock = (flags & TFD_NONBLOCK) ? 1 : 0;
    return t->fd;
}

/* Fill a Linux struct itimerspec {it_interval, it_value} from the table. */
static void tfd_old(const tfd *t, int64_t *o)
{
    uint64_t now = tfd_now(t->clockid), v = 0;
    if (t->next) v = t->next > now ? t->next - now : 0;
    o[0] = (int64_t)(t->interval / 1000000000ULL);   /* it_interval.sec */
    o[1] = (int64_t)(t->interval % 1000000000ULL);
    o[2] = (int64_t)(v / 1000000000ULL);             /* it_value.sec */
    o[3] = (int64_t)(v % 1000000000ULL);
}

long ilx_timerfd_settime(int fd, int flags, const int64_t *nt, int64_t *ot)
{
    tfd *t = tfd_of(fd);
    if (!t) return -9 /* EBADF */;
    if (!nt) return -14 /* EFAULT */;
    /* struct itimerspec is { it_interval, it_value } -- interval *first*. */
    int64_t isec = nt[0], insec = nt[1], sec = nt[2], nsec = nt[3];
    if (nsec < 0 || isec < 0 || insec < 0) return -22;
    if (ot) tfd_old(t, ot);

    t->ticks = 0;
    t->interval = (uint64_t)isec * 1000000000ULL + (uint64_t)insec;
    if (sec == 0 && nsec == 0) { t->next = 0; return 0; }   /* disarm */
    uint64_t v = (uint64_t)sec * 1000000000ULL + (uint64_t)nsec;
    t->next = (flags & TFD_TIMER_ABSTIME) ? v : tfd_now(t->clockid) + v;
    if (t->next == 0) t->next = 1;      /* 0 is our "disarmed" marker */
    return 0;
}

long ilx_timerfd_gettime(int fd, int64_t *ot)
{
    tfd *t = tfd_of(fd);
    if (!t) return -9;
    if (!ot) return -14;
    tfd_old(t, ot);
    return 0;
}

long ilx_timerfd_read(int fd, void *buf, size_t len)
{
    tfd *t = tfd_of(fd);
    if (!t) return -9;
    if (len < 8) return -22;
    for (;;) {
        tfd_reap(t);
        if (t->ticks) {
            uint64_t n = t->ticks;
            t->ticks = 0;
            memcpy(buf, &n, 8);
            return 8;
        }
        if (t->nonblock) return -11 /* EAGAIN */;
        struct timespec ts = { 0, 20 * 1000 * 1000 };
        if (t->next) {
            uint64_t now = tfd_now(t->clockid);
            if (now < t->next) {
                uint64_t d = t->next - now;
                ts.tv_sec = (time_t)(d / 1000000000ULL);
                ts.tv_nsec = (long)(d % 1000000000ULL);
            } else {
                continue;
            }
        }
        /* An unarmed timer blocks until it is armed; poll for that rather than
           sleeping forever, because there is nothing to wake us. */
        nanosleep(&ts, NULL);
    }
}

void ilx_timerfd_closed(int fd)
{
    tfd *t = tfd_of(fd);
    if (!t) return;
    close(t->wfd);
    t->used = 0;
}

/* ------------------------------------------------------- wait integration */

/*
 * ms until the earliest timerfd in `fds` is due, or -1 if none constrains the
 * wait.  Called before the host poll; the caller caps its timeout with it.
 */
int ilx_timerfd_poll_cap(const void *fds, unsigned long nfds, int timeout_ms)
{
    const struct pollfd *p = (const struct pollfd *)fds;
    int best = -1;
    for (unsigned long i = 0; i < nfds; i++) {
        if (p[i].fd < 0) continue;
        tfd *t = tfd_of(p[i].fd);
        if (!t) continue;
        tfd_reap(t);
        int ms = 0;
        if (!t->ticks) {
            if (!t->next) continue;
            uint64_t now = tfd_now(t->clockid);
            uint64_t d = t->next > now ? t->next - now : 0;
            uint64_t m = (d + 999999) / 1000000;
            ms = m > 0x7fffffff ? 0x7fffffff : (int)m;
        }
        if (best < 0 || ms < best) best = ms;
    }
    if (best >= 0 && (timeout_ms < 0 || best < timeout_ms)) timeout_ms = best;
    return timeout_ms;
}

/* After the host wait: mark due timerfds readable.  Returns how many. */
int ilx_timerfd_poll_mark(void *fds, unsigned long nfds)
{
    struct pollfd *p = (struct pollfd *)fds;
    int n = 0;
    for (unsigned long i = 0; i < nfds; i++) {
        if (p[i].fd < 0) continue;
        tfd *t = tfd_of(p[i].fd);
        if (!t) continue;
        tfd_reap(t);
        if (t->ticks && (p[i].events & POLLIN)) {
            p[i].revents |= POLLIN;
            n++;
        }
    }
    return n;
}

/* select(2)'s fd_set is 1024 bits on both sides. */
static int bit(const uint64_t *set, int fd)
{
    return set && fd >= 0 && fd < 1024 && ((set[fd / 64] >> (fd % 64)) & 1);
}

int ilx_timerfd_select_cap(const uint64_t *r, int nfds, int timeout_ms)
{
    int best = -1;
    for (int fd = 0; fd < nfds && fd < 1024; fd++) {
        if (!bit(r, fd)) continue;
        tfd *t = tfd_of(fd);
        if (!t) continue;
        tfd_reap(t);
        int ms = 0;
        if (!t->ticks) {
            if (!t->next) continue;
            uint64_t now = tfd_now(t->clockid);
            uint64_t d = t->next > now ? t->next - now : 0;
            uint64_t m = (d + 999999) / 1000000;
            ms = m > 0x7fffffff ? 0x7fffffff : (int)m;
        }
        if (best < 0 || ms < best) best = ms;
    }
    if (best >= 0 && (timeout_ms < 0 || best < timeout_ms)) timeout_ms = best;
    return timeout_ms;
}

int ilx_timerfd_select_mark(uint64_t *r, int nfds)
{
    int n = 0;
    for (int fd = 0; fd < nfds && fd < 1024; fd++) {
        if (!bit(r, fd)) continue;
        tfd *t = tfd_of(fd);
        if (!t) continue;
        tfd_reap(t);
        if (t->ticks) {
            r[fd / 64] |= 1ULL << (fd % 64);
            n++;
        }
    }
    return n;
}
