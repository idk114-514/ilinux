/*
 * proc.c - /proc, synthesized.
 *
 * Nothing on Darwin looks like procfs, so the guest gets a synthetic one.  The
 * shape of the implementation matters more than it looks: rather than
 * intercepting read()/stat()/getdents() on magic descriptors, a /proc path is
 * *materialized* -- the content is generated and written to an unlinked temp
 * file (a directory gets a temp directory with the right entries and symlinks
 * in it), and that file's descriptor is handed to the guest.  Then seek, stat,
 * fstat, dup, getdents and close all behave exactly as a real procfs file
 * would, with no special cases anywhere else in the runtime.
 *
 * The content is generated at open time, so /proc/self/stat is live: it is
 * built from getrusage(), task_info() and the runtime's own state.  Processes
 * are enumerated with sysctl and filtered to those running this same ilinux
 * binary, so `ps` in the guest lists the guest's processes and nothing else.
 */
#include "ilx.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <time.h>
#include <sys/time.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <sys/resource.h>
#include <mach/mach.h>
#include <libproc.h>
#include <sys/utsname.h>
#include <dirent.h>

/* The guest's own argv/environ, saved by main.c when the stack is built (and
   rebuilt on every exec, since exec re-runs main). */
extern char **ilx_guest_argv;
extern int    ilx_guest_argc;
extern char **ilx_guest_envp;

/* trap.c */
void ilx_clock_monotonic(int64_t *sec, int64_t *nsec);
uint64_t ilx_guest_tp_get(void);
/* sig.c */
uint64_t ilx_sig_blocked(void);
uint64_t ilx_sig_ignored(void);
uint64_t ilx_sig_caught(void);
/* loader.c */
void ilx_guest_image(uint64_t *base, uint64_t *end, const char **interp, uint64_t *interp_base);
/* fs.c */
const char *ilx_fs_exec(void);

#define LX_PID_MAX 4194304

/* ------------------------------------------------------------ small talk */

typedef struct { char *p; size_t len, cap; } buf;

static void bput(buf *b, const char *s, size_t n)
{
    if (b->len + n + 1 > b->cap) {
        size_t nc = b->cap ? b->cap * 2 : 4096;
        while (nc < b->len + n + 1) nc *= 2;
        char *np = realloc(b->p, nc);
        if (!np) return;
        b->p = np; b->cap = nc;
    }
    memcpy(b->p + b->len, s, n);
    b->len += n;
    b->p[b->len] = 0;
}

static void bprintf(buf *b, const char *fmt, ...)
{
    char tmp[4096];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(tmp, sizeof tmp, fmt, ap);
    va_end(ap);
    if (n > 0) bput(b, tmp, (size_t)(n < (int)sizeof tmp ? n : (int)sizeof tmp - 1));
}

/* --------------------------------------------------------- host numbers */

void ilx_host_mem(uint64_t *total, uint64_t *free_kb, uint64_t *avail_kb);
void ilx_host_mem(uint64_t *total, uint64_t *free_kb, uint64_t *avail_kb)
{
    uint64_t a, i, w;
    ilx_host_vm(total, free_kb, avail_kb, &a, &i, &w);
}

/* The full Darwin picture: /proc/meminfo needs more than three numbers to be
   self-consistent (the old Active was a copy of MemAvailable and Cached was
   Total-Available, so Free+Cached said nothing). */
void ilx_host_vm(uint64_t *total, uint64_t *free_kb, uint64_t *avail_kb,
                 uint64_t *active_kb, uint64_t *inactive_kb, uint64_t *wired_kb)
{
    uint64_t memsize = 0;
    size_t sz = sizeof memsize;
    if (sysctlbyname("hw.memsize", &memsize, &sz, NULL, 0) != 0) memsize = 0;
    vm_statistics_data_t vm;
    mach_msg_type_number_t cnt = HOST_VM_INFO_COUNT;
    uint64_t free_pages = 0, inactive = 0, speculative = 0, active = 0, wire = 0;
    if (host_statistics(mach_host_self(), HOST_VM_INFO, (host_info_t)&vm, &cnt) == KERN_SUCCESS) {
        free_pages = vm.free_count;
        inactive = vm.inactive_count;
        speculative = vm.speculative_count;
        active = vm.active_count;
        wire = vm.wire_count;
    }
    vm_size_t page = 4096;
    host_page_size(mach_host_self(), &page);
    uint64_t kb = (uint64_t)page / 1024;
    *total = memsize;
    *free_kb  = free_pages * kb;
    *inactive_kb = (inactive + speculative) * kb;
    *avail_kb = (free_pages + inactive + speculative) * kb;
    *active_kb = active * kb;
    *wired_kb = wire * kb;
}

static void host_cpu_model(char *out, size_t n)
{
    size_t sz = n;
    if (sysctlbyname("machdep.cpu.brand_string", out, &sz, NULL, 0) != 0) {
        sz = n;
        if (sysctlbyname("hw.model", out, &sz, NULL, 0) != 0) snprintf(out, n, "unknown");
    }
}

/* One CPU count for every consumer: /proc/cpuinfo, sched_getaffinity,
   /proc/<pid>/status's mask, and through glibc sysconf()'s nproc.  The three
   used to disagree (8 in cpuinfo, 2 in getaffinity, 1 in status). */
int ilx_cpu_count(void)
{
    int n = 0;
    size_t sz = sizeof n;
    if (sysctlbyname("hw.logicalcpu", &n, &sz, NULL, 0) != 0 || n <= 0) {
        sz = sizeof n;
        if (sysctlbyname("hw.ncpu", &n, &sz, NULL, 0) != 0 || n <= 0) n = 1;
    }
    if (n > 64) n = 64;
    return n;
}

static int host_ncpu(void) { return ilx_cpu_count(); }

static int sysctl_int(const char *name, int def)
{
    int v = def;
    size_t sz = sizeof v;
    if (sysctlbyname(name, &v, &sz, NULL, 0) != 0) return def;
    return v;
}

static uint64_t sysctl_u64(const char *name, uint64_t def)
{
    uint64_t v = def;
    size_t sz = sizeof v;
    if (sysctlbyname(name, &v, &sz, NULL, 0) != 0) return def;
    return v;
}

static void sysctl_str(const char *name, char *out, size_t n, const char *def)
{
    size_t sz = n;
    if (sysctlbyname(name, out, &sz, NULL, 0) != 0 || !out[0])
        snprintf(out, n, "%s", def);
}

static double host_loadavg(void)
{
    double l[3] = { 0, 0, 0 };
    getloadavg(l, 3);
    return l[0];
}

/* ----------------------------------------------------- this process ---- */

typedef struct {
    long pid, ppid, pgrp, sid;
    uint64_t utime_ms, stime_ms, start_s, vsize, rss_pages;
    char comm[64];
} pinfo;

/* Resident/virtual size of any process owned by this user (libproc knows; a
   task port would need privileges). */
static void proc_sizes(long pid, uint64_t *vsize, uint64_t *rss_pages)
{
    struct proc_taskinfo ti;
    *vsize = 0; *rss_pages = 0;
    if (proc_pidinfo((int)pid, PROC_PIDTASKINFO, 0, &ti, sizeof ti) == (int)sizeof ti) {
        *vsize = ti.pti_virtual_size;
        *rss_pages = ti.pti_resident_size / 4096;
    }
}

static void proc_sizes(long pid, uint64_t *vsize, uint64_t *rss_pages);

static void self_info(pinfo *pi)
{
    memset(pi, 0, sizeof *pi);
    pi->pid = (long)getpid();
    pi->ppid = (long)getppid();
    pi->pgrp = (long)getpgrp();
    pi->sid = (long)getsid(0);
    struct rusage ru;
    memset(&ru, 0, sizeof ru);
    if (getrusage(RUSAGE_SELF, &ru) == 0) {
        pi->utime_ms = (uint64_t)ru.ru_utime.tv_sec * 1000 + (uint64_t)(ru.ru_utime.tv_usec / 1000);
        pi->stime_ms = (uint64_t)ru.ru_stime.tv_sec * 1000 + (uint64_t)(ru.ru_stime.tv_usec / 1000);
    }
    struct timeval bt;
    int mib[4] = { CTL_KERN, KERN_PROC, KERN_PROC_PID, (int)getpid() };
    struct kinfo_proc kp;
    size_t ksz = sizeof kp;
    if (sysctl(mib, 4, &kp, &ksz, NULL, 0) == 0 && ksz) {
        bt = kp.kp_proc.p_starttime;
        pi->start_s = (uint64_t)bt.tv_sec;
    } else pi->start_s = (uint64_t)time(NULL);

    proc_sizes(pi->pid, &pi->vsize, &pi->rss_pages);   /* libproc, same user */
    /* comm is the executed image's name, not the argv[0] the program chose
       (busybox's `sh` is still comm "busybox" on Linux).  g_exec is exactly
       that image, and its basename is what ps expects to see without the
       {braces} that procps prints when comm and cmdline disagree. */
    const char *ex = ilx_fs_exec();
    const char *slash = ex ? strrchr(ex, '/') : NULL;
    if (ex && ex[0]) snprintf(pi->comm, sizeof pi->comm, "%s", slash ? slash + 1 : ex);
    else {
        const char *name = ilx_guest_argv && ilx_guest_argv[0] ? ilx_guest_argv[0] : "?";
        slash = strrchr(name, '/');
        snprintf(pi->comm, sizeof pi->comm, "%s", slash ? slash + 1 : name);
    }
}

/* Bytes of a NUL-separated vector, ending with an extra NUL. */
static void put_vector(buf *b, char **v)
{
    if (!v) { bput(b, "", 1); return; }
    for (int i = 0; v[i]; i++) { bput(b, v[i], strlen(v[i])); bput(b, "", 1); }
    bput(b, "", 1);
}

/* ------------------------------------------------------ process list ---- */

typedef struct { long pid; long ppid; char comm[64]; } plist_ent;

