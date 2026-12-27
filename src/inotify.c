/*
 * inotify.c - Linux's inotify, on Darwin's kqueue.
 *
 * kqueue has everything the job needs: EVFILT_VNODE on a file descriptor says
 * when the file is written, deleted, renamed or has its attributes changed, and
 * a descriptor opened with O_EVTONLY is enough to watch with (it cannot be read
 * or written, which is exactly what watching needs).
 *
 * What kqueue does not have is Linux's shape of the answer, so this file is the
 * translation:
 *
 *  - one kqueue for the whole runtime, and one thread blocked in kevent(); it
 *    turns each vnode event into a `struct inotify_event` and appends it to the
 *    instance that registered the watch,
 *
 *  - each inotify instance is a *pipe* from the guest's point of view.  The read
 *    end is the descriptor it gets back, and the thread writes one byte to the
 *    write end when events are queued -- so poll(), epoll() and select() on an
 *    inotify descriptor work without knowing anything about this file, which is
 *    most of why programs use inotify at all.
 *
 * The one thing that is coarser than Linux: watching a *directory* reports that
 * something changed in it (IN_MODIFY/IN_ATTRIB), not which child was created or
 * removed, because kqueue's vnode note does not carry the name.  Programs that
 * watch files -- tail -F, editors, build tools -- get the whole of what Linux
 * gives them; a directory watcher gets a correct wake-up and rescans, which is
 * what most of them do with the name anyway.
 */
#include "ilx.h"

#include <pthread.h>
#include <string.h>
#include <stdlib.h>
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/event.h>
#include <sys/time.h>

/* Linux's inotify constants (x86-64 <sys/inotify.h>). */
#define IN_ACCESS        0x00000001
#define IN_MODIFY        0x00000002
#define IN_ATTRIB        0x00000004
#define IN_CLOSE_WRITE   0x00000008
#define IN_CLOSE_NOWRITE 0x00000010
#define IN_OPEN          0x00000020
#define IN_MOVED_FROM    0x00000040
#define IN_MOVED_TO      0x00000080
#define IN_CREATE        0x00000100
#define IN_DELETE        0x00000200
#define IN_DELETE_SELF   0x00000400
#define IN_MOVE_SELF     0x00000800
#define IN_CLOSE         (IN_CLOSE_WRITE | IN_CLOSE_NOWRITE)
#define IN_MOVE          (IN_MOVED_FROM | IN_MOVED_TO)
#define IN_ALL_EVENTS    0x00000fff
#define IN_IGNORED       0x00008000
#define IN_ISDIR         0x40000000
#define IN_ONESHOT       0x80000000

#define IN_MAX          32
#define IN_WATCH_MAX    256
#define IN_QBYTES       16384

typedef struct {
    int      used;
    int      fd;                 /* the guest's descriptor (pipe read end) */
    int      wfd;                /* our end of the same pipe */
    unsigned char q[IN_QBYTES];  /* pending events, in Linux's layout */
    size_t   qn;
} in_inst;

typedef struct {
    int      used;
    int      inst;
    int      wd;
    int      kfd;                /* O_EVTONLY descriptor kqueue watches */
    uint32_t mask;               /* what the guest asked for */
} in_watch;

static in_inst   g_in[IN_MAX];
static in_watch  g_watch[IN_WATCH_MAX];
static int       g_kq = -1;
static pthread_mutex_t g_in_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_once_t  g_in_once = PTHREAD_ONCE_INIT;

static void *in_thread(void *arg);

static void in_start(void)
{
    g_kq = kqueue();
    if (g_kq < 0) return;
    pthread_t t;
    pthread_attr_t a;
    pthread_attr_init(&a);
    pthread_attr_setstacksize(&a, 256 * 1024);
    if (pthread_create(&t, &a, in_thread, NULL) != 0) {
        close(g_kq);
        g_kq = -1;
    }
    pthread_attr_destroy(&a);
}

static in_inst *inst_of(int fd)
{
    for (int i = 0; i < IN_MAX; i++)
        if (g_in[i].used && g_in[i].fd == fd) return &g_in[i];
    return NULL;
}

int ilx_inotify_is(int fd) { return inst_of(fd) != NULL; }

long ilx_inotify_init(int flags)
{
    pthread_once(&g_in_once, in_start);
    if (g_kq < 0) return -38 /* ENOSYS */;

    pthread_mutex_lock(&g_in_lock);
    int slot = -1;
    for (int i = 0; i < IN_MAX; i++) if (!g_in[i].used) { slot = i; break; }
    if (slot < 0) { pthread_mutex_unlock(&g_in_lock); return -24 /* EMFILE */; }

    int fds[2];
    if (pipe(fds) != 0) { pthread_mutex_unlock(&g_in_lock); return -(long)errno; }
    fcntl(fds[1], F_SETFL, fcntl(fds[1], F_GETFL, 0) | O_NONBLOCK);
    fcntl(fds[1], F_SETFD, FD_CLOEXEC);
    if (flags & 0x800 /* IN_NONBLOCK == O_NONBLOCK */)
        fcntl(fds[0], F_SETFL, fcntl(fds[0], F_GETFL, 0) | O_NONBLOCK);
    if (flags & 0x80000 /* IN_CLOEXEC == O_CLOEXEC */)
        fcntl(fds[0], F_SETFD, FD_CLOEXEC);

    in_inst *in = &g_in[slot];
    memset(in, 0, sizeof *in);
    in->used = 1;
    in->fd = fds[0];
    in->wfd = fds[1];
    pthread_mutex_unlock(&g_in_lock);
    return in->fd;
}

