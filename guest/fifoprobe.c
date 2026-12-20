#include <stdio.h>
#include <fcntl.h>
#include <errno.h>
#include <string.h>
#include <dirent.h>
int main(int argc, char **argv) {
    if (argc > 1 && !strcmp(argv[1], "ls")) {
        DIR *d = opendir("/tmp");
        struct dirent *e;
        while (d && (e = readdir(d)))
            if (!strncmp(e->d_name, ".ilx-ptrace-", 12)) puts(e->d_name);
        return 0;
    }
    int fd = open(argv[1], O_WRONLY | O_NONBLOCK);
    printf("open %s -> %d errno=%d (%s)\n", argv[1], fd, errno, strerror(errno));
    return 0;
}
