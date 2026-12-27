/*
 * fs.c - the guest's view of the filesystem.
 *
 * Linux programs expect "/" to hold their libraries and their tools.  Rather
 * than touch the Mac's own tree, a guest path is rebased onto a root directory:
 *
 *      /lib/x86_64-linux-gnu/libc.so.6  ->  $ILX_ROOT/lib/x86_64-linux-gnu/libc.so.6
 *
 * A few device paths are passed straight through (/dev/null, /dev/urandom), and
 * relative paths keep their host meaning for now.
 *
 * Everything in here runs from the trap handler, i.e. with Darwin's %gs restored
 * (see ilx_trap), so libc calls such as strlen() and stat() are safe to use.
 */
#include "ilx.h"
#include "hostcall.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>
#include <mach-o/dyld.h>
#include <sys/stat.h>
#include <fcntl.h>
#include <limits.h>
#include <sys/types.h>

static char g_root[1024];          /* "" means "no rebasing" */
static char g_exec[2048];          /* host path of the running guest image */
static char g_absroot[2048];       /* the root as an absolute host path */

/* /proc/self/exe is how busybox re-executes itself to run an applet, so this
   one procfs path has to answer before anything else works. */
const char *ilx_fs_exec(void) { return g_exec; }

void ilx_fs_set_exec(const char *host_path)
{
    size_t n = strlen(host_path);
    if (n >= sizeof g_exec) n = sizeof g_exec - 1;
    memcpy(g_exec, host_path, n);
    g_exec[n] = 0;
}

void ilx_fs_init(const char *root)
{
    if (!root) { g_root[0] = 0; return; }
    size_t n = strlen(root);
    if (n >= sizeof g_root - 2) n = sizeof g_root - 2;
    memcpy(g_root, root, n);
    g_root[n] = 0;
    while (n > 1 && g_root[n - 1] == '/') g_root[--n] = 0;   /* strip trailing / */

    /* Also remember it resolved to an absolute path: paths that come back from
       the kernel (F_GETPATH) are absolute host paths, and the guard below has to
       recognise them or they get the root prepended a second time. */
    char cwd[2048];
    if (g_root[0] != '/' && getcwd(cwd, sizeof cwd)) {
        /* A relative root must be pinned down *now*: exec re-runs main, and by
           then the guest may have changed directory, so "root" would be resolved
           against the wrong place and the loader would fail to find the
           interpreter ("cannot open root/lib64/ld-linux-x86-64.so.2" from a
           shell that had cd'd elsewhere). */
        char abs[4096];
        snprintf(abs, sizeof abs, "%s/%s", cwd, g_root);
        snprintf(g_root, sizeof g_root, "%s", abs);
        setenv("ILX_ROOT", g_root, 1);      /* children inherit the absolute one */
    }
    if (realpath(g_root, g_absroot) == NULL) g_absroot[0] = 0;
}

/* ------------------------------------------- case-insensitive host disks */
/*
 * HFS+ (and default APFS) is case-insensitive; Linux is case-sensitive.  That
 * difference is not academic: Debian packages really do ship names that differ
 * only in case -- libffi8's html docs contain both Index.html and index.html --
 * and dpkg's two-pass unpack dies on them.  It creates both .dpkg-new files,
 * then reopens each, renames it into place; on this host the two names are one
 * inode, so the first rename takes the second file away and the next open
 * fails with ENOENT ("unable to open .../index.html.dpkg-new").
 *
 * A guest name that would alias a differently-spelled existing entry is kept
 * under a deterministic mangled host name:
 *
 *     .ilxcase-<16 lowercase hex of FNV-1a 64 of the exact name>-<name>
 *
 * Because the spelling depends only on the guest name, every process can find
 * it again without a table: lookups try the mangled twin first, creations that
 * would alias an existing spelling use it, and getdents decodes it back.  The
 * hash is verified on decode, so a guest file that merely begins with the
 * prefix is not mistaken for one.
 */
#define ILX_CASE_PREFIX     ".ilxcase-"
#define ILX_CASE_PREFIX_LEN 9
#define ILX_CASE_HASH_LEN   16

static uint64_t case_hash(const char *s)
{
    uint64_t h = 1469598103934665603ULL;          /* FNV-1a 64 */
    for (; *s; s++) { h ^= (unsigned char)*s; h *= 1099511628211ULL; }
    return h;
}

/* Build the mangled host name for one basename.  Returns 0 or -1 if the name
   cannot be mangled (empty, dot names, or too long for NAME_MAX). */
static int case_mangle(const char *name, char *out, size_t outsz)
{
    if (!*name || strcmp(name, ".") == 0 || strcmp(name, "..") == 0) return -1;
    if (strlen(name) > 220) return -1;            /* prefix+hash take 26 */
    int n = snprintf(out, outsz, ILX_CASE_PREFIX "%016llx-",
                     (unsigned long long)case_hash(name));
    if (n < 0 || (size_t)n + strlen(name) + 1 > outsz ||
        (size_t)n + strlen(name) > 254) return -1;
    strcpy(out + n, name);
    return 0;
}

/* Recover the guest name from a mangled host name; 0 when this is not one. */
static int case_demangle(const char *name, char *out, size_t outsz)
{
    if (strncmp(name, ILX_CASE_PREFIX, ILX_CASE_PREFIX_LEN) != 0) return 0;
    const char *hex = name + ILX_CASE_PREFIX_LEN;
    if (strlen(hex) <= ILX_CASE_HASH_LEN || hex[ILX_CASE_HASH_LEN] != '-') return 0;
    char hb[ILX_CASE_HASH_LEN + 1];
    memcpy(hb, hex, ILX_CASE_HASH_LEN);
    hb[ILX_CASE_HASH_LEN] = 0;
    for (int i = 0; i < ILX_CASE_HASH_LEN; i++)
        if (!((hb[i] >= '0' && hb[i] <= '9') ||
              (hb[i] >= 'a' && hb[i] <= 'f'))) return 0;
    const char *orig = hex + ILX_CASE_HASH_LEN + 1;
    if (case_hash(orig) != strtoull(hb, NULL, 16)) return 0;
    if (strlen(orig) + 1 > outsz) return 0;
    strcpy(out, orig);
    return 1;
}

/* Is this an absolute host path inside the guest root?  Only those get the
   case treatment; /host, /dev passthrough and the shared directory keep the
   Mac's own (case-insensitive) semantics. */
static int under_root(const char *p)
{
    const char *base = g_absroot[0] ? g_absroot : g_root;
    size_t n = strlen(base);
    if (!n || !p || p[0] != '/') return 0;
    return strncmp(p, base, n) == 0 && (p[n] == '/' || p[n] == 0);
}

/* Look up the final component: prefer a mangled twin when it exists. */
static void case_resolve(char *path, size_t cap)
{
    if (!under_root(path)) return;
    char *slash = strrchr(path, '/');
    const char *base = slash ? slash + 1 : path;
    char mang[300];
    if (case_mangle(base, mang, sizeof mang)) return;
    char cand[2048];
    size_t dl = slash ? (size_t)(base - path) : 0;
    if (dl + strlen(mang) + 1 > sizeof cand || dl + strlen(mang) >= cap) return;
    memcpy(cand, path, dl);
    strcpy(cand + dl, mang);
    struct stat st;
    if (lstat(cand, &st) == 0) strcpy(path, cand);
}

/* A path that is about to be created: if its exact spelling does not exist
   but a differently-spelled entry does, keep the new object mangled so both
   can coexist.  (On a case-sensitive host lstat fails for the variant and
   nothing is changed.) */
void ilx_fs_case_create(char *path, size_t cap)
{
    if (!under_root(path)) return;
    struct stat st;
    if (lstat(path, &st) != 0) return;            /* nothing to collide with */
    char *slash = strrchr(path, '/');
    if (!slash || !slash[1]) return;
    const char *base = slash + 1;
    size_t dl = (size_t)(base - path);
    char dir[2048];
    if (dl >= sizeof dir) return;
    memcpy(dir, path, dl);
    dir[dl] = 0;

    /* Does an entry with *exactly* this spelling exist?  readdir is the only
       way to tell on a case-insensitive filesystem; lstat() answers "yes" for
       any spelling. */
    DIR *d = opendir(dir);
    if (!d) return;
    int exact = 0;
    struct dirent *e;
    while ((e = readdir(d)) != NULL)
        if (strcmp(e->d_name, base) == 0) { exact = 1; break; }
    closedir(d);
    if (exact) return;

    char mang[300];
    if (case_mangle(base, mang, sizeof mang)) return;
    char cand[2048];
    if (dl + strlen(mang) + 1 > sizeof cand || dl + strlen(mang) >= cap) return;
    memcpy(cand, path, dl);
    strcpy(cand + dl, mang);
    strcpy(path, cand);
}

