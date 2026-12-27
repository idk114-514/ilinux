/*
 * ilx.h - shared definitions for ilinux.
 *
 * ilinux runs Linux x86_64 ELF binaries on macOS in userland: no VM, no kernel
 * extension.  Same CPU architecture, so nothing needs to be translated
 * instruction by instruction -- only the ABI:
 *
 *      guest Linux binary
 *            |  loads via ilx_elf_load()
 *      ELF loader        maps PT_LOAD segments, builds the Linux stack + auxv,
 *                        rewrites `syscall` (0f 05) into `int3` (cc 90)
 *            |
 *      SIGTRAP handler   reads the guest registers out of the ucontext,
 *                        translates the Linux syscall number into Darwin
 *                        syscalls, writes the result back, resumes the guest
 *
 * The trap handler runs with the guest's %gs active (Linux TLS), so it must
 * never call Darwin libc -- only raw syscalls (see ilx_raw).
 */
#ifndef ILX_H
#define ILX_H

#define _XOPEN_SOURCE 700   /* 700 so fdopendir() is visible */
#define _DARWIN_C_SOURCE 1

#include <stdint.h>
#include <stddef.h>

/* Mach bits: the trap handler reads guest registers straight out of the
   thread state that the kernel saves into the signal ucontext. */
#include <mach/mach.h>
#include <mach/thread_act.h>
#include <mach/thread_status.h>

/* For ucontext_t, which is where a delivered signal leaves the guest
   registers, and for the Linux-visible signal bookkeeping in sig.c. */
#include <signal.h>
#include <ucontext.h>
#include <sys/mount.h>   /* struct statfs, for the statfs translation */

/* ---------------------------------------------------------------- ELF64 */
/* macOS ships no <elf.h>, so the structures we need live here. */

typedef struct {
    unsigned char e_ident[16];
    uint16_t e_type;
    uint16_t e_machine;
    uint32_t e_version;
    uint64_t e_entry;
    uint64_t e_phoff;
    uint64_t e_shoff;
    uint32_t e_flags;
    uint16_t e_ehsize;
    uint16_t e_phentsize;
    uint16_t e_phnum;
    uint16_t e_shentsize;
    uint16_t e_shnum;
    uint16_t e_shstrndx;
} Elf64_Ehdr;

typedef struct {
    uint32_t p_type;
    uint32_t p_flags;
    uint64_t p_offset;
    uint64_t p_vaddr;
    uint64_t p_paddr;
    uint64_t p_filesz;
    uint64_t p_memsz;
    uint64_t p_align;
} Elf64_Phdr;

#define EI_CLASS   4
#define EI_DATA    5
#define ELFCLASS64 2
#define ELFDATA2LSB 1

#define ET_EXEC 2
#define ET_DYN  3

#define EM_X86_64  62
#define EM_AARCH64 183
#ifdef __aarch64__
#define ILX_ELF_MACHINE EM_AARCH64
#define ILX_PAGE_SIZE   16384ULL
#else
#define ILX_ELF_MACHINE EM_X86_64
#define ILX_PAGE_SIZE   4096ULL
#endif
#define ILX_PAGE_MASK   (ILX_PAGE_SIZE - 1)

#define PT_LOAD       1
#define PT_DYNAMIC    2
#define PT_INTERP     3
#define PT_NOTE       4
#define PT_PHDR       6
#define PT_GNU_STACK  0x6474e551
#define PT_GNU_RELRO  0x6474e552

#define PF_X 1
#define PF_W 2
#define PF_R 4

/* ------------------------------------------------------------ raw calls */
/*
 * Darwin's 64-bit syscall ABI: `syscall` with the number in rax, arguments in
 * rdi/rsi/rdx/r10/r8/r9, and the carry flag set on error (rax = errno).
 * The class lives in the high byte: 2 = BSD/unix, 3 = machdep.
 */
#ifdef __aarch64__
/* On Darwin arm64, BSD syscall numbers are passed directly in x16 (no class
   prefix); machdep fast traps use x16 = 0x80000000 with trap nr in x3. */
#define ILX_CLASS_UNIX    0L
#define ILX_CLASS_MACHDEP 0x80000000L
#else
#define ILX_CLASS_UNIX    0x2000000L
#define ILX_CLASS_MACHDEP 0x3000000L
#endif

