/*
 * event.c - waiting for I/O: poll, select, ppoll, pselect6.
 *
 * These are almost direct calls, which is worth saying explicitly because so
 * much else here is not: `struct pollfd` has the same size and field offsets on
 * both systems, `fd_set` is 1024 bits = 128 bytes on both, and `struct timeval`
 * is 16 bytes with tv_usec at offset 8 on both (Linux makes it 8 bytes wide,
 * Darwin 4 plus padding, so a value that fits -- and a usec always does --
 * copies straight across, but the padding has to be zeroed on the way back).
 *
 * The one real difference is two event bits:
 *
 *      POLLWRNORM   Linux 0x100   Darwin 0x4   (Darwin folds it into POLLOUT)
 *      POLLWRBAND   Linux 0x200   Darwin 0x100
 *      POLLRDHUP    Linux 0x2000  Darwin --    (no equivalent)
 *
 * Everything below 0x100 is identical.  Without this, a program that polls a
 * terminal for POLLIN would still work -- which is exactly why these two bits
 * are worth a table instead of a passthrough.
 */
#include "ilx.h"

#include <poll.h>
#include <sys/select.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <errno.h>
#include <string.h>
#include <stdlib.h>

/* linux POLLWRNORM/WRBAND <-> darwin */
#define LX_POLLWRNORM 0x100
#define LX_POLLWRBAND 0x200
#define DW_POLLWRNORM 0x004      /* == POLLOUT */
#define DW_POLLWRBAND 0x100      /* == linux POLLWRNORM's bit, hence the table */

/*
 * POLLIN..POLLRDBAND (0x1..0x80) are identical on both systems, and so is
 * POLLOUT (0x4).  Only the two "write normal/band" spellings move:
 *
 *      Linux POLLWRNORM 0x100   Darwin has no separate bit -- it is POLLOUT
 *      Linux POLLWRBAND 0x200   Darwin POLLWRBAND 0x100
 *
 * so 0x100 means "write normal" one way and "write band" the other.  The
 * mapping therefore cannot be symmetric, and the first version of this file
 * masked both bits out of revents -- which silently deleted POLLOUT from every
 * reply, since Darwin reports it as its POLLWRNORM.
 */
static short ev_to_dw(short lx)
{
    short dw = (short)(lx & ~(LX_POLLWRNORM | LX_POLLWRBAND));
    if (lx & LX_POLLWRNORM) dw |= DW_POLLWRNORM;   /* == POLLOUT */
    if (lx & LX_POLLWRBAND) dw |= DW_POLLWRBAND;
    return dw;
}

static short ev_to_lx(short dw)
{
    short lx = (short)(dw & ~DW_POLLWRBAND);
    if (dw & DW_POLLWRBAND) lx |= LX_POLLWRBAND;
    return lx;                    /* 0x4 stays 0x4: POLLOUT on both */
}

long ilx_event_poll(void *fds, unsigned long nfds, int timeout_ms)
{
    if (nfds > 100000) return -ILX_EINVAL;
    /* A signal the guest would take is pending in our software queue (it
       arrived while the runtime was still on the thread's stack -- see
       ilx_sig_async).  The kernel cannot wake this wait for it, and sleeping
       would leave the handler undelivered: return EINTR, as a real signal
       would have.  The trap exit delivers the handler. */
    if (ilx_sig_pending_ready()) return -4 /* EINTR */;
    struct pollfd *in = (struct pollfd *)fds;
    size_t bytes = nfds * sizeof *in;

    /* The guest's array is translated in place: events in, revents out. */
    short *saved = NULL;
    if (nfds) {
        saved = malloc(nfds * sizeof *saved);
        if (!saved) return -ILX_ENOMEM;
        for (unsigned long i = 0; i < nfds; i++) {
            saved[i] = in[i].events;
            in[i].events = ev_to_dw(in[i].events);
            in[i].revents = 0;
        }
    }
    /* timerfds and POSIX timers are plain deadlines: cap the wait to the
       nearest one. */
    timeout_ms = ilx_timerfd_poll_cap(in, nfds, timeout_ms);
    timeout_ms = ilx_posix_timer_cap(timeout_ms);
    long r = ilx_raw3(ILX_CLASS_UNIX | 230 /* poll */, (long)(uintptr_t)in,
                      (long)nfds, timeout_ms);
    if (r >= 0 && nfds) {
        int extra = ilx_timerfd_poll_mark(in, nfds);   /* due ones become POLLIN */
        if (extra > 0) r += extra;
        for (unsigned long i = 0; i < nfds; i++) {
            short rev = ev_to_lx(in[i].revents);
            /* XNU reports POLLPRI alongside POLLIN on readable pipes/FIFOs;
               Linux never does. NSPR translates POLLPRI to PR_POLL_EXCEPT,
               which causes Firefox's nsSocketTransportService to rebuild its
               pollable-event pipe in a 100% CPU loop. */
            if ((rev & (POLLIN | POLLPRI)) == (POLLIN | POLLPRI)) {
                struct stat st;
                if (fstat(in[i].fd, &st) == 0 && !S_ISSOCK(st.st_mode))
                    rev &= (short)~POLLPRI;
            }
            in[i].revents = rev;
            in[i].events = saved[i];
        }
    }
    free(saved);
    (void)bytes;
    return r;
}