/* Does the host directory hold an entry spelled exactly like this path's last
   component?  Returns 1 yes, 0 only a different-case spelling exists, -1 when
   the path is outside the guest root (do not enforce).  Deletion uses this:
   on a case-insensitive disk, unlink("index.html") would otherwise delete an
   existing "Index.html", and dpkg's unpack relies on the difference. */
int ilx_fs_case_exact(const char *path)
{
    if (!under_root(path)) return -1;
    char *slash = strrchr(path, '/');
    if (!slash || !slash[1]) return -1;
    const char *base = slash + 1;
    size_t dl = (size_t)(base - path);
    char dir[2048];
    if (dl >= sizeof dir) return -1;
    memcpy(dir, path, dl);
    dir[dl] = 0;
    DIR *d = opendir(dir);
    if (!d) return -1;
    int exact = 0;
    struct dirent *e;
    while ((e = readdir(d)) != NULL)
        if (strcmp(e->d_name, base) == 0) { exact = 1; break; }
    closedir(d);
    return exact;
}

/* ------------------------------------------------------------- /dev/full */
/*
 * Linux's /dev/full is a character device: reads return zeros, every write
 * fails with ENOSPC.  Darwin has no such node, and ordinary path mapping made
 * it a regular file inside the guest root -- writes silently succeeded and the
 * file grew.  Open /dev/zero (which has the read side) and remember the
 * descriptor so LX_write can answer ENOSPC.
 */
#define ILX_FULL_MAX 16
static int g_full_fds[ILX_FULL_MAX];         /* fd + 1; 0 = free */

void ilx_full_register(int fd)
{
    for (int i = 0; i < ILX_FULL_MAX; i++)
        if (g_full_fds[i] == 0) { g_full_fds[i] = fd + 1; return; }
}

int ilx_full_is(int fd)
{
    for (int i = 0; i < ILX_FULL_MAX; i++)
        if (g_full_fds[i] == fd + 1) return 1;
    return 0;
}

void ilx_full_closed(int fd)
{
    for (int i = 0; i < ILX_FULL_MAX; i++)
        if (g_full_fds[i] == fd + 1) g_full_fds[i] = 0;
}

/*
 * The one directory the guest shares with the Mac: the one ilinux was started
 * in.
 *
 * Everything else is the guest's own filesystem -- the Linux userland we ship,
 * under the root -- because mixing the two cost more than it gave: the guest's
 * $HOME was a directory inside this repository, its /tmp collected the host's
 * temporary files, and a Linux package manager could rewrite the user's real
 * dotfiles.  What one world *did* give, and what people actually use, is being
 * able to say `ilinux ./busybox sh` and have ./busybox be the file in front of
 * them.  So that directory stays real, and nothing else does.
 *
 * A path under it is the Mac's; every other path is the root's.
 */
static char g_shared[2048];

/* Resolve ilinux's standalone guest-libs/ directory (for /ilx/lib). */
static const char *ilx_libs_dir(void)
{
    static char g_libs_dir[2048];
    if (g_libs_dir[0]) return g_libs_dir;
    const char *env = getenv("ILX_LIBS");
    if (env && env[0]) {
        char rp[2048];
        if (realpath(env, rp)) snprintf(g_libs_dir, sizeof g_libs_dir, "%s", rp);
        else snprintf(g_libs_dir, sizeof g_libs_dir, "%s", env);
        return g_libs_dir;
    }
    char exe[2048], rp[2048];
    uint32_t esz = sizeof exe;
    if (_NSGetExecutablePath(exe, &esz) == 0) {
        const char *p = realpath(exe, rp) ? rp : exe;
        char dir[2048];
        snprintf(dir, sizeof dir, "%s", p);
        char *sl = strrchr(dir, '/');
        if (sl) *sl = 0;
        char cand[2048];
        struct stat st;
        snprintf(cand, sizeof cand, "%s/guest-libs", dir);
        if (stat(cand, &st) == 0 && S_ISDIR(st.st_mode)) {
            snprintf(g_libs_dir, sizeof g_libs_dir, "%s", cand);
        } else {
            snprintf(cand, sizeof cand, "%s/../guest-libs", dir);
            if (realpath(cand, rp)) snprintf(g_libs_dir, sizeof g_libs_dir, "%s", rp);
            else snprintf(g_libs_dir, sizeof g_libs_dir, "%s", cand);
        }
    }
    return g_libs_dir;
}

/* Backing placeholder dir for /ilx (contains a `lib` entry so `ls /ilx` and
   `cd /ilx/lib && cd ..` work seamlessly without touching host or rootfs `/`). */
static const char *ilx_virtual_dir(void)
{
    static char vdir[2048];
    if (vdir[0]) return vdir;
    const char *base = g_absroot[0] ? g_absroot : g_root;
    if (base && base[0])
        snprintf(vdir, sizeof vdir, "%s/tmp/.ilx-virtual", base);
    else
        snprintf(vdir, sizeof vdir, "/tmp/.ilx-virtual");
    mkdir(vdir, 0755);
    char sub[2200];
    snprintf(sub, sizeof sub, "%s/lib", vdir);
    mkdir(sub, 0755);
    return vdir;
}

/* The guest's name for a host path: strip the root, keep the leading slash.
   Used by /proc/self/maps, which must name files the way the guest named them. */
void ilx_fs_guest_path(const char *host, char *out, size_t n)
{
    if (!host || !host[0]) { snprintf(out, n, ""); return; }
    const char *ld = ilx_libs_dir();
    if (ld && ld[0]) {
        size_t ll = strlen(ld);
        if (strncmp(host, ld, ll) == 0 && (host[ll] == '/' || host[ll] == 0)) {
            snprintf(out, n, "/ilx/lib%s", host + ll);
            return;
        }
    }
    const char *vd = ilx_virtual_dir();
    if (vd && vd[0]) {
        size_t vl = strlen(vd);
        if (strncmp(host, vd, vl) == 0 && (host[vl] == '/' || host[vl] == 0)) {
            snprintf(out, n, "/ilx%s", host + vl);
            return;
        }
    }
    const char *base = g_absroot[0] ? g_absroot : g_root;
    size_t bl = base ? strlen(base) : 0;
    if (bl && strncmp(host, base, bl) == 0 && (host[bl] == '/' || host[bl] == 0)) {
        const char *rest = host + bl;
        if (rest[0] == 0) rest = "/";
        snprintf(out, n, "%s", rest);
        return;
    }
    /* When isolated (no host-branch sharing), present host paths cleanly under /host
       so `cd /host/var/mobile && pwd` prints `/host/private/var/mobile`. */
    if (!g_shared[0] && host[0] == '/' &&
        strncmp(host, "/dev/", 5) != 0 && strcmp(host, "/dev") != 0 &&
        strncmp(host, "/host/", 6) != 0 && strcmp(host, "/host") != 0) {
        if (strcmp(host, "/") == 0) snprintf(out, n, "/host");
        else snprintf(out, n, "/host%s", host);
        return;
    }
    snprintf(out, n, "%s", host);
}

void ilx_fs_share_here(void)
{
    char cwd[2048];
    g_shared[0] = 0;
    /* When ILX_NO_SHARE_CWD=1 (default in iLinux.app), isolate guest "/" completely
       so host paths like /private never bleed into "/", while host "/" remains
       cleanly accessible at /host. */
    if (getenv("ILX_NO_SHARE_CWD")) return;
    if (!getcwd(cwd, sizeof cwd)) return;
    size_t n = strlen(cwd);
    while (n > 1 && cwd[n - 1] == '/') cwd[--n] = 0;
    /* If already started inside the guest root, no host branch needs sharing. */
    if (under_root(cwd)) return;
    if (n && n < sizeof g_shared) memcpy(g_shared, cwd, n + 1);
}