/* The kernel call itself lives in raw.S (thread-safe carry-flag output). */
extern long ilx_rawcall(long nr, const long args[6], int *cf_out);

/* Returns the raw rax; *err is set to the errno when the kernel reported one
   (carry flag set), otherwise 0. */
static inline long ilx_rawsys(long nr, long a1, long a2, long a3,
                              long a4, long a5, long a6, int *err)
{
    long args[6];
    int cf = 0;
    args[0] = a1; args[1] = a2; args[2] = a3;
    args[3] = a4; args[4] = a5; args[5] = a6;
    long ret = ilx_rawcall(nr, args, &cf);
    if (err) *err = cf ? (int)ret : 0;
    return ret;
}

/* Convenience wrappers: return -errno on failure, like Linux does. */
static inline long ilx_raw(long nr, long a1, long a2, long a3, long a4, long a5, long a6)
{
    int err = 0;
    long r = ilx_rawsys(nr, a1, a2, a3, a4, a5, a6, &err);
    return err ? -(long)err : r;
}

static inline long ilx_raw4(long nr, long a1, long a2, long a3, long a4) { return ilx_raw(nr, a1, a2, a3, a4, 0, 0); }
static inline long ilx_raw3(long nr, long a1, long a2, long a3)           { return ilx_raw(nr, a1, a2, a3, 0, 0, 0); }
static inline long ilx_raw1(long nr, long a1)                             { return ilx_raw(nr, a1, 0, 0, 0, 0, 0); }
static inline long ilx_raw0(long nr)                                      { return ilx_raw(nr, 0, 0, 0, 0, 0, 0); }

/* Darwin syscall numbers we need (BSD class).  Names mirror <sys/syscall.h>. */
#define ILX_SYS_exit       1
#define ILX_SYS_read       3
#define ILX_SYS_write      4
#define ILX_SYS_open       5
#define ILX_SYS_close      6
#define ILX_SYS_munmap     73
#define ILX_SYS_mprotect   74
#define ILX_SYS_mmap       197

/* BSD errno values (subset) */
#define ILX_EPERM   1
#define ILX_ENOENT  2
#define ILX_E2BIG   7
#define ILX_EBADF   9
#define ILX_ENOMEM 12
#define ILX_EACCES 13
#define ILX_EFAULT 14
#define ILX_EINVAL 22
#define ILX_ENOSPC 28
#define ILX_ENOSYS 78

/* Not an error and not a return value: dispatch() hands this to the trap
   epilogue to mean "this guest thread has to end, and it cannot be done from
   inside the handler" -- see the LX_exit case in trap.c. */
#define ILX_EXIT_THREAD (-0x40000000L)

/* Likewise not a return value: a clone() child that has to be moved to the
   stack its caller gave it -- see ilx_child_restack() in trap.c. */
#define ILX_RESTACK_CHILD (-0x40000001L)

/* A fork/vfork/clone child that must resume guest code directly without
   returning through Darwin's _sigtramp/sigreturn (macOS 11+ rejects the
   parent's sigreturn token in a forked child with EINVAL -> SIGILL). */
#define ILX_FORK_CHILD    (-0x40000002L)

/* ------------------------------------------------------------- guest image */

/* What `uname` and /proc/version both claim.  One string, one place: they used
   to disagree (3.10 in the syscall layer, 6.1 in /proc), and anything that reads
   both -- python's platform module, configure scripts -- draws conclusions from
   the difference. */
#define ILX_UTS_RELEASE "6.1.0-ilinux"
#define ILX_UTS_VERSION "#1 SMP PREEMPT_DYNAMIC ilinux"

#define ILX_MAX_INTERP 256

typedef struct {
    uint64_t base;                  /* where the image was mapped           */
    uint64_t entry;                 /* guest entry point                    */
    uint64_t phdr;                  /* AT_PHDR                              */
    uint64_t phnum;
    uint64_t load_end;              /* end of the highest PT_LOAD           */
    char     interp[ILX_MAX_INTERP];/* PT_INTERP path, "" when static       */
    int      is_dyn;
    uint64_t interp_base;           /* where ld-linux was mapped (0 = static) */
    uint64_t interp_entry;
    int      patches;               /* syscall instructions rewritten       */
    int      prefixes;              /* %fs -> %gs prefixes rewritten        */
    int      guard_fixups;          /* %fs:0x28 accesses the disassembler missed */
} ilx_image;

