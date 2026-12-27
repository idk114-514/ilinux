/*
 * tty.c - terminals: ioctl translation, so that isatty() is true and a shell
 * can do job control.
 *
 * Linux and Darwin disagree about almost every termios constant.  IYON/IXOFF
 * are not even in the same bit order, the line disciplines (ISIG, ICANON,
 * ECHO...) sit in completely different bits, c_cc is a permutation, and the
 * baud rate is an index on Linux and the actual rate here.  The tables below
 * were *generated from the two headers* (a probe compiled on each system
 * printed every constant), not written from memory -- which matters, because
 * the plausible-looking guess (that they are the same) is wrong for every
 * single group.
 *
 * The struct the guest hands to ioctl(TCGETS) is the *kernel* termios: 36
 * bytes, 4-byte flags, c_line, c_cc[19] (glibc converts to its own wider form
 * on the way out, so this is the form we must produce).
 */
#include "ilx.h"
#include "hostcall.h"

#include <termios.h>
#include <sys/ioctl.h>
#include <stdio.h>
#include <string.h>
#include <errno.h>
#include <stdlib.h>
#include <fcntl.h>
#include <unistd.h>

#define LX_TCGETS   0x5401
#define LX_TCSETS   0x5402
#define LX_TCSETSW  0x5403
#define LX_TCSETSF  0x5404
#define LX_TIOCGWINSZ 0x5413
#define LX_TIOCSWINSZ 0x5414
#define LX_TIOCGPGRP  0x540f
#define LX_TIOCSPGRP  0x5410
#define LX_FIONREAD   0x541b
#define LX_TIOCNOTTY  0x5422
#define LX_TIOCSCTTY  0x540e
#define LX_TIOCEXCL   0x540c
#define LX_TIOCNXCL   0x540d
#define LX_TIOCSTI    0x5412
#define LX_FIONBIO    0x5421         /* set/clear O_NONBLOCK (a pointer to int) */
#define LX_FIOCLEX    0x5451         /* close-on-exec on */
#define LX_FIONCLEX   0x5450         /* close-on-exec off */
#define LX_TIOCGPTN   0x80045430     /* ptsname(3): out an int        */
#define LX_TIOCSPTLCK 0x40045431     /* lock/unlock the slave         */
#define LX_TCFLSH     0x540B         /* arg is a *value*: 0 in, 1 out, 2 both */
#define LX_TIOCPKT    0x5420         /* packet mode on the pty master */
#define LX_TIOCGPKT   0x80045438     /* ... and its getter            */

/* Darwin's TIOCFLUSH takes a pointer to FREAD/FWRITE bits, and TIOCPKT a
   pointer to an int.  FREAD is 1 and FWRITE is 2 (sys/file.h). */
#define DW_TIOCFLUSH  0x80047410
#define DW_TIOCPKT    0x80047470

/* Darwin has no TIOCGPKT, so packet mode has to be remembered here. */
#define PKT_MAX 16
static struct { int fd; int on; } g_pkt[PKT_MAX];

/* Darwin spells these differently and hands back the slave's *name*, not a
   number: measured from the SDK (_IO('t',84) and friends). */
#define DW_TIOCPTYGRANT 0x20007454
#define DW_TIOCPTYGNAME 0x40807453
#define DW_TIOCPTYUNLK  0x20007452

/* The guest asks for a pts *number* and later opens "/dev/pts/N", but the
   kernel gave us a name (/dev/ttys003).  Remember the pairing when it is handed
   out -- that is the only moment we learn it. */
#define PTY_MAX 32
static struct { int num; char name[128]; } g_ptys[PTY_MAX];
static int g_pty_next;

static void pty_remember(int num, const char *name)
{
    for (int i = 0; i < PTY_MAX; i++) {
        if (g_ptys[i].num == num) { snprintf(g_ptys[i].name, sizeof g_ptys[i].name, "%s", name); return; }
    }
    int i = g_pty_next = (g_pty_next + 1) % PTY_MAX;
    g_ptys[i].num = num;
    snprintf(g_ptys[i].name, sizeof g_ptys[i].name, "%s", name);
}