/*
 * The shared directory and the Mac branch it hangs from.
 *
 * The directory itself has to be shared -- that is what makes `ilinux ./busybox
 * sh` work -- and so does the chain above it, or `cd ..` fails with "No such
 * file" from a directory that plainly exists.  Walking up from the shared
 * directory therefore stays on the Mac until it reaches "/", which is the
 * guest's own root again: the hole is the branch of the tree the shared
 * directory hangs from, not the whole filesystem.
 *
 * The whole subtree of the topmost component of that branch is on the Mac, not
 * just the chain itself.  The guest can already see a sibling directory through
 * a relative path after `cd ..` -- the host cwd is the Mac directory, and
 * relative paths are handed to Darwin unchanged -- so an absolute spelling of
 * the same directory must resolve there too, or a program that rewrites its
 * logical cwd into an absolute path lands in the guest root instead.  busybox
 * ash does exactly that: `cd busybox-1.37.0/` becomes
 * /Users/tom/Documents/busybox-1.37.0 before chdir(), while `ls
 * busybox-1.37.0` (relative) shows the Mac directory; cd reported "No such file
 * or directory" for a directory ls had just listed.  Everything under /Users is
 * therefore the Mac's, while "/" and the guest's own top-level directories
 * (/etc, /usr, /home, /tmp, ...) stay the guest's.
 *
 * The guest's $HOME is deliberately *not* on that branch (/home/tom, not
 * /Users/tom), so "the user's home" and "the directory this was started in" do
 * not collide: a program that follows $HOME lands in the guest's own tree, while
 * a human who types a path into the Mac can still get there.
 */
static int under_shared(const char *guest)
{
    size_t n = strlen(g_shared);
    if (!n || !guest[0]) return 0;
    if (strncmp(guest, g_shared, n) == 0)                 /* below it */
        return guest[n] == '/' || guest[n] == 0;
    /* Below the topmost component of the shared path (/Users for
       /Users/tom/Documents/ilinux).  When the shared directory is itself just
       below "/", there is no Mac branch to share: "/" stays the guest's. */
    size_t top = 1;
    while (g_shared[top] && g_shared[top] != '/') top++;
    if (top > 1 && strncmp(guest, g_shared, top) == 0 &&
        (guest[top] == '/' || guest[top] == 0))
        return 1;
    size_t gl = strlen(guest);                            /* above it */
    return gl < n && strncmp(g_shared, guest, gl) == 0 && g_shared[gl] == '/';
}

int ilx_fs_has_root(void) { return g_root[0] != 0; }
const char *ilx_fs_root(void) { return g_root; }

/* Paths that must keep their host meaning. */
static int passthrough(const char *p)
{
    static const char *ok[] = { "/dev/ptmx",
                                "/dev/null", "/dev/zero", "/dev/urandom",
                                "/dev/random", "/dev/tty", "/dev/fd", "/dev/stdin",
                                "/dev/stdout", "/dev/stderr", NULL };
    for (int i = 0; ok[i]; i++)
        if (strcmp(p, ok[i]) == 0) return 1;
    return 0;
}

static int fs_path_depth(const char *guest, char *out, size_t outsz, int follow, int depth);

/*
 * Walk a host path inside the guest root, resolving symlinks in guest space so
 * absolute symlink targets (e.g. /usr/lib/ssl/cert.pem -> /etc/ssl/certs/...,
 * /usr/bin/awk -> /etc/alternatives/awk -> /usr/bin/mawk, /var/run -> /run)
 * stay rebased onto the guest root instead of escaping to macOS's "/".
 *
 * Intermediate directory symlinks are always followed; the final component is
 * followed iff follow != 0 or the input path ended with '/'.  ".." is clamped
 * at the guest root, and case_resolve() runs at each component.
 */
static int resolve_under_root(char *path, size_t cap, int follow, int depth)
{
    const char *base = g_absroot[0] ? g_absroot : g_root;
    size_t bl = strlen(base);
    if (!bl || strncmp(path, base, bl) != 0 || (path[bl] != '/' && path[bl] != 0))
        return 0;

    char rem[2048];
    const char *rest = path + bl;
    size_t rlen = strlen(rest);
    if (rlen >= sizeof rem) return -ENAMETOOLONG;
    memcpy(rem, rest, rlen + 1);
    int trailing_slash = (rlen > 1 && rem[rlen - 1] == '/');

    char cur[2048];
    size_t clen = 0;
    cur[0] = 0;

    int hops = depth;
    char *p = rem;

    while (*p) {
        while (*p == '/') p++;
        if (!*p) break;

        char *start = p;
        while (*p && *p != '/') p++;
        size_t complen = (size_t)(p - start);
        int had_slash = (*p == '/');
        const char *after = p;
        while (*after == '/') after++;
        int is_last = (*after == 0);

        if (complen == 1 && start[0] == '.') continue;
        if (complen == 2 && start[0] == '.' && start[1] == '.') {
            while (clen > 0 && cur[clen - 1] != '/') clen--;
            if (clen > 0) clen--;
            cur[clen] = 0;
            continue;
        }

        char cand[2048];
        if (bl + clen + 1 + complen + 1 > sizeof cand) return -ENAMETOOLONG;
        memcpy(cand, base, bl);
        memcpy(cand + bl, cur, clen);
        cand[bl + clen] = '/';
        memcpy(cand + bl + clen + 1, start, complen);
        cand[bl + clen + 1 + complen] = 0;

        case_resolve(cand, sizeof cand);
        const char *actual = cand + bl + clen + 1;
        size_t alen = strlen(actual);

        int should_follow = (!is_last) || follow || had_slash;
        if (!should_follow) {
            if (clen + 1 + alen + 1 > sizeof cur) return -ENAMETOOLONG;
            cur[clen++] = '/';
            memcpy(cur + clen, actual, alen);
            clen += alen;
            cur[clen] = 0;
            break;
        }

        char linkbuf[2048];
        ssize_t n = readlink(cand, linkbuf, sizeof linkbuf - 1);
        if (n < 0) {
            int stop_now = (errno == ENOENT || errno == ENOTDIR);
            if (clen + 1 + alen + 1 > sizeof cur) return -ENAMETOOLONG;
            cur[clen++] = '/';
            memcpy(cur + clen, actual, alen);
            clen += alen;
            cur[clen] = 0;
            if (stop_now) {
                if (!is_last) {
                    size_t tail = strlen(p);
                    if (clen + tail + 1 > sizeof cur) return -ENAMETOOLONG;
                    memcpy(cur + clen, p, tail + 1);
                    clen += tail;
                }
                break;
            }
            continue;
        }

        linkbuf[n] = 0;
        if (++hops > 40) return -ELOOP;

        char next_rem[2048];
        if (!is_last) {
            if ((size_t)n + strlen(p) + 1 > sizeof next_rem) return -ENAMETOOLONG;
            memcpy(next_rem, linkbuf, (size_t)n);
            strcpy(next_rem + n, p);
        } else if (had_slash && (n == 0 || linkbuf[n - 1] != '/')) {
            if ((size_t)n + 2 > sizeof next_rem) return -ENAMETOOLONG;
            memcpy(next_rem, linkbuf, (size_t)n);
            next_rem[n] = '/';
            next_rem[n + 1] = 0;
            trailing_slash = 1;
        } else {
            if ((size_t)n + 1 > sizeof next_rem) return -ENAMETOOLONG;
            memcpy(next_rem, linkbuf, (size_t)n + 1);
        }

        if (linkbuf[0] == '/') {
            if (strncmp(next_rem, base, bl) == 0 && (next_rem[bl] == '/' || next_rem[bl] == 0)) {
                size_t gl = strlen(next_rem + bl);
                memmove(rem, next_rem + bl, gl + 1);
                cur[0] = 0;
                clen = 0;
                p = rem;
                continue;
            }
            if (passthrough(next_rem) ||
                strncmp(next_rem, "/dev/pts/", 9) == 0 ||
                strncmp(next_rem, "/dev/tty", 8) == 0 ||
                strncmp(next_rem, "/dev/shm", 8) == 0 ||
                strncmp(next_rem, "/host/", 6) == 0 || strcmp(next_rem, "/host") == 0 ||
                strncmp(next_rem, "/ilx/", 5) == 0 || strcmp(next_rem, "/ilx") == 0 ||
                strncmp(next_rem, "/tmp/.X11-unix", 14) == 0 ||
                strncmp(next_rem, "/tmp/.virgl_test", 16) == 0 ||
                under_shared(next_rem)) {
                return fs_path_depth(next_rem, path, cap, follow, hops);
            }
            strcpy(rem, next_rem);
            cur[0] = 0;
            clen = 0;
            p = rem;
        } else {
            strcpy(rem, next_rem);
            p = rem;
        }
    }

    int add_slash = (trailing_slash && clen > 0 && cur[clen - 1] != '/');
    size_t need = bl + clen + (add_slash ? 1 : 0) + 1;
    if (need > cap) return -ENAMETOOLONG;
    memcpy(path, base, bl);
    memcpy(path + bl, cur, clen);
    if (add_slash) path[bl + clen] = '/';
    path[need - 1] = 0;
    return 0;
}

