/*
 * epoll.c - epoll and eventfd, on top of what Darwin does have.
 *
 * Darwin has no epoll, but it has kqueue, which is the same idea with a
 * different spelling: a set of (descriptor, filter) registrations that a
 * thread blocks in.  The mapping is close enough to be almost mechanical --
 * EVFILT_READ/EVFILT_WRITE are the two filters, and kqueue's EV_CLEAR is
 * edge-triggering: an event is delivered once per edge, and a wait that has
 * nothing new blocks, which is exactly what EPOLLET promises.
 *
 * That last point is why this is not built on poll.  A poll-based emulation
 * has to fake edges by remembering what it reported last time, but poll()
 * cannot wait for an edge -- a socket that is permanently writable comes back
 * ready on every call.  The ET bookkeeping then filters every one of those
 * ready bits away and epoll_wait returns 0 to an infinite wait, over and over:
 * Go's netpoller spun like that (a writable socket registered with EPOLLOUT
 * and EPOLLET) and `go build` could not make progress.  kqueue can wait for
 * the edge because the kernel is tracking it.
 *
 * Level-triggered registrations simply leave EV_CLEAR off; kqueue is
 * level-triggered by default.  EPOLLONESHOT is emulated in software (events
 * are cleared after one report and restored by EPOLL_CTL_MOD), because the
 * kernel flag EV_ONESHOT would delete the filter and lose the registration
 * the guest expects to re-arm.
 *
 * eventfd is a counter with a descriptor attached, and it is implemented as
 * exactly that: a pipe carries "there is something to read" and the counter
 * lives in a table next to it, so poll/epoll on the eventfd work because the
 * pipe is what they see -- including as an EVFILT_READ here.
 *
 * timerfds are *not* real sources: their pipe is kept open but never written,
 * so kqueue cannot wake us for them.  The wait is capped to the nearest
 * deadline and the due descriptors are marked readable after it (the same
 * scheme poll uses, see timerfd.c).
 *
 * What this file does not do: EPOLLPRI (kqueue has no portable equivalent on
 * 10.8), and watching a descriptor kqueue refuses (a regular file is accepted
 * by Darwin's EVFILT_READ but Linux rejects it in epoll_ctl; a kqueue cannot
 * watch a kqueue).  The program classes this runtime targets -- Go, C event
 * loops -- watch sockets, pipes, ttys and eventfds.
 */
#include "ilx.h"

#include <sys/event.h>
#include <sys/time.h>
#include <sys/socket.h>
#include <poll.h>
#include <string.h>
#include <errno.h>
#include <stdlib.h>
#include <unistd.h>
#include <fcntl.h>
#include <pthread.h>

#define LX_EPOLL_CREATE  213
#define LX_EPOLL_CREATE1 291
#define LX_EPOLL_CTL     233
#define LX_EPOLL_WAIT    232
#define LX_EPOLL_PWAIT   281
#define LX_EVENTFD       284
#define LX_EVENTFD2      290

#define EPOLL_CTL_ADD 1
#define EPOLL_CTL_DEL 2
#define EPOLL_CTL_MOD 3

#define LX_EPOLLET       0x80000000u
#define LX_EPOLLONESHOT  0x40000000u
#define LX_EPOLLRDHUP    0x2000u

/* The low bits agree with poll's, which is why this is a small file. */
#define LX_EPOLLIN  0x001u
#define LX_EPOLLOUT 0x004u
#define LX_EPOLLERR 0x008u
#define LX_EPOLLHUP 0x010u
#define LX_EPOLLPRI 0x002u

typedef struct {
    int      fd;
    uint32_t events;         /* what the guest asked for */
    uint64_t data;
    int      is_sock;        /* getsockopt(SO_TYPE) said so: EOF maps to RDHUP */
    int      r_eof, w_eof;   /* sockets: which direction has seen EV_EOF */
    int      tfd_ready;      /* EPOLLET bookkeeping for timerfd marks */
} ep_item;

#define EP_MAX_ITEMS 256
#define EP_MAX_SETS  32

typedef struct {
    int             used;
    int             handle;      /* the descriptor the guest sees (the kqueue) */
    pthread_mutex_t lock;
    int             n;
    ep_item         items[EP_MAX_ITEMS];
} ep_set;

static ep_set g_eps[EP_MAX_SETS];
static pthread_mutex_t g_eps_lock = PTHREAD_MUTEX_INITIALIZER;