/* Linux thread-state-ish view of the guest registers on trap */
typedef struct {
    uint64_t nr;
    uint64_t arg[6];
} ilx_syscall;

extern int ilx_verbose;

/* dis.c -- the instruction decoder (HDE64; see the note there about capstone) */
int  ilx_is_prefix_byte(unsigned char b);
int  ilx_decode(const unsigned char *p, size_t n, unsigned *len, int *is_syscall, int *fs_prefix_at);

/* loader.c */
int  ilx_elf_load(const char *path, ilx_image *img, int argc, char **argv, char **envp);
int  ilx_elf_load_host(const char *host_path, ilx_image *img);
int  ilx_elf_load_interp(ilx_image *img);
int  ilx_patch_file(const char *path);
int  ilx_unpatch_file(const char *path);
long ilx_patch_mapped(int fd, uint64_t file_off, uint64_t vaddr, uint64_t len, int prot);
void ilx_patch_memory(uint64_t addr, uint64_t len);
void ilx_reserve_guest_span(const char *path);
void ilx_reserve_heap_area(void);

/* Where the guest's brk() (its malloc arena) starts, and how much address space
   is reserved for it.  Linux would put it just after the image's bss, but that
   is where Darwin keeps its own heap and our signal alt stack -- see
   ilx_reserve_heap_area() in loader.c.  Nothing of Darwin's lives this high, and
   the range is reserved PROT_NONE before anything of ours is allocated. */
#ifdef __aarch64__
#ifdef ILX_IOS
#define ILX_BRK_BASE    0x500000000ULL
#else
#define ILX_BRK_BASE    0x400000000ULL
#endif        /* 16 GB (above Mach-O & dyld) */
#else
#define ILX_BRK_BASE    0x100000000ULL        /* 4 GB */
#endif
#define ILX_BRK_RESERVE (1024ULL << 20)       /* 1 GB, taken as holes only */
void ilx_build_stack(ilx_image *img, int argc, char **argv, char **envp,
                     uint64_t *sp_out);
void ilx_jump(uint64_t entry, uint64_t rsp, uint64_t atexit_fn);

/* fs.c -- guest root and path/stat translation */
void ilx_self_extent(uint64_t *lo, uint64_t *hi);   /* loader.c: our own Mach-O */

/* tty.c -- terminal ioctls (termios translation lives there, see the header) */
long ilx_tty_ioctl(int fd, uint64_t req, uint64_t arg);
const char *ilx_pty_name_for(int num);
int         ilx_pty_num_for(const char *darwin_name);

/* thread.c -- guest threads and futex */
typedef struct ilx_thread ilx_thread;
/* The guest's sigaltstack is per thread: Go installs a separate gsignal stack
   on every M, and a process-wide one builds the frame for a signal delivered
   to thread A on thread B's stack (Go then reports "morestack on g0" with an
   sp outside its stack).  sig.c keeps the main thread's, thread.c the rest. */
struct ilx_altstack {
    uint64_t sp, size;
    int flags;          /* SS_DISABLE / SS_ONSTACK as the guest sees them */
    int active;         /* handlers currently running on this altstack      */
};
struct ilx_altstack *ilx_thread_altstack(uint64_t rsp);
void ilx_thread_fork_child(uint64_t caller_rsp);
/* Per-thread runtime state used to decide whether a signal may be delivered
   straight into the guest.  A process-wide flag let another thread's trap
   clear it under Go's concurrent signal storms. */