const char *ilx_pty_name_for(int num)
{
    if (num < 0) return NULL;
    for (int i = 0; i < PTY_MAX; i++)
        if (g_ptys[i].name[0] && g_ptys[i].num == num) return g_ptys[i].name;
    /* Fallback for PTYs inherited across execve or received via SCM_RIGHTS
       (e.g. OpenSSH privsep child opening /dev/pts/N allocated by monitor). */
    static _Thread_local char fallback[32];
    snprintf(fallback, sizeof fallback, "/dev/ttys%03d", num);
    if (access(fallback, F_OK) == 0) return fallback;
    return NULL;
}

int ilx_pty_num_for(const char *darwin_name)
{
    if (!darwin_name || !darwin_name[0]) return -1;
    for (int i = 0; i < PTY_MAX; i++)
        if (g_ptys[i].name[0] && strcmp(g_ptys[i].name, darwin_name) == 0)
            return g_ptys[i].num;
    /* Also handle inherited Darwin PTYs (e.g. from iOS GUI Terminal App: /dev/ttys000 -> 0). */
    if (strncmp(darwin_name, "/dev/ttys", 9) == 0 &&
        darwin_name[9] >= '0' && darwin_name[9] <= '9')
        return atoi(darwin_name + 9);
    return -1;
}

#define DW_TIOCGETA 0x40487413UL
#define DW_TIOCSETA 0x80487414UL
#define DW_TIOCSETAW 0x80487415UL
#define DW_TIOCSETAF 0x80487416UL

typedef struct {                    /* the Linux kernel's struct termios */
    uint32_t iflag, oflag, cflag, lflag;
    uint8_t  line;
    uint8_t  cc[19];
} lx_termios;

/* BITMAPS: {linux bit, darwin bit} pairs, generated from the two headers. */
static const uint32_t bm_iflag[][2] = {
    { 0x1, 0x1 },   /* IGNBRK */
    { 0x2, 0x2 },   /* BRKINT */
    { 0x4, 0x4 },   /* IGNPAR */
    { 0x8, 0x8 },   /* PARMRK */
    { 0x10, 0x10 },   /* INPCK */
    { 0x20, 0x20 },   /* ISTRIP */
    { 0x40, 0x40 },   /* INLCR */
    { 0x80, 0x80 },   /* IGNCR */
    { 0x100, 0x100 },   /* ICRNL */
    { 0x400, 0x200 },   /* IXON */
    { 0x800, 0x800 },   /* IXANY */
    { 0x1000, 0x400 },   /* IXOFF */
    { 0x2000, 0x2000 },   /* IMAXBEL */
};
#define BM_IFLAG_N (sizeof bm_iflag / sizeof bm_iflag[0])
static const uint32_t bm_oflag[][2] = {
    { 0x1, 0x1 },   /* OPOST */
    { 0x4, 0x2 },   /* ONLCR */
    { 0x8, 0x10 },   /* OCRNL */
    { 0x10, 0x20 },   /* ONOCR */
    { 0x20, 0x40 },   /* ONLRET */
    { 0x40, 0x80 },   /* OFILL */
    { 0x80, 0x20000 },   /* OFDEL */
};
#define BM_OFLAG_N (sizeof bm_oflag / sizeof bm_oflag[0])
static const uint32_t bm_cflag[][2] = {
    { 0x40, 0x400 },   /* CSTOPB */
    { 0x80, 0x800 },   /* CREAD */
    { 0x100, 0x1000 },   /* PARENB */
    { 0x200, 0x2000 },   /* PARODD */
    { 0x400, 0x4000 },   /* HUPCL */
    { 0x800, 0x8000 },   /* CLOCAL */
};
#define BM_CFLAG_N (sizeof bm_cflag / sizeof bm_cflag[0])
static const uint32_t bm_lflag[][2] = {
    { 0x1, 0x80 },   /* ISIG */
    { 0x2, 0x100 },   /* ICANON */
    { 0x8, 0x8 },   /* ECHO */
    { 0x10, 0x2 },   /* ECHOE */
    { 0x20, 0x4 },   /* ECHOK */
    { 0x40, 0x10 },   /* ECHONL */
    { 0x200, 0x40 },   /* ECHOCTL */
    { 0x800, 0x1 },   /* ECHOKE */
    { 0x8000, 0x400 },   /* IEXTEN */
    { 0x80, 0x80000000 },   /* NOFLSH */
    { 0x100, 0x400000 },   /* TOSTOP */
    { 0x1000, 0x800000 },   /* FLUSHO */
    { 0x4000, 0x20000000 },   /* PENDIN */
    { 0x10000, 0x800 },   /* EXTPROC */
};
#define BM_LFLAG_N (sizeof bm_lflag / sizeof bm_lflag[0])