static ep_set *set_of(int handle)
{
    for (int i = 0; i < EP_MAX_SETS; i++)
        if (g_eps[i].used && g_eps[i].handle == handle) return &g_eps[i];
    return NULL;
}

long ilx_epoll_create(int flags)
{
    pthread_mutex_lock(&g_eps_lock);
    int slot = -1;
    for (int i = 0; i < EP_MAX_SETS; i++) if (!g_eps[i].used) { slot = i; break; }
    if (slot < 0) { pthread_mutex_unlock(&g_eps_lock); return -24 /* EMFILE */; }

    int kq = kqueue();
    if (kq < 0) { pthread_mutex_unlock(&g_eps_lock); return -(long)errno; }
    /* A kqueue descriptor is itself pollable -- it becomes readable when
       events are pending -- just like an epoll descriptor on Linux, so the
       guest can see this fd in its own table and close it normally. */
    if (flags & 0x80000 /* O_CLOEXEC */) fcntl(kq, F_SETFD, FD_CLOEXEC);

    ep_set *e = &g_eps[slot];
    memset(e, 0, sizeof *e);
    pthread_mutex_init(&e->lock, NULL);
    e->used = 1;
    e->handle = kq;
    pthread_mutex_unlock(&g_eps_lock);
    return e->handle;
}

/* Linux struct epoll_event: 12 bytes packed on x86_64, 16 bytes aligned on aarch64. */
#ifdef __aarch64__
#define LX_EPOLL_EV_SIZE  16
#define LX_EPOLL_DATA_OFF 8
#else
#define LX_EPOLL_EV_SIZE  12
#define LX_EPOLL_DATA_OFF 4
#endif
static uint64_t ev_data(const unsigned char *p) { uint64_t d; memcpy(&d, p + LX_EPOLL_DATA_OFF, 8); return d; }
static uint32_t ev_events(const unsigned char *p) { uint32_t v; memcpy(&v, p, 4); return v; }

static void ep_filter_del(ep_set *e, int fd, int16_t filter)
{
    struct kevent kev;
    EV_SET(&kev, (uintptr_t)fd, filter, EV_DELETE, 0, 0, 0);
    /* Not registered (EV_ONESHOT in the kernel used to remove it, or the
       filter was never accepted for this kind of descriptor): nothing to do. */
    (void)kevent(e->handle, &kev, 1, NULL, 0, NULL);
}

/*
 * (Re)register `fd` with the kqueue according to the item's current events.
 * A filter the kernel refuses (EVFILT_WRITE on the read end of a pipe, for
 * one) is skipped: Linux accepts the registration and simply never reports
 * that direction, and so must we.  An edge-triggered registration is EV_CLEAR;
 * a level-triggered one is not, which is kqueue's default.
 *
 * An item that asks for neither direction still has to be watched: EPOLLERR
 * and EPOLLHUP are reported regardless of the event mask.  A read filter in
 * EV_CLEAR mode is enough to see a HUP without turning every readable fd into
 * an immediate wakeup.
 */
static void ep_apply(ep_set *e, ep_item *it)
{
    ep_filter_del(e, it->fd, EVFILT_READ);
    ep_filter_del(e, it->fd, EVFILT_WRITE);

    int et = (it->events & LX_EPOLLET) != 0;
    int want_r = (it->events & (LX_EPOLLIN | LX_EPOLLRDHUP | LX_EPOLLPRI)) != 0;
    int want_w = (it->events & LX_EPOLLOUT) != 0;
    int r_et = et;
    if (!want_r && !want_w) {
        want_r = 1;                  /* HUP/ERR detector */
        r_et = 1;
    } else if (want_r && !(it->events & LX_EPOLLIN)) {
        /* Waiting only for RDHUP: do not spin on ordinary readability. */
        r_et = 1;
    }

    struct kevent kev;
    if (want_r) {
        EV_SET(&kev, (uintptr_t)it->fd, EVFILT_READ,
               EV_ADD | (r_et ? EV_CLEAR : 0), 0, 0, 0);
        (void)kevent(e->handle, &kev, 1, NULL, 0, NULL);
    }
    if (want_w) {
        EV_SET(&kev, (uintptr_t)it->fd, EVFILT_WRITE,
               EV_ADD | (et ? EV_CLEAR : 0), 0, 0, 0);
        (void)kevent(e->handle, &kev, 1, NULL, 0, NULL);
    }
}

static void ep_classify(ep_item *it)
{
    int type = 0;
    socklen_t len = sizeof type;
    it->is_sock = getsockopt(it->fd, SOL_SOCKET, SO_TYPE, &type, &len) == 0;
    it->r_eof = it->w_eof = 0;
    it->tfd_ready = 0;
}

