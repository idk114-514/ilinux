/*
 * ilinux - run Linux x86_64 binaries on macOS, in userland.
 *
 *   ilinux <linux-elf> [args...]
 *
 * ILX_VERBOSE=1 prints what the loader and the syscall layer are doing.
 */
#include "ilx.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <mach-o/dyld.h>
#include <dirent.h>
#include <sys/stat.h>
#include <mach/mach.h>
#include <mach/mach_vm.h>
#include <dirent.h>

/* Every Mach-O in this process, with the address it actually landed at.  Worth
   having when the guest wants an address range of its own. */
static void dump_images(void)
{
    for (uint32_t i = 0; i < _dyld_image_count(); i++)
        printf("  [dyld] %-40s base=%p slide=0x%lx\n", _dyld_get_image_name(i),
               (void *)_dyld_get_image_header(i),
               (unsigned long)_dyld_get_image_vmaddr_slide(i));
}

extern char **environ;
char **ilx_guest_argv;
int    ilx_guest_argc;
char **ilx_guest_envp;

/*
 * --patch / --unpatch take files *or directories*.  The guest root is the usual
 * argument and it holds hundreds of ELFs across a dozen directories; walking it
 * here keeps that out of the shell, where a find(1) with 469 paths is one
 * ARG_MAX away from silently doing half the job.  Symbolic links are skipped:
 * every library alias in the root points at a file the walk reaches directly.
 */
static void walk(const char *path, int unpatch)
{
    struct stat st;
    if (lstat(path, &st) != 0) return;
    if (S_ISDIR(st.st_mode)) {
        DIR *d = opendir(path);
        if (!d) return;
        struct dirent *e;
        while ((e = readdir(d)) != NULL) {
            if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
            char sub[4096];
            if (snprintf(sub, sizeof sub, "%s/%s", path, e->d_name) >= (int)sizeof sub) continue;
            walk(sub, unpatch);
        }
        closedir(d);
        return;
    }
    if (!S_ISREG(st.st_mode)) return;
    if (unpatch) {
        int n = ilx_unpatch_file(path);
        if (n >= 0) printf("%-52s %5d bytes back\n", path, n);
    } else {
        ilx_patch_file(path);
    }
}

