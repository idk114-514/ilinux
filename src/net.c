/*
 * net.c - sockets.
 *
 * Same idea as tty.c: the constants are generated from a probe compiled on each
 * system, because almost nothing agrees.  socket() itself is a one-word change
 * (AF_INET6 is 10 on Linux, 30 here), but the option levels are not even the
 * same width (SOL_SOCKET is 1 vs 0xffff), errno values differ for half the
 * network errors (EAGAIN is 11 vs 35, EINPROGRESS 115 vs 36, ECONNREFUSED 111
 * vs 61), MSG_* flags shuffle (DONTWAIT 64 vs 128, WAITALL 256 vs 64), and the
 * sockaddr/msghdr layouts are only accidentally similar:
 *
 *      sockaddr_in     identical (16 bytes) -- passthrough
 *      sockaddr_in6    same layout, family 10 vs 30      (28 bytes)
 *      sockaddr_un     Linux {u16 family; char path[108]}  110 bytes
 *                      Darwin {u8 len; u8 family; char path[104]}  106 bytes
 *      msghdr          Linux 56 bytes, iovlen/controllen 8 wide
 *                      Darwin 48, those 4 wide, flags at 44 not 48
 *      cmsghdr         Linux {size_t len; int level; int type}  16
 *                      Darwin {socklen_t len; int level; int type}  12
 *
 * The errno table is small on purpose: 74 of the 122 values agree.  It is
 * applied at the trap boundary (see ilx_trap), so every syscall gets it, not
 * just these.
 */
#include "ilx.h"

#include <sys/socket.h>
#include <sys/uio.h>
#include <sys/stat.h>
#include <poll.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/un.h>
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <fcntl.h>
#include <unistd.h>

/* darwin syscall numbers (sys/syscall.h) */
#define DW_socket      97
#define DW_connect     98
#define DW_accept      30
#define DW_bind       104
#define DW_listen     106
#define DW_sendto     133
#define DW_recvfrom    29
#define DW_sendmsg     28
#define DW_recvmsg     27
#define DW_getsockname 32
#define DW_getpeername 31
#define DW_setsockopt 105
#define DW_getsockopt 118
#define DW_shutdown   134
#define DW_socketpair 135

/* linux names for the same things */
#define LX_SOL_SOCKET   1
#define DW_SOL_SOCKET   0xffff
#define LX_SOCK_NONBLOCK 0x800
#define LX_SOCK_CLOEXEC 0x80000
#define LX_MSG_NOSIGNAL 0x4000
#define DW_SO_NOSIGPIPE 0x1022
#define DW_SO_LINGER_SEC 0x1080      /* NOT 0x0080: that one counts ticks */
#define LX_TCP_KEEPIDLE 4
#define DW_TCP_KEEPALIVE 0x10
#define LX_SO_LINGER 13

/* errno: only the values that actually differ (74 of them agree). */
static const struct { int dw, lx; } errno_map[] = {
    { 11, 35 },   /* EDEADLK */
    { 35, 11 },   /* EAGAIN */
    { 36, 115 },   /* EINPROGRESS */
    { 37, 114 },   /* EALREADY */
    { 38, 88 },   /* ENOTSOCK */
    { 39, 89 },   /* EDESTADDRREQ */
    { 40, 90 },   /* EMSGSIZE */
    { 41, 91 },   /* EPROTOTYPE */
    { 42, 92 },   /* ENOPROTOOPT */
    { 43, 93 },   /* EPROTONOSUPPORT */
    { 44, 94 },   /* ESOCKTNOSUPPORT */
    { 45, 95 },   /* ENOTSUP (Linux aliases ENOTSUP == EOPNOTSUPP == 95) */
    { 46, 96 },   /* EPFNOSUPPORT */
    { 47, 97 },   /* EAFNOSUPPORT */
    { 48, 98 },   /* EADDRINUSE */
    { 49, 99 },   /* EADDRNOTAVAIL */
    { 50, 100 },   /* ENETDOWN */
    { 51, 101 },   /* ENETUNREACH */
    { 52, 102 },   /* ENETRESET */
    { 53, 103 },   /* ECONNABORTED */
    { 54, 104 },   /* ECONNRESET */
    { 55, 105 },   /* ENOBUFS */
    { 56, 106 },   /* EISCONN */
    { 57, 107 },   /* ENOTCONN */
    { 58, 108 },   /* ESHUTDOWN */
    { 59, 109 },   /* ETOOMANYREFS */
    { 60, 110 },   /* ETIMEDOUT */
    { 61, 111 },   /* ECONNREFUSED */
    { 62, 40 },   /* ELOOP */
    { 63, 36 },   /* ENAMETOOLONG */
    { 64, 112 },   /* EHOSTDOWN */
    { 65, 113 },   /* EHOSTUNREACH */
    { 66, 39 },   /* ENOTEMPTY */
    { 68, 87 },   /* EUSERS */
    { 69, 122 },   /* EDQUOT */
    { 70, 116 },   /* ESTALE */
    { 71, 66 },   /* EREMOTE */
    { 77, 37 },   /* ENOLCK */
    { 78, 38 },   /* ENOSYS */
    { 84, 75 },   /* EOVERFLOW */
    { 89, 125 },   /* ECANCELED */
    { 90, 43 },   /* EIDRM */
    { 91, 42 },   /* ENOMSG */
    { 92, 84 },   /* EILSEQ */
    { 93, 61 },   /* ENOATTR -> ENODATA */
    { 94, 74 },   /* EBADMSG */
    { 95, 72 },   /* EMULTIHOP */
    { 96, 61 },   /* ENODATA */
    { 97, 67 },   /* ENOLINK */
    { 98, 63 },   /* ENOSR */
    { 99, 60 },   /* ENOSTR */
    { 100, 71 },   /* EPROTO */
    { 101, 62 },   /* ETIME */
    { 102, 95 },   /* EOPNOTSUPP */
    { 104, 131 },  /* ENOTRECOVERABLE */
    { 105, 130 },  /* EOWNERDEAD */
};
typedef struct { int lx, dw; } net_map_pair;
static const net_map_pair so_map[] = {
    { 30, 2 },   /* SO_ACCEPTCONN */
    { 6, 32 },   /* SO_BROADCAST */
    { 5, 16 },   /* SO_DONTROUTE */
    { 4, 4103 },   /* SO_ERROR */
    { 9, 8 },   /* SO_KEEPALIVE */
    { 10, 256 },   /* SO_OOBINLINE */
    { 8, 4098 },   /* SO_RCVBUF */
    { 18, 4100 },   /* SO_RCVLOWAT */
    { 20, 4102 },   /* SO_RCVTIMEO */
    { 2, 4 },   /* SO_REUSEADDR */
    { 15, 512 },   /* SO_REUSEPORT */
    { 7, 4097 },   /* SO_SNDBUF */
    { 19, 4099 },   /* SO_SNDLOWAT */
    { 21, 4101 },   /* SO_SNDTIMEO */
    { 3, 4104 },   /* SO_TYPE */
};
static const net_map_pair ip_map[] = {
    { 35, 12 },   /* IP_ADD_MEMBERSHIP */
    { 36, 13 },   /* IP_DROP_MEMBERSHIP */
    { 3, 2 },   /* IP_HDRINCL */
    { 32, 9 },   /* IP_MULTICAST_IF */
    { 34, 11 },   /* IP_MULTICAST_LOOP */
    { 33, 10 },   /* IP_MULTICAST_TTL */
    { 4, 1 },   /* IP_OPTIONS */
    { 1, 3 },   /* IP_TOS */
    { 2, 4 },   /* IP_TTL */
};
static const net_map_pair ipv6_map[] = {
    { 18, 10 },   /* IPV6_MULTICAST_HOPS */
    { 17, 9 },   /* IPV6_MULTICAST_IF */
    { 19, 11 },   /* IPV6_MULTICAST_LOOP */
    { 16, 4 },   /* IPV6_UNICAST_HOPS */
    { 26, 27 },   /* IPV6_V6ONLY */
};
static const struct { int lx, dw; } msg_map[] = {
    { 8, 32 },   /* MSG_CTRUNC */
    { 64, 128 },   /* MSG_DONTWAIT */
    { 128, 8 },   /* MSG_EOR */
    { 32, 16 },   /* MSG_TRUNC */
    { 256, 64 },   /* MSG_WAITALL */
};
/* AF/PF_INET6 is 10 on Linux and 30 on Darwin; the other families we
   support (UNIX 1, INET 2) are the same number. */