long ilx_epoll_ctl(int epfd, int op, int fd, const void *event)
{
    ep_set *e = set_of(epfd);
    if (!e) return -9 /* EBADF */;
    if (set_of(fd)) return -22;               /* epoll on epoll: not supported */

    pthread_mutex_lock(&e->lock);
    int idx = -1;
    for (int i = 0; i < e->n; i++) if (e->items[i].fd == fd) { idx = i; break; }

    long ret = 0;
    if (op == EPOLL_CTL_ADD) {
        if (idx >= 0) ret = -17 /* EEXIST */;
        else if (e->n >= EP_MAX_ITEMS) ret = -28 /* ENOSPC */;
        else if (fcntl(fd, F_GETFD) < 0) ret = -(long)errno;   /* EBADF */
        else {
            ep_item *it = &e->items[e->n++];
            memset(it, 0, sizeof *it);
            it->fd = fd;
            it->events = event ? ev_events(event) : 0;
            it->data = event ? ev_data(event) : 0;
            ep_classify(it);
            ep_apply(e, it);
        }
    } else if (op == EPOLL_CTL_MOD) {
        if (idx < 0) ret = -2 /* ENOENT */;
        else if (fcntl(fd, F_GETFD) < 0) ret = -(long)errno;
        else {
            ep_item *it = &e->items[idx];
            it->events = event ? ev_events(event) : 0;
            it->data = event ? ev_data(event) : 0;
            ep_classify(it);
            ep_apply(e, it);
        }
    } else if (op == EPOLL_CTL_DEL) {
        if (idx < 0) ret = -2;
        else {
            ep_filter_del(e, fd, EVFILT_READ);
            ep_filter_del(e, fd, EVFILT_WRITE);
            e->items[idx] = e->items[--e->n];
        }
    } else ret = -22;
    pthread_mutex_unlock(&e->lock);
    return ret;
}

/* Translate one kevent result into Linux event bits, updating the per-item
   EOF state that decides when a socket is fully hung up. */
static uint32_t ep_kevent_bits(ep_item *it, const struct kevent *kev)
{
    uint32_t got = 0;

    if (kev->flags & EV_ERROR) return LX_EPOLLERR;

    if (kev->filter == EVFILT_READ) {
        got |= LX_EPOLLIN;
        if (kev->flags & EV_EOF) {
            it->r_eof = 1;
            if (it->is_sock) {
                /* Peer shut down its write side: still readable (0 bytes),
                   and Linux calls this EPOLLRDHUP. */
                got |= LX_EPOLLRDHUP;
            } else {
                /* A pipe read end with no writers left: Linux reports HUP,
                   with IN only if there is still data to drain. */
                got |= LX_EPOLLHUP;
                if (kev->data == 0) got &= ~LX_EPOLLIN;
            }
        } else {
            it->r_eof = 0;
        }
    } else if (kev->filter == EVFILT_WRITE) {
        got |= LX_EPOLLOUT;
        if (kev->flags & EV_EOF) {
            it->w_eof = 1;
            if (!it->is_sock) got |= LX_EPOLLERR;   /* EPIPE territory */
        } else {
            it->w_eof = 0;
        }
    }

    if (it->is_sock && it->r_eof && it->w_eof) got |= LX_EPOLLHUP;
    return got;
}

