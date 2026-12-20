/*
 * inotify: watch a file, change it, and see the event.
 *
 * Both halves matter and both are checked: the descriptor has to become readable
 * through poll() (that is how every event loop uses inotify), and read() has to
 * hand back Linux's struct inotify_event.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <poll.h>
#include <sys/inotify.h>

static const char *path = "/tmp/ilx-inotify-test";

static void touch(const char *what)
{
    int f = open(path, O_CREAT | O_WRONLY | O_APPEND, 0644);
    if (f < 0) { perror("open"); exit(1); }
    if (write(f, what, strlen(what)) < 0) { perror("write"); exit(1); }
    close(f);
}

int main(void)
{
    unlink(path);
    touch("start\n");

    int fd = inotify_init1(0);                 /* blocking: reads must wait */
    if (fd < 0) { perror("inotify_init1"); return 1; }
    int wd = inotify_add_watch(fd, path, IN_MODIFY | IN_ATTRIB);
    if (wd < 0) { perror("inotify_add_watch"); return 1; }
    printf("watch descriptor %d\n", wd);

    /* poll must say "readable" only after the change */
    struct pollfd p = { fd, POLLIN, 0 };
    if (poll(&p, 1, 200) != 0) { printf("poll fired before the change\n"); return 1; }

    touch("more\n");

    int r = poll(&p, 1, 2000);
    printf("poll after the change: n=%d revents=%#x\n", r, p.revents);
    if (r <= 0) { printf("FAIL: no wake-up\n"); return 1; }

    struct inotify_event ev;
    ssize_t n = read(fd, &ev, sizeof ev);
    if (n <= 0) { perror("read"); return 1; }
    printf("event: wd=%d mask=%#x len=%u (%s)\n", ev.wd, ev.mask, ev.len,
           (ev.mask & IN_MODIFY) ? "IN_MODIFY" : "other");
    if (ev.wd != wd || !(ev.mask & IN_MODIFY)) { printf("FAIL: wrong event\n"); return 1; }

    if (inotify_rm_watch(fd, wd) != 0) { perror("rm_watch"); return 1; }
    close(fd);
    unlink(path);
    printf("inotify: PASS\n");
    return 0;
}