/* c_cc is a permutation: linux index -> darwin index (19 entries). */
static const signed char cc_map[19] = {
    8, 9, 3, 5, 0, 17, 16, -1, 12, 13, 10, 1, 6, 15, 4, 14, 2, -1, -1
};
static const char *const cc_names[19] __attribute__((unused)) = {
    "VINTR", "VQUIT", "VERASE", "VKILL", "VEOF", "VTIME", "VMIN", "?", "VSTART", "VSTOP", "VSUSP", "VEOL", "VREPRINT", "VDISCARD", "VWERASE", "VLNEXT", "VEOL2", "?", "?"
};

/* linux CBAUD index -> real rate (darwin constant is the rate itself) */
static const struct { uint32_t lx; speed_t dw; } baud_map[] = {
    { 0x0, 0 },   /* B0 */
    { 0x1, 50 },   /* B50 */
    { 0x2, 75 },   /* B75 */
    { 0x3, 110 },   /* B110 */
    { 0x4, 134 },   /* B134 */
    { 0x5, 150 },   /* B150 */
    { 0x6, 200 },   /* B200 */
    { 0x7, 300 },   /* B300 */
    { 0x8, 600 },   /* B600 */
    { 0x9, 1200 },   /* B1200 */
    { 0xa, 1800 },   /* B1800 */
    { 0xb, 2400 },   /* B2400 */
    { 0xc, 4800 },   /* B4800 */
    { 0xd, 9600 },   /* B9600 */
    { 0xe, 19200 },   /* B19200 */
    { 0xf, 38400 },   /* B38400 */
    { 0x1001, 57600 },   /* B57600 */
    { 0x1002, 115200 },   /* B115200 */
    { 0x1003, 230400 },   /* B230400 */
};
#define BAUDE_MASK 0x100fU


/* One field: set the darwin bits whose linux counterparts are present. */
static tcflag_t to_dw(uint32_t lx, const uint32_t (*bm)[2], size_t n)
{
    tcflag_t dw = 0;
    for (size_t i = 0; i < n; i++)
        if (lx & bm[i][0]) dw |= (tcflag_t)bm[i][1];
    return dw;
}

static uint32_t to_lx(uint32_t dw, const uint32_t (*bm)[2], size_t n)
{
    uint32_t lx = 0;
    for (size_t i = 0; i < n; i++)
        if (dw & bm[i][1]) lx |= bm[i][0];
    return lx;
}

/* CSIZE and the delay fields are multi-bit: same value, different position. */
static uint32_t field_mv(uint32_t v, uint32_t lmask, uint32_t dmask)
{
    if (!lmask || !dmask) return 0;
    uint32_t l = (v & lmask) / (lmask & (~lmask + 1));      /* value, 0..n */
    uint32_t d = (dmask & (~dmask + 1));                    /* lowest bit   */
    return l * d;
}

static uint32_t field_get(uint32_t v, uint32_t dmask)
{
    if (!dmask) return 0;
    return (v & dmask) / (dmask & (~dmask + 1));
}

static speed_t baud_to_dw(uint32_t cflag)
{
    uint32_t idx = cflag & BAUDE_MASK;
    for (unsigned i = 0; i < sizeof baud_map / sizeof baud_map[0]; i++)
        if (baud_map[i].lx == idx) return baud_map[i].dw;
    return 0;
}

static uint32_t baud_to_lx(speed_t rate)
{
    for (unsigned i = 0; i < sizeof baud_map / sizeof baud_map[0]; i++)
        if (baud_map[i].dw == rate) return baud_map[i].lx;
    return 0;
}

