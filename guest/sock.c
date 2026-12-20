/*
 * sock.c - the socket layer, tested against real servers on the Mac:
 *   - TCP to 127.0.0.1:2222 (the ssh daemon) and read its banner
 *   - AF_UNIX to the X server's socket, speaking the real X11 connection setup
 */
#define _GNU_SOURCE
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <unistd.h>
#include <errno.h>
#include <netdb.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <arpa/inet.h>
#include <fcntl.h>
#include <poll.h>

static int failures;

static void check(const char *what, int ok, const char *extra)
{
    printf("%-46s %s%s%s\n", what, ok ? "PASS" : "FAIL",
           extra && *extra ? "  " : "", extra ? extra : "");
    if (!ok) failures++;
}

int main(void)
{
    setvbuf(stdout, NULL, _IONBF, 0);

    /* ---- 1. socket() basics ---- */
    int s = socket(AF_INET, SOCK_STREAM, 0);
    check("socket(AF_INET, SOCK_STREAM)", s >= 0, s < 0 ? strerror(errno) : "");
    if (s >= 0) {
        int one = 1, got = 0; socklen_t gl = sizeof got;
        { int rr = setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
          check("setsockopt(SO_REUSEADDR)", rr == 0, rr ? strerror(errno) : ""); }
        { int rr = getsockopt(s, SOL_SOCKET, SO_TYPE, &got, &gl);
          char b[64]; snprintf(b, sizeof b, "got=%d want=%d%s%s", got, SOCK_STREAM,
                               rr ? " errno=" : "", rr ? strerror(errno) : "");
          check("getsockopt(SO_TYPE) round-trip", rr == 0 && got == SOCK_STREAM, b); }
        check("setsockopt(TCP_NODELAY)", setsockopt(s, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one) == 0, "");
        struct sockaddr_in a; socklen_t al = sizeof a;
        check("getsockname on an unbound socket", getsockname(s, (struct sockaddr *)&a, &al) == 0 && al == sizeof a, "");
        { char b[64]; snprintf(b, sizeof b, "family=%d (AF_INET=%d) len=%u port=%u",
                               a.sin_family, AF_INET, (unsigned)al, (unsigned)ntohs(a.sin_port));
          check("  family comes back as AF_INET", a.sin_family == AF_INET, b); }
        close(s);
    }

    /* ---- 2. TCP to a real server (sshd on 2222) ---- */
    s = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in sa;
    memset(&sa, 0, sizeof sa);
    sa.sin_family = AF_INET;
    sa.sin_port = htons(2222);
    sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    int r = connect(s, (struct sockaddr *)&sa, sizeof sa);
    check("connect(127.0.0.1:2222)", r == 0, r < 0 ? strerror(errno) : "");
    if (r == 0) {
        char banner[128];
        ssize_t n = recv(s, banner, sizeof banner - 1, 0);
        if (n > 0) banner[n] = 0;
        check("recv() got the ssh banner", n > 0 && strncmp(banner, "SSH-", 4) == 0, n > 0 ? banner : "");
        struct sockaddr_in peer; socklen_t pl = sizeof peer;
        check("getpeername() gives the server address",
              getpeername(s, (struct sockaddr *)&peer, &pl) == 0 &&
              ntohs(peer.sin_port) == 2222, "");
        check("send() works", send(s, "x", 1, MSG_NOSIGNAL) == 1, "");
    }
    close(s);

    /* ---- 3. AF_UNIX: the X server, with a real X11 setup request ---- */
    s = socket(AF_UNIX, SOCK_STREAM, 0);
    check("socket(AF_UNIX, SOCK_STREAM)", s >= 0, s < 0 ? strerror(errno) : "");
    if (s >= 0) {
        struct sockaddr_un un;
        memset(&un, 0, sizeof un);
        un.sun_family = AF_UNIX;
        strcpy(un.sun_path, "/tmp/.X11-unix/X0");
        r = connect(s, (struct sockaddr *)&un, sizeof un);
        check("connect(/tmp/.X11-unix/X0)", r == 0, r < 0 ? strerror(errno) : "");
        if (r == 0) {
            unsigned char req[12];
            memset(req, 0, sizeof req);
            req[0] = 'l';                 /* little endian */
            req[2] = 11; req[3] = 0;      /* protocol 11.0 */
            /* no auth data: an empty setup is legal, the server may refuse */
            if (write(s, req, 12) == 12) {
                unsigned char rep[8];
                ssize_t n = read(s, rep, sizeof rep);
                check("X server answered the setup", n == 8, "");
                if (n == 8) {
                    if (rep[0] == 1) {
                        unsigned char setup[512];
                        ssize_t m = read(s, setup, sizeof setup);
                        char vendor[128] = "";
                        if (m >= 40) {
                            int vlen = setup[16] | (setup[17] << 8);
                            if (vlen > 0 && vlen < 120 && 40 + vlen <= m) {
                                memcpy(vendor, setup + 40, (size_t)vlen);
                                vendor[vlen] = 0;
                            }
                        }
                        check("X setup accepted", 1, vendor);
                    } else {
                        char reason[128] = "";
                        int rl = rep[1];
                        if (rl > 0) { ssize_t m = read(s, reason, sizeof reason - 1);
                                      if (m > 0) reason[m] = 0; }
                        /* refused for lack of auth, but the socket worked */
                        check("X server answered (auth refused, as expected)",
                              1, reason);
                    }
                }
            }
        }
        close(s);
    }

    /* ---- 4. non-blocking + poll on a socket ---- */
    int p[2];
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, p) == 0) {
        check("socketpair(AF_UNIX)", 1, "");
        struct pollfd pf = { p[0], POLLIN, 0 };
        check("poll() on an empty socketpair times out",
              poll(&pf, 1, 50) == 0, "");
        write(p[1], "hi", 2);
        pf.revents = 0;
        check("poll() sees the data", poll(&pf, 1, 50) == 1 && (pf.revents & POLLIN), "");
        char buf[8]; ssize_t n = read(p[0], buf, sizeof buf);
        check("read() got it", n == 2 && !memcmp(buf, "hi", 2), "");
        close(p[0]); close(p[1]);
    } else check("socketpair(AF_UNIX)", 0, strerror(errno));

    /* ---- 5. the errors a network program branches on ---- */
    int bad = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in dead;
    memset(&dead, 0, sizeof dead);
    dead.sin_family = AF_INET;
    dead.sin_port = htons(1);                     /* nothing listens on 1 */
    dead.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    errno = 0;
    r = connect(bad, (struct sockaddr *)&dead, sizeof dead);
    check("connect() to a dead port fails", r < 0, strerror(errno));
    check("  and the errno is Linux's ECONNREFUSED",
          r < 0 && errno == ECONNREFUSED, "");
    close(bad);

    printf("sockets: %d failure(s)\n", failures);
    return failures;
}