/* Every process running *this* ilinux binary is a guest process: the guest's
   pids are Darwin pids, so `ps` sees exactly the right set. */
static int proc_list(plist_ent *out, int max)
{
    int mib[4] = { CTL_KERN, KERN_PROC, KERN_PROC_ALL, 0 };
    size_t sz = 0;
    if (sysctl(mib, 4, NULL, &sz, NULL, 0) != 0) return 0;
    struct kinfo_proc *kp = malloc(sz);
    if (!kp) return 0;
    if (sysctl(mib, 4, kp, &sz, NULL, 0) != 0) { free(kp); return 0; }
    int n = (int)(sz / sizeof *kp);
    char me[1024];
    uint32_t mesz = sizeof me;
    _NSGetExecutablePath(me, &mesz);
    const char *mename = strrchr(me, '/');
    mename = mename ? mename + 1 : me;

    int cnt = 0;
    for (int i = 0; i < n && cnt < max; i++) {
        const char *name = kp[i].kp_proc.p_comm;
        if (strcmp(name, mename) != 0) continue;
        out[cnt].pid = (long)kp[i].kp_proc.p_pid;
        out[cnt].ppid = (long)kp[i].kp_eproc.e_ppid;
        snprintf(out[cnt].comm, sizeof out[cnt].comm, "%s", name);
        cnt++;
    }
    free(kp);
    return cnt;
}

int ilx_proc_count(void)
{
    plist_ent pl[512];
    return proc_list(pl, 512);
}

/* The guest's argv for another one of our processes: the real command line is
   [ilinux, <host path>, guest args...], so drop the first two and turn the host
   path back into the guest path it came from. */
static void guest_cmdline(long pid, buf *b)
{
    /* KERN_PROCARGS2 has to be fetched in ONE call with a generous buffer: the
       usual "ask for the size, then fetch" dance returns a buffer that is all
       zeros apart from argc (measured), which showed up as binary garbage in
       ps's COMMAND column.  Layout:
            int argc; char exec_path\0; padding; argv[0]\0 argv[1]\0 ... env...
       The real command line is [ilinux, <host path>, guest args...], so argv[0]
       and argv[1] are ours and the rest is what the guest asked for -- with the
       host path turned back into the guest path it stands for. */
    size_t sz = 64 * 1024;
    char *args = calloc(1, sz);
    if (!args) return;
    int mib[3] = { CTL_KERN, KERN_PROCARGS2, (int)pid };
    if (sysctl(mib, 3, args, &sz, NULL, 0) != 0 || sz < sizeof(int)) { free(args); return; }

    int argc = 0;
    memcpy(&argc, args, sizeof argc);
    if (argc <= 0 || argc > 4096) { free(args); return; }

    char *p = args + sizeof argc;
    char *end = args + sz;
    p += strnlen(p, (size_t)(end - p)) + 1;      /* exec path */
    while (p < end && !*p) p++;                  /* padding   */

    const char *root = ilx_fs_root();
    size_t rl = root ? strlen(root) : 0;
    for (int i = 0; i < argc && p < end; i++) {
        size_t len = strnlen(p, (size_t)(end - p));
        if (i == 0) {
            /* argv[0] is ilinux itself */
        } else if (i == 1) {
            const char *show = p;
            if (rl && strncmp(p, root, rl) == 0 && p[rl] == '/') show = p + rl;
            bput(b, show, strlen(show));
            bput(b, "", 1);
        } else {
            bput(b, p, len);
            bput(b, "", 1);
        }
        p += len + 1;
    }
    if (!b->len) bput(b, "", 1);
    free(args);
}

/* Is this pid one of our own processes?  Every guest process is a re-exec of
   this runtime, so Darwin's comm (the executable's basename) is our binary's --
   the same test proc_list() uses to decide what /proc lists.  It matters here
   because the guest's /proc also answers for *host* pids that appear in a
   parent chain (fastfetch walks ppid to find the terminal).  Treating such a
   pid as ours read its real argv[1]: for Terminal.app that is Apple's
   `-psn_0_122910` LaunchServices argument, and fastfetch printed exactly that
   as the terminal name. */
static int is_our_process(const struct kinfo_proc *kp)
{
    if (!kp) return 0;
    char me[1024];
    uint32_t mesz = sizeof me;
    if (_NSGetExecutablePath(me, &mesz) != 0) return 0;
    const char *slash = strrchr(me, '/');
    const char *name = slash ? slash + 1 : me;
    return strcmp(kp->kp_proc.p_comm, name) == 0;
}

static int proc_is_ours(long pid)
{
    int mib[4] = { CTL_KERN, KERN_PROC, KERN_PROC_PID, (int)pid };
    struct kinfo_proc kp; size_t ksz = sizeof kp;
    if (sysctl(mib, 4, &kp, &ksz, NULL, 0) != 0 || !ksz) return 0;
    return is_our_process(&kp);
}

/* comm for another one of our processes: basename of the guest image, which
   is argv[1] of the real (Darwin) command line.  Same KERN_PROCARGS2 layout
   as guest_cmdline.  Without this every process's comm was the runtime's own
   binary name and procps printed "{ilinux}" next to every line. */
static void guest_comm(long pid, char *out, size_t n)
{
    out[0] = 0;
    size_t sz = 64 * 1024;
    char *args = calloc(1, sz);
    if (!args) return;
    int mib[3] = { CTL_KERN, KERN_PROCARGS2, (int)pid };
    if (sysctl(mib, 3, args, &sz, NULL, 0) != 0 || sz < sizeof(int)) { free(args); return; }
    int argc = 0;
    memcpy(&argc, args, sizeof argc);
    if (argc < 2 || argc > 4096) { free(args); return; }
    char *p = args + sizeof argc;
    char *end = args + sz;
    p += strnlen(p, (size_t)(end - p)) + 1;      /* exec path */
    while (p < end && !*p) p++;                  /* padding   */
    for (int i = 0; i < argc && p < end; i++) {
        size_t len = strnlen(p, (size_t)(end - p));
        if (i == 1) {
            const char *slash = strrchr(p, '/');
            snprintf(out, n, "%s", slash ? slash + 1 : p);
            break;
        }
        p += len + 1;
    }
    free(args);
}

/* ----------------------------------------------------------- tty name -- */

static void tty_name(int fd, char *out, size_t n)
{
    struct stat st;
    if (fstat(fd, &st) == 0) {
        if (S_ISSOCK(st.st_mode)) { snprintf(out, n, "socket:[%d]", fd); return; }
        if (S_ISFIFO(st.st_mode)) { snprintf(out, n, "pipe:[%d]", fd); return; }
    }
    char path[1024];
    if (fcntl(fd, F_GETPATH, path) == 0) { snprintf(out, n, "%s", path); return; }
    snprintf(out, n, "/dev/fd/%d", fd);
}

static int fd_is_symlink_path(const char *p, long *fdout);

/* --------------------------------------------------------- generators -- */

static void gen_meminfo(buf *b)
{
    uint64_t total = 0, free_kb = 0, avail = 0, active = 0, inactive = 0, wired = 0;
    ilx_host_vm(&total, &free_kb, &avail, &active, &inactive, &wired);
    uint64_t tkb = total / 1024;
    bprintf(b, "MemTotal:       %8llu kB\n", (unsigned long long)tkb);
    bprintf(b, "MemFree:        %8llu kB\n", (unsigned long long)free_kb);
    bprintf(b, "MemAvailable:   %8llu kB\n", (unsigned long long)avail);
    bprintf(b, "Buffers:        %8u kB\n", 0);
    bprintf(b, "Cached:         %8llu kB\n", (unsigned long long)inactive);
    bprintf(b, "SwapCached:     %8u kB\n", 0);
    bprintf(b, "SwapTotal:      %8u kB\n", 0);
    bprintf(b, "SwapFree:       %8u kB\n", 0);
    bprintf(b, "Shmem:          %8u kB\n", 0);
    bprintf(b, "Dirty:          %8u kB\n", 0);
    bprintf(b, "Writeback:      %8u kB\n", 0);
    /* Mapped from Darwin's active/inactive/wired page counts: on Linux
       "Active" is the LRU-active part and "Mlocked" the wired part; the exact
       names are less important than the numbers being mutually consistent
       (free + cached <= available <= total). */
    bprintf(b, "Active:         %8llu kB\n", (unsigned long long)active);
    bprintf(b, "Inactive:       %8llu kB\n", (unsigned long long)inactive);
    /* Wired pages are Darwin's kernel-pinned memory, not a guest mlock(2)
       request (which this runtime cannot honour anyway); reporting it under
       Mlocked would be a number no guest asked for. */
    bprintf(b, "Mlocked:        %8u kB\n", 0);
    bprintf(b, "Committed_AS:   %8u kB\n", 0);
    bprintf(b, "PageTables:     %8u kB\n", 0);
    /* No HighTotal/LowTotal: x86_64 has no highmem and Linux omits them. */
}

/* Darwin names CPU features in its own spelling; Linux users (glibc ifunc,
   lscpu, OpenMP) look for these.  Order in the output does not matter. */