/* Per-thread fault & demand-W^X tracking (avoids process-wide races in JVM/V8). */
typedef struct {
    int      fault_depth;
    uint64_t jit_last_pc, jit_last_addr;
    int      jit_rep;
    uint64_t fault_last_pc, fault_last_addr;
    int      fault_rep;
} ilx_fault_tls;
ilx_fault_tls *ilx_thread_fault_tls(uint64_t rsp);
void ilx_maps_fork_child(void);
void ilx_thread_enter_trap(void);
void ilx_thread_leave_trap(void);
int  ilx_thread_in_trap(void);
void ilx_thread_deliver_inc(void);
void ilx_thread_deliver_dec(void);
int  ilx_thread_delivering(void);
void ilx_thread_init_main(uint64_t rsp, uint64_t guest_tp);
ilx_thread *ilx_thread_self_by_rsp(uint64_t rsp);
ilx_thread *ilx_thread_current(uint64_t rsp);
uint64_t ilx_thread_get_host_tcb(ilx_thread *t);
uint64_t ilx_thread_get_host_sp(ilx_thread *t);
uint64_t ilx_thread_get_guest_tp(ilx_thread *t);
int  ilx_thread_get_tid(ilx_thread *t);
void ilx_thread_set_in_trap(ilx_thread *t, int v);
ilx_thread *ilx_thread_main(void);
int  ilx_thread_count(void);
void ilx_thread_range(int i, uint64_t *lo, uint64_t *hi);
uint64_t ilx_thread_tp_of(int i);
void ilx_thread_resume(const uint64_t *regs, uint64_t rip, uint64_t rsp, uint64_t rax);
void ilx_fork_resume(const uint64_t *regs, const void *fxstate);
void ilx_thread_finish(ilx_thread *t, long status);
long ilx_thread_spawn(uint64_t flags, uint64_t stack, uint64_t guest_tp,
                      uint64_t sigmask,
                      uint64_t resume_rip, uint64_t resume_rax,
                      const uint64_t *regs,
                      int *clear_tid, int *parent_tid, int *child_tid, uint64_t tls);
#define ILX_THREAD_SLOTS 1024               /* size of the thread table (thread.c) */

uint64_t *ilx_thread_mask_slot(uint64_t rsp);   /* NULL = the main thread's */
int  ilx_thread_mask_any_allows(uint64_t pending);
int  ilx_thread_mask_any_blocks(uint64_t pending);
int  ilx_thread_is_main(void);
int  ilx_thread_owns_tid(int tid);
void ilx_thread_set_clear_tid(int *p);
void ilx_thread_set_main_tp(uint64_t tp);
void ilx_thread_set_tp(ilx_thread *t, uint64_t tp);
uint64_t ilx_thread_exit_stack(ilx_thread *t);
int  ilx_thread_tid_at(int i);
uint64_t ilx_thread_mask_at(int i);         /* ~0 for an unused slot */
int  ilx_thread_tid_of_self(void);
void ilx_thread_exit_current(int status);
void ilx_thread_exit_stub(long status);   /* asm/C entry: ends this thread */
extern void ilx_child_restack(void);      /* raw.S: move a clone child to its stack */
extern uint64_t g_child_resume, g_child_stack;
extern uint64_t g_child_resume, g_child_stack;
long ilx_thread_kill(int tid, int dsig);
long ilx_futex_wait(uint32_t *addr, uint32_t val, const int64_t *abs, uint32_t bitset, int realtime);
long ilx_futex_wake(uint32_t *addr, int n, uint32_t bitset);
long ilx_futex_requeue(uint32_t *addr, int nwake, uint32_t *addr2, int nreq, int cmp, uint32_t cmpval);
long ilx_futex_wake_op(uint32_t *addr, int nwake, uint32_t *addr2, int nwake2, uint32_t val3);

/* ptrace.c -- Linux's ptrace between two ilinux processes (see that file) */
long ilx_ptrace(int request, int pid, void *addr, void *data);
void ilx_ptrace_init_from_env(void);
int  ilx_ptrace_traced(void);
void ilx_ptrace_note_nr(uint64_t nr);
int  ilx_ptrace_entry_stopped(void);
int  ilx_ptrace_mode(void);
long ilx_ptrace_stop(ucontext_t *uc, int reason, int sig, long status);
void ilx_ptrace_exec_stop(uint64_t entry, uint64_t sp);
void ilx_ptrace_exec_exit_stop(uint64_t entry, uint64_t sp);
int  ilx_ptrace_exec_entry_pending(void);
void ilx_ptrace_exit_event(int status);
int  ilx_ptrace_options(void);
void ilx_ptrace_fork_child(void);
int  ilx_ptrace_fault_stop(ucontext_t *uc, int sig);
int  ilx_ptrace_take_resume_sig(void);
/* The auxv the guest was started with, for /proc/<pid>/auxv. */
void ilx_guest_auxv(uint64_t **p, int *n);
void ilx_ptrace_publish_auxv(void);
void ilx_ptrace_exit_stop(int status);
int  ilx_ptrace_is_child(int pid);
long ilx_ptrace_wait(int pid, int options, int *status, int *real);
long ilx_ptrace_wait_any(int options, int *status, int *out_pid, int *real, int *from_kernel);
uint64_t ilx_thread_host_tcb(uint64_t rsp);      /* the TCB to swap to, by rsp */
uint64_t ilx_thread_guest_tp(uint64_t rsp);

