/*
 * shm.c - System V shared memory (shmget, shmat, shmdt, shmctl).
 *
 * Used heavily by X11 MIT-SHM (XShmCreateImage), Xvnc/Xvfb, GTK/Qt, and
 * PostgreSQL.
 *
 * Hybrid strategy:
 *   1. Try Darwin's real SysV SHM (shmget/shmat/shmdt/shmctl) first.  That
 *      makes MIT-SHM work even across the Linux-guest <-> native-macOS
 *      boundary (e.g. a Linux X11 client inside ilinux talking to macOS
 *      XQuartz!).
 *   2. macOS ships very tight defaults (kern.sysv.shmmax = 4 MB, shmmni = 32,
 *      shmseg = 8).  When Darwin's shmget rejects a creation with EINVAL /
 *      ENOMEM / ENOSPC / EMFILE, transparently fall back to a shared backing
 *      file under $TMPDIR/ilx-sysvshm/ mapped with mmap(MAP_SHARED), using
 *      synthetic shmids >= ILX_SHM_EMU_BASE so Linux-to-Linux SHM (such as
 *      Xvnc + desktop apps) never hits macOS's 4 MB / 32-segment wall.
 */
#include "ios_compat.h"
#include "ilx.h"

#include <sys/types.h>
#include <sys/ipc.h>
#include <sys/shm.h>
#include <sys/stat.h>
#include <sys/mman.h>
#include <fcntl.h>
#include <unistd.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <pthread.h>

#define ILX_SHM_EMU_BASE  0x40000000
#define ILX_SHM_PRIV_BASE 0x60000000
#define ILX_SHM_MAX_ATT   512

/* Linux x86_64 struct ipc_perm (48 bytes) and struct shmid_ds (112 bytes). */
struct lx_ipc_perm {
    int32_t  key;
    uint32_t uid;
    uint32_t gid;
    uint32_t cuid;
    uint32_t cgid;
    uint32_t mode;
    uint16_t seq;
    uint16_t pad2;
    uint32_t pad3;
    uint64_t res1;
    uint64_t res2;
};

struct lx_shmid_ds {
    struct lx_ipc_perm shm_perm;
    uint64_t shm_segsz;
    int64_t  shm_atime;
    int64_t  shm_dtime;
    int64_t  shm_ctime;
    int32_t  shm_cpid;
    int32_t  shm_lpid;
    uint64_t shm_nattch;
    uint64_t res5;
    uint64_t res6;
};

/* Linux struct shminfo (for IPC_INFO). */
struct lx_shminfo {
    uint64_t shmmax;
    uint64_t shmmin;
    uint64_t shmmni;
    uint64_t shmseg;
    uint64_t shmall;
    uint64_t res[4];
};

static struct {
    void  *addr;
    size_t len;
    int    shmid;
    int    emulated;
    int    rmid_pending;
} g_att[ILX_SHM_MAX_ATT];
static pthread_mutex_t g_shm_lock = PTHREAD_MUTEX_INITIALIZER;
static unsigned g_priv_seq;
static int g_darwin_shm_ok = -1;   /* -1 = untested, 1 = usable, 0 = blocked */
static int g_shm_atexit_registered = 0;

static void shm_emu_path(int shmid, char *out, size_t n);

static void shm_atexit_cleanup(void)
{
    for (int i = 0; i < ILX_SHM_MAX_ATT; i++) {
        if (g_att[i].addr && g_att[i].emulated && g_att[i].rmid_pending) {
            char path[1200];
            shm_emu_path(g_att[i].shmid, path, sizeof path);
            unlink(path);
            g_att[i].rmid_pending = 0;
        }
    }
}

static int darwin_shm_usable(void)
{
#ifdef ILX_IOS
    /* iOS XNU compiles out CONFIG_SYSV_SHM: invoking Darwin shmget() delivers
       SIGSYS ("Bad system call") immediately! Always use our file-backed
       mmap(MAP_SHARED) emulator on iOS so X11 MIT-SHM / glxgears / GTK work. */
    return 0;
#else
    if (getenv("ILX_SHM_EMU")) return 0;
    if (g_darwin_shm_ok >= 0) return g_darwin_shm_ok;
    int id = shmget(IPC_PRIVATE, 4096, IPC_CREAT | 0600);
    if (id < 0 || id >= ILX_SHM_EMU_BASE) { g_darwin_shm_ok = 0; return 0; }
    void *p = shmat(id, NULL, 0);
    if (p == (void *)-1) {
        shmctl(id, IPC_RMID, NULL);
        g_darwin_shm_ok = 0;
        return 0;
    }
    shmdt(p);
    shmctl(id, IPC_RMID, NULL);
    g_darwin_shm_ok = 1;
    return 1;
#endif
}