/* Translate a guest path into a host path.  Returns 0 or -errno. */
static int fs_path_depth(const char *guest, char *out, size_t outsz, int follow, int depth)
{
    if (!guest) return -ILX_EFAULT;
    if (depth > 40) return -ELOOP;
    /* The guest's pty slaves: /dev/pts/N is whatever Darwin called that pty
       when TIOCGPTN handed the number out. */
    if (strncmp(guest, "/dev/pts/", 9) == 0) {
        const char *name = ilx_pty_name_for(atoi(guest + 9));
        if (!name) return -ILX_ENOENT;
        if (strlen(name) + 1 > outsz) return -36;
        strcpy(out, name);
        return 0;
    }
#ifdef ILX_MOD_USB
    if (strncmp(guest, "/dev/ttyUSB", 11) == 0 || strncmp(guest, "/dev/ttyACM", 11) == 0) {
        if (ilx_usb_resolve_dev(guest, out, outsz) == 0) return 0;
        return -ILX_ENOENT;
    }
#endif
    if (strncmp(guest, "/dev/tty", 8) == 0) {      /* darwin's own pty names */
        if (strlen(guest) + 1 > outsz) return -36;
        strcpy(out, guest);
        return 0;
    }
    if (g_exec[0] && strcmp(guest, "/proc/self/exe") == 0) {
        if (strlen(g_exec) + 1 > outsz) return -36;
        strcpy(out, g_exec);
        return 0;
    }
    if (!g_root[0]) {
        if (strlen(guest) + 1 > outsz) return -36 /*ENAMETOOLONG*/;
        strcpy(out, guest);
        return 0;
    }
    if (guest[0] != '/') {
        /* Relative path: when host cwd is inside the guest root, resolve against
           cwd so symlinks with absolute targets stay inside the guest root. */
        if (guest[0]) {
            char cwd[2048];
            if (getcwd(cwd, sizeof cwd) && under_root(cwd)) {
                if (strlen(cwd) + 1 + strlen(guest) + 1 > outsz) return -ENAMETOOLONG;
                snprintf(out, outsz, "%s/%s", cwd, guest);
                return resolve_under_root(out, outsz, follow, depth);
            }
        }
        if (strlen(guest) + 1 > outsz) return -36 /*ENAMETOOLONG*/;
        strcpy(out, guest);
        return 0;
    }
    /* /host is the machine the guest is running on: /host/Users/tom/... is the
       host's /Users/tom/... .  A compatibility layer that cannot reach the host
       filesystem at all is inconvenient (a build needs its sources); giving the
       host one explicit name keeps the rest of the namespace honest, which is
       the same thing containers do. */
    if (strncmp(guest, "/host/", 6) == 0 || strcmp(guest, "/host") == 0) {
        if (strcmp(guest, "/host/..") == 0 || strcmp(guest, "/host/../") == 0) {
            const char *b0 = g_absroot[0] ? g_absroot : g_root;
            if (strlen(b0) + 1 > outsz) return -36;
            strcpy(out, b0);
            return 0;
        }
        const char *h = guest[5] ? guest + 5 : "/";
        if (strlen(h) + 1 > outsz) return -36;
        strcpy(out, h);
        return 0;
    }
    /* /ilx and /ilx/lib map to ilinux's standalone distro-independent
       guest-libs/ folder (outside the Linux rootfs, works on musl & glibc). */
    if (strcmp(guest, "/ilx") == 0 || strcmp(guest, "/ilx/") == 0 ||
        strcmp(guest, "/ilx/.") == 0 || strcmp(guest, "/ilx/lib/..") == 0) {
        const char *vd = ilx_virtual_dir();
        if (!vd || !vd[0]) return -ILX_ENOENT;
        if (strlen(vd) + 1 > outsz) return -36;
        strcpy(out, vd);
        return 0;
    }
    if (strcmp(guest, "/ilx/..") == 0) {
        const char *b0 = g_absroot[0] ? g_absroot : g_root;
        if (!b0 || !b0[0]) b0 = "/";
        if (strlen(b0) + 1 > outsz) return -36;
        strcpy(out, b0);
        return 0;
    }
    if (strncmp(guest, "/ilx/lib/", 9) == 0 || strcmp(guest, "/ilx/lib") == 0) {
        const char *ld = ilx_libs_dir();
        if (!ld || !ld[0]) return -ILX_ENOENT;
        const char *rest = guest[8] ? guest + 8 : "";
        if (snprintf(out, outsz, "%s%s", ld, rest) >= (int)outsz) return -36;
        return 0;
    }
    /*
     * /dev/shm is POSIX shared memory, and it has to be a *real* directory that
     * every process of the guest can see, because that is the whole point: two
     * processes that open shm/foo by name must get the same pages.  It cannot
     * live in the root (it would collect the guest's shared memory inside this
     * repository) and it cannot be a per-process temp file (nothing would be
     * shared), so it is one directory under the host's temporary directory.
     */
    if (strncmp(guest, "/dev/shm", 8) == 0 && (guest[8] == '/' || guest[8] == 0)) {
        const char *tmp = getenv("TMPDIR");
        if (!tmp || !tmp[0]) tmp = "/tmp";
        char dir[1024];
        snprintf(dir, sizeof dir, "%s/ilx-shm", tmp);
        mkdir(dir, 01777);
        chmod(dir, 01777);          /* mkdir() is subject to umask; this is not */
        if (snprintf(out, outsz, "%s%s", dir, guest + 8) >= (int)outsz) return -36;
        return 0;
    }
    if (passthrough(guest)) {
        if (strlen(guest) + 1 > outsz) return -36;
        strcpy(out, guest);
        return 0;
    }
    /* Host XQuartz launchd sockets:
       - macOS 10.10+: /private/tmp/com.apple.launchd.XXXX/org.xquartz:0
       - OS X 10.8:    /tmp/launch-XXXX/org.macosforge.xquartz:0
       Pass straight through so DISPLAY from macOS XQuartz works out of the box. */
    if ((strncmp(guest, "/private/tmp/com.apple.launchd.", 31) == 0 &&
         (strstr(guest, "org.xquartz") || strstr(guest, "org.macosforge.xquartz"))) ||
        (strncmp(guest, "/tmp/launch-", 12) == 0 &&
         (strstr(guest, "org.macosforge.xquartz") || strstr(guest, "org.xquartz")))) {
        if (strlen(guest) + 1 > outsz) return -36;
        strcpy(out, guest);
        return 0;
    }
    /* Host XAUTHORITY file when inherited from the host environment. */
    {   const char *xa = getenv("XAUTHORITY");
        if (xa && xa[0] == '/' && strcmp(guest, xa) == 0 && access(xa, R_OK) == 0) {
            if (strlen(xa) + 1 > outsz) return -36;
            strcpy(out, xa);
            return 0;
        }
    }
    /* If root/tmp/.X11-unix is an explicit passthrough symlink to /tmp/.X11-unix,
       honour it directly (avoiding a self-loop in resolve_under_root). */
    if (strncmp(guest, "/tmp/.X11-unix", 14) == 0 &&
        (guest[14] == '/' || (guest[14] == 0 && follow))) {
        const char *b0 = g_absroot[0] ? g_absroot : g_root;
        char gdir[2048], lbuf[64];
        if (snprintf(gdir, sizeof gdir, "%s/tmp/.X11-unix", b0) < (int)sizeof gdir) {
            ssize_t ln = readlink(gdir, lbuf, sizeof lbuf - 1);
            if (ln > 0) {
                lbuf[ln] = 0;
                if (strcmp(lbuf, "/tmp/.X11-unix") == 0) {
                    if (strlen(guest) + 1 > outsz) return -36;
                    strcpy(out, guest);
                    return 0;
                }
            }
        }
    }
    /* Smart X11 & VirGL Unix socket forwarding: if the guest asks for
       /tmp/.X11-unix/X* or /tmp/.virgl_test* and no guest-side server exists
       under <root>/tmp, fall back to the host's real socket (e.g. XQuartz or
       virgl_test_server running on macOS).  Guest-side Xvnc/Xvfb still wins
       whenever it has bound inside <root>/tmp. */
    if (strncmp(guest, "/tmp/.X11-unix/X", 16) == 0 ||
        strncmp(guest, "/tmp/.virgl_test", 16) == 0) {
        const char *b0 = g_absroot[0] ? g_absroot : g_root;
        char gcand[2048];
        if (snprintf(gcand, sizeof gcand, "%s%s", b0, guest) < (int)sizeof gcand &&
            access(gcand, F_OK) != 0 && access(guest, F_OK) == 0) {
            if (strlen(guest) + 1 > outsz) return -36;
            strcpy(out, guest);
            return 0;
        }
    }
    /* The host path must be *absolute*.  With the default root ("root", a
       relative path) the result depended on the process's current directory,
       and the moment a guest changed into the root everything broke: busybox's
       `cd /tmp` then `cd demo` translated /tmp/demo into "root/tmp/demo" and the
       kernel looked for it inside the directory the process was already in --
       "can't cd to demo: No such file or directory" while `ls demo` worked. */
    const char *base = g_absroot[0] ? g_absroot : g_root;
    size_t bl = strlen(base);
    if (strncmp(guest, base, bl) == 0 && (guest[bl] == '/' || guest[bl] == 0)) {
        if (strlen(guest) + 1 > outsz) return -36;
        strcpy(out, guest);
        return resolve_under_root(out, outsz, follow, depth);
    }
    /* The directory ilinux was started in is the Mac's, and it is the only one
       that is: this is what makes `ilinux ./busybox sh` work, and what keeps
       every other path -- $HOME, /tmp, /usr -- inside the guest's own tree. */
    if (guest[0] == '/' && under_shared(guest)) {
        if (strlen(guest) + 1 > outsz) return -36;
        strcpy(out, guest);
        return 0;
    }
    size_t need = bl + strlen(guest) + 1;
    if (need > outsz) return -36;
    strcpy(out, base);
    strcat(out, guest);
    return resolve_under_root(out, outsz, follow, depth);
}