#define LX_AF_INET6 10
#define DW_AF_INET6 30

/* ------------------------------------------------------------ errno ---- */

int ilx_errno_dw_to_lx(int e)
{
    for (unsigned i = 0; i < sizeof errno_map / sizeof errno_map[0]; i++)
        if (errno_map[i].dw == e) return errno_map[i].lx;
    return e;
}

int ilx_errno_lx_to_dw(int e)
{
    for (unsigned i = 0; i < sizeof errno_map / sizeof errno_map[0]; i++)
        if (errno_map[i].lx == e) return errno_map[i].dw;
    return e;
}

/* ----------------------------------------------------------- options ---- */

static int level_to_dw(int lx) { return lx == LX_SOL_SOCKET ? DW_SOL_SOCKET : lx; }
static int level_to_lx(int dw) { return dw == DW_SOL_SOCKET ? LX_SOL_SOCKET : dw; }

static int opt_to_dw(int lxlevel, int lxopt)
{
    const net_map_pair *t = NULL; size_t n = 0;
    if (lxlevel == LX_SOL_SOCKET) {
        if (lxopt == LX_SO_LINGER) return DW_SO_LINGER_SEC;
        t = so_map; n = sizeof so_map / sizeof so_map[0];
    }
    else if (lxlevel == 0 /*IPPROTO_IP*/)  { t = ip_map;   n = sizeof ip_map / sizeof ip_map[0]; }
    else if (lxlevel == 41 /*IPV6*/)  { t = ipv6_map; n = sizeof ipv6_map / sizeof ipv6_map[0]; }
    else if (lxlevel == 6 /*TCP*/) {
        if (lxopt == LX_TCP_KEEPIDLE) return DW_TCP_KEEPALIVE;
        return lxopt;                      /* TCP_NODELAY and MAXSEG agree */
    }
    for (size_t i = 0; i < n; i++) if (t[i].lx == lxopt) return t[i].dw;
    return lxopt;
}

static int opt_to_lx(int lxlevel, int dwopt)
{
    const net_map_pair *t = NULL; size_t n = 0;
    if (lxlevel == LX_SOL_SOCKET) {
        if (dwopt == DW_SO_LINGER_SEC) return LX_SO_LINGER;
        for (size_t i = 0; i < sizeof so_map / sizeof so_map[0]; i++)
            if (so_map[i].dw == dwopt) return so_map[i].lx;
        return dwopt;
    }
    if (lxlevel == 0)       { t = ip_map;   n = sizeof ip_map / sizeof ip_map[0]; }
    else if (lxlevel == 41) { t = ipv6_map; n = sizeof ipv6_map / sizeof ipv6_map[0]; }
    else if (lxlevel == 6) { if (dwopt == DW_TCP_KEEPALIVE) return LX_TCP_KEEPIDLE; return dwopt; }
    for (size_t i = 0; i < n; i++) if (t[i].dw == dwopt) return t[i].lx;
    return dwopt;
}

/* setsockopt's *value* is occasionally a struct that also differs. */
static int opt_value_to_dw(int lxlevel, int lxopt, const void *lx, unsigned lxlen,
                           void *dw, unsigned *dwlen)
{
    if (lxlevel == LX_SOL_SOCKET && (lxopt == 20 || lxopt == 21)) {   /* RCVTIMEO/SNDTIMEO */
        const int64_t *t = (const int64_t *)lx;
        struct timeval tv;
        tv.tv_sec = (time_t)t[0]; tv.tv_usec = (suseconds_t)t[1];
        memcpy(dw, &tv, sizeof tv); *dwlen = sizeof tv;
        return 0;
    }
    if (lxlen > *dwlen) lxlen = *dwlen;
    memcpy(dw, lx, lxlen); *dwlen = lxlen;
    return 0;
}

static void opt_value_to_lx(int lxlevel, int lxopt, const void *dw, unsigned dwlen,
                            void *lx, unsigned *lxlen)
{
    if (lxlevel == LX_SOL_SOCKET && (lxopt == 20 || lxopt == 21)) {
        const struct timeval *tv = (const struct timeval *)dw;
        int64_t *t = (int64_t *)lx;
        t[0] = tv->tv_sec; t[1] = tv->tv_usec; *lxlen = 16;
        return;
    }
    if (dwlen > *lxlen) dwlen = *lxlen;
    memcpy(lx, dw, dwlen); *lxlen = dwlen;
}

/* --------------------------------------------------------- addresses ---- */

/*
 * Address translation.  The family is not in the same place: Linux starts the
 * struct with a 16-bit family, Darwin with a 1-byte length followed by a 1-byte
 * family.  Everything from offset 2 on is identical, which is why
 * connect() to a v4 address "worked" while getsockname() reported a family of
 * 528 (0x0210 = Darwin's len 16 and family 2, read as one 16-bit field).
 *
 *      linux    {u16 family;  payload...}          family 2 = AF_INET
 *      darwin   {u8 len; u8 family; payload...}    family 2 = AF_INET
 *
 * AF_INET6 additionally changes *value* (10 on Linux, 30 here).  AF_UNIX has a
 * different struct length (110 vs 106, sun_path 108 vs 104).
 */