long ilx_epoll_wait(int epfd, void *events, int maxevents, int timeout_ms, const sigset_t *sigmask)
{
    ep_set *e = set_of(epfd);
    if (!e) return -9;
    if (maxevents <= 0 || !events) return -22;
    if (maxevents > EP_MAX_ITEMS) maxevents = EP_MAX_ITEMS;

    /* A signal the guest would take is queued in our software layer (it
       arrived while the runtime was still on the thread's stack -- see
       ilx_sig_async).  The kernel cannot wake this wait for it, so return
       EINTR and let the trap exit deliver the handler. */
    if (ilx_sig_pending_ready()) return -4 /* EINTR */;

    (void)sigmask;

    /*
     * timerfd descriptors carry no kernel event, so the wait must not outlast
     * the nearest deadline in the set; after it, the due ones are marked
     * readable by hand.  The snapshot is rebuilt from the live table after
     * the wait, because epoll_ctl may run while we sleep.
     */
    struct pollfd cap[EP_MAX_ITEMS];
    pthread_mutex_lock(&e->lock);
    int n = e->n;
    for (int i = 0; i < n; i++) {
        cap[i].fd = e->items[i].fd;
        cap[i].events = POLLIN;
        cap[i].revents = 0;
    }
    pthread_mutex_unlock(&e->lock);

    int tmo = ilx_timerfd_poll_cap(cap, (unsigned long)n, timeout_ms);
    tmo = ilx_posix_timer_cap(tmo);

    struct timespec ts, *tsp = NULL;
    if (tmo >= 0) {
        ts.tv_sec = tmo / 1000;
        ts.tv_nsec = (long)(tmo % 1000) * 1000000L;
        tsp = &ts;
    }

    struct kevent kbuf[EP_MAX_ITEMS];
    int kn = kevent(e->handle, NULL, 0, kbuf, maxevents, tsp);
    if (kn < 0) return -(long)errno;

    unsigned char *out = (unsigned char *)events;
    int out_n = 0;

    pthread_mutex_lock(&e->lock);

    struct pollfd tp[EP_MAX_ITEMS];
    int tn = e->n;
    for (int i = 0; i < tn; i++) {
        tp[i].fd = e->items[i].fd;
        tp[i].events = POLLIN;
        tp[i].revents = 0;
    }
    ilx_timerfd_poll_mark(tp, (unsigned long)tn);

    for (int i = 0; i < e->n && out_n < maxevents; i++) {
        ep_item *it = &e->items[i];
        uint32_t got = 0;

        if (tp[i].revents & POLLIN) {          /* only timerfds are marked */
            if (it->events & LX_EPOLLET) {
                if (!it->tfd_ready) got |= LX_EPOLLIN;   /* one report per expiry */
            } else {
                got |= LX_EPOLLIN;
            }
            it->tfd_ready = 1;
        } else {
            it->tfd_ready = 0;
        }

        for (int k = 0; k < kn; k++)
            if ((int)kbuf[k].ident == it->fd)
                got |= ep_kevent_bits(it, &kbuf[k]);

        got &= (it->events | LX_EPOLLERR | LX_EPOLLHUP);   /* only what was asked for */
        if (!got) continue;
        memset(out + out_n * LX_EPOLL_EV_SIZE, 0, LX_EPOLL_EV_SIZE);
        memcpy(out + out_n * LX_EPOLL_EV_SIZE, &got, 4);
        memcpy(out + out_n * LX_EPOLL_EV_SIZE + LX_EPOLL_DATA_OFF, &it->data, 8);
        out_n++;
        if (it->events & LX_EPOLLONESHOT) it->events = 0;
    }
    pthread_mutex_unlock(&e->lock);
    return out_n;
}

void ilx_epoll_closed(int fd)          /* called from LX_close */
{
    pthread_mutex_lock(&g_eps_lock);
    for (int i = 0; i < EP_MAX_SETS; i++) {
        if (g_eps[i].used && g_eps[i].handle == fd) {
            pthread_mutex_destroy(&g_eps[i].lock);
            g_eps[i].used = 0;
            break;
        }
    }
    pthread_mutex_unlock(&g_eps_lock);
}

/* ------------------------------------------------------------- eventfd -- */

#define EV_MAX 64

typedef struct {
    int      used;
    int      fd;            /* the descriptor the guest sees (the pipe's read end) */
    int      write_fd;      /* our side of the same pipe */
    uint64_t counter;
    int      semaphore;     /* EFD_SEMAPHORE: each read takes 1 */
} ev_item;

static ev_item g_evs[EV_MAX];
static pthread_mutex_t g_evs_lock = PTHREAD_MUTEX_INITIALIZER;

static ev_item *ev_of(int fd)
{
    for (int i = 0; i < EV_MAX; i++)
        if (g_evs[i].used && g_evs[i].fd == fd) return &g_evs[i];
    return NULL;
}

int ilx_eventfd_is(int fd) { return ev_of(fd) != NULL; }