int ilx_fs_path(const char *guest, char *out, size_t outsz)
{
    return fs_path_depth(guest, out, outsz, 1, 0);
}

int ilx_fs_path_nofollow(const char *guest, char *out, size_t outsz)
{
    return fs_path_depth(guest, out, outsz, 0, 0);
}

/* Resolve a dirfd-relative guest path.  Tools that walk directories (find, ls,
   tar) call openat(dirfd, "name"), and treating "name" as relative to the
   loader's own cwd fails as soon as they descend.  Darwin can hand us the fd's
   path, so join the two. */
int ilx_fs_path_at_ex(int dirfd, const char *guest, char *out, size_t outsz, int follow)
{
    /* A NULL path is EFAULT, not a dereference: the *at calls that now come
       through here include a few whose path argument libc is allowed to leave
       out (utimensat with a NULL name is "the file the descriptor names"). */
    if (!guest) return -ILX_EFAULT;
    if (dirfd == -100 /* AT_FDCWD */ || guest[0] == '/' || !guest[0])
        return fs_path_depth(guest, out, outsz, follow, 0);
    char dir[2048];
    if (fcntl(dirfd, F_GETPATH, dir) < 0) return -ILX_EBADF;
    /* dir is an absolute *host* path (it came from the kernel), so the result is
       already rooted: running it through ilx_fs_path() again would prepend the
       guest root a second time and every openat() would report "no such file". */
    if (strlen(dir) + strlen(guest) + 2 > outsz) return -36;
    snprintf(out, outsz, "%s/%s", dir, guest);
    if (under_root(out))
        return resolve_under_root(out, outsz, follow, 0);
    return 0;
}

int ilx_fs_path_at(int dirfd, const char *guest, char *out, size_t outsz)
{
    return ilx_fs_path_at_ex(dirfd, guest, out, outsz, 1);
}

/* ---------------------------------------------------------------- stat */
/* Linux and Darwin lay their stat structures out differently; translate. */

#ifdef __aarch64__
/* Linux aarch64 struct stat (asm-generic/stat.h, 128 bytes). */
struct lx_stat {
    uint64_t st_dev;
    uint64_t st_ino;
    uint32_t st_mode;
    uint32_t st_nlink;
    uint32_t st_uid;
    uint32_t st_gid;
    uint64_t st_rdev;
    uint64_t __pad1;
    int64_t  st_size;
    int32_t  st_blksize;
    int32_t  __pad2;
    int64_t  st_blocks;
    int64_t  st_atime_sec; uint64_t st_atime_nsec;
    int64_t  st_mtime_sec; uint64_t st_mtime_nsec;
    int64_t  st_ctime_sec; uint64_t st_ctime_nsec;
    uint32_t __lx_unused[2];
};
#else
struct lx_stat {
    uint64_t st_dev;
    uint64_t st_ino;
    uint64_t st_nlink;
    uint32_t st_mode;
    uint32_t st_uid;
    uint32_t st_gid;
    uint32_t __pad0;
    uint64_t st_rdev;
    int64_t  st_size;
    int64_t  st_blksize;
    int64_t  st_blocks;
    int64_t  st_atime_sec; uint64_t st_atime_nsec;
    int64_t  st_mtime_sec; uint64_t st_mtime_nsec;
    int64_t  st_ctime_sec; uint64_t st_ctime_nsec;
    int64_t  __lx_unused[3];   /* "__unused" is a macro on Darwin */
};
#endif

static void stat_to_linux(const struct stat *s, struct lx_stat *l)
{
    memset(l, 0, sizeof *l);
    l->st_dev     = (uint64_t)s->st_dev;
    l->st_ino     = (uint64_t)s->st_ino;
#ifdef __aarch64__
    l->st_nlink   = (uint32_t)s->st_nlink;
#else
    l->st_nlink   = (uint64_t)s->st_nlink;
#endif
    l->st_mode    = (uint32_t)s->st_mode;
    /*
     * The guest runs as root, in the way a container does: uid 0 is what it is
     * told, and the real privilege is whatever macOS gave this process.  So the
     * owner shown here is 0 for everything -- otherwise `ls -l` would name a
     * user the guest has never heard of, and programs that compare their own
     * uid against a file's would decide they do not own their own files.
     *
     * (This is the one place it is decided: stat, statx and getdents all come
     * through here.)
     */
    l->st_uid     = 0;
    l->st_gid     = 0;
    l->st_rdev    = (uint64_t)s->st_rdev;
    l->st_size    = (int64_t)s->st_size;
#ifdef __aarch64__
    l->st_blksize = (int32_t)s->st_blksize;
#else
    l->st_blksize = (int64_t)s->st_blksize;
#endif
    l->st_blocks  = (int64_t)s->st_blocks;
    l->st_atime_sec  = s->st_atimespec.tv_sec;  l->st_atime_nsec  = (uint64_t)s->st_atimespec.tv_nsec;
    l->st_mtime_sec  = s->st_mtimespec.tv_sec;  l->st_mtime_nsec  = (uint64_t)s->st_mtimespec.tv_nsec;
    l->st_ctime_sec  = s->st_ctimespec.tv_sec;  l->st_ctime_nsec  = (uint64_t)s->st_ctimespec.tv_nsec;
}

/*
 * Where the guest thinks it is, when that is a synthetic /proc directory.
 *
 * chdir("/proc") cannot leave the guest in our synthesized tree: there is no
 * such directory on the host, so it is materialized into a temp tree -- which is
 * empty, and stays empty, because the content is generated from the path.  So
 * the guest's own view of the directory is remembered here, and a relative path
 * is joined back onto it before the /proc hooks see it.  Without this, `top`
 * (which chdir()s to /proc and then reads ./stat, ./meminfo, ...) could not
 * start at all: "top: can't change directory to '/proc'".
 */
static char g_proc_cwd[512];
static int  g_proc_cwd_fd = -1;

void ilx_fs_set_proc_cwd(const char *p)
{
    g_proc_cwd[0] = 0;
    g_proc_cwd_fd = -1;
    if (p && p[0] == '/') { snprintf(g_proc_cwd, sizeof g_proc_cwd, "%s", p); }
}

void ilx_fs_set_proc_cwd_fd(int fd) { g_proc_cwd_fd = fd; }

const char *ilx_fs_proc_cwd(void) { return g_proc_cwd[0] ? g_proc_cwd : NULL; }

/* Lexically normalize an absolute path (collapse //, /./, and foo/..) so
   /sys/., /sys/.., /sys/devices/system/cpu/.. resolve accurately before
   ilx_proc_match() checks whether the path still belongs to /proc or /sys. */