struct lx_sun { uint16_t family; char path[108]; };
struct dw_sun { uint8_t len; uint8_t family; char path[104]; };

#define LX_AF_UNIX 1
#define DW_AF_UNIX 1
#define LX_AF_INET 2
#define DW_AF_INET 2

/* The abstract-socket helpers are defined after the address translation but
   used by it. */
static int abs_name_of(const void *sa, int len, char *name, int *nlen, uint64_t *hash);
static int abs_shadow_for(const char *name, int nlen, char *out, size_t n);
static int abs_decode_path(const char *path, char *name, int *nlen);

int ilx_net_sa_to_dw(const void *lxp, int lxlen, void *dwp, int *dwlen)
{
    if (!lxp || lxlen < 2) { *dwlen = 0; return 0; }
    uint16_t lxfam;
    memcpy(&lxfam, lxp, 2);
    unsigned char *dw = (unsigned char *)dwp;

    if (lxfam == LX_AF_UNIX) {
        if (lxlen > (int)sizeof(struct lx_sun)) lxlen = sizeof(struct lx_sun);
        const struct lx_sun *l = (const struct lx_sun *)lxp;
        struct dw_sun d;
        memset(&d, 0, sizeof d);
        int pathlen = lxlen - 2;
        if (pathlen > (int)sizeof d.path) pathlen = sizeof d.path;
        if (pathlen < 0) pathlen = 0;
        /* Abstract names have no Darwin equivalent; give them a shadow path. */
        char nm[108]; int nl = 0;
        if (abs_name_of(lxp, lxlen, nm, &nl, NULL) && nl > 0) {
            char sp[300];
            if (abs_shadow_for(nm, nl, sp, sizeof sp) != 0) return -1;
            size_t sl = strlen(sp);
            if (sl >= sizeof d.path) return -1;
            d.family = DW_AF_UNIX;
            memcpy(d.path, sp, sl + 1);
            d.len = (uint8_t)(2 + sl + 1);
            memcpy(dwp, &d, sizeof d);
            *dwlen = d.len;
            return 0;
        }
        /* A pathname belongs to the guest's filesystem: /tmp/x is <root>/tmp/x,
           not the Mac's /tmp.  Without this, sockets leaked into the host's
           /tmp and chmod/stat on the path looked somewhere else. */
        if (pathlen > 0 && l->path[0] != '\0') {
            char gp[108], host[2048];
            int gl = pathlen; if (gl > 107) gl = 107;
            memcpy(gp, l->path, (size_t)gl);
            gp[gl] = 0;
            if (ilx_fs_path(gp, host, sizeof host) == 0) {
                size_t hl = strlen(host);
                if (hl >= sizeof d.path) return -1;   /* over Darwin's 104 */
                d.family = DW_AF_UNIX;
                memcpy(d.path, host, hl + 1);
                d.len = (uint8_t)(2 + hl + 1);
                memcpy(dwp, &d, sizeof d);
                *dwlen = d.len;
                return 0;
            }
        }
        d.family = DW_AF_UNIX;
        memcpy(d.path, l->path, (size_t)pathlen);
        d.len = (uint8_t)(2 + pathlen);
        memcpy(dwp, &d, sizeof d);
        *dwlen = d.len;
        return 0;
    }

    if (lxlen > 128) lxlen = 128;
    if (lxlen < 2) lxlen = 2;
    memset(dw, 0, (size_t)lxlen);
    memcpy(dw + 2, (const char *)lxp + 2, (size_t)(lxlen - 2));
    dw[0] = (unsigned char)lxlen;                       /* sa_len */
    dw[1] = (unsigned char)(lxfam == LX_AF_INET6 ? DW_AF_INET6 : lxfam);
    *dwlen = lxlen;
    return 0;
}

int ilx_net_sa_to_lx(const void *dwp, int dwlen, void *lxp, int *lxlen)
{
    if (!dwp || dwlen < 2) { *lxlen = 0; return 0; }
    const unsigned char *d = (const unsigned char *)dwp;
    unsigned char fam = d[1];

    if (fam == DW_AF_UNIX) {
        const struct dw_sun *dd = (const struct dw_sun *)dwp;
        /* sa_len is reliable for a unix address; using the caller's buffer
           length here reported an unnamed peer as a block of stack bytes. */
        int pathlen = dd->len >= 2 ? dd->len - 2 : 0;
        if (pathlen > 104) pathlen = 104;
        if (pathlen < 0) pathlen = 0;
        /* An unbound peer comes back as a zeroed path; Linux reports addrlen 2
           (an empty address), and reporting the zeros made Python print 14 NUL
           bytes. */
        if (pathlen > 0) {
            int z = 1;
            for (int i = 0; i < pathlen; i++) if (dd->path[i]) { z = 0; break; }
            if (z) pathlen = 0;
        }
        char p[105];
        p[0] = 0;
        if (pathlen > 0) {
            memcpy(p, dd->path, (size_t)pathlen);
            p[pathlen] = 0;
            /* A shadow path is an abstract name in the guest's view. */
            char nm[108]; int nl = 0;
            if (abs_decode_path(p, nm, &nl)) {
                int need = 2 + 1 + nl;
                if (need > *lxlen) { *lxlen = need; return -1; }
                struct lx_sun l;
                memset(&l, 0, sizeof l);
                l.family = LX_AF_UNIX;
                l.path[0] = '\0';
                memcpy(l.path + 1, nm, (size_t)nl);
                memcpy(lxp, &l, (size_t)need);
                *lxlen = need;
                return 0;
            }
        }
        /* A pathname lives in the guest's filesystem: strip the root, or the
           guest would see <root>/tmp/... after binding /tmp/... */
        char gp[110];
        if (pathlen > 0) ilx_fs_guest_path(p, gp, sizeof gp);
        else gp[0] = 0;
        int gl = (int)strlen(gp);
        int n = 2 + gl;
        if (n > *lxlen) { *lxlen = n; return -1; }
        struct lx_sun l;
        memset(&l, 0, sizeof l);
        l.family = LX_AF_UNIX;
        memcpy(l.path, gp, (size_t)gl);
        memcpy(lxp, &l, (size_t)n);
        *lxlen = n;
        return 0;
    }

    int n = dwlen > 128 ? 128 : dwlen;
    if (n < 2) n = 2;
    if (n > *lxlen) { *lxlen = n; return -1; }
    memset(lxp, 0, (size_t)n);
    uint16_t lxfam = (fam == DW_AF_INET6) ? LX_AF_INET6 : fam;
    memcpy(lxp, &lxfam, 2);
    memcpy((char *)lxp + 2, d + 2, (size_t)(n - 2));
    *lxlen = n;
    return 0;
}