#ifndef __aarch64__
static const struct { const char *apple, *lin; } g_feat[] = {
    { "FPU", "fpu" }, { "VME", "vme" }, { "DE", "de" }, { "PSE", "pse" },
    { "TSC", "tsc" }, { "MSR", "msr" }, { "PAE", "pae" }, { "MCE", "mce" },
    { "CX8", "cx8" }, { "APIC", "apic" }, { "SEP", "sep" }, { "MTRR", "mtrr" },
    { "PGE", "pge" }, { "MCA", "mca" }, { "CMOV", "cmov" }, { "PAT", "pat" },
    { "PSE36", "pse36" }, { "CLFSH", "clflush" }, { "DS", "ds" },
    { "ACPI", "acpi" }, { "MMX", "mmx" }, { "FXSR", "fxsr" }, { "SSE", "sse" },
    { "SSE2", "sse2" }, { "SS", "ss" }, { "HTT", "ht" }, { "TM", "tm" },
    { "PBE", "pbe" }, { "SSE3", "sse3" }, { "PCLMULQDQ", "pclmulqdq" },
    { "DTES64", "dtes64" }, { "MON", "monitor" }, { "DSCPL", "ds_cpl" },
    { "VMX", "vmx" }, { "SMX", "smx" }, { "EST", "est" }, { "TM2", "tm2" },
    { "SSSE3", "ssse3" }, { "CX16", "cx16" }, { "TPR", "tpr" },
    { "PDCM", "pdcm" }, { "SSE4.1", "sse4_1" }, { "SSE4.2", "sse4_2" },
    { "POPCNT", "popcnt" }, { "AES", "aes" }, { "PCID", "pcid" },
    { "XSAVE", "xsave" }, { "OSXSAVE", "osxsave" }, { "AVX", "avx" },
    { "AVX1.0", "avx" }, { "RDRAND", "rdrand" }, { "F16C", "f16c" },
    { "SYSCALL", "syscall" }, { "XD", "nx" }, { "EM64T", "lm" },
    { "64BIT", "lm" }, { "LAHF", "lahf_lm" }, { "RDTSCP", "rdtscp" },
    { "LZCNT", "abm" }, { "1GBPAGE", "pdpe1gb" }, { "XSAVEOPT", "xsaveopt" },
    { "BMI1", "bmi1" }, { "BMI2", "bmi2" }, { "SMEP", "smep" },
    { "SMAP", "smap" }, { "ADX", "adx" }, { "RDSEED", "rdseed" },
    { "MOVBE", "movbe" }, { "PREFETCHW", "3dnowprefetch" },
    /* Leaf-7 and extended names, in Darwin's spelling (machdep.cpu.
       leaf7_features / extfeatures).  The Linux side is the ABI glibc's
       ifunc resolvers and lscpu look for; the bit positions come from the
       Intel SDM and match google/cpu_features' x86 tables. */
    { "X2APIC", "x2apic" }, { "TSCTMR", "constant_tsc" },
    { "RDWRFSGS", "fsgsbase" }, { "SMEP", "smep" }, { "ENFSTRG", "erms" },
    { "INVPCID", "invpcid" }, { "AVX2", "avx2" }, { "BMI1", "bmi1" },
    { "BMI2", "bmi2" }, { "HLE", "hle" }, { "RTM", "rtm" },
    { "CLFLUSHOPT", "clflushopt" }, { "CLWB", "clwb" }, { "SHA", "sha_ni" },
    { "SGX", "sgx" }, { "GFNI", "gfni" }, { "VAES", "vaes" },
    { "VPCLMULQDQ", "vpclmulqdq" }, { "MOVDIRI", "movdiri" },
    { "MOVDIR64B", "movdir64b" }, { "FSRM", "fsrm" }, { "MPX", "mpx" },
    { "PQE", "pqe" }, { "PQM", "pqm" }, { "FMA", "fma" }, { "FMA4", "fma4" },
    { "XOP", "xop" }, { "TBM", "tbm" }, { "SSE4A", "sse4a" },
    { "ABM", "abm" }, { "SVME", "svm" },
    { "AVX512F", "avx512f" }, { "AVX512DQ", "avx512dq" },
    { "AVX512IFMA", "avx512ifma" }, { "AVX512PF", "avx512pf" },
    { "AVX512ER", "avx512er" }, { "AVX512CD", "avx512cd" },
    { "AVX512BW", "avx512bw" }, { "AVX512VL", "avx512vl" },
    { "AVX512VBMI", "avx512vbmi" }, { "AVX512VBMI2", "avx512vbmi2" },
    { "AVX512VNNI", "avx512vnni" }, { "AVX512BITALG", "avx512bitalg" },
    { "AVX512VPOPCNTDQ", "avx512vpopcntdq" },
    { "AVX512_4VNNIW", "avx512_4vnniw" }, { "AVX512_4FMAPS", "avx512_4fmaps" },
};

/* Leaf 7 EBX, in case a macOS does not publish the named string (the value is
   the raw CPUID.7.0:EBX mask).  Bits from the Intel SDM / cpu_features. */
static const struct { int bit; const char *lin; } g_leaf7_ebx[] = {
    { 0, "fsgsbase" }, { 2, "sgx" }, { 3, "bmi1" }, { 4, "hle" },
    { 5, "avx2" }, { 7, "smep" }, { 8, "bmi2" }, { 9, "erms" },
    { 10, "invpcid" }, { 11, "rtm" }, { 12, "pqm" }, { 14, "mpx" },
    { 15, "pqe" }, { 16, "avx512f" }, { 17, "avx512dq" }, { 18, "rdseed" },
    { 19, "adx" }, { 20, "smap" }, { 21, "avx512ifma" },
    { 23, "clflushopt" }, { 24, "clwb" }, { 26, "avx512pf" },
    { 27, "avx512er" }, { 28, "avx512cd" }, { 29, "sha_ni" },
    { 30, "avx512bw" }, { 31, "avx512vl" },
};

static void feat_add(char names[][32], int *n, const char *name)
{
    for (int i = 0; i < *n; i++)
        if (!strcasecmp(names[i], name)) return;
    if (*n < 96) snprintf(names[(*n)++], 32, "%s", name);
}

static void feat_parse(char names[][32], int *n, const char *list)
{
    char tmp[1024];
    snprintf(tmp, sizeof tmp, "%s", list);
    for (char *p = strtok(tmp, " "); p; p = strtok(NULL, " ")) {
        for (size_t i = 0; i < sizeof g_feat / sizeof g_feat[0]; i++)
            if (!strcasecmp(p, g_feat[i].apple)) { feat_add(names, n, g_feat[i].lin); break; }
    }
}
#endif

#ifdef __aarch64__
/*
 * Dynamic Apple Silicon / Darwin ARM64 feature detection -> Linux HWCAP / HWCAP2
 * and /proc/cpuinfo "Features".  Every bit is queried at runtime via sysctlbyname
 * (no chip model hardcoding), so newer Silicon (M2/M3/M4+ with BF16/I8MM/AFP/...)
 * automatically exposes its supported EL0 ISA extensions.
 *
 * Intentionally omitted:
 *   - HWCAP_CPUID (bit 11): XNU does not emulate EL0 `mrs id_aa64*_el1` traps.
 *   - PACA/PACG (bits 30-31), BTI, MTE, SME: require kernel ABI/page-table state.
 */
typedef struct {
    const char *sysctl1;     /* modern macOS 12+ hw.optional.arm.FEAT_* key */
    const char *sysctl2;     /* legacy macOS 11 fallback key (or NULL)      */
    int         which;       /* 1 = AT_HWCAP, 2 = AT_HWCAP2                 */
    int         bit;         /* Linux bit position                          */
    const char *name;        /* /proc/cpuinfo Features token                */
} arm64_cap_entry;

static const arm64_cap_entry g_arm64_caps[] = {
    { "hw.optional.floatingpoint",      NULL,                              1,  0, "fp"       },
    { "hw.optional.AdvSIMD",            "hw.optional.neon",                1,  1, "asimd"    },
    { "hw.optional.arm.FEAT_AES",       NULL,                              1,  3, "aes"      },
    { "hw.optional.arm.FEAT_PMULL",     NULL,                              1,  4, "pmull"    },
    { "hw.optional.arm.FEAT_SHA1",      NULL,                              1,  5, "sha1"     },
    { "hw.optional.arm.FEAT_SHA256",    NULL,                              1,  6, "sha2"     },
    { "hw.optional.arm.FEAT_CRC32",     "hw.optional.armv8_crc32",         1,  7, "crc32"    },
    { "hw.optional.arm.FEAT_LSE",       "hw.optional.armv8_1_atomics",     1,  8, "atomics"  },
    { "hw.optional.arm.FEAT_FP16",      "hw.optional.neon_fp16",           1,  9, "fphp"     },
    { "hw.optional.arm.FEAT_FP16",      "hw.optional.neon_fp16",           1, 10, "asimdhp"  },
    { "hw.optional.arm.FEAT_RDM",       NULL,                              1, 12, "asimdrdm" },
    { "hw.optional.arm.FEAT_JSCVT",     NULL,                              1, 13, "jscvt"    },
    { "hw.optional.arm.FEAT_FCMA",      NULL,                              1, 14, "fcma"     },
    { "hw.optional.arm.FEAT_LRCPC",     NULL,                              1, 15, "lrcpc"    },
    { "hw.optional.arm.FEAT_DPB",       NULL,                              1, 16, "dcpop"    },
    { "hw.optional.arm.FEAT_SHA3",      "hw.optional.armv8_2_sha3",        1, 17, "sha3"     },
    { "hw.optional.arm.FEAT_DotProd",   NULL,                              1, 20, "asimddp"  },
    { "hw.optional.arm.FEAT_SHA512",    "hw.optional.armv8_2_sha512",      1, 21, "sha512"   },
    { "hw.optional.arm.FEAT_FHM",       "hw.optional.armv8_2_fhm",         1, 23, "asimdfhm" },
    { "hw.optional.arm.FEAT_DIT",       NULL,                              1, 24, "dit"      },
    { "hw.optional.arm.FEAT_LSE2",      NULL,                              1, 25, "uscat"    },
    { "hw.optional.arm.FEAT_LRCPC2",    NULL,                              1, 26, "ilrcpc"   },
    { "hw.optional.arm.FEAT_FlagM",     NULL,                              1, 27, "flagm"    },
    { "hw.optional.arm.FEAT_SSBS",      NULL,                              1, 28, "ssbs"     },
    { "hw.optional.arm.FEAT_SB",        NULL,                              1, 29, "sb"       },
    { "hw.optional.arm.FEAT_DPB2",      NULL,                              2,  0, "dcpodp"   },
    { "hw.optional.arm.FEAT_FlagM2",    NULL,                              2,  7, "flagm2"   },
    { "hw.optional.arm.FEAT_FRINTTS",   NULL,                              2,  8, "frint"    },
    { "hw.optional.arm.FEAT_I8MM",      NULL,                              2, 13, "i8mm"     },
    { "hw.optional.arm.FEAT_BF16",      NULL,                              2, 14, "bf16"     },
    { "hw.optional.arm.FEAT_AFP",       NULL,                              2, 20, "afp"      },
    { "hw.optional.arm.FEAT_RPRES",     NULL,                              2, 21, "rpres"    },
};