int main(int argc, char **argv)
{
    setvbuf(stdout, NULL, _IONBF, 0);   /* a crash must not eat our diagnostics */
    if (argc < 2) {
        fprintf(stderr, "usage: ilinux <linux-elf> [args...]\n"
                        "       ilinux --patch <elf-file>...   rewrite code to run under ilinux\n");
        return 2;
    }
    if (strcmp(argv[1], "--patch") == 0 || strcmp(argv[1], "--unpatch") == 0) {
        int unpatch = argv[1][2] == 'u';
        if (argc < 3) {
            fprintf(stderr, "%s needs at least one file or directory\n", argv[1]);
            return 2;
        }
        /* The patched-file list lives under the guest root, so the root has to
           be known here too -- otherwise it lands in the current directory. */
        const char *r = getenv("ILX_ROOT");
        ilx_fs_init(r ? r : "root");
        for (int i = 2; i < argc; i++) walk(argv[i], unpatch);
        return 0;
    }
    ilx_verbose = getenv("ILX_VERBOSE") != NULL;

    /*
     * Before anything else at all -- before the first getenv-driven printf,
     * before ilx_fs_init's setenv, before the loader reads a byte: take the
     * address ranges the guest is going to want, so that Darwin cannot put
     * anything of ours in them.
     *
     * This is not a nicety.  Darwin's allocator grows *down* from its first
     * region, and its first region is just above this executable -- which for a
     * non-PIE guest is 0x400000, exactly where the guest's own image goes.  The
     * heap regions appear one after another as startup allocates (0x800000,
     * 0xa00000, ...), so a reservation made even a few statements later finds
     * them already mapped and cannot take them back.  See
     * ilx_reserve_guest_span() and ilx_reserve_heap_area() in loader.c.
     */
    {   const char *p = getenv("ILX_EXECHOST");
        if (!p) p = argv[1];
        ilx_reserve_guest_span(p); }
    ilx_reserve_heap_area();

    /* A process that called ptrace(PTRACE_TRACEME) carries its channel fds in
       the environment, which survives our exec -- adopt them before anything
       can stop. */
    ilx_ptrace_init_from_env();

    ilx_trap_set_verbose(ilx_verbose);
    ilx_trap_set_strict(getenv("ILX_STRICT") != NULL);
    ilx_trap_set_trace(getenv("ILX_TRACE") != NULL);
    ilx_sig_set_trace(getenv("ILX_SIGTRACE") != NULL);
    ilx_sig_set_chld_debug(getenv("ILX_SIGCHLD_DEBUG") != NULL);

    /* The guest's "/" is a directory of our choosing (the Debian userland we
       ship with ilinux); /dev/null and friends still resolve to the real ones. */
    const char *root = getenv("ILX_ROOT");
    if (!root) root = "root";
    ilx_fs_init(root);
    /* ... and remember where we were started, which is the only directory the
       guest shares with the Mac (see ilx_fs_share_here). */
    ilx_fs_share_here();

    if (ilx_verbose) dump_images();

    ilx_image img;
    /* On exec, the path we are handed is already a host path (ILX_EXECHOST). */
    const char *exechost = getenv("ILX_EXECHOST");
    if (exechost) ilx_elf_load_host(exechost, &img);
    else ilx_elf_load(argv[1], &img, argc - 1, argv + 1, environ);
    /* the loader loads the interpreter itself, before mapping the image (it has
       to: the guest's span buries libcapstone, and ld-linux needs rewriting) */
    ilx_guest_image_note(&img);   /* for /proc/self/maps */

    ilx_gs_cache_host();          /* remember this thread's Darwin TCB */
    /* Allocate a scratch thread pointer for the guest before it installs its
       own: its early %fs-relative accesses (rewritten to %gs) would otherwise
       land in Darwin's TCB and corrupt it -- see ilx_gs_scratch_tls().
       Do NOT switch %gs yet: startup code below still calls Darwin libc
       (arc4random/os_unfair_lock, calloc, printf, pthread_self), which on
       macOS 10.12+ aborts immediately if %gs does not point at Darwin's TCB. */
    uint64_t scratch_tp = ilx_gs_scratch_tls();
    ilx_heap_init();      /* the guest's brk, at ILX_BRK_BASE -- not after the image */
    ilx_trap_install(&img);

    /* The guest gets a Linux PATH, but *our* environment must stay intact:
       assigning to environ would leave glibc's getenv/setenv (which cache it)
       looking at a different array than the one we hand the guest -- and the
       exec path calls setenv.  So build a separate array for the guest only. */
    static char *genv[4096];
    int genvn = 0;
    for (int i = 0; environ[i] && genvn < 4089; i++) {
        if (strncmp(environ[i], "PATH=", 5) == 0) continue;
        if (strncmp(environ[i], "ILX_", 4) == 0) continue;
        /* The host's locale settings are not ours to inherit: tmux refuses to
           start with "invalid LC_ALL, LC_CTYPE or LANG" from a value this
           machine happens to use, and the guest's root has no locale data beyond
           C anyway.  TERM, on the other hand, describes the terminal both sides
           share and is kept. */
        if (strncmp(environ[i], "LANG=", 5) == 0) continue;
        if (strncmp(environ[i], "LC_", 3) == 0) continue;
        if (strncmp(environ[i], "HOME=", 5) == 0) continue;    /* the guest's own */
        if (strncmp(environ[i], "TMPDIR=", 7) == 0) continue;
        genv[genvn++] = environ[i];
    }
    genv[genvn++] = "PATH=/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin";
    /* C.UTF-8 rather than plain C: tmux refuses to start without a UTF-8
       LC_CTYPE, and glibc has C.UTF-8 built in, so it needs no locale data. */
    genv[genvn++] = "LC_ALL=C.UTF-8";
    /* Not /Users/tom: that path is an ancestor of the directory ilinux was
       started in, so it would be the Mac's real home -- and the whole point of
       separating the filesystems is that a Linux package manager following $HOME
       stays out of it.  /home/tom is the guest's own. */
    genv[genvn++] = "HOME=/home/tom";
    genv[genvn++] = "TMPDIR=/tmp";
    /* TMPDIR is the same trap as PATH and the locale: the host's points at
       /var/folders/... which does not exist inside the guest, and mc reported
       exactly that ("Cannot create temporary directory /var/folders/77/..."). */
    /* HOME and TMPDIR are the *guest's*: its filesystem is its own (see
       ilx_fs_share_here), so /Users/tom and /tmp resolve inside the root and a
       Linux package manager cannot rewrite the user's real dotfiles.  The Mac is
       still reachable by name, at /host. */
    /* PWD is the one that hid the longest: it is what the shell prints in its
       prompt and what mc trusts as the current directory, and the host's value
       ("/Users/tom/Documents/ilinux") means nothing inside the root -- the shell
       showed it, mc tried to cd to it and failed.  Neither variable is set: the
       shells set PWD themselves from getcwd, which is translated. */
    genv[genvn] = NULL;

    ilx_guest_argv = argv + 1;          /* /proc/self/cmdline */
    ilx_guest_argc = argc - 1;
    ilx_guest_envp = genv;

    uint64_t sp = 0;
    /* On execve the loader re-execs itself; ILX_ARGV0 carries the guest's
       original argv[0], which need not be the path that was exec'd. */
    const char *argv0 = getenv("ILX_ARGV0");
    if (argv0) argv[1] = (char *)argv0;
    ilx_build_stack(&img, argc - 1, argv + 1, genv, &sp);
    /* A tracer reads /proc/<pid>/auxv to relocate the PIE; the tracee is the
       only process that can see its own auxv, so it publishes it. */
    if (ilx_ptrace_traced()) ilx_ptrace_publish_auxv();

    /* A dynamic guest starts in ld-linux, not at its own entry point. */
    uint64_t entry = img.interp_entry ? img.interp_entry : img.entry;
    /* A traced child stops here, before its first instruction (Linux delivers
       SIGTRAP after exec; strace's first wait is exactly that stop). */
    if (ilx_ptrace_traced()) ilx_ptrace_exec_stop(entry, sp);
    /* The execed-from syscall still owes the tracer its exit stop; Linux
       reports it after the exec event, before this image's first syscall. */
    if (ilx_ptrace_exec_entry_pending()) ilx_ptrace_exec_exit_stop(entry, sp);
    if (ilx_verbose)
        printf("[ilx] jumping into %s at 0x%llx\n",
               img.interp_entry ? "ld-linux" : "the guest",
               (unsigned long long)entry);
    fflush(stdout);
    fflush(stderr);

    /* The main thread's record must carry the thread pointer the guest is
       about to use (the scratch one, until arch_prctl replaces it).  Switch
       %gs only after every startup Darwin libc call (including pthread_self
       inside ilx_thread_init_main) has finished. */
    ilx_thread_init_main(sp, scratch_tp);
    { extern void ilx_hostcall_init(void); ilx_hostcall_init(); }
    if (scratch_tp) {
        ilx_guest_tp = scratch_tp;
        ilx_gs_base_set(scratch_tp);
    }
    ilx_jump(entry, sp, 0);
    return 0;
}
