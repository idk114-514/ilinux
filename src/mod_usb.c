/*
 * mod_usb.c - Pluggable USB-Serial module for ilinux (macOS).
 *
 * Cleanly toggled via Makefile ILX_MOD_USB=1/0.
 *
 * Provides:
 *   1. Automatic Linux /dev/ttyUSB<N> -> /dev/cu.usbserial-* and
 *      /dev/ttyACM<N> -> /dev/cu.usbmodem* mapping (for esptool.py, avrdude,
 *      stm32flash, minicom, pyserial).
 *   2. Serial modem control line ioctls (TIOCMGET/TIOCMSET/TIOCMBIS/TIOCMBIC
 *      for ESP32/Arduino DTR/RTS auto-reset) and arbitrary high baud rates
 *      (TCGETS2/TCSETS2 -> Darwin IOSSIOSPEED for 460800/921600/1500000+ bps).
 */
#ifdef ILX_MOD_USB

#include "ilx.h"

#include <dirent.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <termios.h>

#define LX_TIOCMGET    0x5415
#define LX_TIOCMBIS    0x5416
#define LX_TIOCMBIC    0x5417
#define LX_TIOCMSET    0x5418
#define LX_TCGETS2     0x802c542aUL
#define LX_TCSETS2     0x402c542bUL
#define LX_TCSETSW2    0x402c542cUL
#define LX_TCSETSF2    0x402c542dUL

/* Darwin IOKit arbitrary serial baud rate ioctl: _IOW('T', 2, speed_t) */
#define DW_IOSSIOSPEED 0x80045402UL

typedef struct {
    uint32_t iflag, oflag, cflag, lflag;
    uint8_t  line;
    uint8_t  cc[19];
    uint32_t ispeed;
    uint32_t ospeed;
} lx_termios2;

static int cmp_str(const void *a, const void *b)
{
    return strcmp((const char *)a, (const char *)b);
}

static int scan_cu_devs(const char *prefix, char out[][128], int max)
{
    DIR *d = opendir("/dev");
    if (!d) return 0;
    int n = 0;
    size_t plen = strlen(prefix);
    struct dirent *de;
    while ((de = readdir(d)) != NULL && n < max) {
        if (strncmp(de->d_name, prefix, plen) == 0) {
            snprintf(out[n], 128, "/dev/%s", de->d_name);
            n++;
        }
    }
    closedir(d);
    if (n > 1) qsort(out, (size_t)n, 128, cmp_str);
    return n;
}

int ilx_usb_resolve_dev(const char *guest, char *out, size_t outsz)
{
    const char *prefix = NULL;
    int idx = -1;
    if (strncmp(guest, "/dev/ttyUSB", 11) == 0 && guest[11] >= '0' && guest[11] <= '9') {
        prefix = "cu.usbserial";
        idx = atoi(guest + 11);
    } else if (strncmp(guest, "/dev/ttyACM", 11) == 0 && guest[11] >= '0' && guest[11] <= '9') {
        prefix = "cu.usbmodem";
        idx = atoi(guest + 11);
    } else {
        return -1;
    }

    char list[16][128];
    int n = scan_cu_devs(prefix, list, 16);
    if (idx < 0 || idx >= n) return -1;
    if (strlen(list[idx]) + 1 > outsz) return -36;
    strcpy(out, list[idx]);
    return 0;
}

long ilx_usb_tty_ioctl(int fd, uint64_t req, uint64_t arg)
{
    switch (req) {
    case LX_TIOCMGET: {
        int m = 0;
        if (ioctl(fd, TIOCMGET, &m) != 0) return -(long)errno;
        *(int *)(uintptr_t)arg = m;
        return 0;
    }
    case LX_TIOCMSET: {
        int m = *(const int *)(uintptr_t)arg;
        return ioctl(fd, TIOCMSET, &m) != 0 ? -(long)errno : 0;
    }
    case LX_TIOCMBIS: {
        int m = *(const int *)(uintptr_t)arg;
        return ioctl(fd, TIOCMBIS, &m) != 0 ? -(long)errno : 0;
    }
    case LX_TIOCMBIC: {
        int m = *(const int *)(uintptr_t)arg;
        return ioctl(fd, TIOCMBIC, &m) != 0 ? -(long)errno : 0;
    }
    case LX_TCGETS2: {
        struct termios d;
        if (tcgetattr(fd, &d) != 0) return -(long)errno;
        lx_termios2 l;
        memset(&l, 0, sizeof l);
        l.ispeed = (uint32_t)cfgetispeed(&d);
        l.ospeed = (uint32_t)cfgetospeed(&d);
        memcpy((void *)(uintptr_t)arg, &l, sizeof l);
        return 0;
    }
    case LX_TCSETS2:
    case LX_TCSETSW2:
    case LX_TCSETSF2: {
        lx_termios2 l;
        memcpy(&l, (const void *)(uintptr_t)arg, sizeof l);
        unsigned long spd = l.ospeed ? l.ospeed : l.ispeed;
        if (spd > 0) {
            if (ioctl(fd, DW_IOSSIOSPEED, &spd) != 0) return -(long)errno;
        }
        return 0;
    }
    default:
        return -38; /* ENOSYS */
    }
}

#endif /* ILX_MOD_USB */
