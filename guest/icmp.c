/* Unprivileged ICMP: SOCK_DGRAM + IPPROTO_ICMP, the way macOS's own ping does
   it (busybox's ping asks for SOCK_RAW, which needs root here). */
#define _GNU_SOURCE
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <poll.h>

static unsigned short csum(const void *p, int n)
{
    const unsigned short *w = p; unsigned long s = 0;
    for (; n > 1; n -= 2) s += *w++;
    if (n) s += *(const unsigned char *)w;
    while (s >> 16) s = (s & 0xffff) + (s >> 16);
    return (unsigned short)~s;
}

int main(int argc, char **argv)
{
    setvbuf(stdout, NULL, _IONBF, 0);
    const char *dst = argc > 1 ? argv[1] : "127.0.0.1";
    int s = socket(AF_INET, SOCK_DGRAM, IPPROTO_ICMP);
    if (s < 0) { printf("socket(DGRAM, ICMP): %s\n", strerror(errno)); return 1; }
    printf("socket(AF_INET, SOCK_DGRAM, IPPROTO_ICMP) = %d\n", s);

    struct sockaddr_in to; memset(&to, 0, sizeof to);
    to.sin_family = AF_INET; to.sin_port = 0;
    inet_pton(AF_INET, dst, &to.sin_addr);

    unsigned char pkt[64];
    memset(pkt, 0, sizeof pkt);
    pkt[0] = 8;                       /* echo request */
    pkt[4] = 0x12; pkt[5] = 0x34;     /* id */
    pkt[6] = 0;    pkt[7] = 1;        /* seq  */
    for (int i = 12; i < 48; i++) pkt[i] = (unsigned char)i;
    unsigned short c = csum(pkt, 56);
    pkt[2] = (unsigned char)(c & 0xff); pkt[3] = (unsigned char)(c >> 8);

    ssize_t n = sendto(s, pkt, 56, 0, (struct sockaddr *)&to, sizeof to);
    printf("sendto = %zd %s\n", n, n < 0 ? strerror(errno) : "");
    if (n < 0) return 1;

    struct pollfd pf = { s, POLLIN, 0 };
    int pr = poll(&pf, 1, 3000);
    printf("poll = %d revents=%#x\n", pr, pf.revents);
    if (pr > 0) {
        unsigned char buf[256];
        struct sockaddr_in from; socklen_t fl = sizeof from;
        ssize_t m = recvfrom(s, buf, sizeof buf, 0, (struct sockaddr *)&from, &fl);
        if (m < 0) { printf("recvfrom: %s\n", strerror(errno)); return 1; }
        char ip[32]; inet_ntop(AF_INET, &from.sin_addr, ip, sizeof ip);
        printf("reply: %zd bytes from %s, type=%d (0 = echo reply)\n", m, ip, buf[0]);
        printf("ICMP WORKS: %s\n", buf[0] == 0 ? "yes" : "no");
    }
    close(s);
    return 0;
}