static int arm64_has_cap(const arm64_cap_entry *c)
{
    if (c->sysctl1 && sysctl_int(c->sysctl1, 0) > 0) return 1;
    if (c->sysctl2 && sysctl_int(c->sysctl2, 0) > 0) return 1;
    return 0;
}

void ilx_arm64_hwcaps(uint64_t *hwcap, uint64_t *hwcap2)
{
    static int probed;
    static uint64_t c1, c2;
    if (!probed) {
        c1 = 0x3ULL; /* FP | ASIMD are mandatory in ARMv8-A */
        c2 = 0;
        for (size_t i = 0; i < sizeof g_arm64_caps / sizeof g_arm64_caps[0]; i++) {
            if (arm64_has_cap(&g_arm64_caps[i])) {
                if (g_arm64_caps[i].which == 1) c1 |= (1ULL << g_arm64_caps[i].bit);
                else                            c2 |= (1ULL << g_arm64_caps[i].bit);
            }
        }
        probed = 1;
    }
    if (hwcap)  *hwcap  = c1;
    if (hwcap2) *hwcap2 = c2;
}

static void gen_cpuinfo(buf *b, int ncpu)
{
    char model[256];
    host_cpu_model(model, sizeof model);
    uint64_t hc1 = 0, hc2 = 0;
    ilx_arm64_hwcaps(&hc1, &hc2);
    uint64_t cntfrq = 0;
    __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(cntfrq));
    double bogomips = cntfrq ? (2.0 * (double)cntfrq / 1000000.0) : 48.0;

    char feat_line[1024];
    size_t flen = 0;
    feat_line[0] = 0;
    for (size_t i = 0; i < sizeof g_arm64_caps / sizeof g_arm64_caps[0]; i++) {
        uint64_t mask = (g_arm64_caps[i].which == 1) ? hc1 : hc2;
        if (mask & (1ULL << g_arm64_caps[i].bit)) {
            int n = snprintf(feat_line + flen, sizeof feat_line - flen,
                             "%s%s", flen ? " " : "", g_arm64_caps[i].name);
            if (n > 0 && flen + (size_t)n < sizeof feat_line) flen += (size_t)n;
        }
    }

    for (int i = 0; i < ncpu; i++) {
        bprintf(b, "processor\t: %d\n", i);
        bprintf(b, "BogoMIPS\t: %.2f\n", bogomips);
        bprintf(b, "Features\t: %s\n", feat_line);
        bprintf(b, "CPU implementer\t: 0x61\n");
        bprintf(b, "CPU architecture: 8\n");
        bprintf(b, "CPU variant\t: 0x0\n");
        bprintf(b, "CPU part\t: 0x000\n");
        bprintf(b, "CPU revision\t: 0\n\n");
    }
    bprintf(b, "Hardware\t: %s\n", model);
}
#else
static void gen_cpuinfo(buf *b, int ncpu)
{
    char model[256], vendor[64], features[1024] = "", extfeatures[1024] = "";
    char leaf7[512] = "";
    host_cpu_model(model, sizeof model);
    sysctl_str("machdep.cpu.vendor", vendor, sizeof vendor, "GenuineIntel");
    int family   = sysctl_int("machdep.cpu.family", 6);
    int cpu_model = sysctl_int("machdep.cpu.model", 1);
    int stepping = sysctl_int("machdep.cpu.stepping", 1);
    int phys     = sysctl_int("machdep.cpu.core_count", 1);
    int threads  = sysctl_int("machdep.cpu.thread_count", ncpu);
    if (phys <= 0) phys = 1;
    if (threads <= 0) threads = ncpu;
    /* kHz on Darwin; Linux prints MHz with three decimals. */
    uint64_t freq_hz = sysctl_u64("hw.cpufrequency", 0);
    if (!freq_hz) freq_hz = sysctl_u64("hw.cpufrequency_max", 0);
    uint64_t cache = sysctl_u64("hw.l3cachesize", 0);
    if (!cache) cache = sysctl_u64("hw.l2cachesize", 0);
    int abits_phys = sysctl_int("machdep.cpu.address_bits.physical", 36);
    int abits_virt = sysctl_int("machdep.cpu.address_bits.virtual", 48);
    sysctl_str("machdep.cpu.features", features, sizeof features, "");
    sysctl_str("machdep.cpu.extfeatures", extfeatures, sizeof extfeatures, "");
    sysctl_str("machdep.cpu.leaf7_features", leaf7, sizeof leaf7, "");

    char feats[96][32];
    int nf = 0;
    feat_parse(feats, &nf, features);
    feat_parse(feats, &nf, extfeatures);
    feat_parse(feats, &nf, leaf7);
    if (!leaf7[0]) {
        /* Some Darwin builds expose only the raw CPUID.7.0:EBX mask. */
        uint64_t l7 = sysctl_u64("machdep.cpu.leaf7_feature_bits", 0);
        for (size_t i = 0; i < sizeof g_leaf7_ebx / sizeof g_leaf7_ebx[0]; i++)
            if (l7 & (1ULL << g_leaf7_ebx[i].bit)) feat_add(feats, &nf, g_leaf7_ebx[i].lin);
    }
    feat_add(feats, &nf, "lm");           /* every x86_64 guest has these */
    feat_add(feats, &nf, "syscall");

    for (int i = 0; i < ncpu; i++) {
        bprintf(b, "processor\t: %d\n", i);
        bprintf(b, "vendor_id\t: %s\n", vendor);
        bprintf(b, "cpu family\t: %d\n", family);
        bprintf(b, "model\t\t: %d\n", cpu_model);
        bprintf(b, "model name\t: %s\n", model);
        bprintf(b, "stepping\t: %d\n", stepping);
        bprintf(b, "cpu MHz\t\t: %.3f\n", (double)freq_hz / 1000000.0);
        bprintf(b, "cache size\t: %llu KB\n", (unsigned long long)(cache / 1024));
        bprintf(b, "physical id\t: 0\n");
        bprintf(b, "siblings\t: %d\n", threads);
        bprintf(b, "core id\t\t: %d\n", i % phys);
        bprintf(b, "cpu cores\t: %d\n", phys);
        bprintf(b, "flags\t\t: ");
        for (int k = 0; k < nf; k++) bprintf(b, "%s%s", k ? " " : "", feats[k]);
        bprintf(b, "\n");
        bprintf(b, "bogomips\t: %.2f\n", (double)freq_hz / 500000.0);
        bprintf(b, "address sizes\t: %d bits physical, %d bits virtual\n",
                abits_phys, abits_virt);
        bprintf(b, "\n");
    }
}
#endif

static void gen_uptime(buf *b)
{
    int64_t sec, nsec;
    ilx_clock_monotonic(&sec, &nsec);
    double up = (double)sec + (double)nsec / 1e9;
    double idle = up * host_ncpu() * 0.9;
    bprintf(b, "%.2f %.2f\n", up, idle);
}

static void gen_loadavg(buf *b)
{
    double l[3] = { 0, 0, 0 };
    getloadavg(l, 3);
    plist_ent e[512];
    int n = proc_list(e, 512);
    bprintf(b, "%.2f %.2f %.2f %d/%d %ld\n", l[0], l[1], l[2],
            n > 0 ? 1 : 0, 1024, e[0].pid);
}

static void gen_filesystems(buf *b)
{
    bprintf(b, "nodev\tsysfs\nnodev\tproc\nnodev\ttmpfs\nnodev\tdevpts\n"
               "nodev\tdevtmpfs\n\text2\n\text3\n\text4\n");
}

static void gen_mounts(buf *b, int mountinfo)
{
    /* The device name, not the host path: our root became an absolute host
       path when it was pinned (see fs.c), and `df` prints this field. */
    if (!mountinfo) {
        bprintf(b, "/dev/disk0s2 / ext4 rw,relatime 0 0\n");
        bprintf(b, "devfs /dev devfs rw 0 0\n");
        bprintf(b, "proc /proc proc rw,nosuid,nodev,noexec,relatime 0 0\n");
        bprintf(b, "tmpfs /tmp tmpfs rw,nosuid,nodev 0 0\n");
        bprintf(b, "devpts /dev/pts devpts rw,nosuid,noexec 0 0\n");
        return;
    }
    bprintf(b, "1 0 0:1 / / rw,relatime - ext4 /dev/disk0s2 rw\n");
    bprintf(b, "2 1 0:2 / /dev rw - devfs devfs rw\n");
    bprintf(b, "3 1 0:3 / /proc rw,nosuid,nodev,noexec - proc proc rw\n");
    bprintf(b, "4 1 0:4 / /tmp rw,nosuid,nodev - tmpfs tmpfs rw\n");
}

static void gen_stat(buf *b)
{
    int ncpu = host_ncpu();
    for (int i = 0; i < ncpu; i++)
        bprintf(b, "cpu%d  100 0 100 10000 0 0 0 0 0 0\n", i);
    bprintf(b, "cpu  100 0 100 10000 0 0 0 0 0 0\n");
    /* btime is what ps uses to turn starttime (ticks since boot) into a
       wall-clock START: leaving it 0 makes every process start in 1970. */
    int64_t up_s, up_ns;
    ilx_clock_monotonic(&up_s, &up_ns);
    long btime = (long)time(NULL) - (long)up_s;
    bprintf(b, "intr 0\nctxt 0\nbtime %ld\nprocesses 1\nprocs_running 1\nprocs_blocked 0\n", btime);
    bprintf(b, "softirq 0 0 0 0 0 0 0 0 0 0 0\n");
}

