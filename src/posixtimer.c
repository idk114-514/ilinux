/*
 * posixtimer.c - Linux POSIX timers (timer_create and friends).
 *
 * Threadless, like timerfd (see timerfd.c for the history of that decision:
 * pthread_create from the SIGTRAP handler hung).  A timer is a deadline in a
 * table:
 *
 *   - timer_settime records it;
 *   - every wait that can be capped (poll/select/nanosleep/clock_nanosleep) is
 *     capped to the nearest deadline, so a process waiting in an event loop
 *     wakes on time;
 *   - every trap exit reaps expired timers and queues their signal through
 *     sig.c, which delivers it to the guest handler (or leaves it pending if
 *     the guest blocks it).
 *
 * The gap that follows from having no thread: a raw blocking read() is not
 * capped, so a timer signal waits until that read returns.  Event loops and
 * sleeps -- how timers are normally used -- are covered.
 *
 * Timers are per-process and are not inherited by fork; the fork child clears
 * the table (Linux behaves the same way).  The siginfo is SI_TIMER: the timer
 * id rides in si_timerid (the si_pid slot of the union), the overrun in
 * si_overrun (si_uid), and sigevent.sigev_value in si_value.
 */
#include "ilx.h"

#include <errno.h>
#include <string.h>
#include <sys/time.h>
#include <mach/mach_time.h>

#define PT_MAX 32

#define LX_SIGEV_SIGNAL    0
#define LX_SIGEV_NONE      1
#define LX_SIGEV_THREAD_ID 4        /* accepted; delivered process-wide */
#define LX_TIMER_ABSTIME   1

typedef struct {
    int      used;
    int      clockid;
    int      notify;                /* SIGEV_SIGNAL (0) or SIGEV_NONE (1) */
    int      sig;                   /* Linux signal number */
    long     value;                 /* sigev_value.sival_ptr */
    uint64_t next;                  /* deadline in ns on clockid; 0 disarmed */
    uint64_t interval;              /* ns; 0 one-shot */
    int      overrun;
} ptimer;

static ptimer g_pt[PT_MAX];
static volatile int g_pt_active;

int ilx_posix_timer_has_active(void) { return g_pt_active != 0; }

static void pt_recount(void)
{
    int n = 0;
    for (int i = 0; i < PT_MAX; i++)
        if (g_pt[i].used && g_pt[i].next) n++;
    g_pt_active = n;
}

static uint64_t pt_now(int clockid)
{
    if (clockid == 0) {             /* CLOCK_REALTIME */
        struct timeval tv;
        gettimeofday(&tv, NULL);
        return (uint64_t)tv.tv_sec * 1000000000ULL + (uint64_t)tv.tv_usec * 1000ULL;
    }
    static mach_timebase_info_data_t tb;
    if (!tb.denom) mach_timebase_info(&tb);
    return mach_absolute_time() * (uint64_t)tb.numer / (uint64_t)tb.denom;
}

static ptimer *pt_of(int id)
{
    if (id < 0 || id >= PT_MAX || !g_pt[id].used) return NULL;
    return &g_pt[id];
}

/* Fill a Linux itimerspec: interval first, then the remaining value. */
static void pt_old(const ptimer *t, int64_t *o)
{
    uint64_t now = pt_now(t->clockid), v = 0;
    if (t->next) v = t->next > now ? t->next - now : 0;
    o[0] = (int64_t)(t->interval / 1000000000ULL);
    o[1] = (int64_t)(t->interval % 1000000000ULL);
    o[2] = (int64_t)(v / 1000000000ULL);
    o[3] = (int64_t)(v % 1000000000ULL);
}

long ilx_timer_create(const uint64_t *a)
{
    int clockid = (int)a[0];
    const unsigned char *ev = (const unsigned char *)(uintptr_t)a[1];
    int32_t *out = (int32_t *)(uintptr_t)a[2];

    if (!(clockid == 0 || clockid == 1 || clockid == 4 || clockid == 6 || clockid == 7))
        return -ILX_EINVAL;         /* the clocks we can read */

    int notify = LX_SIGEV_SIGNAL, sig = 14 /* SIGALRM default */, tid = 0;
    long value = 0;
    if (ev) {
        memcpy(&value, ev + 0, 8);  /* sigval */
        memcpy(&sig, ev + 8, 4);    /* sigev_signo */
        memcpy(&notify, ev + 12, 4);/* sigev_notify */
        if (notify == LX_SIGEV_THREAD_ID) memcpy(&tid, ev + 16, 4);
    }
    (void)tid;                      /* delivered process-wide */
    if (notify != LX_SIGEV_SIGNAL && notify != LX_SIGEV_NONE &&
        notify != LX_SIGEV_THREAD_ID) return -ILX_EINVAL;
    if (notify != LX_SIGEV_NONE && (sig < 1 || sig > 32)) return -ILX_EINVAL;

    int slot = -1;
    for (int i = 0; i < PT_MAX; i++) if (!g_pt[i].used) { slot = i; break; }
    if (slot < 0) return -EAGAIN;   /* the per-process timer limit */

    ptimer *t = &g_pt[slot];
    memset(t, 0, sizeof *t);
    t->used = 1;
    t->clockid = clockid;
    t->notify = (notify == LX_SIGEV_NONE) ? LX_SIGEV_NONE : LX_SIGEV_SIGNAL;
    t->sig = sig;
    t->value = value;
    if (out) *out = slot;           /* the kernel writes an int here */
    return 0;
}