static const char *norm_abs_path(const char *in, char *out, size_t cap)
{
    if (!in || in[0] != '/' || cap < 2) return in;
    const char *segs[128];
    size_t slens[128];
    int nseg = 0;
    const char *p = in;
    while (*p) {
        while (*p == '/') p++;
        if (!*p) break;
        const char *s = p;
        while (*p && *p != '/') p++;
        size_t len = (size_t)(p - s);
        if (len == 1 && s[0] == '.') continue;
        if (len == 2 && s[0] == '.' && s[1] == '.') {
            if (nseg > 0) nseg--;
            continue;
        }
        if (nseg < 128) { segs[nseg] = s; slens[nseg] = len; nseg++; }
    }
    if (nseg == 0) { out[0] = '/'; out[1] = 0; return out; }
    size_t pos = 0;
    for (int i = 0; i < nseg; i++) {
        if (pos + 1 + slens[i] + 1 > cap) return in;
        out[pos++] = '/';
        memcpy(out + pos, segs[i], slens[i]);
        pos += slens[i];
    }
    out[pos] = 0;
    return out;
}

static const char *proc_join_at(int dirfd, const char *p, char *buf, size_t n)
{
    if (!p) return p;
    if (p[0] == '/') {
        if ((strncmp(p, "/proc", 5) == 0 && (p[5] == '/' || p[5] == 0)) ||
            (strncmp(p, "/sys", 4) == 0  && (p[4] == '/' || p[4] == 0)))
            return norm_abs_path(p, buf, n);
        return p;
    }
    const char *base = NULL;
    if (dirfd == -100 /* AT_FDCWD */) {
        if (g_proc_cwd[0]) base = g_proc_cwd;
    } else {
        base = ilx_proc_dir_path(dirfd);
    }
    if (!base) return p;
    if (p[0] == 0) { snprintf(buf, n, "%s", base); return buf; }
    char tmp[2048];
    if (snprintf(tmp, sizeof tmp, "%s/%s", base, p) >= (int)sizeof tmp) return p;
    return norm_abs_path(tmp, buf, n);
}

static const char *proc_join(const char *p, char *buf, size_t n)
{
    return proc_join_at(-100 /* AT_FDCWD */, p, buf, n);
}

/* flags: 0 = stat, 1 = lstat, 2 = fstat on a host fd */
long ilx_fs_stat_at(int dirfd, const char *guest, void *buf, int kind)
{
    /* The *at variant needs the /proc & /sys hook too (for ls -l, lscpu,
       ul_path_open/fstatat on materialized synthetic dirfds). */
    char pj[2048];
    guest = proc_join_at(dirfd, guest, pj, sizeof pj);
    if (guest && guest[0] == '/' && ilx_proc_match(guest))
        return ilx_fs_stat(guest, buf, kind, 0);
#ifdef ILX_MOD_AUDIO
    if (guest && guest[0] == '/' && ilx_audio_match_path(guest))
        return ilx_fs_stat(guest, buf, kind, 0);
#endif
    char host[2048];
    int e = ilx_fs_path_at_ex(dirfd, guest, host, sizeof host, kind != 1);
    if (e) return e;
    /* host is a host path already (from F_GETPATH, or the share/cwd rule) */
    return ilx_fs_stat_host(host, buf, kind);
}

long ilx_fs_stat(const char *guest, void *buf, int kind, int fd)
{
    struct stat s;
    int r;
    /* Synthetic /proc: materialize it just far enough to stat, so that
       `test -e /proc/self/stat` agrees with open(). */
    char pj[2048];
    guest = proc_join(guest, pj, sizeof pj);
    if (kind != 2 && guest && strcmp(guest, "/dev/kmsg") == 0) {
        char host[2048];
        if (ilx_fs_path("/tmp/.ilx-kmsg", host, sizeof host) == 0) {
            int tfd = open(host, O_RDONLY | O_CREAT, 0644);
            if (tfd >= 0) {
                r = fstat(tfd, &s);
                close(tfd);
                if (r == 0) {
                    s.st_mode = (s.st_mode & ~S_IFMT) | S_IFCHR;
                    stat_to_linux(&s, (struct lx_stat *)buf);
                    return 0;
                }
            }
        }
    }
#ifdef ILX_MOD_AUDIO
    if (kind != 2 && guest) {
        int ak = ilx_audio_match_path(guest);
        if (ak) {
            memset(&s, 0, sizeof s);
            s.st_mode  = S_IFCHR | 0666;
            s.st_nlink = 1;
            s.st_rdev  = (dev_t)((14 << 8) | (ak == 2 ? 0 : 3));
            s.st_ino   = (ino_t)(0x710000ULL + (uint64_t)ak);
            stat_to_linux(&s, (struct lx_stat *)buf);
            return 0;
        }
    }
#endif
    if (kind != 2 && guest && guest[0] == '/' && ilx_proc_match(guest)) {
        if (!ilx_proc_exists(guest)) return -ILX_ENOENT;
        if (kind == 1 /* lstat */ && ilx_proc_is_link(guest)) {
            struct stat ls;
            memset(&ls, 0, sizeof ls);
            ls.st_mode = S_IFLNK | 0777;
            ls.st_nlink = 1;
            stat_to_linux(&ls, (struct lx_stat *)buf);
            return 0;
        }
        long tfd = ilx_proc_open(guest, 0, 0);
        if (tfd < 0) {
            /* a symlink or a directory we materialized lazily */
            struct stat ls;
            memset(&ls, 0, sizeof ls);
            ls.st_mode = S_IFLNK | 0777;
            ls.st_nlink = 1;
            stat_to_linux(&ls, (struct lx_stat *)buf);
            return 0;
        }
        r = fstat((int)tfd, &s);
        ilx_proc_closed((int)tfd);
        close((int)tfd);
        if (r != 0) return -(long)errno;
        /* Distinct virtual st_dev for /proc (5) and /sys (6) so systemd/path_is_mount_point
           recognizes them as mounted filesystems separate from "/". */
        s.st_dev = (strncmp(guest, "/sys", 4) == 0) ? (dev_t)6 : (dev_t)5;
        stat_to_linux(&s, (struct lx_stat *)buf);
        return 0;
    }
    if (kind == 2) {
#ifdef ILX_MOD_AUDIO
        if (ilx_audio_is(fd)) {
            memset(&s, 0, sizeof s);
            s.st_mode  = S_IFCHR | 0666;
            s.st_nlink = 1;
            s.st_rdev  = (dev_t)((14 << 8) | 3);
            s.st_ino   = 0x710001ULL;
            stat_to_linux(&s, (struct lx_stat *)buf);
            return 0;
        }
#endif
        r = fstat(fd, &s);
        if (r != 0) return -(long)errno;
        const char *pd = ilx_proc_dir_path(fd);
        if (pd && strncmp(pd, "/proc", 5) == 0) s.st_dev = (dev_t)5;
        else if (pd && strncmp(pd, "/sys", 4) == 0) s.st_dev = (dev_t)6;
        stat_to_linux(&s, (struct lx_stat *)buf);
        return 0;
    }
    char host[2048];
    int e = (kind == 1) ? ilx_fs_path_nofollow(guest, host, sizeof host)
                        : ilx_fs_path(guest, host, sizeof host);
    if (e) return e;
    return ilx_fs_stat_host(host, buf, kind);
}

/*
 * stat() a path that is *already* a host path -- the result of resolving a
 * relative name against a directory descriptor, which came back from the kernel
 * absolute.  It must not go through ilx_fs_path() again: that would prepend the
 * root a second time, and with a separated filesystem nothing rescues it (the
 * overlay used to, by falling through to the host whenever the re-rooted path did
 * not exist -- and it stopped the moment the guest had a /Users/tom of its own,
 * which is exactly when `ls /host/Users/tom` started listing names it could not
 * stat).
 */
long ilx_fs_stat_host(const char *host, void *buf, int kind)
{
    struct stat s;
    int r = (kind == 1) ? lstat(host, &s) : stat(host, &s);
    if (r != 0) return -(long)errno;
    stat_to_linux(&s, (struct lx_stat *)buf);
    return 0;
}

/* ---------------------------------------------------------------- open */
/* Linux and Darwin open flags differ in a few places that matter. */
#define LX_O_CREAT      0100
#define LX_O_EXCL       0200
#define LX_O_TRUNC      01000
#define LX_O_APPEND     02000
#define LX_O_NONBLOCK   04000
#ifdef __aarch64__
/* Linux aarch64 overrides O_DIRECTORY and O_NOFOLLOW (arch/arm64/include/uapi/asm/fcntl.h). */
#define LX_O_DIRECTORY  040000
#define LX_O_NOFOLLOW   0100000
#else
#define LX_O_DIRECTORY  0200000
#define LX_O_NOFOLLOW   0400000
#endif
#define LX_O_CLOEXEC    02000000
#define LX_O_SYNC       04010000

long ilx_fs_open(const char *guest, int lxflags, int mode)
{
    return ilx_fs_open_at(-100 /* AT_FDCWD */, guest, lxflags, mode);
}