/* proc.c -- the synthetic /proc */
int  ilx_proc_match(const char *path);
long ilx_proc_open(const char *path, int lxflags, int mode);
int  ilx_proc_readlink(const char *path, char *out, size_t n);
int  ilx_proc_exists(const char *path);
int  ilx_proc_is_link(const char *path);
void ilx_proc_closed(int fd);      /* release a materialized /proc or /sys directory */
const char *ilx_proc_dir_path(int fd);
/* proc.c: the guest's own view of its address space, for /proc/self/maps */
void ilx_maps_add(uint64_t lo, uint64_t hi, int prot, uint64_t off, const char *path);
void ilx_maps_remove(uint64_t lo, uint64_t hi);
void ilx_maps_protect(uint64_t lo, uint64_t hi, int prot);
int  ilx_proc_count(void);
void ilx_proc_kill_all_others(void);
long ilx_syslog(int type, char *buf, int len);
void ilx_host_mem(uint64_t *total, uint64_t *free_kb, uint64_t *avail_kb);
void ilx_host_vm(uint64_t *total, uint64_t *free_kb, uint64_t *avail_kb,
                 uint64_t *active_kb, uint64_t *inactive_kb, uint64_t *wired_kb);
/* The single CPU count that cpuinfo, sched_getaffinity and /proc/status share. */
int  ilx_cpu_count(void);
/* The container's recorded identity: ruid,euid,suid, rgid,egid,sgid. */
void ilx_id_get(uint32_t out[6]);

/* trap.c */
void ilx_statfs_to_lx(const struct statfs *d, int64_t *o);
void ilx_statfs_to_lx_typed(const struct statfs *d, int64_t *o, int64_t magic);
long ilx_sysinfo(void *out);

/* net.c -- sockets (constants generated from the two systems' headers) */
int  ilx_errno_dw_to_lx(int e);
int  ilx_errno_lx_to_dw(int e);
int  ilx_net_sa_to_dw(const void *lx, int lxlen, void *dw, int *dwlen);
int  ilx_net_sa_to_lx(const void *dw, int dwlen, void *lx, int *lxlen);
long ilx_net_socket(int domain, int type, int proto);
long ilx_net_socketpair(int domain, int type, int proto, int *sv);
long ilx_net_bind(int fd, const void *sa, int len);
long ilx_net_listen(int fd, int backlog);
long ilx_net_connect(int fd, const void *sa, int len);
long ilx_net_accept(int fd, void *sa, int *lenp, int flags);
long ilx_net_getname(int fd, void *sa, int *lenp, int peer);
long ilx_net_shutdown(int fd, int how);
long ilx_net_setsockopt(int fd, int level, int opt, const void *val, unsigned len);
long ilx_net_getsockopt(int fd, int level, int opt, void *val, unsigned *lenp);
long ilx_net_sendto(int fd, const void *buf, size_t len, int flags, const void *sa, int salen);
long ilx_net_recvfrom(int fd, void *buf, size_t len, int flags, void *sa, int *salen);
long ilx_net_sendmsg(int fd, const void *msghdr, int flags);
long ilx_net_recvmsg(int fd, void *msghdr, int flags);
long ilx_net_sendmmsg(int fd, void *vec, unsigned vlen, int flags);
long ilx_net_recvmmsg(int fd, void *vec, unsigned vlen, int flags, const int64_t *timeout);
void ilx_net_closed(int fd);
void ilx_net_dup(int oldfd, int newfd);
int  ilx_net_nl_is(int fd);
long ilx_net_nl_write(int fd, const void *buf, size_t len);
long ilx_net_ioctl(int fd, uint64_t req, uint64_t arg);