static void gen_version(buf *b)
{
    struct utsname u;
    if (uname(&u) != 0) { u.sysname[0] = 'D'; }
    bprintf(b, "Linux version " ILX_UTS_RELEASE " (ilinux@ilinux) (gcc version 12.2.0) "
               ILX_UTS_VERSION "\n");
}

/* Information about any of our processes -- "self" and a numeric pid must give
   the same answer, because ps asks for both ways and compares. */
static void pinfo_for(long pid, pinfo *pi)
{
    if (pid == (long)getpid()) { self_info(pi); return; }
    memset(pi, 0, sizeof *pi);
    pi->pid = pid;
    int mib[4] = { CTL_KERN, KERN_PROC, KERN_PROC_PID, (int)pid };
    struct kinfo_proc kp; size_t ksz = sizeof kp;
    int ours = 0;
    if (sysctl(mib, 4, &kp, &ksz, NULL, 0) == 0 && ksz) {
        pi->ppid = (long)kp.kp_eproc.e_ppid;
        pi->pgrp = (long)kp.kp_eproc.e_pgid;
        pi->start_s = (uint64_t)kp.kp_proc.p_starttime.tv_sec;
        snprintf(pi->comm, sizeof pi->comm, "%s", kp.kp_proc.p_comm);
        ours = is_our_process(&kp);
    }
    if (ours) {
        char gc[64];
        guest_comm(pid, gc, sizeof gc);
        if (gc[0]) snprintf(pi->comm, sizeof pi->comm, "%s", gc);
    }
    proc_sizes(pid, &pi->vsize, &pi->rss_pages);
}

static void gen_self_stat(buf *b, long pid)
{
    pinfo pi;
    pinfo_for(pid, &pi);
    if (!pi.comm[0]) snprintf(pi.comm, sizeof pi.comm, "ilinux");
    /* starttime is in clock ticks since boot (100 Hz) = wall-clock age, since
       the start time we have is a wall clock too.  Using the *monotonic* now
       here (as the first version did) put every process about a day in the past:
       ps showed Oct10 for something that had just started. */
    /* starttime counts from *boot*, not from now -- so it is the uptime minus
       how long ago the process started. */
    int64_t up_s, up_ns;
    ilx_clock_monotonic(&up_s, &up_ns);
    long age = (pi.start_s && time(NULL) > (time_t)pi.start_s) ? (long)(time(NULL) - (time_t)pi.start_s) : 0;
    long since_boot = (long)up_s - age;
    unsigned long long starttime = since_boot > 0 ? (unsigned long long)since_boot * 100ULL : 0;
    bprintf(b, "%ld (%s) R %ld %ld %ld 0 -1 4194304 %llu 0 0 0 %llu %llu 0 0 20 0 1 0 %llu %llu %llu 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0\n",
            pi.pid, pi.comm, pi.ppid, pi.pgrp, pi.sid,
            0ULL /* minflt */, pi.utime_ms / 10, pi.stime_ms / 10,
            starttime, pi.vsize, pi.rss_pages);
}

static void gen_self_statm(buf *b, long pid)
{
    pinfo pi;
    pinfo_for(pid, &pi);
    bprintf(b, "%llu %llu %llu 0 %llu 0 0\n",
            (unsigned long long)(pi.vsize / 4096), (unsigned long long)pi.rss_pages,
            (unsigned long long)(pi.vsize / 4096), (unsigned long long)pi.rss_pages);
}

static void gen_self_status(buf *b, long pid, int self)
{
    pinfo pi;
    pinfo_for(pid, &pi);
    if (!pi.comm[0]) snprintf(pi.comm, sizeof pi.comm, "ilinux");
    /* The signal masks are the *guest's*, and only this process has them. */
    int mine = (pid == (long)getpid());
    uint64_t blk = mine ? ilx_sig_blocked() : 0;
    uint64_t ign = mine ? ilx_sig_ignored() : 0;
    uint64_t cgt = mine ? ilx_sig_caught() : 0;
    bprintf(b, "Name:\t%s\n", pi.comm);
    bprintf(b, "State:\tR (running)\n");
    bprintf(b, "Tgid:\t%ld\n", pi.pid);
    bprintf(b, "Pid:\t%ld\n", pi.pid);
    bprintf(b, "PPid:\t%ld\n", pi.ppid);
    /* The container identity, not the Mac's (502/staff).  stat has always
       reported root; getuid() reports the recorded identity; this line used
       to answer the host's ids and was the odd one out. */
    {   uint32_t id[6] = { 0, 0, 0, 0, 0, 0 };
        if (mine) ilx_id_get(id);
        bprintf(b, "Uid:\t%u\t%u\t%u\t%u\n", id[0], id[1], id[2], id[1]);
        bprintf(b, "Gid:\t%u\t%u\t%u\t%u\n", id[3], id[4], id[5], id[4]); }
    bprintf(b, "FDSize:\t256\n");
    bprintf(b, "VmPeak:\t%8llu kB\n", (unsigned long long)(pi.vsize / 1024));
    bprintf(b, "VmSize:\t%8llu kB\n", (unsigned long long)(pi.vsize / 1024));
    bprintf(b, "VmRSS:\t%8llu kB\n", (unsigned long long)(pi.rss_pages * 4));
    bprintf(b, "Threads:\t1\n");
    bprintf(b, "SigQ:\t0/1024\n");
    bprintf(b, "SigPnd:\t%016llx\n", 0ULL);
    bprintf(b, "ShdPnd:\t%016llx\n", 0ULL);
    bprintf(b, "SigBlk:\t%016llx\n", (unsigned long long)blk);
    bprintf(b, "SigIgn:\t%016llx\n", (unsigned long long)ign);
    bprintf(b, "SigCgt:\t%016llx\n", (unsigned long long)cgt);
    /* The guest is the container's root: an *effective* capability set of
       zero while apt writes /var/lib/dpkg was the half-and-half the other way
       round.  Nothing here enforces capabilities, so report what the model
       claims. */
    bprintf(b, "CapInh:\t0000000000000000\n");
    bprintf(b, "CapPrm:\t0000003fffffffff\n");
    bprintf(b, "CapEff:\t0000003fffffffff\n");
    bprintf(b, "CapBnd:\t0000003fffffffff\n");
    bprintf(b, "Seccomp:\t0\n");
    {   int nc = ilx_cpu_count();
        unsigned long long mask = nc >= 64 ? ~0ULL : ((1ULL << nc) - 1);
        bprintf(b, "Cpus_allowed:\t%08llx\n", mask);
        if (nc == 1) bprintf(b, "Cpus_allowed_list:\t0\n");
        else bprintf(b, "Cpus_allowed_list:\t0-%d\n", nc - 1); }
    bprintf(b, "Mems_allowed:\t1\nMems_allowed_list:\t0\n");
}

/*
 * /proc/self/maps -- from what the guest did, not from what the host has.
 *
 * The host's own map (mach_vm_region) is the wrong view in both directions: it
 * shows this runtime's image at 0x10000, Darwin's heap and the handler's alt
 * stack, none of which the guest has ever heard of, and it cannot show the
 * addresses the guest does use, because those are ours to choose -- the image at
 * 0x400000, the libraries at 0x7f2000..., the heap at 0x100000000.
 *
 * But every mapping the guest makes goes through this runtime, so the guest's
 * view can simply be recorded as it happens: the loader reports the image's
 * segments, the interpreter and the stack, and the syscall layer reports every
 * mmap, munmap and mprotect.  psutil, faulthandler, tracemalloc and
 * multiprocessing's resource_tracker all read this file and draw conclusions
 * from it, so a plausible-looking three-line answer is worse than useless.
 */
#define ILX_MAPS_MAX 512

typedef struct {
    uint64_t lo, hi;
    int      prot;              /* PROT_READ|WRITE|EXEC, the Linux numbering */
    uint64_t off;               /* file offset, when there is a file */
    char     path[160];         /* as the *guest* sees it; "" = anonymous */
} ilx_map;

static ilx_map g_maps[ILX_MAPS_MAX];
static int     g_maps_n;

static int same_map(const ilx_map *a, const ilx_map *b)
{
    return a->prot == b->prot && a->off + (a->hi - a->lo) == b->off
        && strcmp(a->path, b->path) == 0;
}

/* What does this address belong to?  (The fault reporter prints it: a SIGBUS
   during an instruction fetch usually means the page is not executable.) */
int ilx_maps_lookup(uint64_t addr, int *prot, uint64_t *off, const char **path)
{
    for (int i = 0; i < g_maps_n; i++)
        if (addr >= g_maps[i].lo && addr < g_maps[i].hi) {
            if (prot) *prot = g_maps[i].prot;
            if (off) *off = g_maps[i].off + (addr - g_maps[i].lo);
            if (path) *path = g_maps[i].path;
            return 1;
        }
    return 0;
}

void ilx_maps_add(uint64_t lo, uint64_t hi, int prot, uint64_t off, const char *path){
    if (hi <= lo) return;
    ilx_map m;
    m.lo = lo; m.hi = hi; m.prot = prot; m.off = off;
    snprintf(m.path, sizeof m.path, "%s", path ? path : "");

    /* A growth of the same mapping (the heap, a library mapped in two steps)
       extends the entry that is already there rather than adding a duplicate. */
    for (int i = 0; i < g_maps_n; i++) {
        ilx_map *e = &g_maps[i];
        if (e->hi == m.lo && same_map(e, &m)) { e->hi = m.hi; return; }
        if (e->lo == m.hi && e->prot == m.prot && e->path[0] == m.path[0] &&
            strcmp(e->path, m.path) == 0 && e->off == m.off + (m.hi - m.lo)) {
            e->lo = m.lo; e->off = m.off;
            return;
        }
        if (e->prot == m.prot && e->off == m.off && strcmp(e->path, m.path) == 0 &&
            m.lo <= e->hi && m.hi >= e->lo) {           /* overlap: merge */
            if (m.lo < e->lo) e->lo = m.lo;
            if (m.hi > e->hi) e->hi = m.hi;
            return;
        }
    }
    if (g_maps_n >= ILX_MAPS_MAX) return;
    g_maps[g_maps_n++] = m;
}