static void shm_dir(char *out, size_t n)
{
#ifdef ILX_IOS
    /* Put SysV SHM backing files inside <rootfs>/tmp/ilx-sysvshm so Xvfb and
       all guest clients share the exact same directory regardless of TMPDIR. */
    const char *root = ilx_fs_root();
    if (root && root[0]) {
        snprintf(out, n, "%s/tmp/ilx-sysvshm", root);
    } else {
        snprintf(out, n, "/tmp/ilx-sysvshm");
    }
#else
    const char *tmp = getenv("TMPDIR");
    if (!tmp || !tmp[0]) tmp = "/tmp";
    snprintf(out, n, "%s/ilx-sysvshm", tmp);
#endif
    mkdir(out, 01777);
    chmod(out, 01777);
}

static void shm_emu_path(int shmid, char *out, size_t n)
{
    char dir[1024];
    shm_dir(dir, sizeof dir);
    snprintf(out, n, "%s/id-%08x", dir, (unsigned)shmid);
}

static int shm_key_to_emu_id(int key)
{
    /* Deterministic non-negative ID in [ILX_SHM_EMU_BASE, ILX_SHM_PRIV_BASE). */
    uint32_t h = (uint32_t)key * 2654435761U;
    return ILX_SHM_EMU_BASE | (int)(h & 0x1fffffffU);
}

static int shm_alloc_priv_id(void)
{
    unsigned seq = __sync_fetch_and_add(&g_priv_seq, 1) & 0xfffU;
    unsigned pid = (unsigned)getpid() & 0xffffU;
    return ILX_SHM_PRIV_BASE | (int)((pid << 12) | seq);
}

static void att_record(void *addr, size_t len, int shmid, int emulated)
{
    pthread_mutex_lock(&g_shm_lock);
    if (emulated && !g_shm_atexit_registered) {
        g_shm_atexit_registered = 1;
        atexit(shm_atexit_cleanup);
    }
    for (int i = 0; i < ILX_SHM_MAX_ATT; i++) {
        if (!g_att[i].addr) {
            g_att[i].addr = addr;
            g_att[i].len = len;
            g_att[i].shmid = shmid;
            g_att[i].emulated = emulated;
            g_att[i].rmid_pending = 0;
            break;
        }
    }
    pthread_mutex_unlock(&g_shm_lock);
}

static int att_mark_rmid(int shmid)
{
    int marked = 0;
    pthread_mutex_lock(&g_shm_lock);
    for (int i = 0; i < ILX_SHM_MAX_ATT; i++) {
        if (g_att[i].addr && g_att[i].emulated && g_att[i].shmid == shmid) {
            g_att[i].rmid_pending = 1;
            marked = 1;
        }
    }
    pthread_mutex_unlock(&g_shm_lock);
    return marked;
}

static int att_take(const void *addr, size_t *len_out, int *emu_out, int *shmid_out, int *rmid_out)
{
    int found = 0;
    pthread_mutex_lock(&g_shm_lock);
    for (int i = 0; i < ILX_SHM_MAX_ATT; i++) {
        if (g_att[i].addr == addr) {
            *len_out = g_att[i].len;
            *emu_out = g_att[i].emulated;
            *shmid_out = g_att[i].shmid;
            *rmid_out = g_att[i].rmid_pending;
            g_att[i].addr = NULL;
            g_att[i].len = 0;
            g_att[i].shmid = 0;
            g_att[i].emulated = 0;
            g_att[i].rmid_pending = 0;
            found = 1;
            break;
        }
    }
    pthread_mutex_unlock(&g_shm_lock);
    return found;
}

static long shm_emu_get(int key, size_t size, int flags)
{
    int id = (key == IPC_PRIVATE) ? shm_alloc_priv_id() : shm_key_to_emu_id(key);
    char path[1200];
    shm_emu_path(id, path, sizeof path);

    int oflags = O_RDWR;
    if (flags & IPC_CREAT) oflags |= O_CREAT;
    if ((flags & (IPC_CREAT | IPC_EXCL)) == (IPC_CREAT | IPC_EXCL)) oflags |= O_EXCL;

    int mode = flags & 0777;
    if (!mode) mode = 0600;

    int fd = open(path, oflags, 0666);
    if (fd < 0) return -(long)errno;
    fchmod(fd, (mode_t)(mode | 0600));

    struct stat st;
    if (fstat(fd, &st) != 0) {
        int e = errno;
        close(fd);
        return -(long)e;
    }
    if (st.st_size == 0 && size > 0) {
        size_t aligned = (size + 4095) & ~(size_t)4095;
        if (ftruncate(fd, (off_t)aligned) != 0) {
            int e = errno;
            close(fd);
            unlink(path);
            return -(long)e;
        }
    }
    close(fd);
    return (long)id;
}

