/*
 * ttyraw - what does the terminal actually deliver, and when?
 *
 * Put the tty in raw mode, then print every read with the gap since the
 * previous one.  A direction key is three bytes (ESC O A); if they arrive in
 * one read the terminal and the line discipline are behaving, and if they
 * arrive separately with a gap, a program that times its escape sequences (vim,
 * less, every line editor) will treat the ESC as a key of its own.
 */
#define _GNU_SOURCE
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <unistd.h>
#include <errno.h>
#include <termios.h>
#include <sys/time.h>
#include <sys/select.h>

static double now(void) { struct timeval tv; gettimeofday(&tv, NULL); return tv.tv_sec + tv.tv_usec/1e6; }

int main(void)
{
    setvbuf(stdout, NULL, _IONBF, 0);
    if (!isatty(0)) { printf("stdin is not a terminal (%d)\n", isatty(0)); return 1; }

    struct termios t, save;
    if (tcgetattr(0, &save) != 0) { perror("tcgetattr"); return 1; }
    t = save;
    cfmakeraw(&t);
    if (tcsetattr(0, TCSANOW, &t) != 0) { perror("tcsetattr"); return 1; }

    /* what the flags actually became */
    struct termios back;
    tcgetattr(0, &back);
    printf("raw: ICANON=%d ECHO=%d ISIG=%d VMIN=%d VTIME=%d\r\n",
           !!(back.c_lflag & ICANON), !!(back.c_lflag & ECHO), !!(back.c_lflag & ISIG),
           back.c_cc[VMIN], back.c_cc[VTIME]);
    printf("press keys for 8 seconds (arrows, then q)\r\n");

    double t0 = now(), last = t0;
    while (now() - t0 < 8.0) {
        fd_set r; FD_ZERO(&r); FD_SET(0, &r);
        struct timeval tv = { 0, 100000 };
        if (select(1, &r, NULL, NULL, &tv) <= 0) continue;
        unsigned char buf[64];
        ssize_t n = read(0, buf, sizeof buf);
        if (n <= 0) continue;
        double t = now();
        printf("read %2zd bytes, gap %6.1f ms:", n, (t - last) * 1000.0);
        for (ssize_t i = 0; i < n; i++) printf(" %02x", buf[i]);
        printf("   (");
        for (ssize_t i = 0; i < n; i++) printf("%c", (buf[i] >= 32 && buf[i] < 127) ? buf[i] : '.');
        printf(")\r\n");
        last = t;
        if (memchr(buf, 'q', (size_t)n)) break;
    }
    tcsetattr(0, TCSANOW, &save);
    printf("done\r\n");
    return 0;
}