void ilx_maps_remove(uint64_t lo, uint64_t hi)
{
    if (hi <= lo) return;
    for (int i = 0; i < g_maps_n; i++) {
        ilx_map *e = &g_maps[i];
        if (e->hi <= lo || e->lo >= hi) continue;
        if (lo <= e->lo && hi >= e->hi) {               /* gone */
            e->hi = e->lo;                              /* emptied */
            continue;
        }
        if (lo <= e->lo) { e->lo = hi; continue; }      /* front cut off */
        if (hi >= e->hi) { e->hi = lo; continue; }      /* tail cut off */
        /* a hole in the middle: keep the tail as a new entry */
        if (g_maps_n < ILX_MAPS_MAX) {
            ilx_map t = *e;
            t.lo = hi;
            t.off = e->off + (hi - e->lo);
            g_maps[g_maps_n++] = t;
        }
        e->hi = lo;
    }
}

void ilx_maps_protect(uint64_t lo, uint64_t hi, int prot)
{
    if (hi <= lo) return;
    for (int i = 0; i < g_maps_n; i++) {
        ilx_map *e = &g_maps[i];
        if (e->hi <= lo || e->lo >= hi || e->prot == prot) continue;
        if (lo <= e->lo && hi >= e->hi) { e->prot = prot; continue; }
        if (lo <= e->lo) {                              /* head keeps the old */
            if (g_maps_n < ILX_MAPS_MAX) {
                ilx_map t = *e;
                t.lo = hi; t.off = e->off + (hi - e->lo);
                g_maps[g_maps_n++] = t;
            }
            e->hi = hi; e->prot = prot;
            continue;
        }
        if (hi >= e->hi) {                              /* tail changes */
            if (g_maps_n < ILX_MAPS_MAX) {
                ilx_map t = *e;
                t.hi = lo;
                g_maps[g_maps_n++] = t;
            }
            e->lo = lo; e->off += lo - e->lo; e->prot = prot;
            continue;
        }
        if (g_maps_n + 1 < ILX_MAPS_MAX) {              /* middle */
            ilx_map t = *e, m = *e;
            t.hi = lo;
            m.lo = lo; m.hi = hi; m.prot = prot; m.off = e->off + (lo - e->lo);
            e->lo = hi; e->off += hi - e->lo;
            g_maps[g_maps_n++] = t;
            g_maps[g_maps_n++] = m;
        }
    }
}

static void gen_self_maps(buf *b)
{
    /* Linux prints them in address order, and so does everything that parses
       this file. */
    for (int i = 0; i < g_maps_n; i++) {
        for (int j = i + 1; j < g_maps_n; j++)
            if (g_maps[j].lo < g_maps[i].lo) { ilx_map t = g_maps[i]; g_maps[i] = g_maps[j]; g_maps[j] = t; }
    }
    for (int i = 0; i < g_maps_n; i++) {
        ilx_map *e = &g_maps[i];
        if (e->hi <= e->lo) continue;
        bprintf(b, "%08llx-%08llx %c%c%c%c %08llx 00:00 0",
                (unsigned long long)e->lo, (unsigned long long)e->hi,
                e->prot & 1 ? 'r' : '-', e->prot & 2 ? 'w' : '-',
                e->prot & 4 ? 'x' : '-', e->path[0] ? 'p' : 'p',
                (unsigned long long)e->off);
        if (e->path[0]) bprintf(b, "        %s", e->path);
        bprintf(b, "\n");
    }
}

static void gen_self_limits(buf *b)
{
    struct rlimit rl;
    const char *names[] = { "Max cpu time", "Max file size", "Max data size",
                            "Max stack size", "Max core file size", "Max resident set",
                            "Max processes", "Max open files", "Max locked memory",
                            "Max address space", "Max file locks", "Max pending signals",
                            "Max msgqueue size", "Max nice priority", "Max realtime priority" };
    for (int i = 0; i < 15; i++) {
        char cur[32] = "unlimited", max[32] = "unlimited";
        if (getrlimit(i, &rl) == 0) {
            if (rl.rlim_cur != RLIM_INFINITY) snprintf(cur, sizeof cur, "%llu", (unsigned long long)rl.rlim_cur);
            if (rl.rlim_max != RLIM_INFINITY) snprintf(max, sizeof max, "%llu", (unsigned long long)rl.rlim_max);
        }
        bprintf(b, "%-25s %-20s %-20s %-10s\n", names[i], "soft", cur, "bytes");
        bprintf(b, "%-25s %-20s %-20s %-10s\n", "", "hard", max, "bytes");
    }
}

static void gen_sys_kernel(buf *b, const char *what)
{
    struct utsname u;
    uname(&u);
    if (!strcmp(what, "ostype"))         bprintf(b, "Linux\n");
    else if (!strcmp(what, "osrelease")) bprintf(b, ILX_UTS_RELEASE "\n");
    else if (!strcmp(what, "version"))   bprintf(b, ILX_UTS_VERSION "\n");
    else if (!strcmp(what, "hostname"))  bprintf(b, "%s\n", u.nodename);
    else if (!strcmp(what, "pid_max"))   bprintf(b, "%d\n", LX_PID_MAX);
    else if (!strcmp(what, "threads-max")) bprintf(b, "8192\n");
    else if (!strcmp(what, "random/boot_id"))
        bprintf(b, "00000000-0000-4000-8000-%012llx\n", (unsigned long long)getpid());
    else if (!strcmp(what, "cap_last_cap")) bprintf(b, "40\n");
    else bprintf(b, "0\n");
}

static void gen_misc(buf *b, const char *what)
{
    if (!strcmp(what, "dev")) {
        bprintf(b, "Inter-|   Receive                                                |  Transmit\n");
        bprintf(b, " face |bytes    packets errs drop fifo frame compressed multicast|bytes    packets errs drop fifo colls carrier compressed\n");
        bprintf(b, "    lo:       0       0    0    0    0     0          0         0        0       0    0    0    0     0       0          0\n");
        bprintf(b, "  en0:       0       0    0    0    0     0          0         0        0       0    0    0    0     0       0          0\n");
    } else if (!strcmp(what, "route")) {
        bprintf(b, "Iface\tDestination\tGateway \tFlags\tRefCnt\tUse\tMetric\tMask\t\tMTU\tWindow\tIRTT\n");
    } else if (!strcmp(what, "unix")) {
        bprintf(b, "Num       RefCount Protocol Flags    Type St Inode Path\n");
    } else if (!strcmp(what, "tcp")) {
        bprintf(b, "  sl  local_address rem_address   st tx_queue rx_queue tr tm->when retrnsmt   uid  timeout inode\n");
    } else if (!strcmp(what, "vmstat")) {
        /* vmstat(8) refuses to run without this one. */
        uint64_t total = 0, free_kb = 0, avail_kb = 0;
        ilx_host_mem(&total, &free_kb, &avail_kb);
        bprintf(b, "nr_free_pages %llu\n", (unsigned long long)(free_kb / 4));
        bprintf(b, "nr_inactive_file %llu\n", (unsigned long long)(avail_kb / 4));
        bprintf(b, "nr_active_file 0\nnr_slab_reclaimable 0\nnr_slab_unreclaimable 0\n");
        bprintf(b, "pgpgin 0\npgpgout 0\npswpin 0\npswpout 0\n");
        bprintf(b, "pgalloc_dma 0\npgalloc_dma32 0\npgalloc_normal 0\npgalloc_movable 0\n");
        bprintf(b, "pgfree 0\npgactivate 0\npgdeactivate 0\npgfault 0\npgmajfault 0\n");
        bprintf(b, "pgrefill 0\npgscan 0\npgsteal 0\n");
    } else if (!strcmp(what, "diskstats")) {
        bprintf(b, "   1       0 ram0 0 0 0 0 0 0 0 0 0 0 0\n");
    } else if (!strcmp(what, "cgroup")) {
        bprintf(b, "0::/\n");
    } else if (!strcmp(what, "filesystems")) {
        gen_filesystems(b);
    }
}

/* ------------------------------------------------------- materialize ---- */

static char g_tmpdir[512];

static void tmpdir_init(void)
{
    if (g_tmpdir[0]) return;
    const char *t = getenv("TMPDIR");
    if (!t || !*t) t = "/tmp";
    snprintf(g_tmpdir, sizeof g_tmpdir, "%s/ilx-proc-%d/", t, (int)getpid());
    mkdir(g_tmpdir, 0700);
}

static long materialize(const char *content, size_t len, int mode)
{
    tmpdir_init();
    char name[700];
    snprintf(name, sizeof name, "%sf-XXXXXX", g_tmpdir);
    int fd = mkstemp(name);
    if (fd < 0) return -(long)errno;
    unlink(name);
    fchmod(fd, (mode_t)mode);
    if (len && write(fd, content, len) != (ssize_t)len) { int e = errno; close(fd); return -(long)e; }
    lseek(fd, 0, SEEK_SET);
    return fd;
}

typedef struct { const char *name; int is_dir; const char *link; } ent;

static void dir_slot_remember(int fd, const char *path);

/* A directory is materialized the same way a file is: build it, hand over the
   descriptor, then unlink the tree.  An open descriptor keeps listing entries
   that no longer have names, so the guest sees a live directory and the
   filesystem sees nothing. */