long ilx_shmget(int key, size_t size, int flags)
{
    /* If a named emulated segment already exists for this key, return it. */
    if (key != IPC_PRIVATE) {
        int eid = shm_key_to_emu_id(key);
        char path[1200];
        shm_emu_path(eid, path, sizeof path);
        if (access(path, F_OK) == 0) {
            if ((flags & (IPC_CREAT | IPC_EXCL)) == (IPC_CREAT | IPC_EXCL))
                return -(long)EEXIST;
            return (long)eid;
        }
    }

    if (darwin_shm_usable()) {
        int dwflags = flags & (IPC_CREAT | IPC_EXCL | 0777);
        int r = shmget((key_t)key, size, dwflags);
        if (r >= 0 && r < ILX_SHM_EMU_BASE)
            return (long)r;

        int e = errno;
        if (!(flags & IPC_CREAT) ||
            (e != EINVAL && e != ENOMEM && e != ENOSPC && e != EMFILE &&
             e != EACCES && e != EPERM))
            return -(long)e;
    }
    return shm_emu_get(key, size, flags);
}

long ilx_shmat(int shmid, const void *shmaddr, int shmflg)
{
    if (shmid >= ILX_SHM_EMU_BASE) {
        char path[1200];
        shm_emu_path(shmid, path, sizeof path);
        int rdonly = (shmflg & SHM_RDONLY) != 0;
        int fd = open(path, rdonly ? O_RDONLY : O_RDWR);
        if (fd < 0) return -(long)errno;
        struct stat st;
        if (fstat(fd, &st) != 0 || st.st_size <= 0) {
            int e = errno ? errno : EINVAL;
            close(fd);
            return -(long)e;
        }
        void *want = (void *)(uintptr_t)shmaddr;
        if (want && (shmflg & SHM_RND))
            want = (void *)((uintptr_t)want & ~4095ULL);
        int prot = rdonly ? PROT_READ : (PROT_READ | PROT_WRITE);
        int mflags = MAP_SHARED | (want ? MAP_FIXED : 0);
        void *p = mmap(want, (size_t)st.st_size, prot, mflags, fd, 0);
        int e = errno;
        close(fd);
        if (p == MAP_FAILED) return -(long)e;
        att_record(p, (size_t)st.st_size, shmid, 1);
        ilx_maps_add((uint64_t)(uintptr_t)p,
                     (uint64_t)(uintptr_t)p + (uint64_t)st.st_size,
                     rdonly ? 1 : 3, 0, "/SYSV");
        return (long)(uintptr_t)p;
    }

#ifdef ILX_IOS
    return -ILX_EINVAL;
#else
    int dwflg = shmflg & (SHM_RDONLY | SHM_RND);
    void *p = shmat(shmid, shmaddr, dwflg);
    if (p == (void *)-1) return -(long)errno;

    struct shmid_ds ds;
    size_t sz = 4096;
    if (shmctl(shmid, IPC_STAT, &ds) == 0 && ds.shm_segsz > 0)
        sz = (size_t)ds.shm_segsz;
    att_record(p, sz, shmid, 0);
    ilx_maps_add((uint64_t)(uintptr_t)p,
                 (uint64_t)(uintptr_t)p + (uint64_t)sz,
                 (dwflg & SHM_RDONLY) ? 1 : 3, 0, "/SYSV");
    return (long)(uintptr_t)p;
#endif
}

long ilx_shmdt(const void *shmaddr)
{
    size_t len = 0;
    int emu = 0, shmid = 0, rmid = 0;
    int known = att_take(shmaddr, &len, &emu, &shmid, &rmid);
    if (known && emu) {
        ilx_maps_remove((uint64_t)(uintptr_t)shmaddr,
                        (uint64_t)(uintptr_t)shmaddr + (uint64_t)len);
        if (rmid) {
            /* Deferred Linux IPC_RMID cleanup: unlink now that creator detaches
               (any peer like Xvnc/Xvfb that already mmapped keeps its inode). */
            char path[1200];
            shm_emu_path(shmid, path, sizeof path);
            unlink(path);
        }
#ifdef ILX_IOS
        return ilx_ios_munmap((uint64_t)(uintptr_t)shmaddr, len) == 0 ? 0 : -(long)errno;
#else
        return munmap((void *)(uintptr_t)shmaddr, len) == 0 ? 0 : -(long)errno;
#endif
    }
#ifdef ILX_IOS
    return -ILX_EINVAL;
#else
    int r = shmdt(shmaddr);
    if (r == 0 && known && len) {
        ilx_maps_remove((uint64_t)(uintptr_t)shmaddr,
                        (uint64_t)(uintptr_t)shmaddr + (uint64_t)len);
    }
    return r == 0 ? 0 : -(long)errno;
#endif
}