/* event.c -- poll/select */
long ilx_event_poll(void *fds, unsigned long nfds, int timeout_ms);
long ilx_event_select(int nfds, uint64_t *r, uint64_t *w, uint64_t *e, int64_t *tv);
long ilx_event_pselect6(int nfds, uint64_t *r, uint64_t *w, uint64_t *e,
                        const int64_t *ts, const uint64_t *sigmask);
long ilx_event_ppoll(void *fds, unsigned long nfds, const int64_t *ts,
                     const uint64_t *sigmask);
void ilx_fs_init(const char *root);
void ilx_fs_share_here(void);            /* the one directory shared with the Mac */
void ilx_fs_guest_path(const char *host, char *out, size_t n);
void ilx_fs_set_exec(const char *host_path);
int  ilx_fs_has_root(void);
const char *ilx_fs_root(void);
int  ilx_fs_path(const char *guest, char *out, size_t outsz);
int  ilx_fs_path_nofollow(const char *guest, char *out, size_t outsz);
int  ilx_fs_path_at(int dirfd, const char *guest, char *out, size_t outsz);
int  ilx_fs_path_at_ex(int dirfd, const char *guest, char *out, size_t outsz, int follow);
long ilx_fs_stat(const char *guest, void *buf, int kind, int fd);
long ilx_fs_stat_host(const char *host, void *buf, int kind);
long ilx_fs_open(const char *guest, int lxflags, int mode);
long ilx_fs_open_at(int dirfd, const char *guest, int lxflags, int mode);
/* A host path about to be created: mangle it if it would alias a
   differently-spelled existing entry (case-insensitive HFS+/APFS). */
void ilx_fs_case_create(char *path, size_t cap);
/* 1 = exact spelling present, 0 = only another case exists, -1 = not under
   the guest root.  Deletion must not touch a differently-spelled entry. */
int  ilx_fs_case_exact(const char *path);
/* /dev/full: a /dev/zero descriptor whose writes must fail ENOSPC. */
int  ilx_full_is(int fd);
void ilx_full_register(int fd);
void ilx_full_closed(int fd);
long ilx_fs_stat_at(int dirfd, const char *guest, void *buf, int kind);
long ilx_fs_readlink(const char *guest, char *buf, size_t n);
long ilx_fs_readlink_at(int dirfd, const char *guest, char *buf, size_t n);
long ilx_fs_access(const char *guest, int mode);
long ilx_fs_access_at(int dirfd, const char *guest, int mode);
long ilx_fs_getdents64(int fd, void *buf, size_t len);
void ilx_fs_forget(int fd);
int  ilx_fs_is_dir_cached(int fd);
void ilx_fs_rewind_dir(int fd);
void ilx_fs_set_proc_cwd(const char *p);   /* the guest chdir'd into /proc */
const char *ilx_fs_proc_cwd(void);
void ilx_fs_set_proc_cwd_fd(int fd);
long ilx_fs_statx(const char *guest, void *buf, int kind);
long ilx_fs_statx_at(int dirfd, const char *guest, void *buf, int kind);
long ilx_fs_statx_fd(int fd, void *buf);
long ilx_fs_flock(int fd, int op);
long ilx_fs_fcntl_lock(int fd, int cmd, uint64_t arg);

