/* A pty from the guest's point of view: posix_openpt, grantpt, unlockpt,
   ptsname, then a real conversation through the pair. */
#define _GNU_SOURCE
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <unistd.h>
#include <errno.h>
#include <fcntl.h>
#include <termios.h>
#include <sys/ioctl.h>

static int failures;
static void check(const char *what, int ok, const char *extra)
{
    printf("%-44s %s%s%s\n", what, ok ? "PASS" : "FAIL",
           (!ok && extra && *extra) ? "  " : "", (!ok && extra) ? extra : "");
    if (!ok) failures++;
}

int main(void)
{
    setvbuf(stdout, NULL, _IONBF, 0);
    int m = posix_openpt(O_RDWR | O_NOCTTY);
    check("posix_openpt", m >= 0, strerror(errno));
    if (m < 0) return 1;
    check("grantpt", grantpt(m) == 0, strerror(errno));
    check("unlockpt", unlockpt(m) == 0, strerror(errno));
    char *name = ptsname(m);
    check("ptsname", name != NULL && strncmp(name, "/dev/", 5) == 0, name ? name : "(null)");
    printf("  slave is %s\n", name ? name : "?");

    int s = open(name, O_RDWR | O_NOCTTY);
    check("open the slave", s >= 0, s < 0 ? strerror(errno) : "");
    if (s >= 0) {
        /* the master sees what the slave writes, and the pair carries a
           termios round trip (which is what a subshell under a pty needs) */
        const char *msg = "through-the-pty\n";
        ssize_t w = write(s, msg, strlen(msg));
        check("write to the slave", w == (ssize_t)strlen(msg), strerror(errno));
        char buf[64];
        memset(buf, 0, sizeof buf);
        ssize_t r = read(m, buf, sizeof buf - 1);
        check("read it from the master", r > 0 && strstr(buf, "through-the-pty") != NULL,
              r > 0 ? buf : strerror(errno));

        struct termios t;
        check("tcgetattr on the slave", tcgetattr(s, &t) == 0, strerror(errno));
        struct winsize ws;
        check("TIOCGWINSZ on the slave", ioctl(s, TIOCGWINSZ, &ws) == 0, strerror(errno));
        printf("  slave winsize %dx%d\n", ws.ws_row, ws.ws_col);
        close(s);
    }
    close(m);
    printf("pty: %d failure(s)\n", failures);
    return failures;
}