/* ------------------------------------------------ abstract AF_UNIX ---- */
/*
 * Linux has an "abstract" AF_UNIX namespace: sun_path[0] == '\0' and the name
 * is the remaining bytes, with no filesystem entry.  dbus and Wayland use it,
 * and Darwin has nothing like it.  Map each name to a shadow pathname socket
 * under /tmp, shared by every guest process:
 *
 *     /tmp/.ilx-abs-<uid>/<16 hex of FNV-1a64(name bytes)>
 *     /tmp/.ilx-abs-<uid>/<hash>.info     -> "<pid> <hex name>\n"
 *
 * The hash keeps the path inside Darwin's 104-byte sun_path (the name itself
 * can be 107 bytes, so it cannot be encoded there).  The info file carries
 * the exact name for getpeername/accept, and the owner's pid so a name left
 * behind by a dead process can be reclaimed, the way an abstract name
 * disappears with its last socket.
 */
#define LX_SO_PASSCRED     16
#define LX_SO_PEERCRED     17
#define LX_SCM_CREDENTIALS 2
#define DW_SOL_LOCAL       0
#define DW_LOCAL_PEERPID   0x002

struct lx_ucred { int32_t pid; uint32_t uid, gid; };

static uint64_t abs_hash(const char *p, int len)
{
    uint64_t h = 1469598103934665603ULL;
    for (int i = 0; i < len; i++) { h ^= (unsigned char)p[i]; h *= 1099511628211ULL; }
    return h;
}

static int hexv(int c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    return -1;
}

static int abs_dir(char *out, size_t n)
{
    static char cached[256];
    if (!cached[0]) {
        snprintf(cached, sizeof cached, "/tmp/.ilx-abs-%u", (unsigned)getuid());
        if (mkdir(cached, 0700) != 0 && errno != EEXIST) cached[0] = 0;
    }
    if (!cached[0] || strlen(cached) + 1 > n) return -1;
    strcpy(out, cached);
    return 0;
}

static int abs_shadow_for(const char *name, int nlen, char *out, size_t n)
{
    char dir[256];
    if (abs_dir(dir, sizeof dir) != 0) return -1;
    if (snprintf(out, n, "%s/%016llx", dir,
                 (unsigned long long)abs_hash(name, nlen)) >= (int)n) return -1;
    return 0;
}

/* Read "<pid> <hex name>" next to a shadow socket. */
static int abs_read_info(const char *shadow, long *pid, char *name, int *nlen)
{
    char ip[320];
    if (snprintf(ip, sizeof ip, "%s.info", shadow) >= (int)sizeof ip) return -1;
    int fd = open(ip, O_RDONLY);
    if (fd < 0) return -1;
    char buf[280];
    ssize_t r = read(fd, buf, sizeof buf - 1);
    close(fd);
    if (r <= 0) return -1;
    buf[r] = 0;
    char *sp = strchr(buf, ' ');
    if (!sp) return -1;
    *pid = strtol(buf, NULL, 10);
    const char *h = sp + 1;
    size_t hl = strlen(h);
    while (hl && h[hl - 1] == '\n') hl--;
    if (!hl || (hl & 1) || hl > 214) return -1;
    int n = (int)(hl / 2);
    for (int i = 0; i < n; i++) {
        int a = hexv(h[2 * i]), b = hexv(h[2 * i + 1]);
        if (a < 0 || b < 0) return -1;
        name[i] = (char)((a << 4) | b);
    }
    *nlen = n;
    return 0;
}

