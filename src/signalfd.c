/*
 * signalfd.c - Linux's signalfd.
 *
 * A signalfd turns signals the guest has *blocked* into a file descriptor that
 * becomes readable and hands out struct signalfd_siginfo records.  The runtime
 * already intercepts every signal in the guest's name (sig.c); the only thing
 * missing was somewhere to put the ones that should go to a descriptor instead
 * of a handler.
 *
 * That is what this table is.  sig.c calls ilx_signalfd_push() from its signal
 * queue: if a signalfd covers the signal and the guest has it blocked, the
 * record is appended and one byte is written to the pipe (a descriptor has to
 * be a descriptor -- poll, select, epoll and read all then behave exactly as
 * they would on Linux).  A record read from the descriptor never also reaches
 * a handler, because the pending bit is cleared when the push succeeds.
 *
 * The record layout is Linux's 128-byte struct signalfd_siginfo.
 */
#include "ilx.h"

#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <string.h>

#define SFD_MAX   32
#define SFD_QSZ   64
#define SFD_REC   128

#define SFD_NONBLOCK 0x800     /* == O_NONBLOCK, as on Linux */
#define SFD_CLOEXEC  0x80000

typedef struct {
    int used;
    int fd;                    /* what the guest sees (pipe read end) */
    int wfd;                   /* kept open; the byte written wakes pollers */
    int nonblock;
    uint64_t mask;             /* signals 1..64 */
    unsigned char q[SFD_QSZ * SFD_REC];
    int head, tail;
} sfd;

static sfd g_sfd[SFD_MAX];

static sfd *sfd_of(int fd)
{
    for (int i = 0; i < SFD_MAX; i++)
        if (g_sfd[i].used && g_sfd[i].fd == fd) return &g_sfd[i];
    return NULL;
}

int ilx_signalfd_is(int fd) { return sfd_of(fd) != NULL; }

int ilx_signalfd_covers(int lx)
{
    if (lx < 1 || lx > 64) return 0;
    for (int i = 0; i < SFD_MAX; i++)
        if (g_sfd[i].used && (g_sfd[i].mask & (1ULL << (lx - 1)))) return 1;
    return 0;
}

long ilx_signalfd(int fd, const uint64_t *mask, int flags)
{
    if (fd >= 0) {                      /* update an existing descriptor */
        sfd *s = sfd_of(fd);
        if (!s) return -9 /* EBADF */;
        if (mask) {
            s->mask = *mask;
            for (int i = 1; i <= 31; i++)
                if (s->mask & (1ULL << (i - 1))) ilx_sig_arm(i, ilx_sig_blocked());
        }
        return fd;
    }

    int slot = -1;
    for (int i = 0; i < SFD_MAX; i++) if (!g_sfd[i].used) { slot = i; break; }
    if (slot < 0) return -24 /* EMFILE */;

    int fds[2];
    if (pipe(fds) != 0) return -(long)errno;
    if (flags & SFD_CLOEXEC) { fcntl(fds[0], F_SETFD, FD_CLOEXEC); fcntl(fds[1], F_SETFD, FD_CLOEXEC); }
    int fl = fcntl(fds[0], F_GETFL, 0);
    if (flags & SFD_NONBLOCK) fcntl(fds[0], F_SETFL, fl | O_NONBLOCK);

    sfd *s = &g_sfd[slot];
    memset(s, 0, sizeof *s);
    s->used = 1;
    s->fd = fds[0];
    s->wfd = fds[1];
    s->nonblock = (flags & SFD_NONBLOCK) ? 1 : 0;
    s->mask = mask ? *mask : 0;

    /* A blocked signal now has a destination, so sig.c must intercept it even
       when the guest disposition is SIG_DFL. */
    for (int i = 1; i <= 31; i++)
        if (s->mask & (1ULL << (i - 1))) ilx_sig_arm(i, ilx_sig_blocked());
    return s->fd;
}

/* Called from the signal queue.  Returns 1 if at least one signalfd took it. */
int ilx_signalfd_push(int lx, const ilx_siginfo *si)
{
    if (lx < 1 || lx > 64) return 0;
    int any = 0;
    for (int i = 0; i < SFD_MAX; i++) {
        sfd *s = &g_sfd[i];
        if (!s->used || !(s->mask & (1ULL << (lx - 1)))) continue;
        any = 1;
        if ((s->tail + 1) % SFD_QSZ == s->head) continue;   /* full: drop, as Linux does */
        unsigned char *r = s->q + (size_t)s->tail * SFD_REC;
        memset(r, 0, SFD_REC);
        *(uint32_t *)(r + 0)  = (uint32_t)lx;               /* ssi_signo */
        *(int32_t  *)(r + 4)  = 0;                          /* ssi_errno */
        *(int32_t  *)(r + 8)  = (int32_t)si->code;
        *(uint32_t *)(r + 12) = (uint32_t)si->from_pid;
        *(uint32_t *)(r + 16) = (uint32_t)si->uid;
        *(int32_t  *)(r + 20) = s->fd;                      /* ssi_fd */
        *(uint32_t *)(r + 24) = (uint32_t)si->from_pid;     /* ssi_tid */
        *(int32_t  *)(r + 40) = si->status;
        *(int64_t  *)(r + 48) = si->value;                  /* ssi_ptr */
        *(uint64_t *)(r + 72) = (uint64_t)(uintptr_t)si->addr;
        s->tail = (s->tail + 1) % SFD_QSZ;
        char b = 1;
        ilx_raw3(ILX_CLASS_UNIX | ILX_SYS_write, s->wfd, (long)(uintptr_t)&b, 1);
    }
    return any;
}

long ilx_signalfd_read(int fd, void *buf, size_t len)
{
    sfd *s = sfd_of(fd);
    if (!s) return -9;
    if (len < SFD_REC) return -22 /* EINVAL */;
    for (;;) {
        if (s->head != s->tail) {
            memcpy(buf, s->q + (size_t)s->head * SFD_REC, SFD_REC);
            s->head = (s->head + 1) % SFD_QSZ;
            if (s->head == s->tail) {          /* drain the readiness byte */
                char b;
                ilx_raw3(ILX_CLASS_UNIX | ILX_SYS_read, fd, (long)(uintptr_t)&b, 1);
            }
            return SFD_REC;
        }
        if (s->nonblock) return -11 /* EAGAIN */;
        char b;
        long r = ilx_raw3(ILX_CLASS_UNIX | ILX_SYS_read, fd, (long)(uintptr_t)&b, 1);
        /* The signal that filled the queue also interrupted this read: on
           Linux it was blocked and would never have produced EINTR, so retry
           and pick the record up. */
        if (r == -4 /* EINTR */) continue;
        if (r < 0) return r;
    }
}

void ilx_signalfd_closed(int fd)
{
    sfd *s = sfd_of(fd);
    if (!s) return;
    close(s->wfd);
    s->used = 0;
}