/* Linux struct timeval is {long, long}; Darwin's is {long, int, pad}. */
typedef struct { long sec; int usec; int pad; } dw_timeval;

static void tv_lx_to_dw(const int64_t *lx, dw_timeval *dw)
{
    dw->sec = (long)lx[0];
    dw->usec = (int)lx[1];
    dw->pad = 0;
}

static void tv_dw_to_lx(const dw_timeval *dw, int64_t *lx)
{
    lx[0] = dw->sec;
    lx[1] = dw->usec;
}

long ilx_event_select(int nfds, uint64_t *r, uint64_t *w, uint64_t *e, int64_t *tv)
{
    if (ilx_sig_pending_ready()) return -4 /* EINTR */;   /* see ilx_event_poll */
    dw_timeval dwtv;
    dw_timeval *p = NULL;
    int ms = -1;
    if (tv) { tv_lx_to_dw(tv, &dwtv); p = &dwtv;
              long long v = (long long)tv[0] * 1000 + tv[1] / 1000;
              ms = v > 0x7fffffff ? 0x7fffffff : (int)v; }
    /* POSIX timer deadlines cap the wait as well. */
    int ptcap = ilx_posix_timer_next_ms();
    if (ptcap >= 0 && (ms < 0 || ptcap < ms)) {
        ms = ptcap;
        dwtv.sec = ms / 1000;
        dwtv.usec = (ms % 1000) * 1000;
        dwtv.pad = 0;
        p = &dwtv;
    }
    /* A timerfd in the read set is a deadline, not a real descriptor: wait no
       longer than its deadline, then set its bit ourselves. */
    int cap = ilx_timerfd_select_cap(r, nfds, ms);
    if (cap >= 0 && (ms < 0 || cap < ms)) {
        dwtv.sec = cap / 1000;
        dwtv.usec = (cap % 1000) * 1000;
        dwtv.pad = 0;
        p = &dwtv;
    }
    long ret = ilx_raw(ILX_CLASS_UNIX | 93 /* select */, nfds,
                       (long)(uintptr_t)r, (long)(uintptr_t)w, (long)(uintptr_t)e,
                       (long)(uintptr_t)p, 0);
    if (ret >= 0) {
        int added = ilx_timerfd_select_mark(r, nfds);
        if (added > 0) ret += added;
        if (tv) tv_dw_to_lx(&dwtv, tv);   /* select updates the timeout */
    }
    return ret;
}

/* pselect6(nfds, r, w, e, timespec, {sigmask, sigsetsize}) -- Darwin's pselect
   (230) takes the same arguments with a plain sigset_t, so only the mask has to
   be narrowed (Linux 8 bytes, Darwin 4). */