long ilx_shmctl(int shmid, int cmd, void *buf)
{
    /* Strip Linux IPC_64 (0x100) flag. */
    int c = cmd & ~0x100;

    if (c == 3 /* IPC_INFO */) {
        if (!buf) return -ILX_EFAULT;
        struct lx_shminfo info;
        memset(&info, 0, sizeof info);
        info.shmmax = 256ULL << 20;
        info.shmmin = 1;
        info.shmmni = 4096;
        info.shmseg = 4096;
        info.shmall = 65536;
        memcpy(buf, &info, sizeof info);
        return 0;
    }
    if (c == 11 /* SHM_LOCK */ || c == 12 /* SHM_UNLOCK */)
        return 0;

    if (shmid >= ILX_SHM_EMU_BASE) {
        char path[1200];
        shm_emu_path(shmid, path, sizeof path);
        if (c == IPC_RMID) {
            /* Linux semantics (relied on by Cairo/GTK3/Qt MIT-SHM!):
               shmget -> shmat -> shmctl(IPC_RMID) -> XShmAttach(shmid).
               While this process still has the segment attached, defer unlink()
               until shmdt() or process exit so Xvnc/Xvfb can still IPC_STAT and
               shmat(shmid) on it! */
            if (att_mark_rmid(shmid))
                return 0;
            return unlink(path) == 0 ? 0 : -(long)errno;
        }
        if (c == IPC_STAT || c == 13 /* SHM_STAT */) {
            if (!buf) return -ILX_EFAULT;
            struct stat st;
            if (stat(path, &st) != 0) return -(long)errno;
            struct lx_shmid_ds lx;
            memset(&lx, 0, sizeof lx);
            lx.shm_perm.mode = (uint32_t)(st.st_mode & 0777);
            lx.shm_segsz = (uint64_t)st.st_size;
            lx.shm_atime = (int64_t)st.st_atime;
            lx.shm_dtime = (int64_t)st.st_mtime;
            lx.shm_ctime = (int64_t)st.st_ctime;
            lx.shm_cpid = (int32_t)getpid();
            lx.shm_lpid = (int32_t)getpid();
            lx.shm_nattch = 1;
            memcpy(buf, &lx, sizeof lx);
            return c == 13 ? (long)shmid : 0;
        }
        if (c == IPC_SET) {
            if (!buf) return -ILX_EFAULT;
            struct lx_shmid_ds lx;
            memcpy(&lx, buf, sizeof lx);
            return chmod(path, (mode_t)(lx.shm_perm.mode & 0777)) == 0 ? 0 : -(long)errno;
        }
        return -ILX_EINVAL;
    }

#ifdef ILX_IOS
    return -ILX_EINVAL;
#else
    if (c == IPC_RMID)
        return shmctl(shmid, IPC_RMID, NULL) == 0 ? 0 : -(long)errno;

    if (c == IPC_STAT || c == 13 /* SHM_STAT */) {
        if (!buf) return -ILX_EFAULT;
        struct shmid_ds ds;
        if (shmctl(shmid, IPC_STAT, &ds) != 0) return -(long)errno;
        struct lx_shmid_ds lx;
        memset(&lx, 0, sizeof lx);
        lx.shm_perm.key  = (int32_t)ds.shm_perm._key;
        lx.shm_perm.uid  = (uint32_t)ds.shm_perm.uid;
        lx.shm_perm.gid  = (uint32_t)ds.shm_perm.gid;
        lx.shm_perm.cuid = (uint32_t)ds.shm_perm.cuid;
        lx.shm_perm.cgid = (uint32_t)ds.shm_perm.cgid;
        lx.shm_perm.mode = (uint32_t)ds.shm_perm.mode;
        lx.shm_perm.seq  = (uint16_t)ds.shm_perm._seq;
        lx.shm_segsz  = (uint64_t)ds.shm_segsz;
        lx.shm_atime  = (int64_t)ds.shm_atime;
        lx.shm_dtime  = (int64_t)ds.shm_dtime;
        lx.shm_ctime  = (int64_t)ds.shm_ctime;
        lx.shm_cpid   = (int32_t)ds.shm_cpid;
        lx.shm_lpid   = (int32_t)ds.shm_lpid;
        lx.shm_nattch = (uint64_t)ds.shm_nattch;
        memcpy(buf, &lx, sizeof lx);
        return c == 13 ? (long)shmid : 0;
    }

    if (c == IPC_SET) {
        if (!buf) return -ILX_EFAULT;
        struct shmid_ds ds;
        if (shmctl(shmid, IPC_STAT, &ds) != 0) return -(long)errno;
        struct lx_shmid_ds lx;
        memcpy(&lx, buf, sizeof lx);
        ds.shm_perm.mode = (mode_t)(lx.shm_perm.mode & 0777);
        return shmctl(shmid, IPC_SET, &ds) == 0 ? 0 : -(long)errno;
    }

    return -ILX_EINVAL;
#endif
}