long ilx_eventfd_create(unsigned initval, int flags)
{
    pthread_mutex_lock(&g_evs_lock);
    int slot = -1;
    for (int i = 0; i < EV_MAX; i++) if (!g_evs[i].used) { slot = i; break; }
    if (slot < 0) { pthread_mutex_unlock(&g_evs_lock); return -24; }

    int fds[2];
    if (pipe(fds) != 0) { pthread_mutex_unlock(&g_evs_lock); return -(long)errno; }
    /* The write end is ours alone, and must not block or leak across exec. */
    fcntl(fds[1], F_SETFL, fcntl(fds[1], F_GETFL, 0) | O_NONBLOCK);
    fcntl(fds[1], F_SETFD, FD_CLOEXEC);

    ev_item *e = &g_evs[slot];
    e->used = 1;
    e->fd = fds[0];
    e->write_fd = fds[1];
    e->counter = initval;
    e->semaphore = (flags & 1) != 0;          /* EFD_SEMAPHORE */
    if (flags & 0x80000 /* EFD_CLOEXEC */) fcntl(e->fd, F_SETFD, FD_CLOEXEC);
    if (flags & 0x800 /* EFD_NONBLOCK */) fcntl(e->fd, F_SETFL, fcntl(e->fd, F_GETFL, 0) | O_NONBLOCK);
    if (initval) { char b = 1; ssize_t w = write(e->write_fd, &b, 1); (void)w; }
    pthread_mutex_unlock(&g_evs_lock);
    return e->fd;
}

/* NOTE: errno values *inside* the runtime are Darwin's -- the trap boundary
   translates them (Darwin's EAGAIN is 35, Linux's is 11, and returning 11 here
   means EDEADLK to the guest).  This file had it wrong twice. */
#define DW_EAGAIN 35

long ilx_eventfd_write(int fd, const void *buf, size_t len)
{
    ev_item *e = ev_of(fd);
    if (!e || len < 8) return -22;
    uint64_t v;
    memcpy(&v, buf, 8);
    if (v == 0xffffffffffffffffULL) return -22;          /* Linux: EINVAL */
    pthread_mutex_lock(&g_evs_lock);
    if (e->counter + v < e->counter) { pthread_mutex_unlock(&g_evs_lock); return -DW_EAGAIN; }
    e->counter += v;
    /* Always write a wake byte to the pipe so EPOLLET (kqueue EV_CLEAR) gets a
       fresh edge even when counter was already non-zero (required by Rust mio::Waker
       used in Firefox audioipc2). */
    if (v > 0) {
        char b = 1;
        ssize_t w = ilx_raw3(ILX_CLASS_UNIX | ILX_SYS_write, e->write_fd, (long)(uintptr_t)&b, 1);
        (void)w;
    }
    pthread_mutex_unlock(&g_evs_lock);
    return 8;
}

long ilx_eventfd_read(int fd, void *buf, size_t len)
{
    ev_item *e = ev_of(fd);
    if (!e || len < 8) return -22;

    pthread_mutex_lock(&g_evs_lock);
    int blocking = !(fcntl(fd, F_GETFL, 0) & O_NONBLOCK);
    while (e->counter == 0) {
        /* Drain any stale wake bytes before blocking or returning EAGAIN. */
        if (blocking) fcntl(fd, F_SETFL, fcntl(fd, F_GETFL, 0) | O_NONBLOCK);
        char junk[64];
        while (ilx_raw3(ILX_CLASS_UNIX | ILX_SYS_read, fd, (long)(uintptr_t)junk, sizeof junk) > 0) { }
        if (blocking) fcntl(fd, F_SETFL, fcntl(fd, F_GETFL, 0) & ~O_NONBLOCK);
        pthread_mutex_unlock(&g_evs_lock);
        if (!blocking) return -DW_EAGAIN;
        char b;
        long r = ilx_raw3(ILX_CLASS_UNIX | ILX_SYS_read, fd, (long)(uintptr_t)&b, 1);
        if (r < 0) return r;
        pthread_mutex_lock(&g_evs_lock);
    }
    uint64_t v = e->semaphore ? 1 : e->counter;
    e->counter -= v;
    if (e->counter == 0) {                 /* drain all queued wake bytes */
        if (blocking) fcntl(fd, F_SETFL, fcntl(fd, F_GETFL, 0) | O_NONBLOCK);
        char junk[64];
        while (ilx_raw3(ILX_CLASS_UNIX | ILX_SYS_read, fd, (long)(uintptr_t)junk, sizeof junk) > 0) { }
        if (blocking) fcntl(fd, F_SETFL, fcntl(fd, F_GETFL, 0) & ~O_NONBLOCK);
    }
    pthread_mutex_unlock(&g_evs_lock);
    memcpy(buf, &v, 8);
    return 8;
}

void ilx_eventfd_closed(int fd)
{
    pthread_mutex_lock(&g_evs_lock);
    for (int i = 0; i < EV_MAX; i++) {
        if (g_evs[i].used && g_evs[i].fd == fd) {
            close(g_evs[i].write_fd);
            g_evs[i].used = 0;
            break;
        }
    }
    pthread_mutex_unlock(&g_evs_lock);
}