static void lx_to_dw_termios(const lx_termios *l, struct termios *d)
{
    memset(d, 0, sizeof *d);
    d->c_iflag = to_dw(l->iflag, bm_iflag, BM_IFLAG_N);
    d->c_oflag = to_dw(l->oflag, bm_oflag, BM_OFLAG_N);
    d->c_cflag = to_dw(l->cflag, bm_cflag, BM_CFLAG_N);
    d->c_lflag = to_dw(l->lflag, bm_lflag, BM_LFLAG_N);
    d->c_cflag |= field_mv(l->cflag, 0x30U, 0x300U);         /* CSIZE  */
    d->c_oflag |= field_mv(l->oflag, 0x100U, 0x300U);        /* NLDLY  */
    d->c_oflag |= field_mv(l->oflag, 0x600U, 0x3000U);       /* CRDLY  */
    d->c_oflag |= field_mv(l->oflag, 0x2000U, 0x8000U);      /* BSDLY  */
    d->c_oflag |= field_mv(l->oflag, 0x4000U, 0x10000U);     /* VTDLY  */
    switch (l->oflag & 0x1800U) {                            /* TABDLY */
    case 0x0800U: d->c_oflag |= 0x400U;   break;             /* TAB1   */
    case 0x1000U: d->c_oflag |= 0x800U;   break;             /* TAB2   */
    case 0x1800U: d->c_oflag |= 0x4U;     break;             /* TAB3   */
    }
    speed_t rate = baud_to_dw(l->cflag);
    d->c_ispeed = d->c_ospeed = rate;
    for (int i = 0; i < 19; i++) {
        signed char t = cc_map[i];
        if (t >= 0) d->c_cc[t] = l->cc[i];
    }
}

static void dw_to_lx_termios(const struct termios *d, lx_termios *l)
{
    memset(l, 0, sizeof *l);
    l->iflag = to_lx(d->c_iflag, bm_iflag, BM_IFLAG_N);
    l->oflag = to_lx(d->c_oflag, bm_oflag, BM_OFLAG_N);
    l->cflag = to_lx(d->c_cflag, bm_cflag, BM_CFLAG_N);
    l->lflag = to_lx(d->c_lflag, bm_lflag, BM_LFLAG_N);
    l->cflag |= field_mv(d->c_cflag, 0x300U, 0x30U);
    l->oflag |= field_mv(d->c_oflag, 0x300U, 0x100U);
    l->oflag |= field_mv(d->c_oflag, 0x3000U, 0x600U);
    l->oflag |= field_mv(d->c_oflag, 0x8000U, 0x2000U);
    l->oflag |= field_mv(d->c_oflag, 0x10000U, 0x4000U);
    if (d->c_oflag & 0x4U)    l->oflag |= 0x1800U;
    else if (d->c_oflag & 0x800U) l->oflag |= 0x1000U;
    else if (d->c_oflag & 0x400U) l->oflag |= 0x0800U;
    l->cflag |= baud_to_lx(d->c_ospeed ? d->c_ospeed : d->c_ispeed);
    for (int i = 0; i < 19; i++) {
        signed char t = cc_map[i];
        if (t >= 0) l->cc[i] = d->c_cc[t];
    }
}

/* ILX_TTY_DEBUG: why a job-control query/set failed.  bash's readline turns
   the EIO that a stale foreground process group leaves behind into EOF, so
   these two ioctls are the place the evidence lives. */
