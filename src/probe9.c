/* probe9.c - what does Darwin's getdirentries64 really return?
 * Opens a directory, calls syscall 344 directly, dumps the raw records so the
 * layout and the meaning of the position argument are not guesswork.
 */
#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include <fcntl.h>
#include <unistd.h>

extern long ilx_rawcall(long nr, const long args[6]);
unsigned char ilx_rawcall_cf;   /* defined by raw.S's setc */

static long raw(long nr, long a1, long a2, long a3, long a4)
{
    long args[6] = { a1, a2, a3, a4, 0, 0 };
    return ilx_rawcall(nr, args);
}

int main(int argc, char **argv)
{
    const char *dir = argc > 1 ? argv[1] : "/tmp";
    setvbuf(stdout, NULL, _IONBF, 0);
    int fd = open(dir, O_RDONLY);
    if (fd < 0) { perror("open"); return 1; }
    printf("opened %s fd=%d\n", dir, fd);

    for (int call = 0; call < 3; call++) {
        unsigned char buf[4096];
        memset(buf, 0xcc, sizeof buf);
        int64_t pos = 0;
        long args[6] = { fd, (long)buf, (long)sizeof buf, (long)&pos, 0, 0 };
        long n = ilx_rawcall(0x2000000L | 344, args);
        printf("call %d: nr=344 -> %ld (carry=%d) pos=%lld\n",
               call, n, ilx_rawcall_cf, (long long)pos);
        if (n <= 0) break;
        for (long off = 0; off + 24 <= n; ) {
            uint64_t ino = *(uint64_t *)(buf + off);
            uint16_t reclen = *(uint16_t *)(buf + off + 8);
            unsigned char type = buf[off + 10], namlen = buf[off + 11];
            printf("   off=%3ld ino=%llu reclen=%u type=%u namlen=%u name=\"%.*s\"\n",
                   off, (unsigned long long)ino, reclen, type, namlen,
                   namlen < 200 ? namlen : 200, (char *)buf + off + 12);
            if (!reclen) break;
            off += reclen;
        }
    }
    close(fd);
    return 0;
}