long ilx_timer_settime(const uint64_t *a)
{
    int id = (int)a[0];
    int flags = (int)a[1];
    const int64_t *nt = (const int64_t *)(uintptr_t)a[2];
    int64_t *ot = (int64_t *)(uintptr_t)a[3];
    ptimer *t = pt_of(id);
    if (!t) return -ILX_EINVAL;
    if (!nt) return -ILX_EFAULT;
    if (flags & ~LX_TIMER_ABSTIME) return -ILX_EINVAL;

    int64_t isec = nt[0], insec = nt[1], vsec = nt[2], vnsec = nt[3];
    if (isec < 0 || insec < 0 || insec >= 1000000000 ||
        vsec < 0 || vnsec < 0 || vnsec >= 1000000000) return -ILX_EINVAL;

    if (ot) pt_old(t, ot);
    t->interval = (uint64_t)isec * 1000000000ULL + (uint64_t)insec;
    t->overrun = 0;
    if (vsec == 0 && vnsec == 0) { t->next = 0; pt_recount(); return 0; }   /* disarm */
    uint64_t v = (uint64_t)vsec * 1000000000ULL + (uint64_t)vnsec;
    t->next = (flags & LX_TIMER_ABSTIME) ? v : pt_now(t->clockid) + v;
    if (!t->next) t->next = 1;      /* 0 is the "disarmed" marker */
    pt_recount();
    return 0;
}

long ilx_timer_gettime(const uint64_t *a)
{
    int id = (int)a[0];
    int64_t *ot = (int64_t *)(uintptr_t)a[1];
    ptimer *t = pt_of(id);
    if (!t) return -ILX_EINVAL;
    if (!ot) return -ILX_EFAULT;
    pt_old(t, ot);
    return 0;
}

long ilx_timer_getoverrun(const uint64_t *a)
{
    ptimer *t = pt_of((int)a[0]);
    if (!t) return -ILX_EINVAL;
    return t->overrun;
}

long ilx_timer_delete(const uint64_t *a)
{
    ptimer *t = pt_of((int)a[0]);
    if (!t) return -ILX_EINVAL;
    t->used = 0;
    t->next = 0;
    pt_recount();
    return 0;
}

/* Expired timers: queue one signal each, with the overrun count of the
   expirations that piled up behind it.  Called at every trap exit. */
void ilx_posix_timer_reap(void)
{
    if (!g_pt_active) return;
    int disarmed = 0;
    for (int i = 0; i < PT_MAX; i++) {
        ptimer *t = &g_pt[i];
        if (!t->used || !t->next) continue;
        uint64_t now = pt_now(t->clockid);
        if (now < t->next) continue;
        uint64_t n = 1;
        if (t->interval) {
            n = (now - t->next) / t->interval + 1;
            t->next += n * t->interval;
        } else {
            t->next = 0;
            disarmed = 1;
        }
        t->overrun = (int)(n - 1);
        if (t->notify != LX_SIGEV_NONE)
            ilx_sig_queue_self(t->sig, i, t->overrun, t->value);
    }
    if (disarmed) pt_recount();
}

/* Milliseconds until the nearest deadline; -1 none, 0 already due. */
int ilx_posix_timer_next_ms(void)
{
    int best = -1;
    for (int i = 0; i < PT_MAX; i++) {
        ptimer *t = &g_pt[i];
        if (!t->used || !t->next) continue;
        uint64_t now = pt_now(t->clockid);
        uint64_t d = t->next > now ? t->next - now : 0;
        uint64_t m = (d + 999999) / 1000000;
        int ms = m > 0x7fffffff ? 0x7fffffff : (int)m;
        if (best < 0 || ms < best) best = ms;
    }
    return best;
}

/* Cap a host wait so it does not sleep through a POSIX timer. */
int ilx_posix_timer_cap(int timeout_ms)
{
    int next = ilx_posix_timer_next_ms();
    if (next < 0) return timeout_ms;
    if (timeout_ms < 0 || next < timeout_ms) return next;
    return timeout_ms;
}

void ilx_posix_timer_fork_child(void)
{
    memset(g_pt, 0, sizeof g_pt);   /* POSIX timers are not inherited */
    g_pt_active = 0;
}
