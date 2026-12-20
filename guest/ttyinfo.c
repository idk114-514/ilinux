/* What does the guest see of its terminal? */
#define _GNU_SOURCE
#include <stdio.h>
#include <unistd.h>
#include <termios.h>
#include <sys/ioctl.h>
#include <signal.h>
#include <errno.h>
#include <string.h>

int main(void)
{
    setvbuf(stdout, NULL, _IONBF, 0);
    printf("isatty(0)=%d isatty(1)=%d\n", isatty(0), isatty(1));
    struct termios t;
    if (tcgetattr(0, &t) == 0) {
        printf("termios: iflag=%#x oflag=%#x cflag=%#x lflag=%#x\n",
               t.c_iflag, t.c_oflag, t.c_cflag, t.c_lflag);
        printf("  ICANON=%d ECHO=%d ISIG=%d ICRNL=%d OPOST=%d ONLCR=%d CS8=%d\n",
               !!(t.c_lflag & ICANON), !!(t.c_lflag & ECHO), !!(t.c_lflag & ISIG),
               !!(t.c_iflag & ICRNL), !!(t.c_oflag & OPOST), !!(t.c_oflag & ONLCR),
               (t.c_cflag & CSIZE) == CS8);
        printf("  VINTR=%d VERASE=%d VEOF=%d VMIN=%d VTIME=%d\n",
               t.c_cc[VINTR], t.c_cc[VERASE], t.c_cc[VEOF], t.c_cc[VMIN], t.c_cc[VTIME]);
        /* round-trip: turn ECHO off and back on through TCSETS */
        struct termios t2 = t;
        t2.c_lflag &= ~(tcflag_t)ECHO;
        if (tcsetattr(0, TCSANOW, &t2) == 0) {
            struct termios t3;
            tcgetattr(0, &t3);
            printf("  ECHO off then read back: %d (want 0)\n", !!(t3.c_lflag & ECHO));
            tcsetattr(0, TCSANOW, &t);
        }
    } else printf("tcgetattr failed: %s\n", strerror(errno));
    struct winsize ws;
    if (ioctl(0, TIOCGWINSZ, &ws) == 0) printf("winsize: %d rows x %d cols\n", ws.ws_row, ws.ws_col);
    else printf("TIOCGWINSZ failed: %s\n", strerror(errno));
    printf("pgrp=%d sid=%d pid=%d tcgetpgrp(0)=%d\n", (int)getpgrp(), (int)getsid(0),
           (int)getpid(), (int)tcgetpgrp(0));
    return 0;
}
