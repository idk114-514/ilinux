/* UDP + the resolver: what does a guest see? */
#define _GNU_SOURCE
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <unistd.h>
#include <errno.h>
#include <netdb.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <poll.h>
#include <time.h>

static double now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec + t.tv_nsec/1e9; }

int main(void)
{
    setvbuf(stdout, NULL, _IONBF, 0);

    /* 1. a raw UDP DNS query to the nameserver in resolv.conf */
    FILE *f = fopen("/etc/resolv.conf", "r");
    char ns[64] = ""; char line[256];
    while (f && fgets(line, sizeof line, f))
        if (sscanf(line, "nameserver %63s", ns) == 1) break;
    if (f) fclose(f);
    printf("nameserver: '%s'\n", ns);
    if (*ns) {
        int s = socket(AF_INET, SOCK_DGRAM, 0);
        struct sockaddr_in to; memset(&to, 0, sizeof to);
        to.sin_family = AF_INET; to.sin_port = htons(53);
        inet_pton(AF_INET, ns, &to.sin_addr);
        /* a minimal A query for example.com */
        unsigned char q[] = { 0x12,0x34, 0x01,0x00, 0,1, 0,0, 0,0, 0,0,
                              7,'e','x','a','m','p','l','e', 3,'c','o','m', 0, 0,1, 0,1 };
        ssize_t n = sendto(s, q, sizeof q, 0, (struct sockaddr *)&to, sizeof to);
        printf("sendto(53) = %zd %s\n", n, n < 0 ? strerror(errno) : "");
        struct pollfd pf = { s, POLLIN, 0 };
        double t0 = now();
        int pr = poll(&pf, 1, 3000);
        printf("poll = %d after %.2fs revents=%#x %s\n", pr, now()-t0, pf.revents,
               pr < 0 ? strerror(errno) : "");
        if (pr > 0) {
            unsigned char buf[512];
            struct sockaddr_in from; socklen_t fl = sizeof from;
            ssize_t m = recvfrom(s, buf, sizeof buf, 0, (struct sockaddr *)&from, &fl);
            printf("recvfrom = %zd %s  family=%d port=%d answers=%d\n", m,
                   m < 0 ? strerror(errno) : "", from.sin_family, ntohs(from.sin_port),
                   m > 7 ? buf[6]*256 + buf[7] : -1);
        }
        close(s);
    }

    /* 2. getaddrinfo, which is what ping actually calls */
    double t0 = now();
    struct addrinfo hints, *res = NULL;
    memset(&hints, 0, sizeof hints);
    hints.ai_family = AF_INET; hints.ai_socktype = SOCK_STREAM;
    int r = getaddrinfo("www.baidu.com", "80", &hints, &res);
    printf("getaddrinfo = %d (%s) after %.2fs", r, r ? gai_strerror(r) : "ok", now()-t0);
    if (!r && res) {
        char ip[64] = "";
        inet_ntop(AF_INET, &((struct sockaddr_in *)res->ai_addr)->sin_addr, ip, sizeof ip);
        printf("  -> %s family=%d", ip, res->ai_addr->sa_family);
    }
    printf("\n");
    if (res) freeaddrinfo(res);

    /* 3. and the /etc/hosts path */
    struct addrinfo *h = NULL;
    r = getaddrinfo("localhost", NULL, NULL, &h);
    printf("getaddrinfo(localhost) = %d%s\n", r, r ? "" : " ok");
    if (h) freeaddrinfo(h);
    return 0;
}