long ilx_fs_open_at(int dirfd, const char *guest, int lxflags, int mode)
{
    char pj[2048];
    guest = proc_join_at(dirfd, guest, pj, sizeof pj);
    if (guest && strcmp(guest, "/dev/kmsg") == 0) {
        char host[2048];
        if (ilx_fs_path("/tmp/.ilx-kmsg", host, sizeof host) == 0) {
            int f = (lxflags & 3);
            if (f != O_RDONLY) f |= O_CREAT | O_APPEND;
            else               f |= O_CREAT;
            int fd = open(host, f, 0644);
            return fd < 0 ? -(long)errno : fd;
        }
        return -ILX_ENOENT;
    }
    if (guest && strcmp(guest, "/dev/full") == 0) {
        int fd = open("/dev/zero", O_RDWR);
        if (fd < 0) return -(long)errno;
        ilx_full_register(fd);
        return fd;
    }
#ifdef ILX_MOD_AUDIO
    if (guest && ilx_audio_match_path(guest))
        return ilx_audio_open(guest, lxflags);
#endif
    /* /proc and /sys are synthesized (src/proc.c); intercept before any path
       translation (including relative openat on a synthetic dirfd, used by lscpu). */
    if (guest && guest[0] == '/' && ilx_proc_match(guest)) {
        long fd = ilx_proc_open(guest, lxflags, mode);
        if (fd >= 0) return fd;
        if (fd != -2) return fd;                  /* a real error */
    }
    char host[2048];
    int follow = !(lxflags & LX_O_NOFOLLOW) &&
                 !((lxflags & LX_O_CREAT) && (lxflags & LX_O_EXCL));
    int e = ilx_fs_path_at_ex(dirfd, guest, host, sizeof host, follow);
    if (e) return e;

    /* A creation whose spelling collides case-insensitively with an existing
       entry must not alias it (see ilx_fs_case_create). */
    if (lxflags & LX_O_CREAT) ilx_fs_case_create(host, sizeof host);

    int f = lxflags & 3;                        /* O_RDONLY/WRONLY/RDWR match */
    if (lxflags & LX_O_CREAT)     f |= O_CREAT;
    if (lxflags & LX_O_EXCL)      f |= O_EXCL;
    if (lxflags & LX_O_TRUNC)     f |= O_TRUNC;
    if (lxflags & LX_O_APPEND)    f |= O_APPEND;
    if (lxflags & LX_O_NONBLOCK)  f |= O_NONBLOCK;
    if (lxflags & LX_O_DIRECTORY) f |= O_DIRECTORY;
    if (lxflags & LX_O_NOFOLLOW)  f |= O_NOFOLLOW;
    if (lxflags & LX_O_CLOEXEC)   f |= O_CLOEXEC;

    int fd = open(host, f, mode);
    if (fd < 0) return -(long)errno;
    return fd;
}

long ilx_fs_readlink(const char *guest, char *buf, size_t n)
{
    char pj[2048];
    guest = proc_join(guest, pj, sizeof pj);
    if (guest && guest[0] == '/' && ilx_proc_match(guest)) {
        int r = ilx_proc_readlink(guest, buf, n);
        if (r == 0) return (long)strlen(buf);
        return -22 /* EINVAL: not a symlink */;
    }
    char host[2048];
    int e = ilx_fs_path_nofollow(guest, host, sizeof host);
    if (e) return e;
    ssize_t r = readlink(host, buf, n);
    return r < 0 ? -(long)errno : (long)r;
}

long ilx_fs_readlink_at(int dirfd, const char *guest, char *buf, size_t n)
{
    char pj[2048];
    guest = proc_join_at(dirfd, guest, pj, sizeof pj);
    if (dirfd == -100 /* AT_FDCWD */ || (guest && guest[0] == '/'))
        return ilx_fs_readlink(guest, buf, n);
    char host[2048];
    int e = ilx_fs_path_at_ex(dirfd, guest, host, sizeof host, 0);
    if (e) return e;
    ssize_t r = readlink(host, buf, n);
    return r < 0 ? -(long)errno : (long)r;
}

long ilx_fs_access_at(int dirfd, const char *guest, int mode)
{
    char pj[2048];
    guest = proc_join_at(dirfd, guest, pj, sizeof pj);
    if (guest && guest[0] == '/' && ilx_proc_match(guest))
        return ilx_proc_exists(guest) ? 0 : -ILX_ENOENT;
#ifdef ILX_MOD_AUDIO
    if (guest && guest[0] == '/' && ilx_audio_match_path(guest))
        return 0;
#endif
    char host[2048];
    int e = ilx_fs_path_at(dirfd, guest, host, sizeof host);
    if (e) return e;
    return access(host, mode) == 0 ? 0 : -(long)errno;
}

long ilx_fs_access(const char *guest, int mode)
{
    return ilx_fs_access_at(-100 /* AT_FDCWD */, guest, mode);
}

/* ------------------------------------------------------------ getdents64 */
/*
 * The raw record layout Darwin's getdirentries64 hands back does not match the
 * struct dirent in its own headers (probe9 dumps it), so rather than guess we
 * let libc read the directory and re-serialise into Linux's
 * struct linux_dirent64:
 *
 *   Linux : ino(8) off(8) reclen(2) type(1) name[NUL]
 *
 * libc is usable here because the trap handler has already swapped %gs back to
 * the Darwin TCB.  tell/seekdir keep the position honest when a record does not
 * fit in the caller's buffer.
 */
#include <dirent.h>

#define ILX_MAX_DIRS 32
static struct { int fd; DIR *d; } g_dirs[ILX_MAX_DIRS];

static DIR *dir_for(int fd)
{
    for (int i = 0; i < ILX_MAX_DIRS; i++)
        if (g_dirs[i].d && g_dirs[i].fd == fd) return g_dirs[i].d;

    /* fdopendir() is not declared in the 10.8 SDK, and an implicit declaration
       returns int -- which truncates the DIR* and corrupts everything after it.
       Darwin can tell us the fd's path instead; opendir() from there. */
    char path[1024];
    if (fcntl(fd, F_GETPATH, path) < 0) return NULL;
    DIR *d = opendir(path);
    if (!d) return NULL;
    for (int i = 0; i < ILX_MAX_DIRS; i++)
        if (!g_dirs[i].d) { g_dirs[i].fd = fd; g_dirs[i].d = d; return d; }
    closedir(d);
    errno = EMFILE;
    return NULL;
}

/* getdents64 and close both need to let go of the DIR when the guest is done. */
void ilx_fs_forget(int fd)
{
    for (int i = 0; i < ILX_MAX_DIRS; i++)
        if (g_dirs[i].d && g_dirs[i].fd == fd) { closedir(g_dirs[i].d); g_dirs[i].d = NULL; }
}

static long getdents_from(DIR *d, void *buf, size_t len)
{
    unsigned char *out = (unsigned char *)buf;
    size_t used = 0;
    for (;;) {
        long here = telldir(d);
        errno = 0;
        struct dirent *e = readdir(d);
        if (!e) return used ? (long)used : (errno ? -(long)errno : 0);

        char dem[300];
        const char *name = e->d_name;
        if (case_demangle(e->d_name, dem, sizeof dem)) name = dem;
        size_t namlen = strlen(name);
        size_t need = (19 + namlen + 1 + 7) & ~7UL;
        if (used + need > len) { if (here >= 0) seekdir(d, here); return (long)used; }

        unsigned char *r = out + used;
        *(uint64_t *)(r + 0)  = (uint64_t)e->d_ino;
        *(int64_t  *)(r + 8)  = (int64_t)(used + need);   /* cookie for the next one */
        *(uint16_t *)(r + 16) = (uint16_t)need;
        r[18] = (unsigned char)e->d_type;                 /* DT_* match Linux */
        memcpy(r + 19, name, namlen);
        memset(r + 19 + namlen, 0, need - 19 - namlen);
        used += need;
    }
}

/* The listing of that directory, materialized once per read-through: the guest
   never open()s it (it is its cwd), so the cursor has to be kept here, and a
   fresh copy per call would restart the listing and make `ls` loop forever. */
static DIR *g_proc_cwd_dir;

/* Signal-safe check used by the lseek(fd, 0, SEEK_SET) fast path so
   rewinddir() resets cached DIR* streams without slowing regular file seeks. */
int ilx_fs_is_dir_cached(int fd)
{
    if (g_proc_cwd_dir && fd == g_proc_cwd_fd) return 1;
    for (int i = 0; i < ILX_MAX_DIRS; i++)
        if (g_dirs[i].d && g_dirs[i].fd == fd) return 1;
    return 0;
}