static long materialize_dir(const ent *ents, int n)
{
    tmpdir_init();
    char name[700], p[1024];
    snprintf(name, sizeof name, "%sd-XXXXXX", g_tmpdir);
    if (!mkdtemp(name)) return -(long)errno;
    for (int i = 0; i < n; i++) {
        if (!ents[i].name || !ents[i].name[0]) continue;
        snprintf(p, sizeof p, "%s/%s", name, ents[i].name);
        if (ents[i].link) symlink(ents[i].link, p);
        else if (ents[i].is_dir) mkdir(p, 0700);
        else { int fd = open(p, O_CREAT | O_WRONLY | O_TRUNC, 0444); if (fd >= 0) close(fd); }
    }
    int fd = open(name, O_RDONLY | O_DIRECTORY);
    if (fd < 0) { int e = errno; return -(long)e; }
    /* The entries have to stay: unlinking them (the obvious way to make the
       directory vanish) empties the listing the guest is about to read, which
       is why `ls /proc/self/fd` first came back with nothing at all.  So the
       tree stays on disk and is removed when the guest closes the descriptor
       (see ilx_proc_closed). */
    dir_slot_remember(fd, name);
    return fd;
}

/* Which temporary directory belongs to which descriptor, so it can be cleaned
   up on close. */
#define DIR_SLOTS 32
static struct { int fd; char path[700]; } dir_slots[DIR_SLOTS];

static void dir_slot_remember(int fd, const char *path)
{
    for (int i = 0; i < DIR_SLOTS; i++)
        if (dir_slots[i].fd <= 0) { dir_slots[i].fd = fd + 1; snprintf(dir_slots[i].path, sizeof dir_slots[i].path, "%s", path); return; }
}

void ilx_proc_closed(int fd)
{
    for (int i = 0; i < DIR_SLOTS; i++) {
        if (dir_slots[i].fd != fd + 1) continue;
        DIR *d = opendir(dir_slots[i].path);
        if (d) {
            struct dirent *e;
            char p[1024];
            while ((e = readdir(d))) {
                if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
                snprintf(p, sizeof p, "%s/%s", dir_slots[i].path, e->d_name);
                unlink(p);
            }
            closedir(d);
        }
        rmdir(dir_slots[i].path);
        dir_slots[i].fd = 0;
        return;
    }
}

/* -------------------------------------------------------- path parsing -- */

/* Parse "/proc/[self|<pid>]/rest" and "/proc/<global>".  Returns 1 if the path
   belongs to us at all. */
typedef struct {
    int  is_self;        /* /proc/self or /proc/thread-self */
    long pid;            /* for /proc/<pid> (0 = none) */
    const char *rest;    /* what follows, no leading slash ("" for the dir) */
} proc_path;

static int parse(const char *path, proc_path *pp)
{
    memset(pp, 0, sizeof *pp);
    if (strncmp(path, "/proc", 5) != 0) return 0;
    const char *p = path + 5;
    if (*p == 0) { pp->rest = ""; return 1; }
    if (*p != '/') return 0;
    p++;
    if (!strncmp(p, "self", 4) && (p[4] == 0 || p[4] == '/')) {
        pp->is_self = 1; pp->pid = (long)getpid();
        pp->rest = p[4] ? p + 5 : "";
        return 1;
    }
    if (!strncmp(p, "thread-self", 11) && (p[11] == 0 || p[11] == '/')) {
        pp->is_self = 1; pp->pid = (long)getpid();
        pp->rest = p[11] ? p + 12 : "";
        return 1;
    }
    if (*p >= '0' && *p <= '9') {
        char *end;
        long v = strtol(p, &end, 10);
        if (end == p) return 0;
        if (*end == 0) { pp->pid = v; pp->rest = ""; return 1; }
        if (*end != '/') return 0;
        pp->pid = v;
        pp->rest = end + 1;
        return 1;
    }
    pp->rest = p;                     /* /proc/<global> */
    return 1;
}

/*
 * The guest path of the executable.  /proc/self/exe must be *absolute*: glibc's
 * ld.so reads it and asserts that the first byte is '/' (dl-origin.c), so
 * answering with the relative argv[0] the user happened to type kills the
 * process at startup with "Fatal glibc error: ... linkval[0] == '/'".
 */
static const char *guest_exe(void)
{
    static char out[2048];
    char abs[2048];
    const char *host = ilx_fs_exec();
    const char *root = ilx_fs_root();
    size_t rl = root ? strlen(root) : 0;

    if (host && host[0] && !(host[0] == '/' && host[1] == 0)) {
        if (host[0] != '/' && realpath(host, abs)) host = abs;
        if (host[0] == '/') {
            if (rl && strncmp(host, root, rl) == 0 && host[rl] == '/') {
                snprintf(out, sizeof out, "%s", host + rl);
                return out;
            }
            snprintf(out, sizeof out, "%s", host);
            return out;
        }
    }
    if (ilx_guest_argv && ilx_guest_argv[0] && ilx_guest_argv[0][0]) {
        if (ilx_guest_argv[0][0] == '/') return ilx_guest_argv[0];
        snprintf(out, sizeof out, "/%s", ilx_guest_argv[0]);
        return out;
    }
    return "/";
}

/* ------------------------------------------------------------- content -- */

/* Fill b with the content of a synthetic file.  Returns 0, or -1 if this path
   is not a file we generate (a directory or a symlink, say). */
static int content_for(const char *path, buf *b)
{
    proc_path pp;
    if (!parse(path, &pp)) return -1;
    const char *r = pp.rest;

    if (!pp.is_self && !pp.pid) {                      /* /proc/<global> */
        if (!strcmp(r, "version"))    { gen_version(b); return 0; }
        if (!strcmp(r, "uptime"))     { gen_uptime(b); return 0; }
        if (!strcmp(r, "loadavg"))    { gen_loadavg(b); return 0; }
        if (!strcmp(r, "meminfo"))    { gen_meminfo(b); return 0; }
        if (!strcmp(r, "cpuinfo"))    { gen_cpuinfo(b, host_ncpu()); return 0; }
        if (!strcmp(r, "filesystems")){ gen_filesystems(b); return 0; }
        if (!strcmp(r, "mounts"))     { gen_mounts(b, 0); return 0; }
        if (!strcmp(r, "mountinfo"))  { gen_mounts(b, 1); return 0; }
        if (!strcmp(r, "stat"))       { gen_stat(b); return 0; }
        if (!strcmp(r, "devices"))    { bprintf(b, "Character devices:\n  1 mem\n  5 /dev/tty\n"); return 0; }
        if (!strcmp(r, "swaps"))      { bprintf(b, "Filename\t\t\t\tType\t\tSize\t\tUsed\t\tPriority\n"); return 0; }
        if (!strncmp(r, "sys/kernel/", 11)) { gen_sys_kernel(b, r + 11); return 0; }
        if (!strncmp(r, "net/", 4))   { gen_misc(b, r + 4); return 0; }
        if (!strcmp(r, "vmstat"))     { gen_misc(b, "vmstat"); return 0; }
        if (!strcmp(r, "diskstats"))  { gen_misc(b, "diskstats"); return 0; }
        return -1;
    }

    if (!strcmp(r, "stat"))    { gen_self_stat(b, pp.pid); return 0; }
    if (!strcmp(r, "statm"))   { gen_self_statm(b, pp.pid); return 0; }
    if (!strcmp(r, "status"))  { gen_self_status(b, pp.pid, pp.is_self); return 0; }
    if (!strcmp(r, "cmdline")) {
        if (pp.is_self) put_vector(b, ilx_guest_argv);
        else if (proc_is_ours(pp.pid)) guest_cmdline(pp.pid, b);
        return 0;
    }
    if (!strcmp(r, "environ")) {
        if (pp.is_self) put_vector(b, ilx_guest_envp);
        return 0;
    }
    if (!strcmp(r, "auxv")) {
        if (pp.is_self || pp.pid == (long)getpid()) {
            uint64_t *a;
            int n;
            ilx_guest_auxv(&a, &n);
            bput(b, (const char *)a, (size_t)n * sizeof(uint64_t));
            return 0;
        }
        /* Another process's auxv: no way to see it from here, but a traced
           process publishes its own at startup (the only reader that needs it
           is a tracer, and that is exactly how gdb relocates a PIE). */
        char g[128], h[2048];
        snprintf(g, sizeof g, "/tmp/.ilx-auxv-%ld", pp.pid);
        if (ilx_fs_path(g, h, sizeof h) == 0) {
            int fd = open(h, O_RDONLY);
            if (fd >= 0) {
                char tmp[512];
                ssize_t k;
                while ((k = read(fd, tmp, sizeof tmp)) > 0) bput(b, tmp, (size_t)k);
                close(fd);
                return 0;
            }
        }
        return -1;                    /* a pid we know nothing about */
    }
    if (!strcmp(r, "comm"))    { pinfo pi; self_info(&pi); bprintf(b, "%s\n", pi.comm); return 0; }
    if (!strcmp(r, "maps"))    { if (pp.is_self) gen_self_maps(b); return 0; }
    if (!strcmp(r, "smaps"))   { if (pp.is_self) gen_self_maps(b); return 0; }
    if (!strcmp(r, "limits"))  { gen_self_limits(b); return 0; }
    if (!strcmp(r, "cgroup"))  { bprintf(b, "0::/\n"); return 0; }
    if (!strcmp(r, "mounts"))  { gen_mounts(b, 0); return 0; }
    if (!strcmp(r, "mountinfo")){ gen_mounts(b, 1); return 0; }
    if (!strcmp(r, "io"))      { bprintf(b, "rchar: 0\nwchar: 0\nsyscr: 0\nsyscw: 0\nread_bytes: 0\nwrite_bytes: 0\ncancelled_write_bytes: 0\n"); return 0; }
    if (!strcmp(r, "sched"))   { bprintf(b, "%s (%ld, #threads: 1)\n", "ilinux", pp.pid); return 0; }
    if (!strcmp(r, "schedstat")) { bprintf(b, "0 0 0\n"); return 0; }
    if (!strcmp(r, "wchan"))   { bprintf(b, "0\n"); return 0; }
    if (!strcmp(r, "oom_score")) { bprintf(b, "0\n"); return 0; }
    if (!strcmp(r, "oom_adj")) { bprintf(b, "0\n"); return 0; }
    if (!strcmp(r, "loginuid")){ bprintf(b, "4294967295\n"); return 0; }
    if (!strcmp(r, "personality")) { bprintf(b, "00000000\n"); return 0; }
    return -1;
}