static void abs_write_info(const char *shadow, const char *name, int nlen)
{
    char ip[320];
    if (snprintf(ip, sizeof ip, "%s.info", shadow) >= (int)sizeof ip) return;
    char buf[280];
    int p = snprintf(buf, sizeof buf, "%ld ", (long)getpid());
    static const char hx[] = "0123456789abcdef";
    for (int i = 0; i < nlen && p + 2 < (int)sizeof buf; i++) {
        buf[p++] = hx[(unsigned char)name[i] >> 4];
        buf[p++] = hx[(unsigned char)name[i] & 15];
    }
    buf[p++] = '\n';
    int fd = open(ip, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (fd >= 0) { ssize_t w = write(fd, buf, (size_t)p); (void)w; close(fd); }
}

/* 0 = free (stale file removed), -1 = a live process owns it. */
static int abs_clear_stale(const char *shadow)
{
    struct stat st;
    if (lstat(shadow, &st) != 0) return 0;
    long pid = 0; char nm[108]; int nl = 0;
    if (abs_read_info(shadow, &pid, nm, &nl) == 0 && pid > 0) {
        if (kill((pid_t)pid, 0) == 0 || errno == EPERM) return -1;
    }
    unlink(shadow);
    char ip[320];
    if (snprintf(ip, sizeof ip, "%s.info", shadow) < (int)sizeof ip) unlink(ip);
    return 0;
}

/* Is this Linux sockaddr an abstract AF_UNIX address?  Copy its exact name. */
static int abs_name_of(const void *sa, int len, char *name, int *nlen, uint64_t *hash)
{
    if (!sa || len < 2) return 0;
    uint16_t fam; memcpy(&fam, sa, 2);
    if (fam != LX_AF_UNIX) return 0;
    const struct lx_sun *l = (const struct lx_sun *)sa;
    int pathlen = len - 2;
    if (pathlen < 1 || pathlen > (int)sizeof l->path) pathlen = sizeof l->path;
    if (l->path[0] != '\0') return 0;
    int n = pathlen - 1;
    if (n > 107) n = 107;
    memcpy(name, l->path + 1, (size_t)n);
    *nlen = n;
    if (hash) *hash = abs_hash(name, n);
    return 1;
}

/* Is this Darwin path one of our shadow sockets?  Decode the guest name. */
static int abs_decode_path(const char *path, char *name, int *nlen)
{
    char dir[256];
    if (abs_dir(dir, sizeof dir) != 0) return 0;
    size_t dl = strlen(dir);
    if (strncmp(path, dir, dl) != 0 || path[dl] != '/') return 0;
    const char *h = path + dl + 1;
    if (strlen(h) != 16) return 0;
    for (int i = 0; i < 16; i++) if (hexv(h[i]) < 0) return 0;
    long pid;
    return abs_read_info(path, &pid, name, nlen) == 0;
}

#define ABS_MAX 32
static struct { int fd; int nlen; char name[108]; } g_abs[ABS_MAX];
static int g_pc[ABS_MAX];                      /* SO_PASSCRED: fd + 1 */

static void abs_register(int fd, const char *name, int nlen)
{
    int slot = -1;
    for (int i = 0; i < ABS_MAX; i++) {
        if (g_abs[i].fd == fd + 1) { slot = i; break; }
        if (g_abs[i].fd == 0 && slot < 0) slot = i;
    }
    if (slot < 0) return;
    g_abs[slot].fd = fd + 1;
    g_abs[slot].nlen = nlen > 107 ? 107 : nlen;
    memcpy(g_abs[slot].name, name, (size_t)g_abs[slot].nlen);
}
static int abs_lookup(int fd, char *name, int *nlen)
{
    for (int i = 0; i < ABS_MAX; i++)
        if (g_abs[i].fd == fd + 1) {
            *nlen = g_abs[i].nlen;
            memcpy(name, g_abs[i].name, (size_t)g_abs[i].nlen);
            return 1;
        }
    return 0;
}
static void abs_forget(int fd)
{
    for (int i = 0; i < ABS_MAX; i++) if (g_abs[i].fd == fd + 1) g_abs[i].fd = 0;
}
static int abs_other_holder(int fd, const char *name, int nlen)
{
    for (int i = 0; i < ABS_MAX; i++)
        if (g_abs[i].fd && g_abs[i].fd != fd + 1 &&
            g_abs[i].nlen == nlen && memcmp(g_abs[i].name, name, (size_t)nlen) == 0)
            return 1;
    return 0;
}
static int  pc_get(int fd)
{
    for (int i = 0; i < ABS_MAX; i++) if (g_pc[i] == fd + 1) return 1;
    return 0;
}
static void pc_forget(int fd)
{
    for (int i = 0; i < ABS_MAX; i++) if (g_pc[i] == fd + 1) g_pc[i] = 0;
}
static void pc_set(int fd, int on)
{
    if (!on) { pc_forget(fd); return; }
    for (int i = 0; i < ABS_MAX; i++)
        if (g_pc[i] == fd + 1) return;
    for (int i = 0; i < ABS_MAX; i++)
        if (g_pc[i] == 0) { g_pc[i] = fd + 1; return; }
}

/* ------------------------------------------------------------ msg ---- */

/* Linux msghdr is 56 bytes; Darwin's is 48 with 4-byte iovlen/controllen and
   msg_flags at 44.  The iovec array itself is identical. */
struct lx_msghdr {
    void *name; unsigned namelen; unsigned pad; struct iovec *iov; uint64_t iovlen;
    void *control; uint64_t controllen; int flags;
};
struct dw_msghdr {
    void *name; unsigned namelen; struct iovec *iov; unsigned iovlen;
    void *control; unsigned controllen; int flags;
};

/* cmsghdr: linux {size_t len; int level; int type} (16, 8-aligned),
   darwin {socklen_t len; int level; int type} (12, 4-aligned). */
#define LX_CMSG_ALIGN(n) (((n) + 7) & ~7UL)
#define DW_CMSG_ALIGN(n) (((n) + 3) & ~3UL)

static unsigned cmsg_lx_to_dw(const unsigned char *lx, unsigned lxlen,
                              unsigned char *dw, unsigned dwcap)
{
    unsigned in = 0, out = 0;
    while (in + 16 <= lxlen) {
        uint64_t len; int level, type;
        memcpy(&len, lx + in, 8);
        memcpy(&level, lx + in + 8, 4);
        memcpy(&type, lx + in + 12, 4);
        if (len < 16 || in + len > lxlen) break;
        unsigned dlen = (unsigned)len - 4;                 /* 16-byte header -> 12 */
        unsigned need = DW_CMSG_ALIGN(dlen);
        if (out + need > dwcap) break;
        if (level == LX_SOL_SOCKET && type == 1) {         /* SCM_RIGHTS: fds */
            /* header only; the data is a bare array of descriptors */
        } else {
            /* No translation for the rest (SCM_CREDENTIALS differs); dropping it
               is better than handing Darwin a structure it will misread. */
            in += LX_CMSG_ALIGN((unsigned)len);
            continue;
        }
        unsigned dwhdr = 12;                                /* darwin cmsghdr */
        memcpy(dw + out, &dwhdr, 4);
        memcpy(dw + out + 4, &level, 4);
        memcpy(dw + out + 8, &type, 4);
        memcpy(dw + out + 12, lx + in + 16, (size_t)dlen - 12);
        out += need;
        in += LX_CMSG_ALIGN((unsigned)len);
    }
    return out;
}

static unsigned cmsg_dw_to_lx(const unsigned char *dw, unsigned dwlen,
                              unsigned char *lx, unsigned lxcap)
{
    unsigned in = 0, out = 0;
    while (in + 12 <= dwlen) {
        unsigned len; int level, type;
        memcpy(&len, dw + in, 4);
        memcpy(&level, dw + in + 4, 4);
        memcpy(&type, dw + in + 8, 4);
        if (len < 12 || in + len > dwlen) break;
        unsigned llen = len + 4;
        unsigned need = LX_CMSG_ALIGN(llen);
        if (out + need > lxcap) break;
        uint64_t l64 = llen;
        memcpy(lx + out, &l64, 8);
        memcpy(lx + out + 8, &level, 4);
        memcpy(lx + out + 12, &type, 4);
        memcpy(lx + out + 16, dw + in + 12, len - 12);
        out += need;
        in += DW_CMSG_ALIGN(len);
    }
    return out;
}

/* --------------------------------------------------------- the calls ---- */

static long sock(int dwfd, int err) { (void)dwfd; return err ? -(long)errno : 0; }

/*
 * Unprivileged ICMP ("ping sockets"): a Linux program opens
 * socket(AF_INET, SOCK_DGRAM, IPPROTO_ICMP) and expects to receive just the
 * ICMP message.  Darwin delivers the IP header as well, so the ICMP type is not
 * where the program looks and its parser sees 0x45 ('E') instead of an echo
 * reply.  Remembering which descriptors are ICMP datagram sockets lets
 * recvfrom strip the header, which is what makes a ping that does not need root
 * work.
 */
#define ICMP_TRACK 64
static int icmp_fds[ICMP_TRACK];

static void icmp_track(int fd) { for (int i = 0; i < ICMP_TRACK; i++) if (!icmp_fds[i]) { icmp_fds[i] = fd + 1; return; } }
static int  icmp_tracked(int fd)
{
    for (int i = 0; i < ICMP_TRACK; i++) if (icmp_fds[i] == fd + 1) return 1;
    return 0;
}

/* Drop the IP header Darwin prepends: 20-60 bytes for v4 (IHL), 40 for v6. */
static long strip_ip_header(int fd, void *buf, long n)
{
    if (n < 1 || !icmp_tracked(fd)) return n;
    unsigned char *b = (unsigned char *)buf;
    int ver = b[0] >> 4;
    long hdr = 0;
    if (ver == 4) hdr = (long)(b[0] & 0x0f) * 4;
    else if (ver == 6) hdr = 40;
    if (hdr <= 0 || hdr >= n) return n;
    memmove(buf, b + hdr, (size_t)(n - hdr));
    return n - hdr;
}

/* Descriptor bookkeeping for the abstract-socket registry and SO_PASSCRED.
   Closed fds must not keep a shadow name alive (Linux drops an abstract name
   with its last socket), and a dup must inherit the identity. */
void ilx_net_dup(int oldfd, int newfd)
{
    char an[108]; int anl;
    if (abs_lookup(oldfd, an, &anl)) abs_register(newfd, an, anl);
    if (pc_get(oldfd)) pc_set(newfd, 1);
}

void ilx_net_closed(int fd)
{
    char an[108]; int anl;
    if (abs_lookup(fd, an, &anl)) {
        if (!abs_other_holder(fd, an, anl)) {
            char shadow[300];
            if (abs_shadow_for(an, anl, shadow, sizeof shadow) == 0) {
                unlink(shadow);
                char ip[320];
                if (snprintf(ip, sizeof ip, "%s.info", shadow) < (int)sizeof ip) unlink(ip);
            }
        }
        abs_forget(fd);
    }
    pc_forget(fd);
    for (int i = 0; i < ICMP_TRACK; i++) if (icmp_fds[i] == fd + 1) icmp_fds[i] = 0;
}

long ilx_net_socket(int domain, int type, int proto)
{
    int flags = 0;
    if (type & LX_SOCK_NONBLOCK) { flags |= O_NONBLOCK; type &= ~LX_SOCK_NONBLOCK; }
    if (type & LX_SOCK_CLOEXEC)  { flags |= O_CLOEXEC;  type &= ~LX_SOCK_CLOEXEC; }
    int dwdomain = (domain == LX_AF_INET6) ? DW_AF_INET6 : domain;
    long fd = ilx_raw3(ILX_CLASS_UNIX | DW_socket, dwdomain, type, proto);
    if (fd < 0) return fd;
    if (flags & O_NONBLOCK) fcntl((int)fd, F_SETFL, fcntl((int)fd, F_GETFL, 0) | O_NONBLOCK);
    if (flags & O_CLOEXEC)  fcntl((int)fd, F_SETFD, FD_CLOEXEC);
    if (type == 2 /*SOCK_DGRAM*/ && (proto == 1 /*ICMP*/ || proto == 58 /*ICMPV6*/))
        icmp_track((int)fd);
    return fd;
}

long ilx_net_socketpair(int domain, int type, int proto, int *sv)
{
    int dwdomain = (domain == LX_AF_INET6) ? DW_AF_INET6 : domain;
    long r = ilx_raw4(ILX_CLASS_UNIX | DW_socketpair, dwdomain, type & 0xf, proto, (long)(uintptr_t)sv);
    return r < 0 ? r : 0;
}

long ilx_net_bind(int fd, const void *sa, int len)
{
    char name[108]; int nlen = 0;
    int abstract = abs_name_of(sa, len, name, &nlen, NULL);
    char shadow[300];
    if (abstract && nlen > 0) {
        if (abs_shadow_for(name, nlen, shadow, sizeof shadow) != 0) return -ILX_EINVAL;
        /* A dead owner's shadow file is reclaimable; a live one is EADDRINUSE. */
        if (abs_clear_stale(shadow) != 0) return -(long)EADDRINUSE;
    }
    char dw[128]; int dwlen = (int)sizeof dw;
    if (len > 0 && ilx_net_sa_to_dw(sa, len, dw, &dwlen) != 0) return -ILX_EINVAL;
    long r = ilx_raw3(ILX_CLASS_UNIX | DW_bind, fd, (long)(uintptr_t)dw, dwlen);
    if (r < 0) return r;
    if (abstract && nlen > 0) {
        abs_register(fd, name, nlen);
        abs_write_info(shadow, name, nlen);
    }
    return 0;
}

long ilx_net_listen(int fd, int backlog)
{
    long r = ilx_raw3(ILX_CLASS_UNIX | DW_listen, fd, backlog, 0);
    return r < 0 ? r : 0;
}

long ilx_net_connect(int fd, const void *sa, int len)
{
    char name[108]; int nlen = 0;
    int abstract = abs_name_of(sa, len, name, &nlen, NULL);
    char dw[128]; int dwlen = (int)sizeof dw;
    if (len > 0 && ilx_net_sa_to_dw(sa, len, dw, &dwlen) != 0) return -ILX_EINVAL;
    long r = ilx_raw3(ILX_CLASS_UNIX | DW_connect, fd, (long)(uintptr_t)dw, dwlen);
    /* Linux answers ECONNREFUSED for an abstract name nobody listens on; the
       shadow file is simply absent, which Darwin calls ENOENT. */
    if (r < 0 && abstract && errno == ENOENT) return -(long)ECONNREFUSED;
    return r < 0 ? r : 0;
}

long ilx_net_accept(int fd, void *sa, int *lenp, int flags)
{
    char dw[128];
    int dwlen = (int)sizeof dw;
    long nfd = ilx_raw3(ILX_CLASS_UNIX | DW_accept, fd, (long)(uintptr_t)dw,
                        lenp ? (long)(uintptr_t)&dwlen : 0);
    if (nfd < 0) return nfd;
    {   /* The accepted socket has the listener's local (abstract) name. */
        char an[108]; int anl;
        if (abs_lookup((int)fd, an, &anl)) abs_register((int)nfd, an, anl);
        if (pc_get((int)fd)) pc_set((int)nfd, 1);
    }
    if (sa && lenp) {
        int cap = *lenp, got = dwlen;
        if (ilx_net_sa_to_lx(dw, dwlen, sa, &got) != 0) {   /* buffer too small */
            close((int)nfd);
            *lenp = got;
            return -ILX_EINVAL;
        }
        *lenp = got;
        (void)cap;
    }
    if (flags & LX_SOCK_NONBLOCK) fcntl((int)nfd, F_SETFL, fcntl((int)nfd, F_GETFL, 0) | O_NONBLOCK);
    if (flags & LX_SOCK_CLOEXEC)  fcntl((int)nfd, F_SETFD, FD_CLOEXEC);
    return nfd;
}

long ilx_net_getname(int fd, void *sa, int *lenp, int peer)
{
    /* A bound abstract socket must report the name the guest bound, not the
       shadow pathname underneath. */
    if (!peer) {
        char an[108]; int anl;
        if (abs_lookup(fd, an, &anl)) {
            if (!sa || !lenp) return 0;
            int need = 2 + 1 + anl;
            if (*lenp < need) { *lenp = need; return -ILX_EINVAL; }
            struct lx_sun l;
            memset(&l, 0, sizeof l);
            l.family = LX_AF_UNIX;
            l.path[0] = '\0';
            memcpy(l.path + 1, an, (size_t)anl);
            memcpy(sa, &l, (size_t)need);
            *lenp = need;
            return 0;
        }
    }
    char dw[128];
    int dwlen = (int)sizeof dw;
    long r = ilx_raw3(ILX_CLASS_UNIX | (peer ? DW_getpeername : DW_getsockname),
                      fd, (long)(uintptr_t)dw, (long)(uintptr_t)&dwlen);
    if (r < 0) return r;
    if (!sa || !lenp) return 0;
    int got = dwlen;
    if (ilx_net_sa_to_lx(dw, dwlen, sa, &got) != 0) { *lenp = got; return -ILX_EINVAL; }
    *lenp = got;
    return 0;
}

long ilx_net_shutdown(int fd, int how)
{
    long r = ilx_raw3(ILX_CLASS_UNIX | DW_shutdown, fd, how, 0);
    return r < 0 ? r : 0;
}

long ilx_net_setsockopt(int fd, int level, int opt, const void *val, unsigned len)
{
    if (level == LX_SOL_SOCKET && opt == LX_SO_PASSCRED) {
        int on = 0;
        if (val && len >= 4) memcpy(&on, val, 4);
        pc_set(fd, on != 0);
        return 0;
    }
    int dwlevel = level_to_dw(level);
    int dwopt = opt_to_dw(level, opt);
    char buf[256];
    unsigned dwlen = (unsigned)sizeof buf;
    if (val) opt_value_to_dw(level, opt, val, len, buf, &dwlen);
    long r = ilx_raw(ILX_CLASS_UNIX | DW_setsockopt, fd, dwlevel, dwopt,
                     val ? (long)(uintptr_t)buf : 0, dwlen, 0);
    return r < 0 ? r : 0;
}

long ilx_net_getsockopt(int fd, int level, int opt, void *val, unsigned *lenp)
{
    if (level == LX_SOL_SOCKET && opt == LX_SO_PEERCRED) {
        if (!val || !lenp) return -ILX_EINVAL;
        if (*lenp < sizeof(struct lx_ucred)) return -ILX_EINVAL;
        int pid = 0;
        socklen_t pl = sizeof pid;
        if (getsockopt(fd, DW_SOL_LOCAL, DW_LOCAL_PEERPID, &pid, &pl) != 0)
            return -(long)errno;
        uint32_t id[6];
        ilx_id_get(id);                  /* the guest's fake identity: uid 0 */
        struct lx_ucred uc = { pid, id[0], id[3] };
        memcpy(val, &uc, sizeof uc);
        *lenp = sizeof uc;
        return 0;
    }
    int dwlevel = level_to_dw(level);
    int dwopt = opt_to_dw(level, opt);
    char buf[256];
    unsigned dwlen = (unsigned)sizeof buf;
    if (!val || !lenp) return -ILX_EINVAL;
    long r = ilx_raw(ILX_CLASS_UNIX | DW_getsockopt, fd, dwlevel, dwopt,
                     (long)(uintptr_t)buf, (long)(uintptr_t)&dwlen, 0);
    if (r < 0) return r;
    unsigned got = *lenp;
    opt_value_to_lx(level, opt, buf, dwlen, val, &got);
    *lenp = got;
    return 0;
}

/* MSG_NOSIGNAL has no Darwin flag; the socket option is the equivalent. */
static void no_sigpipe(int fd) { int one = 1;
    ilx_raw(ILX_CLASS_UNIX | DW_setsockopt, fd, DW_SOL_SOCKET, DW_SO_NOSIGPIPE,
            (long)(uintptr_t)&one, sizeof one, 0); }

static int msg_to_dw(int lxflags, int fd)
{
    int dw = lxflags & ~(LX_MSG_NOSIGNAL);
    if (lxflags & LX_MSG_NOSIGNAL) no_sigpipe(fd);
    for (unsigned i = 0; i < sizeof msg_map / sizeof msg_map[0]; i++)
        if (dw & msg_map[i].lx) { dw &= ~msg_map[i].lx; dw |= msg_map[i].dw; }
    return dw;
}

static int msg_to_lx(int dwflags)
{
    int lx = dwflags;
    for (unsigned i = 0; i < sizeof msg_map / sizeof msg_map[0]; i++)
        if (lx & msg_map[i].dw) { lx &= ~msg_map[i].dw; lx |= msg_map[i].lx; }
    return lx;
}

long ilx_net_sendto(int fd, const void *buf, size_t len, int flags,
                    const void *sa, int salen)
{
    char dw[128]; int dwlen = 0;
    if (sa && salen > 0 && ilx_net_sa_to_dw(sa, salen, dw, &dwlen) != 0) return -ILX_EINVAL;
    long r = ilx_raw(ILX_CLASS_UNIX | DW_sendto, fd, (long)(uintptr_t)buf, (long)len,
                     msg_to_dw(flags, fd), sa ? (long)(uintptr_t)dw : 0, dwlen);
    return r;
}

long ilx_net_recvfrom(int fd, void *buf, size_t len, int flags, void *sa, int *salen)
{
    /* dwlen is an in/out parameter on both systems: it must carry the buffer's
       capacity *in*.  Starting it at 0 made Darwin fill the address with
       nothing and report a nonsense length -- a guest's DNS reply came back as
       383 bytes from family 0 port 0, and the resolver then retried forever. */
    char dw[128]; int dwlen = (int)sizeof dw;
    long r = ilx_raw(ILX_CLASS_UNIX | DW_recvfrom, fd, (long)(uintptr_t)buf, (long)len,
                     msg_to_dw(flags, fd),
                     sa ? (long)(uintptr_t)dw : 0, sa ? (long)(uintptr_t)&dwlen : 0);
    if (r < 0) return r;
    r = strip_ip_header(fd, buf, r);
    if (sa && salen) {
        int got = *salen;
        if (ilx_net_sa_to_lx(dw, dwlen, sa, &got) != 0) { *salen = got; return -ILX_EINVAL; }
        *salen = got;
    }
    return r;
}

long ilx_net_sendmsg(int fd, const void *lxp, int flags)
{
    const struct lx_msghdr *l = (const struct lx_msghdr *)lxp;
    struct dw_msghdr d;
    char sa[128]; int salen = 0;
    char cbuf[1024]; unsigned clen = 0;

    memset(&d, 0, sizeof d);
    d.iov = l->iov;
    d.iovlen = (unsigned)l->iovlen;
    if (l->name && l->namelen) {
        if (ilx_net_sa_to_dw(l->name, (int)l->namelen, sa, &salen) != 0) return -ILX_EINVAL;
        d.name = sa; d.namelen = (unsigned)salen;
    }
    if (l->control && l->controllen) {
        clen = cmsg_lx_to_dw((const unsigned char *)l->control, (unsigned)l->controllen,
                             (unsigned char *)cbuf, (unsigned)sizeof cbuf);
        d.control = cbuf; d.controllen = clen;
    }
    d.flags = msg_to_dw(l->flags | flags, fd);
    long r = ilx_raw3(ILX_CLASS_UNIX | DW_sendmsg, fd, (long)(uintptr_t)&d,
                      d.flags & 0x4000 /*MSG_EOR-like*/ ? 0 : 0);
    return r;
}

/* SO_PASSCRED: every received message carries the sender's credentials as
   SCM_CREDENTIALS.  dbus-daemon reads exactly this (with MSG_PEEK) to
   authenticate clients, so a unix socket without it fails EXTERNAL auth. */
static unsigned recvmsg_creds(int fd, unsigned char *ctl, unsigned cap, unsigned off)
{
    unsigned need = LX_CMSG_ALIGN(16 + sizeof(struct lx_ucred));   /* 32 */
    if (off + need > cap) return off;
    int pid = 0;
    socklen_t pl = sizeof pid;
    if (getsockopt(fd, DW_SOL_LOCAL, DW_LOCAL_PEERPID, &pid, &pl) != 0) return off;
    uint32_t id[6];
    ilx_id_get(id);
    struct lx_ucred uc = { pid, id[0], id[3] };
    uint64_t len = 16 + sizeof uc;
    int level = LX_SOL_SOCKET, type = LX_SCM_CREDENTIALS;
    memcpy(ctl + off, &len, 8);
    memcpy(ctl + off + 8, &level, 4);
    memcpy(ctl + off + 12, &type, 4);
    memcpy(ctl + off + 16, &uc, sizeof uc);
    memset(ctl + off + 16 + sizeof uc, 0, need - 16 - sizeof uc);
    return off + need;
}

long ilx_net_recvmsg(int fd, void *lxp, int flags)
{
    struct lx_msghdr *l = (struct lx_msghdr *)lxp;
    struct dw_msghdr d;
    char sa[128];
    char cbuf[1024];

    memset(&d, 0, sizeof d);
    d.iov = l->iov;
    d.iovlen = (unsigned)l->iovlen;
    if (l->name && l->namelen) { d.name = sa; d.namelen = (unsigned)sizeof sa; }
    if (l->control && l->controllen) {
        d.control = cbuf;
        d.controllen = (unsigned)((l->controllen < sizeof cbuf) ? l->controllen : sizeof cbuf);
    }
    long r = ilx_raw3(ILX_CLASS_UNIX | DW_recvmsg, fd, (long)(uintptr_t)&d,
                      msg_to_dw(l->flags | flags, fd));
    if (r < 0) return r;
    l->flags = msg_to_lx(d.flags);
    if (d.name && l->name) {
        int got = (int)l->namelen;
        if (ilx_net_sa_to_lx(d.name, (int)d.namelen, l->name, &got) == 0) l->namelen = (unsigned)got;
    }
    if (d.control && l->control) {
        unsigned cap = (unsigned)l->controllen;
        unsigned got = cmsg_dw_to_lx((const unsigned char *)d.control, d.controllen,
                                     (unsigned char *)l->control, cap);
        if (pc_get(fd)) {
            unsigned no = recvmsg_creds(fd, (unsigned char *)l->control, cap, got);
            if (no == got && got + 32 > cap) l->flags |= 8 /* MSG_CTRUNC */;
            got = no;
        }
        l->controllen = got;
    } else if (!d.control) {
        l->controllen = 0;
    }
    return r;
}

/* ------------------------------------------------------------------------
 * sendmmsg / recvmmsg: Darwin has neither, but both are just a loop over
 * sendmsg/recvmsg.  glibc's resolver uses them (that is what "bad address" from
 * busybox ping was: ENOSYS from 307).
 *
 * Linux's mmsghdr is {struct msghdr msg_hdr; unsigned msg_len;} with msg_hdr 56
 * bytes, so the stride is 64; we never build one, only read the guest's.
 * ---------------------------------------------------------------------- */
struct lx_mmsghdr { unsigned char hdr[56]; unsigned msg_len; unsigned pad; };

long ilx_net_sendmmsg(int fd, void *vec, unsigned vlen, int flags)
{
    unsigned done = 0;
    for (unsigned i = 0; i < vlen; i++) {
        struct lx_mmsghdr *m = (struct lx_mmsghdr *)((unsigned char *)vec + (size_t)i * 64);
        long r = ilx_net_sendmsg(fd, m->hdr, flags);
        if (r < 0) return done ? (long)done : r;
        m->msg_len = (unsigned)r;
        done++;
    }
    return (long)done;
}

long ilx_net_recvmmsg(int fd, void *vec, unsigned vlen, int flags, const int64_t *timeout)
{
    unsigned done = 0;
    for (unsigned i = 0; i < vlen; i++) {
        struct lx_mmsghdr *m = (struct lx_mmsghdr *)((unsigned char *)vec + (size_t)i * 64);
        if (i > 0) {                       /* only the first one may block */
            struct pollfd pf = { fd, POLLIN, 0 };
            if (ilx_event_poll(&pf, 1, 0) <= 0) break;
        } else if (timeout) {              /* honour recvmmsg's timeout */
            int ms = -1;
            if (timeout[0] || timeout[1]) {
                long long v = (long long)timeout[0] * 1000 + (timeout[1] + 999999) / 1000000;
                ms = v > 0x7fffffff ? 0x7fffffff : (int)v;
            }
            struct pollfd pf = { fd, POLLIN, 0 };
            long pr = ilx_event_poll(&pf, 1, ms);
            if (pr < 0) return pr;
            if (pr == 0) return done ? (long)done : -11 /* EAGAIN, in darwin's numbering */
                                       ;
        }
        long r = ilx_net_recvmsg(fd, m->hdr, flags);
        if (r < 0) return done ? (long)done : r;
        m->msg_len = (unsigned)r;
        done++;
    }
    return (long)done;
}