void ilx_fs_rewind_dir(int fd)
{
    if (g_proc_cwd_dir && fd == g_proc_cwd_fd) {
        closedir(g_proc_cwd_dir);
        g_proc_cwd_dir = NULL;
    }
    for (int i = 0; i < ILX_MAX_DIRS; i++) {
        if (g_dirs[i].d && g_dirs[i].fd == fd) {
            rewinddir(g_dirs[i].d);
        }
    }
}

long ilx_fs_getdents64(int fd, void *buf, size_t len)
{
    /* The directory the guest chdir()d into when it went into a synthetic /proc
       tree is an empty placeholder (see ilx_fs_set_proc_cwd): its content is
       generated from the path, so reading it goes through the synthesizer. */
    const char *pcwd = ilx_fs_proc_cwd();
    if (pcwd && fd == g_proc_cwd_fd) {
        if (!g_proc_cwd_dir) {
            long tmp = ilx_proc_open(pcwd, 0200000 /* O_DIRECTORY */, 0);
            if (tmp < 0) return tmp;
            /* fdopendir() is not declared in the 10.8 SDK and an implicit
               declaration returns int, which truncates the DIR* -- the trap
               dir_for() documents.  Ask the kernel for the path instead.  The
               materialized tree is deliberately left on disk: it is removed
               when the guest closes the descriptor, and closing this one here
               would take the listing away from the readdir() below. */
            char path[1024];
            if (fcntl((int)tmp, F_GETPATH, path) != 0) { close((int)tmp); return -(long)errno; }
            g_proc_cwd_dir = opendir(path);
            close((int)tmp);
            if (!g_proc_cwd_dir) return -(long)errno;
        }
        long r = getdents_from(g_proc_cwd_dir, buf, len);
        if (r <= 0) { closedir(g_proc_cwd_dir); g_proc_cwd_dir = NULL; }
        return r;
    }
    DIR *d = dir_for(fd);
    if (!d) return -(long)errno;
    return getdents_from(d, buf, len);
}

/* ---------------------------------------------------------------- statx */
/*
 * Newer coreutils use statx(); translate it onto the same Darwin stat we already
 * have.  Layout per <linux/stat.h>.
 */
struct lx_statx_ts { int64_t sec; uint32_t nsec; int32_t __res; };

static void statx_fill(const struct lx_stat *lp, void *buf)
{
    const struct lx_stat l = *lp;
    unsigned char *b = (unsigned char *)buf;
    memset(b, 0, 256);
    *(uint32_t *)(b + 0)   = 0x7ff;                    /* what we filled in */
    *(uint32_t *)(b + 4)   = (uint32_t)l.st_blksize;
    *(uint32_t *)(b + 16)  = (uint32_t)l.st_nlink;
    *(uint32_t *)(b + 20)  = l.st_uid;
    *(uint32_t *)(b + 24)  = l.st_gid;
    *(uint16_t *)(b + 28)  = (uint16_t)l.st_mode;
    *(uint64_t *)(b + 32)  = l.st_ino;
    *(uint64_t *)(b + 40)  = (uint64_t)l.st_size;
    *(uint64_t *)(b + 48)  = (uint64_t)l.st_blocks;
    ((struct lx_statx_ts *)(b + 64))->sec  = l.st_atime_sec;
    ((struct lx_statx_ts *)(b + 64))->nsec = (uint32_t)l.st_atime_nsec;
    ((struct lx_statx_ts *)(b + 96))->sec  = l.st_ctime_sec;
    ((struct lx_statx_ts *)(b + 96))->nsec = (uint32_t)l.st_ctime_nsec;
    ((struct lx_statx_ts *)(b + 112))->sec  = l.st_mtime_sec;
    ((struct lx_statx_ts *)(b + 112))->nsec = (uint32_t)l.st_mtime_nsec;
    *(uint32_t *)(b + 136) = (uint32_t)(l.st_dev >> 8);   /* major */
    *(uint32_t *)(b + 140) = (uint32_t)(l.st_dev & 0xff);
}

long ilx_fs_statx(const char *guest, void *buf, int kind)
{
    struct lx_stat l;
    long r = ilx_fs_stat(guest, &l, kind, 0);
    if (r < 0) return r;
    statx_fill(&l, buf);
    return 0;
}

long ilx_fs_statx_at(int dirfd, const char *guest, void *buf, int kind)
{
    struct lx_stat l;
    long r = ilx_fs_stat_at(dirfd, guest, &l, kind);
    if (r < 0) return r;
    statx_fill(&l, buf);
    return 0;
}

long ilx_fs_statx_fd(int fd, void *buf)
{
    struct lx_stat l;
    long r = ilx_fs_stat(NULL, &l, 2, fd);
    if (r < 0) return r;
    statx_fill(&l, buf);
    return 0;
}

/* ------------------------------------------------------------------ locks --
 *
 * flock(2) is a passthrough: LOCK_SH/EX/NB/UN are 1/2/4/8 on both systems.
 * fcntl() locking is not -- the commands (F_GETLK 5/6/7 vs 7/8/9 here), the
 * lock types (F_RDLCK/F_WRLCK 0/1 vs 1/3) and `struct flock` itself all differ:
 *
 *      linux   {short type@0; short whence@2; off_t start@8; off_t len@16; pid_t pid@24}  32 bytes
 *      darwin  {off_t start@0; off_t len@8; pid_t pid@16; short type@20; short whence@22} 24 bytes
 *
 * (both measured with a probe compiled on each system).  Lockfiles are how a
 * great deal of command-line software decides who owns what -- `flock`, apt,
 * editors, cron -- so this is worth getting exactly right rather than
 * approximately.  Deleting a lock rather than translating it would be worse
 * than not having it: two processes would both believe they hold it.
 */
#define LX_LOCK_SH 1
#define LX_LOCK_EX 2
#define LX_LOCK_NB 4
#define LX_LOCK_UN 8

#define LX_F_GETLK  5
#define LX_F_SETLK  6
#define LX_F_SETLKW 7

#define LX_F_RDLCK 0
#define LX_F_WRLCK 1
#define LX_F_UNLCK 2

#define DW_F_GETLK  7
#define DW_F_SETLK  8
#define DW_F_SETLKW 9

#define DW_F_RDLCK 1
#define DW_F_WRLCK 3
#define DW_F_UNLCK 2

struct lx_flock { int16_t type; int16_t whence; int32_t pad; int64_t start; int64_t len; int32_t pid; int32_t pad2; };
struct dw_flock { int64_t start; int64_t len; int32_t pid; int16_t type; int16_t whence; };

static int lk_type_to_dw(int t) { return t == LX_F_RDLCK ? DW_F_RDLCK : t == LX_F_WRLCK ? DW_F_WRLCK : DW_F_UNLCK; }
static int lk_type_to_lx(int t) { return t == DW_F_RDLCK ? LX_F_RDLCK : t == DW_F_WRLCK ? LX_F_WRLCK : LX_F_UNLCK; }

long ilx_fs_flock(int fd, int op)
{
    /* The constants agree, so this is a straight call -- with one wrinkle:
       Darwin's flock() takes the operation as its second argument the same way,
       so no translation is needed at all. */
    return ilx_raw3(ILX_CLASS_UNIX | 131 /* flock */, fd, op, 0);
}

/* cmd is a Linux F_GETLK/F_SETLK/F_SETLKW; arg points at a Linux struct flock. */
long ilx_fs_fcntl_lock(int fd, int cmd, uint64_t arg)
{
    if (!arg) return -ILX_EINVAL;
    struct lx_flock l;
    memcpy(&l, (const void *)(uintptr_t)arg, sizeof l);
    struct dw_flock d;
    d.start = l.start; d.len = l.len; d.pid = l.pid;
    d.type = (int16_t)lk_type_to_dw(l.type);
    d.whence = l.whence;

    int dwcmd = (cmd == LX_F_GETLK) ? DW_F_GETLK : (cmd == LX_F_SETLK) ? DW_F_SETLK : DW_F_SETLKW;
    long r = ilx_raw3(ILX_CLASS_UNIX | 92 /* fcntl */, fd, dwcmd, (long)(uintptr_t)&d);
    if (r < 0) return r;
    if (cmd == LX_F_GETLK) {          /* Darwin fills the struct back in */
        l.type = (int16_t)lk_type_to_lx(d.type);
        l.whence = d.whence;
        l.start = d.start; l.len = d.len; l.pid = d.pid;
        memcpy((void *)(uintptr_t)arg, &l, sizeof l);
    }
    return 0;
}