/* epoll.c */
long ilx_epoll_create(int flags);
long ilx_epoll_ctl(int epfd, int op, int fd, const void *event);
long ilx_epoll_wait(int epfd, void *events, int maxevents, int timeout_ms, const sigset_t *sigmask);
void ilx_epoll_closed(int fd);
long ilx_eventfd_create(unsigned initval, int flags);
long ilx_eventfd_read(int fd, void *buf, size_t len);
long ilx_eventfd_write(int fd, const void *buf, size_t len);
int  ilx_eventfd_is(int fd);
/* timerfd.c -- Linux's timerfd, threadless (see that file's comment) */
long ilx_timerfd_create(int clockid, int flags);
long ilx_timerfd_settime(int fd, int flags, const int64_t *nt, int64_t *ot);
long ilx_timerfd_gettime(int fd, int64_t *ot);
long ilx_timerfd_read(int fd, void *buf, size_t len);
int  ilx_timerfd_is(int fd);
/* posixtimer.c -- timer_create et al., threadless; signals queued at trap exit */
long ilx_timer_create(const uint64_t *a);
long ilx_timer_settime(const uint64_t *a);
long ilx_timer_gettime(const uint64_t *a);
long ilx_timer_getoverrun(const uint64_t *a);
long ilx_timer_delete(const uint64_t *a);
void ilx_posix_timer_reap(void);
int  ilx_posix_timer_has_active(void);
int  ilx_posix_timer_next_ms(void);
int  ilx_posix_timer_cap(int timeout_ms);
void ilx_posix_timer_fork_child(void);
void ilx_sig_queue_self(int lx, int timerid, int overrun, long value);
void ilx_timerfd_closed(int fd);
int  ilx_timerfd_poll_cap(const void *fds, unsigned long nfds, int timeout_ms);
int  ilx_timerfd_poll_mark(void *fds, unsigned long nfds);
int  ilx_timerfd_select_cap(const uint64_t *r, int nfds, int timeout_ms);
int  ilx_timerfd_select_mark(uint64_t *r, int nfds);
/* inotify.c -- Linux's inotify on kqueue */
long ilx_inotify_init(int flags);
long ilx_inotify_add_watch(int ifd, const char *path, uint32_t mask);
long ilx_inotify_rm_watch(int ifd, int wd);
long ilx_inotify_read(int fd, void *buf, size_t len);
int  ilx_inotify_is(int fd);
void ilx_inotify_closed(int fd);
void ilx_eventfd_closed(int fd);

/* shm.c -- System V shared memory (hybrid Darwin + file-backed fallback) */
long ilx_shmget(int key, size_t size, int flags);
long ilx_shmat(int shmid, const void *shmaddr, int shmflg);
long ilx_shmdt(const void *shmaddr);
long ilx_shmctl(int shmid, int cmd, void *buf);

/* vdso.c -- synthetic 1-page Linux vDSO (AT_SYSINFO_EHDR) */
uint64_t ilx_vdso_init(void);
uint64_t ilx_vdso_addr(void);

#ifdef __aarch64__
/* proc.c -- dynamic host ARM64 hardware capabilities (sysctlbyname -> Linux HWCAP/HWCAP2) */
void ilx_arm64_hwcaps(uint64_t *hwcap, uint64_t *hwcap2);
#endif

/* gs.c -- %gs (Linux TLS) handling */
uint64_t ilx_gs_base_get(void);             /* read this thread's gs base      */
void     ilx_gs_base_set(uint64_t base);    /* point gs somewhere else         */
void     ilx_gs_cache_host(void);           /* remember the Darwin TCB         */
uint64_t ilx_gs_host(void);
uint64_t ilx_gs_scratch_tls(void);
void     ilx_gs_note(int what, uint64_t base, uint64_t extra, int ret);
void     ilx_gs_dump(void);
void     ilx_gs_to_host(void);              /* gs := Darwin TCB (libc usable)  */

/* trap.c */
void ilx_trap_install(ilx_image *img);
void ilx_trap_set_verbose(int v);
void ilx_trap_set_strict(int v);
void ilx_trap_set_trace(int v);
int  ilx_trace_on(void);
int  ilx_in_trap(void);      /* the runtime is in control, not the guest        */
long ilx_trap_current_nr(void);  /* syscall being emulated (debug)              */
extern volatile uint64_t ilx_trap_guest_rsp;  /* interrupted rsp (debug)        */
void ilx_runtime_enter(void);
void ilx_runtime_leave(void);
void ilx_heap_init(void);                   /* brk() starts at ILX_BRK_BASE */
void ilx_rt_puts(const char *s);            /* freestanding output */
void ilx_rt_hex(uint64_t v);
void ilx_rt_dec(long v);

/* The guest's thread pointer: Linux's %fs base, which lives in %gs here.  It is
   shared with sig.c, which has to swap %gs around the guest's handlers. */
extern uint64_t ilx_guest_tp;

/* The guest's own argv/environ: main.c stores them when it builds the stack,
   and /proc/self/cmdline and /proc/self/environ hand them back. */
extern char **ilx_guest_argv;
extern int    ilx_guest_argc;
extern char **ilx_guest_envp;

/* For /proc: the monotonic clock, the guest's signal masks, the image extent
   and the path the guest was executed from. */