/* Queue one Linux inotify_event on an instance and make its pipe readable. */
static void in_emit(in_inst *in, int wd, uint32_t mask, uint32_t cookie,
                    const char *name, size_t namelen)
{
    size_t len = (namelen + 1 + 3) & ~3UL;
    size_t need = 16 + (name ? len : 0);
    if (in->qn + need > sizeof in->q) return;      /* Linux drops, and so do we */

    unsigned char *p = in->q + in->qn;
    int32_t w = wd;
    memcpy(p + 0, &w, 4);
    memcpy(p + 4, &mask, 4);
    memcpy(p + 8, &cookie, 4);
    uint32_t l = name ? (uint32_t)len : 0;
    memcpy(p + 12, &l, 4);
    if (name) {
        memcpy(p + 16, name, namelen);
        memset(p + 16 + namelen, 0, len - namelen);
    }
    int was_empty = (in->qn == 0);
    in->qn += need;
    if (was_empty) {
        char b = 1;
        ssize_t r = ilx_raw3(ILX_CLASS_UNIX | ILX_SYS_write, in->wfd, (long)(uintptr_t)&b, 1);
        (void)r;
    }
}

static void *in_thread(void *arg)
{
    (void)arg;
    struct kevent evs[32];
    for (;;) {
        int n = kevent(g_kq, NULL, 0, evs, 32, NULL);
        if (n < 0) {
            if (errno == EINTR) continue;
            usleep(10000);
            continue;
        }
        pthread_mutex_lock(&g_in_lock);
        for (int i = 0; i < n; i++) {
            uintptr_t ident = (uintptr_t)evs[i].ident;
            for (int k = 0; k < IN_WATCH_MAX; k++) {
                in_watch *w = &g_watch[k];
                if (!w->used || (uintptr_t)w->kfd != ident) continue;
                uint32_t got = 0;
                uint32_t f = (uint32_t)evs[i].fflags;
                if (f & NOTE_WRITE)  got |= IN_MODIFY;
                if (f & NOTE_EXTEND) got |= IN_MODIFY;
                if (f & NOTE_ATTRIB) got |= IN_ATTRIB;
                if (f & NOTE_DELETE) got |= IN_DELETE_SELF;
                if (f & NOTE_RENAME) got |= IN_MOVE_SELF;
                if (f & NOTE_LINK)   got |= IN_ATTRIB;
                got &= (w->mask | IN_DELETE_SELF | IN_MOVE_SELF);
                if (got) {
                    in_inst *in = &g_in[w->inst];
                    if (in->used) in_emit(in, w->wd, got, 0, NULL, 0);
                }
                if ((evs[i].fflags & (NOTE_DELETE | NOTE_RENAME)) && (w->mask & IN_ONESHOT)) {
                    w->used = 0;
                }
                break;
            }
        }
        pthread_mutex_unlock(&g_in_lock);
    }
    return NULL;
}

long ilx_inotify_add_watch(int ifd, const char *guest_path, uint32_t mask)
{
    pthread_mutex_lock(&g_in_lock);
    in_inst *in = inst_of(ifd);
    if (!in) { pthread_mutex_unlock(&g_in_lock); return -9 /* EBADF */; }

    char host[2048];
    if (ilx_fs_path(guest_path, host, sizeof host) != 0) {
        pthread_mutex_unlock(&g_in_lock);
        return -2 /* ENOENT */;
    }
    int kfd = open(host, O_EVTONLY);
    if (kfd < 0) { pthread_mutex_unlock(&g_in_lock); return -(long)errno; }

    int slot = -1, wd = 1;
    for (int i = 0; i < IN_WATCH_MAX; i++) {
        if (g_watch[i].used && g_watch[i].inst == (int)(in - g_in) &&
            g_watch[i].kfd == kfd) { slot = i; break; }   /* same file: update */
        if (!g_watch[i].used && slot < 0) slot = i;
    }
    if (slot < 0) { close(kfd); pthread_mutex_unlock(&g_in_lock); return -28 /* ENOSPC */; }

    for (int i = 0; i < IN_WATCH_MAX; i++) if (g_watch[i].used && g_watch[i].wd >= wd) wd = g_watch[i].wd + 1;

    struct kevent ke;
    uint32_t notes = NOTE_WRITE | NOTE_EXTEND | NOTE_ATTRIB | NOTE_DELETE | NOTE_RENAME | NOTE_LINK;
    EV_SET(&ke, (uintptr_t)kfd, EVFILT_VNODE, EV_ADD | EV_CLEAR, notes, 0, NULL);
    if (kevent(g_kq, &ke, 1, NULL, 0, NULL) != 0) {
        close(kfd);
        pthread_mutex_unlock(&g_in_lock);
        return -(long)errno;
    }

    in_watch *w = &g_watch[slot];
    w->used = 1;
    w->inst = (int)(in - g_in);
    w->wd = wd;
    w->kfd = kfd;
    w->mask = mask ? mask : IN_ALL_EVENTS;
    pthread_mutex_unlock(&g_in_lock);
    return wd;
}