long ilx_event_pselect6(int nfds, uint64_t *r, uint64_t *w, uint64_t *e,
                        const int64_t *ts, const uint64_t *sigmask)
{
    /*
     * Darwin has no pselect syscall -- and my first version called number 230
     * for it, which is `poll`, so every pselect returned EINVAL and vim span at
     * 100% CPU in its WaitForChar loop (glibc's select() is pselect6, so this
     * broke select() too, which is what the shell's line editor and every TUI
     * use for their timing).
     *
     * The mask is handled by installing it around the call: not atomic the way
     * Linux is, but the window is a few instructions and the alternative is
     * having no pselect at all.
     */
    /*
     * pselect6's sixth argument is *not* the signal set: Linux takes a
     *     struct { const sigset_t *ss; size_t ss_len; }
     * (glibc builds `ulong data[2] = { (uintptr_t) sigmask, 8 }` and passes
     * &data, and musl does the same).  Treating that pointer as the mask bits
     * blocked an arbitrary collection of Darwin signals -- whichever bits the
     * user pointer happened to have -- for the duration of every select.  A
     * SIGCHLD that a program had deliberately unblocked for the call was then
     * blocked by accident.  The kernel wants ss_len == 8 (its sigset_t is one
     * 64-bit word) and answers EINVAL otherwise.
     */
    if (ilx_sig_pending_ready()) return -4 /* EINTR */;   /* see ilx_event_poll */
    uint32_t dwmask = 0;
    if (sigmask) {
        uint64_t ss = 0, ss_len = 0, m = 0;
        if (ilx_mem_read((uint64_t)(uintptr_t)sigmask, &ss) != 0 ||
            ilx_mem_read((uint64_t)(uintptr_t)sigmask + 8, &ss_len) != 0)
            return -ILX_EFAULT;
        if (ss_len != 8) return -ILX_EINVAL;
        if (ss) {
            if (ilx_mem_read(ss, &m) != 0) return -ILX_EFAULT;
            for (int i = 1; i <= 31; i++)
                if (m & (1ULL << (i - 1))) {
                    int d = ilx_sig_lx_to_darwin(i);
                    if (d > 0 && d < 32) dwmask |= 1U << (d - 1);
                }
        }
    }
    dw_timeval dwtv;
    dw_timeval *p = NULL;
    int ms = -1;
    if (ts) {
        dwtv.sec = (long)ts[0];
        dwtv.usec = (int)(ts[1] / 1000);
        dwtv.pad = 0;
        p = &dwtv;
        long long v = (long long)ts[0] * 1000 + ts[1] / 1000000;
        ms = v > 0x7fffffff ? 0x7fffffff : (int)v;
    }
    int ptcap = ilx_posix_timer_next_ms();
    if (ptcap >= 0 && (ms < 0 || ptcap < ms)) {
        ms = ptcap;
        dwtv.sec = ms / 1000;
        dwtv.usec = (ms % 1000) * 1000;
        dwtv.pad = 0;
        p = &dwtv;
    }
    int cap = ilx_timerfd_select_cap(r, nfds, ms);
    if (cap >= 0 && (ms < 0 || cap < ms)) {
        dwtv.sec = cap / 1000;
        dwtv.usec = (cap % 1000) * 1000;
        dwtv.pad = 0;
        p = &dwtv;
    }

    sigset_t saved, want;
    int have_saved = 0;
    if (dwmask) {
        sigprocmask(SIG_SETMASK, NULL, &saved);
        have_saved = 1;
        memcpy(&want, &dwmask, sizeof dwmask);
        sigprocmask(SIG_SETMASK, &want, NULL);
    }
    long ret = ilx_raw(ILX_CLASS_UNIX | 93 /* select */, nfds,
                       (long)(uintptr_t)r, (long)(uintptr_t)w, (long)(uintptr_t)e,
                       (long)(uintptr_t)p, 0);
    if (ret >= 0) {
        int added = ilx_timerfd_select_mark(r, nfds);
        if (added > 0) ret += added;
    }
    if (have_saved) sigprocmask(SIG_SETMASK, &saved, NULL);
    return ret;
}

/* ppoll(fds, nfds, timespec, sigmask, sigsetsize): Darwin has no ppoll, so the
   timeout becomes milliseconds and the mask is applied by the wait itself being
   interruptible -- a signal whose handler is not blocked still breaks the call
   with EINTR, which is what ppoll is for. */
long ilx_event_ppoll(void *fds, unsigned long nfds, const int64_t *ts,
                     const uint64_t *sigmask)
{
    int ms = -1;
    if (ts) {
        if (ts[0] < 0 || ts[1] < 0) return -ILX_EINVAL;
        long long v = (long long)ts[0] * 1000 + (ts[1] + 999999) / 1000000;
        ms = v > 0x7fffffff ? 0x7fffffff : (int)v;
    }
    (void)sigmask;
    return ilx_event_poll(fds, nfds, ms);
}