/* ------------------------------------------------------------- symlinks -- */

/* Returns the readlink target, or NULL. */
static const char *link_for(const char *path, char *tmp, size_t tmpsz)
{
    proc_path pp;
    if (!parse(path, &pp)) return NULL;
    const char *r = pp.rest;

    if (!strcmp(r, "exe") && (pp.is_self || pp.pid)) return guest_exe();
    if (!strcmp(r, "cwd") && (pp.is_self || pp.pid)) {
        if (getcwd(tmp, tmpsz)) {
            const char *root = ilx_fs_root();
            size_t rl = root ? strlen(root) : 0;
            if (rl && strncmp(tmp, root, rl) == 0) {
                char *g = tmp + rl;
                memmove(tmp, g[0] ? g : "/", strlen(g[0] ? g : "/") + 1);
            }
            return tmp;
        }
        return "/";
    }
    if (!strcmp(r, "root") && (pp.is_self || pp.pid)) return "/";
    if (pp.is_self || pp.pid) {
        if (!strncmp(r, "fd/", 3) && r[3]) {
            int fd = atoi(r + 3);
            tty_name(fd, tmp, tmpsz);
            return tmp;
        }
    }
    return NULL;
}

static int fd_is_symlink_path(const char *p, long *fdout) { (void)p; (void)fdout; return 0; }

/* ----------------------------------------------------------- directory -- */

/* The guest's working directory, named the way it would name it: inside a
   synthetic /proc tree it is whatever chdir() remembered, otherwise getcwd()
   with the root stripped back off.  /proc/self/cwd pointed at "/" before, which
   is the one answer that is never right. */
static const char *guest_cwd(void)
{
    static char out[2048];
    const char *pc = ilx_fs_proc_cwd();
    if (pc) return pc;
    char cwd[1024];
    if (!getcwd(cwd, sizeof cwd)) return "/";
    ilx_fs_guest_path(cwd, out, sizeof out);
    return out;
}

static void dir_entries(const char *path, ent *ents, int *n, int max)
{
    proc_path pp;
    if (!parse(path, &pp)) return;
    const char *r = pp.rest;
    int c = 0;
#define ADD(nm, d, lk) do { if (c < max) { ents[c].name = nm; ents[c].is_dir = d; ents[c].link = lk; c++; } } while (0)

    if (pp.is_self || pp.pid) {                    /* /proc/<pid> */
        const char *sub = strchr(r, '/');
        if (!r[0]) {
            ADD("attr", 1, NULL); ADD("cwd", 0, guest_cwd()); ADD("environ", 0, NULL);
            ADD("auxv", 0, NULL);
            ADD("exe", 0, guest_exe()); ADD("fd", 1, NULL); ADD("fdinfo", 1, NULL);
            ADD("limits", 0, NULL); ADD("maps", 0, NULL); ADD("mounts", 0, NULL);
            ADD("mountinfo", 0, NULL); ADD("root", 0, "/"); ADD("stat", 0, NULL);
            ADD("statm", 0, NULL); ADD("status", 0, NULL); ADD("cmdline", 0, NULL);
            ADD("comm", 0, NULL); ADD("cgroup", 0, NULL); ADD("io", 0, NULL);
            ADD("task", 1, NULL); ADD("sched", 0, NULL);
        } else if (!strcmp(r, "fd") || !strncmp(r, "fd/", 3)) {
            for (int fd = 0; fd < 256; fd++) {
                if (fcntl(fd, F_GETFD) < 0) continue;
                char nm[16]; snprintf(nm, sizeof nm, "%d", fd);
                char target[1024]; tty_name(fd, target, sizeof target);
                ADD(strdup(nm), 0, NULL);          /* the readlink is intercepted */
            }
        } else if (!strcmp(r, "task") || !strncmp(r, "task/", 5)) {
            char nm[16]; snprintf(nm, sizeof nm, "%ld", pp.pid);
            ADD(strdup(nm), 1, NULL);
        } else if (!strcmp(r, "attr")) {
            ADD("current", 0, NULL);
        }
        (void)sub;
    } else {                                       /* /proc itself */
        ADD("self", 0, "/proc/self");
        ADD("thread-self", 0, "/proc/self");
        ADD("net", 1, NULL);
        ADD("sys", 1, NULL);
        ADD("version", 0, NULL); ADD("uptime", 0, NULL); ADD("loadavg", 0, NULL);
        ADD("meminfo", 0, NULL); ADD("cpuinfo", 0, NULL);
        ADD("filesystems", 0, NULL); ADD("mounts", 0, NULL); ADD("stat", 0, NULL);
        ADD("devices", 0, NULL); ADD("swaps", 0, NULL);
        ADD("vmstat", 0, NULL); ADD("diskstats", 0, NULL);
        if (!strcmp(r, "net")) {
            ADD("dev", 0, NULL); ADD("route", 0, NULL); ADD("unix", 0, NULL); ADD("tcp", 0, NULL);
        } else if (!strcmp(r, "sys")) {
            ADD("kernel", 1, NULL);
        } else if (!strcmp(r, "sys/kernel")) {
            ADD("pid_max", 0, NULL); ADD("ostype", 0, NULL); ADD("osrelease", 0, NULL);
            ADD("version", 0, NULL); ADD("hostname", 0, NULL); ADD("threads-max", 0, NULL);
            ADD("cap_last_cap", 0, NULL);
        }
        if (!r[0]) {                                /* plus every guest process */
            plist_ent pl[512];
            int np = proc_list(pl, 512);
            for (int i = 0; i < np && c < max; i++) {
                char nm[16]; snprintf(nm, sizeof nm, "%ld", pl[i].pid);
                ADD(strdup(nm), 1, NULL);
            }
        }
    }
#undef ADD
    *n = c;
}

/* ------------------------------------------------------------- the API -- */

/* Does this path belong to the synthetic /proc at all? */
int ilx_proc_match(const char *path)
{
    proc_path pp;
    return parse(path, &pp);
}

long ilx_proc_open(const char *path, int lxflags, int mode)
{
    (void)mode;
    proc_path pp;
    if (!parse(path, &pp)) return -1;

    /* /proc/<pid>/fd/N is a descriptor, not a file: opening it duplicates. */
    if ((pp.is_self || pp.pid) && !strncmp(pp.rest, "fd/", 3) && pp.rest[3]) {
        int fd = atoi(pp.rest + 3);
        int nfd = dup(fd);
        return nfd < 0 ? -(long)errno : nfd;
    }
    if ((pp.is_self || pp.pid) && !strcmp(pp.rest, "cwd")) {
        int fd = open(".", O_RDONLY);
        return fd < 0 ? -(long)errno : fd;
    }

    buf b = { 0 };
    if (content_for(path, &b) == 0) {
        long fd = materialize(b.p ? b.p : "", b.len, 0444);
        free(b.p);
        return fd;
    }
    free(b.p);

    /* a directory? */
    if (!pp.rest[0] || !strcmp(pp.rest, "fd") || !strcmp(pp.rest, "task") ||
        !strcmp(pp.rest, "net") || !strcmp(pp.rest, "sys") || !strcmp(pp.rest, "sys/kernel") ||
        !strcmp(pp.rest, "attr") || !strcmp(pp.rest, "fdinfo") ||
        !strncmp(pp.rest, "task/", 5) || !strncmp(pp.rest, "fd/", 3)) {
        ent ents[600];
        int n = 0;
        dir_entries(path, ents, &n, 600);
        return materialize_dir(ents, n);
    }
    return -2;                       /* exists in procfs, but we do not have it */
}

/* Magic symlinks in /proc: lstat must say S_IFLNK, not the target's type.
   `ls -l /proc/self/fd` used to print character devices (and fd/N lstat
   claimed to be the open file), because the fd special-case duplicates the
   descriptor before stat. */
int ilx_proc_is_link(const char *path)
{
    proc_path pp;
    if (!parse(path, &pp)) return 0;
    if (!pp.is_self && !pp.pid) return 0;
    if (!strncmp(pp.rest, "fd/", 3) && pp.rest[3]) return 1;
    if (!strcmp(pp.rest, "exe") || !strcmp(pp.rest, "cwd") ||
        !strcmp(pp.rest, "root")) return 1;
    return 0;
}

/* 0 = handled (link target in out), -1 = not a symlink we know */
int ilx_proc_readlink(const char *path, char *out, size_t n)
{
    char tmp[2048];
    const char *t = link_for(path, tmp, sizeof tmp);
    if (!t) return -1;
    if (strlen(t) + 1 > n) return -1;
    strcpy(out, t);
    return 0;
}

/* Does this path name something we can produce?  (For stat/access, which must
   agree with what open() would say.) */
int ilx_proc_exists(const char *path)
{
    proc_path pp;
    if (!parse(path, &pp)) return 0;
    if (!pp.rest[0]) return 1;
    buf b = { 0 };
    int ok = content_for(path, &b) == 0;
    free(b.p);
    if (ok) return 1;
    if ((pp.is_self || pp.pid) && (!strcmp(pp.rest, "cwd") || !strcmp(pp.rest, "exe") ||
                                   !strcmp(pp.rest, "root"))) return 1;
    if ((pp.is_self || pp.pid) && !strncmp(pp.rest, "fd/", 3) && pp.rest[3]) return 1;
    {
        ent ents[8];
        int n = 0;
        dir_entries(path, ents, &n, 8);
        return n > 0;
    }
}
