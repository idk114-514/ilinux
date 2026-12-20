/* Two kinds of file locking, and the difference between them mattering. */
#define _GNU_SOURCE
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <unistd.h>
#include <errno.h>
#include <fcntl.h>
#include <sys/file.h>
#include <sys/wait.h>

static int failures;
static void check(const char *what, int ok, const char *extra)
{
    printf("%-44s %s%s%s\n", what, ok ? "PASS" : "FAIL", extra && *extra ? "  " : "", extra ? extra : "");
    if (!ok) failures++;
}

static int try_flock(int fd, int op, int *err)
{
    errno = 0;
    int r = flock(fd, op);
    *err = errno;
    return r;
}
static int try_fcntl(int fd, int cmd, struct flock *fl, int *err)
{
    errno = 0;
    int r = fcntl(fd, cmd, fl);
    *err = errno;
    return r;
}

int main(void)
{
    setvbuf(stdout, NULL, _IONBF, 0);
    const char *path = "/tmp/locktest";
    int fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0644);
    check("open lock file", fd >= 0, "");
    if (fd < 0) return 1;

    /* flock: exclusive, then a second handle in *this* process must fail
       (flock locks are per open file description, so a separate open is a
       separate holder) */
    int err = 0;
    check("flock(LOCK_EX) works", try_flock(fd, LOCK_EX, &err) == 0, strerror(err));
    int fd2 = open(path, O_RDWR);
    check("flock(LOCK_EX|LOCK_NB) on a second open is refused",
          try_flock(fd2, LOCK_EX | LOCK_NB, &err) < 0 && (err == EWOULDBLOCK || err == EAGAIN),
          strerror(err));
    check("flock(LOCK_UN) releases", try_flock(fd, LOCK_UN, &err) == 0, strerror(err));
    check("  and then the second open gets it", try_flock(fd2, LOCK_EX | LOCK_NB, &err) == 0, strerror(err));
    try_flock(fd2, LOCK_UN, &err);
    close(fd2);

    /* POSIX record locks: a second process must be refused, and F_GETLK must
       report who holds it (that is what `flock(1)` and lockfile users read) */
    struct flock fl;
    memset(&fl, 0, sizeof fl);
    fl.l_type = F_WRLCK; fl.l_whence = SEEK_SET; fl.l_start = 0; fl.l_len = 0;
    check("fcntl(F_SETLK, F_WRLCK) works", try_fcntl(fd, F_SETLK, &fl, &err) == 0, strerror(err));

    pid_t p = fork();
    if (p == 0) {
        int cfd = open(path, O_RDWR);
        struct flock cf;
        memset(&cf, 0, sizeof cf);
        cf.l_type = F_WRLCK; cf.l_whence = SEEK_SET; cf.l_start = 0; cf.l_len = 0;
        if (fcntl(cfd, F_SETLK, &cf) == 0) _exit(1);              /* should fail */
        if (errno != EACCES && errno != EAGAIN) _exit(2);         /* the right errno */
        memset(&cf, 0, sizeof cf);                                /* and F_GETLK tells who */
        cf.l_type = F_WRLCK; cf.l_whence = SEEK_SET; cf.l_start = 0; cf.l_len = 0;
        if (fcntl(cfd, F_GETLK, &cf) != 0) _exit(3);
        if (cf.l_type == F_UNLCK) _exit(4);
        if (cf.l_pid != getppid()) _exit(5);
        _exit(0);
    }
    int st = 0;
    waitpid(p, &st, 0);
    check("another process is refused, and F_GETLK names the holder",
          WIFEXITED(st) && WEXITSTATUS(st) == 0, "");

    memset(&fl, 0, sizeof fl);
    fl.l_type = F_UNLCK; fl.l_whence = SEEK_SET; fl.l_start = 0; fl.l_len = 0;
    check("fcntl(F_SETLK, F_UNLCK) releases", try_fcntl(fd, F_SETLK, &fl, &err) == 0, strerror(err));
    close(fd);
    unlink(path);
    printf("locks: %d failure(s)\n", failures);
    return failures;
}