static void tty_dbg_pgrp(const char *what, int fd, int want, int err)
{
    static int dbg = -1;
    if (dbg < 0) dbg = getenv("ILX_TTY_DEBUG") ? 1 : 0;
    if (!dbg) return;
    sigset_t cur;
    sigemptyset(&cur);
    sigprocmask(SIG_SETMASK, NULL, &cur);
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sigaction(SIGTTOU, NULL, &sa);
    ilx_rt_puts("[tty] "); ilx_rt_puts(what);
    ilx_rt_puts(" fd="); ilx_rt_dec(fd);
    if (want >= 0) { ilx_rt_puts(" want="); ilx_rt_dec(want); }
    ilx_rt_puts(" pid="); ilx_rt_dec((long)getpid());
    ilx_rt_puts(" pgrp="); ilx_rt_dec((long)getpgrp());
    errno = 0;
    ilx_rt_puts(" fg="); ilx_rt_dec((long)tcgetpgrp(fd));
    ilx_rt_puts(" err="); ilx_rt_dec(err);
    ilx_rt_puts(" hostblk="); ilx_rt_dec(sigismember(&cur, SIGTTOU));
    ilx_rt_puts(" hdisp="); ilx_rt_dec(sa.sa_handler == SIG_IGN ? 1 : sa.sa_handler == SIG_DFL ? 0 : 2);
    ilx_rt_puts(" gblk="); ilx_rt_dec((long)((ilx_sig_mask_for_rsp(0) >> 21) & 1));
    ilx_rt_puts(" gdisp="); ilx_rt_dec((long)(ilx_sig_handler_for(22) == 1 ? 1 : ilx_sig_handler_for(22) == 0 ? 0 : 2));
    ilx_rt_puts("\n");
}

/* Returns the Linux result (0 or -errno), or -38 (ENOSYS) if this ioctl is not
   one we translate.  trap.c turns ENOSYS into ENOTTY, as before. */