void     ilx_clock_monotonic(int64_t *sec, int64_t *nsec);
uint64_t ilx_sig_blocked(void);             /* the main thread's mask */
uint64_t ilx_sig_mask_for_rsp(uint64_t rsp);
uint64_t ilx_sig_blocked_for(uint64_t rsp);
void     ilx_sig_set_blocked_for(uint64_t rsp, uint64_t m);
uint64_t ilx_sig_handler_for(int lx);
void     ilx_sig_set_blocked(uint64_t m);
void     ilx_sig_force_pending(uint64_t m);
int      ilx_sig_has_pending(uint64_t unblocked_by);
uint64_t ilx_sig_ignored(void);
uint64_t ilx_sig_caught(void);
void     ilx_guest_image(uint64_t *base, uint64_t *end, const char **interp, uint64_t *interp_base);
void     ilx_guest_image_note(ilx_image *img);
const char *ilx_fs_exec(void);

/* sig.c -- Linux signals */
typedef struct {
    int   lx_sig;      /* Linux signal number                              */
    int   code;        /* Linux si_code                                    */
    int   from_pid;    /* si_pid                                           */
    int   uid;         /* si_uid                                           */
    int   status;      /* SIGCHLD si_status                                */
    void *addr;        /* si_addr for the fault signals                    */
    long  value;       /* si_value                                         */
} ilx_siginfo;

void ilx_sig_init(void);
void ilx_sig_set_trace(int v);
void ilx_sig_set_chld_debug(int v);
void ilx_sig_install_altstack_for_thread(void);
int  ilx_sig_install_new_altstack(void **base_out, size_t *len_out);
void ilx_sig_release_altstack(int slot, void *base, size_t len);
void ilx_sig_fork_child(void);
void ilx_sig_mark_thread_directed(int lx);  /* tgkill/tkill: not process-directed */
void ilx_sig_apply_tty_ucontext_mask(ucontext_t *uc);  /* TTIN/TTOU into sigreturn */
void ilx_sig_apply_tty_mask_now(uint64_t lxmask);     /* ... directly, no handler */
void ilx_sig_arm(int lx, uint64_t mask);    /* point Darwin at the guest's handler */
int  ilx_sig_deliver(const ilx_siginfo *si, ucontext_t *uc, int force);
int  ilx_sig_deliver_ready(ucontext_t *uc); /* pending-but-unblocked, at trap exit */
int  ilx_sig_return(ucontext_t *uc);        /* rt_sigreturn */
int  ilx_sig_in_delivery(void);
int  ilx_sig_pending_ready(void);           /* a wait must not sleep through it */
long ilx_sig_sigaction(const uint64_t *a, uint64_t rsp);
long ilx_sig_procmask(const uint64_t *a, uint64_t rsp);

/* signalfd.c -- Linux's signalfd: signals the guest blocked, as records */
long ilx_signalfd(int fd, const uint64_t *mask, int flags);
long ilx_signalfd_read(int fd, void *buf, size_t len);
int  ilx_signalfd_is(int fd);
int  ilx_signalfd_covers(int lx);
int  ilx_signalfd_push(int lx, const ilx_siginfo *si);
void ilx_signalfd_closed(int fd);
long ilx_sig_pending(const uint64_t *a);
long ilx_sig_timedwait(const uint64_t *a);
long ilx_sig_altstack(const uint64_t *a, uint64_t rsp);
long ilx_sig_kill(const uint64_t *a, int is_tgkill);
void ilx_wait_status_to_lx(int *status);   /* trap.c: Darwin signal number -> Linux */
int  ilx_sig_lx_to_darwin(int l);
int  ilx_sig_darwin_to_lx(int d);
/* Guarded accesses for PTRACE_PEEK/POKE: -1 instead of faulting the runtime. */
int  ilx_probe_fault(int sig);
int  ilx_mem_read(uint64_t addr, uint64_t *out);
int  ilx_mem_write(uint64_t addr, uint64_t val);
#if defined(__aarch64__) && defined(ILX_IOS)
int  ilx_probe_rwx_page(void *page);
#endif
/* What a guest address belongs to (for the fault report). */
int  ilx_maps_lookup(uint64_t addr, int *prot, uint64_t *off, const char **path);
extern void ilx_sig_restorer(void);         /* for guests with no SA_RESTORER */

#endif /* ILX_H */