long ilx_inotify_rm_watch(int ifd, int wd)
{
    pthread_mutex_lock(&g_in_lock);
    in_inst *in = inst_of(ifd);
    if (!in) { pthread_mutex_unlock(&g_in_lock); return -9; }
    for (int i = 0; i < IN_WATCH_MAX; i++) {
        in_watch *w = &g_watch[i];
        if (w->used && w->inst == (int)(in - g_in) && w->wd == wd) {
            struct kevent ke;
            EV_SET(&ke, (uintptr_t)w->kfd, EVFILT_VNODE, EV_DELETE, 0, 0, NULL);
            kevent(g_kq, &ke, 1, NULL, 0, NULL);
            close(w->kfd);
            w->used = 0;
            in_emit(in, wd, IN_IGNORED, 0, NULL, 0);
            pthread_mutex_unlock(&g_in_lock);
            return 0;
        }
    }
    pthread_mutex_unlock(&g_in_lock);
    return -22 /* EINVAL */;
}

long ilx_inotify_read(int fd, void *buf, size_t len)
{
    for (;;) {
        pthread_mutex_lock(&g_in_lock);
        in_inst *in = inst_of(fd);
        if (!in) { pthread_mutex_unlock(&g_in_lock); return -9; }
        if (in->qn > 0) {
            size_t n = in->qn < len ? in->qn : len;
            memcpy(buf, in->q, n);
            memmove(in->q, in->q + n, in->qn - n);
            in->qn -= n;
            if (in->qn == 0) {
                /* Drain any wake-up bytes without blocking. */
                int fl = fcntl(fd, F_GETFL, 0);
                if (!(fl & O_NONBLOCK)) fcntl(fd, F_SETFL, fl | O_NONBLOCK);
                char junk[64];
                while (ilx_raw3(ILX_CLASS_UNIX | ILX_SYS_read, fd, (long)(uintptr_t)junk, sizeof junk) > 0) { }
                if (!(fl & O_NONBLOCK)) fcntl(fd, F_SETFL, fl);
            }
            pthread_mutex_unlock(&g_in_lock);
            return (long)n;
        }
        pthread_mutex_unlock(&g_in_lock);
        /* Nothing queued: wait on the pipe (or return EAGAIN if O_NONBLOCK).
           Never return 0 (EOF) -- GLib aborts with "inotify unexpectedly hit eof"! */
        char junk[64];
        long r = ilx_raw3(ILX_CLASS_UNIX | ILX_SYS_read, fd, (long)(uintptr_t)junk, sizeof junk);
        if (r < 0) return r;
        if (r == 0) return -35 /* EAGAIN (Darwin) */;
        /* If a stale wake-up byte arrived while queue was empty and fd is
           non-blocking, return EAGAIN instead of spinning or returning 0. */
        if (fcntl(fd, F_GETFL, 0) & O_NONBLOCK) {
            pthread_mutex_lock(&g_in_lock);
            in_inst *in2 = inst_of(fd);
            size_t qn2 = in2 ? in2->qn : 0;
            pthread_mutex_unlock(&g_in_lock);
            if (qn2 == 0) return -35 /* EAGAIN (Darwin) */;
        }
    }
}

void ilx_inotify_closed(int fd)
{
    pthread_mutex_lock(&g_in_lock);
    for (int i = 0; i < IN_MAX; i++) {
        if (g_in[i].used && g_in[i].fd == fd) {
            for (int k = 0; k < IN_WATCH_MAX; k++) {
                if (g_watch[k].used && g_watch[k].inst == i) {
                    struct kevent ke;
                    EV_SET(&ke, (uintptr_t)g_watch[k].kfd, EVFILT_VNODE, EV_DELETE, 0, 0, NULL);
                    kevent(g_kq, &ke, 1, NULL, 0, NULL);
                    close(g_watch[k].kfd);
                    g_watch[k].used = 0;
                }
            }
            close(g_in[i].wfd);
            g_in[i].used = 0;
            break;
        }
    }
    pthread_mutex_unlock(&g_in_lock);
}