long ilx_tty_ioctl(int fd, uint64_t req, uint64_t arg)
{
    struct termios d;
    if (getenv("ILX_TTYDBG")) fprintf(stderr, "[tty] ioctl fd=%d req=%#llx arg=%#llx\n", fd, (unsigned long long)req, (unsigned long long)arg);
    switch (req) {
    case LX_TCGETS:
        if (ioctl(fd, DW_TIOCGETA, &d) != 0) return -(long)errno;
        { lx_termios l; dw_to_lx_termios(&d, &l);
          memcpy((void *)(uintptr_t)arg, &l, sizeof l); }
        return 0;
    case LX_TCSETS: case LX_TCSETSW: case LX_TCSETSF: {
        lx_termios l;
        memcpy(&l, (const void *)(uintptr_t)arg, sizeof l);
        lx_to_dw_termios(&l, &d);
        unsigned long r = (req == LX_TCSETS) ? DW_TIOCSETA
                        : (req == LX_TCSETSW) ? DW_TIOCSETAW : DW_TIOCSETAF;
        return ioctl(fd, r, &d) != 0 ? -(long)errno : 0;
    }
    case LX_TIOCGWINSZ:
        return ioctl(fd, TIOCGWINSZ, (void *)(uintptr_t)arg) != 0 ? -(long)errno : 0;
    case LX_TIOCSWINSZ:
        return ioctl(fd, TIOCSWINSZ, (void *)(uintptr_t)arg) != 0 ? -(long)errno : 0;
    case LX_TIOCGPGRP: {
        int r = ioctl(fd, TIOCGPGRP, (void *)(uintptr_t)arg);
        int e = errno;
        if (r != 0) tty_dbg_pgrp("GPGRP", fd, -1, e);
        return r != 0 ? -(long)e : 0;
    }
    case LX_TIOCSPGRP: {
        int want = *(const int *)(uintptr_t)arg;
        int r = ioctl(fd, TIOCSPGRP, (void *)(uintptr_t)arg);
        int e = errno;
        if (r != 0) tty_dbg_pgrp("SPGRP", fd, want, e);
        return r != 0 ? -(long)e : 0;
    }
    case LX_FIONREAD:
        return ioctl(fd, FIONREAD, (void *)(uintptr_t)arg) != 0 ? -(long)errno : 0;
    case LX_TIOCNOTTY: return ioctl(fd, TIOCNOTTY, 0) != 0 ? -(long)errno : 0;
    case LX_TIOCSCTTY: return ioctl(fd, TIOCSCTTY, 0) != 0 ? -(long)errno : 0;
    case LX_TIOCEXCL:  return ioctl(fd, TIOCEXCL, 0) != 0 ? -(long)errno : 0;
    case LX_TIOCNXCL:  return ioctl(fd, TIOCNXCL, 0) != 0 ? -(long)errno : 0;
    /*
     * FIONBIO is how CPython's socket.setblocking(False) changes a descriptor
     * (asyncio's self-pipe does it during event-loop creation).  Linux's
     * request number means nothing to Darwin, which answered ENOTTY and made
     * `import asyncio` fail.  It is fcntl(F_SETFL) underneath.
     */
    case LX_FIONBIO: {
        int on = 0;
        memcpy(&on, (const void *)(uintptr_t)arg, sizeof on);
        int fl = fcntl(fd, F_GETFL);
        if (fl < 0) return -(long)errno;
        fl = on ? (fl | O_NONBLOCK) : (fl & ~O_NONBLOCK);
        return fcntl(fd, F_SETFL, fl) < 0 ? -(long)errno : 0;
    }
    case LX_FIOCLEX:   return fcntl(fd, F_SETFD, FD_CLOEXEC) < 0 ? -(long)errno : 0;
    case LX_FIONCLEX:  return fcntl(fd, F_SETFD, 0) < 0 ? -(long)errno : 0;
    case LX_TCFLSH: {
        int what = (int)arg;                    /* by value: 0 in, 1 out, 2 both */
        int f = what == 0 ? 1 /*FREAD*/ : what == 1 ? 2 /*FWRITE*/
              : what == 2 ? 3 : 0;
        if (!f) return -22;                     /* EINVAL */
        return ioctl(fd, DW_TIOCFLUSH, &f) != 0 ? -(long)errno : 0;
    }
    case LX_TIOCPKT: {
        int on = (int)arg ? 1 : 0;
        if (ioctl(fd, DW_TIOCPKT, &on) != 0) return -(long)errno;
        for (int i = 0; i < PKT_MAX; i++) {
            if (g_pkt[i].fd == fd || g_pkt[i].fd == 0) {
                g_pkt[i].fd = fd; g_pkt[i].on = on;
                break;
            }
        }
        return 0;
    }
    case LX_TIOCGPKT: {
        int on = 0;
        for (int i = 0; i < PKT_MAX; i++)
            if (g_pkt[i].fd == fd) { on = g_pkt[i].on; break; }
        *(int *)(uintptr_t)arg = on;
        return 0;
    }
    case LX_TIOCGPTN: {
        /* The guest wants the number; the kernel will only give the name. */
        char name[128];
        memset(name, 0, sizeof name);
        if (ioctl(fd, DW_TIOCPTYGNAME, name) != 0) {
            if (getenv("ILX_TTYDBG")) fprintf(stderr, "[tty] GPTN fd=%d failed errno=%d\n", fd, errno);
            return -(long)errno;
        }
        const char *digits = name + strlen(name);
        while (digits > name && digits[-1] >= '0' && digits[-1] <= '9') digits--;
        int n = atoi(digits);
        pty_remember(n, name);
        memcpy((void *)(uintptr_t)arg, &n, sizeof n);
        return 0;
    }
    case LX_TIOCSPTLCK: {               /* unlock: darwin has a dedicated ioctl */
        ioctl(fd, DW_TIOCPTYGRANT, 0);  /* grantpt is implicit on the way in */
        int r = ioctl(fd, DW_TIOCPTYUNLK, 0);
        if (r != 0) return -(long)errno;
        /*
         * Darwin's master does not answer the tty ioctls (TIOCSWINSZ, TCGETS)
         * until its slave has been opened once; Linux's answers right away.
         * apt, between unlockpt() and opening the slave itself, copies the
         * window size onto the master and sets its termios -- and got ENOTTY
         * for both.  Open and close the slave here; one close does not make
         * the slave a "death end", the master stays fully usable.
         */
        char name[128];
        memset(name, 0, sizeof name);
        if (ioctl(fd, DW_TIOCPTYGNAME, name) == 0) {
            int s = open(name, O_RDWR | O_NOCTTY);
            if (s >= 0) close(s);
        }
        return 0;
    }

    case LX_TIOCSTI: {           /* linux passes the byte by value, darwin a pointer */
        char c = (char)arg;
        return ioctl(fd, TIOCSTI, &c) != 0 ? -(long)errno : 0;
    }
    default:
#ifdef ILX_MOD_USB
        return ilx_usb_tty_ioctl(fd, req, arg);
#else
        return -38;              /* ENOSYS: not ours */
#endif
    }
}
