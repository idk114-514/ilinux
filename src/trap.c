/*
 * trap.c - the Linux system call layer.
 *
 * Every `syscall` instruction in the guest was rewritten to `int3; nop`, so each
 * guest system call arrives here as SIGTRAP with the guest registers sitting in
 * the signal's ucontext.  We translate the Linux syscall into Darwin calls,
 * write the result into %rax, and return -- the guest resumes as if the kernel
 * had answered.
 *
 * IMPORTANT: once the guest has a Linux TLS block in %gs, this code runs with a
 * foreign %gs, so it must never call Darwin libc (printf, malloc, errno... all
 * live off the TCB in %gs).  Only raw syscalls through ilx_raw() are safe.
 */
#include "ilx.h"
#include "hostcall.h"

#include <signal.h>
#include <pthread.h>
#include <ucontext.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/sysctl.h>
#include <errno.h>
#include <stdio.h>
#include <unistd.h>
#include <time.h>
#include <sys/time.h>
#include <sys/resource.h>
#include <sys/mount.h>
#include <sys/wait.h>
#include <sys/event.h>
#include <poll.h>
#include <sys/uio.h>
#include <fcntl.h>
#include <sys/stat.h>

/* Both systems use -2, but the macro is hidden behind feature-test guards. */
#ifndef AT_FDCWD
#define AT_FDCWD (-2)
#endif
#include <mach/mach_time.h>
#include "ios_compat.h"
#include "dbt_arm64.h"
#include <stdlib.h>
#include <mach-o/dyld.h>

extern char **environ;
#include <sys/mman.h>

/* ---------------------------------------------------------------- output */

void ilx_rt_puts(const char *s)
{
    size_t n = 0;
    while (s[n]) n++;
    if (n) ilx_raw3(ILX_CLASS_UNIX | ILX_SYS_write, 2, (long)s, (long)n);
}

void ilx_rt_hex(uint64_t v)
{
    char b[19];
    b[0] = '0'; b[1] = 'x';
    for (int i = 0; i < 16; i++) {
        int d = (int)((v >> ((15 - i) * 4)) & 0xf);
        b[2 + i] = (char)(d < 10 ? '0' + d : 'a' + d - 10);
    }
    b[18] = 0;
    ilx_rt_puts(b);
}

void ilx_rt_dec(long v)
{
    char b[24];
    int i = 23;
    b[i] = 0;
    int neg = v < 0;
    unsigned long u = neg ? (unsigned long)-v : (unsigned long)v;
    if (!u) b[--i] = '0';
    while (u) { b[--i] = (char)('0' + (u % 10)); u /= 10; }
    if (neg) b[--i] = '-';
    ilx_rt_puts(&b[i]);
}

/* ------------------------------------------------------- Linux syscalls */
#ifdef __aarch64__
#define ILX_UC_SP(uc) ((uc) ? (uc)->uc_mcontext->__ss.__sp : 0)
/* Linux aarch64 syscall numbers (include/uapi/asm-generic/unistd.h). */
#define LX_setxattr          5
#define LX_lsetxattr         6
#define LX_fsetxattr         7
#define LX_getxattr          8
#define LX_lgetxattr         9
#define LX_fgetxattr        10
#define LX_listxattr        11
#define LX_llistxattr       12
#define LX_flistxattr       13
#define LX_removexattr      14
#define LX_lremovexattr     15
#define LX_fremovexattr     16
#define LX_getcwd           17
#define LX_eventfd2         19
#define LX_epoll_create1    20
#define LX_epoll_ctl        21
#define LX_epoll_pwait      22
#define LX_dup              23
#define LX_dup3             24
#define LX_fcntl            25
#define LX_inotify_init1    26
#define LX_inotify_add_watch 27
#define LX_inotify_rm_watch 28
#define LX_ioctl            29
#define LX_ioprio_set       30
#define LX_ioprio_get       31
#define LX_flock            32
#define LX_mknodat          33
#define LX_mkdirat          34
#define LX_unlinkat         35
#define LX_symlinkat        36
#define LX_linkat           37
#define LX_renameat         38
#define LX_umount2          39
#define LX_mount            40
#define LX_statfs           43
#define LX_fstatfs          44
#define LX_truncate         45
#define LX_ftruncate        46
#define LX_fallocate        47
#define LX_faccessat        48
#define LX_chdir            49
#define LX_fchdir           50
#define LX_chroot           51
#define LX_fchmod           52
#define LX_fchmodat         53
#define LX_fchownat         54
#define LX_fchown           55
#define LX_openat           56
#define LX_close            57
#define LX_pipe2            59
#define LX_getdents64       61
#define LX_lseek            62
#define LX_read             63
#define LX_write            64
#define LX_readv            65
#define LX_writev           66
#define LX_pread64          67
#define LX_pwrite64         68
#define LX_preadv           69
#define LX_pwritev          70
#define LX_sendfile         71
#define LX_pselect6         72
#define LX_ppoll            73
#define LX_signalfd4        74
#define LX_splice           76
#define LX_tee              77
#define LX_readlinkat       78
#define LX_newfstatat       79
#define LX_fstat            80
#define LX_sync             81
#define LX_fsync            82
#define LX_fdatasync        83
#define LX_sync_file_range  84
#define LX_timerfd_create   85
#define LX_timerfd_settime  86
#define LX_timerfd_gettime  87
#define LX_utimensat        88
#define LX_capget           90
#define LX_capset           91
#define LX_personality      92
#define LX_exit             93
#define LX_exit_group       94
#define LX_waitid           95
#define LX_set_tid_address  96
#define LX_futex            98
#define LX_set_robust_list  99
#define LX_get_robust_list 100
#define LX_nanosleep       101
#define LX_getitimer       102
#define LX_setitimer       103
#define LX_timer_create    107
#define LX_timer_gettime   108
#define LX_timer_getoverrun 109
#define LX_timer_settime   110
#define LX_timer_delete    111
#define LX_clock_settime   112
#define LX_clock_gettime   113
#define LX_clock_getres    114
#define LX_clock_nanosleep 115
#define LX_syslog          116
#define LX_ptrace          117
#define LX_sched_setparam  118
#define LX_sched_setscheduler 119
#define LX_sched_getscheduler 120
#define LX_sched_getparam  121
#define LX_sched_setaffinity 122
#define LX_sched_getaffinity 123
#define LX_sched_yield     124
#define LX_sched_get_priority_max 125
#define LX_sched_get_priority_min 126
#define LX_sched_rr_get_interval  127
#define LX_kill            129
#define LX_tkill           130
#define LX_tgkill          131
#define LX_sigaltstack     132
#define LX_rt_sigsuspend   133
#define LX_rt_sigaction    134
#define LX_rt_sigprocmask  135
#define LX_rt_sigpending   136
#define LX_rt_sigtimedwait 137
#define LX_rt_sigqueueinfo 138
#define LX_rt_sigreturn    139
#define LX_setpriority     140
#define LX_getpriority     141
#define LX_reboot          142
#define LX_setregid        143
#define LX_setgid          144
#define LX_setreuid        145
#define LX_setuid          146
#define LX_setresuid       147
#define LX_getresuid       148
#define LX_setresgid       149
#define LX_getresgid       150
#define LX_setfsuid        151
#define LX_setfsgid        152
#define LX_times           153
#define LX_setpgid         154
#define LX_getpgid         155
#define LX_getsid          156
#define LX_setsid          157
#define LX_getgroups       158
#define LX_setgroups       159
#define LX_uname           160
#define LX_sethostname     161
#define LX_setdomainname   162
#define LX_getrlimit       163
#define LX_setrlimit       164
#define LX_getrusage       165
#define LX_umask           166
#define LX_prctl           167
#define LX_getcpu          168
#define LX_gettimeofday    169
#define LX_settimeofday    170
#define LX_getpid          172
#define LX_getppid         173
#define LX_getuid          174
#define LX_geteuid         175
#define LX_getgid          176
#define LX_getegid         177
#define LX_gettid          178
#define LX_sysinfo         179
#define LX_shmget          194
#define LX_shmctl          195
#define LX_shmat           196
#define LX_shmdt           197
#define LX_socket          198
#define LX_socketpair      199
#define LX_bind            200
#define LX_listen          201
#define LX_accept          202
#define LX_connect         203
#define LX_getsockname     204
#define LX_getpeername     205
#define LX_sendto          206
#define LX_recvfrom        207
#define LX_setsockopt      208
#define LX_getsockopt      209
#define LX_shutdown        210
#define LX_sendmsg         211
#define LX_recvmsg         212
#define LX_readahead       213
#define LX_brk             214
#define LX_munmap          215
#define LX_mremap          216
#define LX_clone           220
#define LX_execve          221
#define LX_mmap            222
#define LX_fadvise64       223
#define LX_mprotect        226
#define LX_msync           227
#define LX_mlock           228
#define LX_munlock         229
#define LX_mlockall        230
#define LX_munlockall      231
#define LX_mincore         232
#define LX_madvise         233
#define LX_remap_file_pages 234
#define LX_mbind           235
#define LX_get_mempolicy   236
#define LX_set_mempolicy   237
#define LX_migrate_pages   238
#define LX_move_pages      239
#define LX_rt_tgsigqueueinfo 240
#define LX_accept4         242
#define LX_recvmmsg        243
#define LX_wait4           260
#define LX_prlimit64       261
#define LX_fanotify_init   262
#define LX_fanotify_mark   263
#define LX_name_to_handle_at 264
#define LX_open_by_handle_at 265
#define LX_clock_adjtime   266
#define LX_syncfs          267
#define LX_setns           268
#define LX_sendmmsg        269
#define LX_process_vm_readv  270
#define LX_process_vm_writev 271
#define LX_sched_setattr     274
#define LX_sched_getattr     275
#define LX_renameat2       276
#define LX_seccomp         277
#define LX_getrandom       278
#define LX_memfd_create    279
#define LX_bpf             280
#define LX_execveat        281
#define LX_membarrier      283
#define LX_mlock2          284
#define LX_copy_file_range 285
#define LX_preadv2         286
#define LX_pwritev2        287
#define LX_pkey_mprotect   288
#define LX_pkey_alloc      289
#define LX_pkey_free       290
#define LX_statx           291
#define LX_rseq            293
#define LX_pidfd_send_signal 424
#define LX_io_uring_setup    425
#define LX_io_uring_enter    426
#define LX_io_uring_register 427
#define LX_open_tree         428
#define LX_move_mount        429
#define LX_fsopen            430
#define LX_fsconfig          431
#define LX_fsmount           432
#define LX_fspick            433
#define LX_pidfd_open      434
#define LX_clone3          435
#define LX_close_range     436
#define LX_openat2         437
#define LX_pidfd_getfd     438
#define LX_faccessat2      439
#define LX_process_madvise 440
#define LX_epoll_pwait2    441
#define LX_mount_setattr   442
#define LX_quotactl_fd     443
#define LX_landlock_create_ruleset 444
#define LX_landlock_add_rule 445
#define LX_landlock_restrict_self 446
#define LX_memfd_secret    447
#define LX_process_mrelease 448
#define LX_futex_waitv     449
#define LX_set_mempolicy_home_node 450
#define LX_cachestat       451
#define LX_fchmodat2       452
#define LX_map_shadow_stack 453
#define LX_futex_wake      454
#define LX_futex_wait      455
#define LX_futex_requeue   456
#define LX_statmount       457
#define LX_listmount       458
#define LX_lsm_get_self_attr 459
#define LX_lsm_set_self_attr 460
#define LX_lsm_list_modules 461
#define LX_mseal           462

/* Legacy x86_64-only syscalls absent on aarch64: unique negative sentinels so
   switch(nr) compiles cleanly across both architectures. */
#define LX_open         (-1001)
#define LX_stat         (-1002)
#define LX_lstat        (-1003)
#define LX_poll         (-1004)
#define LX_access       (-1005)
#define LX_pipe         (-1006)
#define LX_select       (-1007)
#define LX_dup2         (-1008)
#define LX_pause        (-1009)
#define LX_alarm        (-1010)
#define LX_fork         (-1011)
#define LX_vfork        (-1012)
#define LX_getdents     (-1013)
#define LX_rename       (-1014)
#define LX_mkdir        (-1015)
#define LX_rmdir        (-1016)
#define LX_creat        (-1017)
#define LX_link         (-1018)
#define LX_unlink       (-1019)
#define LX_symlink      (-1020)
#define LX_readlink     (-1021)
#define LX_chmod        (-1022)
#define LX_chown        (-1023)
#define LX_lchown       (-1024)
#define LX_getpgrp      (-1025)
#define LX_utime        (-1026)
#define LX_mknod        (-1027)
#define LX_arch_prctl   (-1028)
#define LX_time         (-1029)
#define LX_epoll_create (-1030)
#define LX_epoll_wait   (-1031)
#define LX_utimes       (-1032)
#define LX_inotify_init (-1033)
#define LX_futimesat    (-1034)
#define LX_signalfd     (-1035)
#define LX_eventfd      (-1036)
#else
#define ILX_UC_SP(uc) ((uc) ? (uc)->uc_mcontext->__ss.__rsp : 0)
#define LX_read          0
#define LX_write         1
#define LX_open          2
#define LX_close         3
#define LX_lseek         8
#define LX_mmap          9
#define LX_mremap       25
#define LX_msync        26
#define LX_mprotect     10
#define LX_munmap       11
#define LX_brk          12
#define LX_rt_sigaction 13
#define LX_rt_sigprocmask 14
#define LX_rt_sigreturn 15
#define LX_ioctl        16
#define LX_sysinfo      99
#define LX_flock        73
#define LX_setfsuid    122
#define LX_setfsgid    123
#define LX_getresuid   118
#define LX_getresgid   120
#define LX_setresuid   117
#define LX_setresgid   119
#define LX_setreuid    113
#define LX_setregid    114
#define LX_epoll_create 213
#define LX_epoll_ctl    233
#define LX_epoll_wait   232
#define LX_epoll_pwait  281
#define LX_epoll_create1 291
#define LX_timerfd_create  283
#define LX_timerfd_gettime 287
#define LX_timerfd_settime 286
#define LX_eventfd      284
#define LX_eventfd2     290
#define LX_sendfile     40
#define LX_copy_file_range 326
#define LX_fadvise64   221
#define LX_readahead   187
#define LX_rt_sigsuspend 130
#define LX_socket       41
#define LX_connect      42
#define LX_accept       43
#define LX_sendto       44
#define LX_recvfrom     45
#define LX_sendmsg      46
#define LX_recvmsg      47
#define LX_shutdown     48
#define LX_bind         49
#define LX_listen       50
#define LX_getsockname  51
#define LX_getpeername  52
#define LX_socketpair   53
#define LX_setsockopt   54
#define LX_getsockopt   55
#define LX_sendmmsg    307
#define LX_recvmmsg    299
#define LX_accept4     288
#define LX_poll          7
#define LX_select       23
#define LX_pselect6    270
#define LX_ppoll       271
#define LX_signalfd    282
#define LX_signalfd4   289
#define LX_writev       20
#define LX_readv        19
#define LX_pread64      17
#define LX_pwrite64     18
#define LX_access       21
#define LX_madvise      28
#define LX_remap_file_pages 216
#define LX_mbind        237
#define LX_set_mempolicy 238
#define LX_get_mempolicy 239
#define LX_migrate_pages 256
#define LX_move_pages   279
#define LX_sched_getaffinity 204
#define LX_nanosleep    35
#define LX_pause        34
#define LX_getitimer    36
#define LX_alarm        37
#define LX_setitimer    38
#define LX_getpid       39
#define LX_uname        63
#define LX_fcntl        72
#define LX_getcwd       79
#define LX_stat          4
#define LX_fstat         5
#define LX_lstat         6
#define LX_readlink     89
#define LX_statfs      137
#define LX_readlinkat  267
#define LX_rt_sigpending 127
#define LX_exit         60
#define LX_getuid      102
#define LX_getgid      104
#define LX_geteuid     107
#define LX_getegid     108
#define LX_arch_prctl  158
#define LX_gettid      186
#define LX_futex       202
#define LX_set_tid_address 218
#define LX_exit_group  231
#define LX_openat      257
#define LX_newfstatat  262
#define LX_set_robust_list 273
#define LX_prlimit64   302
#define LX_getrandom   318
#define LX_memfd_create 319
#define LX_inotify_init     253
#define LX_inotify_add_watch 254
#define LX_inotify_rm_watch 255
#define LX_inotify_init1    294
#define LX_dup          32
#define LX_dup2         33
#define LX_dup3        292
#define LX_pipe         22
#define LX_pipe2       293
#define LX_clone        56
#define LX_clone3     435
#define LX_fork         57
#define LX_vfork        58
#define LX_execve       59
#define LX_ptrace      101
#define LX_wait4        61
#define LX_getppid     110
#define LX_getpgrp     111
#define LX_getpgid     121
#define LX_getsid      124
#define LX_setpgid     109
#define LX_setuid      105
#define LX_setgroups   116
#define LX_setgid      106
#define LX_time        201
#define LX_sched_yield   24
#define LX_mincore       27
#define LX_umask         95
#define LX_gettimeofday  96
#define LX_truncate      76
#define LX_ftruncate     77
#define LX_fallocate    285
#define LX_rename        82
#define LX_creat         85
#define LX_kill          62
#define LX_tgkill       234
#define LX_tkill        200
#define LX_sigaltstack  131
#define LX_getrusage     98
#define LX_getrlimit     97
#define LX_setrlimit    160
#define LX_setsid       112
#define LX_getgroups    115
#define LX_fchdir        81
#define LX_chdir         80
#define LX_faccessat    269
#define LX_faccessat2   439
#define LX_fstatfs      138
#define LX_mkdir         83
#define LX_rmdir         84
#define LX_link          86
#define LX_unlink        87
#define LX_symlink       88
#define LX_chmod         90
#define LX_fchmod        91
#define LX_chown         92
#define LX_fchown        93
#define LX_lchown        94
#define LX_fsync         74
#define LX_fdatasync     75
#define LX_utimes       235
#define LX_futimesat    261
#define LX_mkdirat      258
#define LX_unlinkat     263
#define LX_renameat     264
#define LX_linkat       265
#define LX_symlinkat    266
#define LX_fchmodat     268
#define LX_fchownat     260
#define LX_utimensat    280
#define LX_clock_gettime 228
#define LX_clock_getres 229
#define LX_clock_nanosleep 230
#define LX_prctl       157
#define LX_statx       332
#define LX_getdents64  217
#define LX_getdents     78
#define LX_setxattr     188
#define LX_lsetxattr    189
#define LX_fsetxattr    190
#define LX_getxattr     191
#define LX_lgetxattr    192
#define LX_fgetxattr    193
#define LX_listxattr    194
#define LX_llistxattr   195
#define LX_flistxattr   196
#define LX_removexattr  197
#define LX_lremovexattr 198
#define LX_fremovexattr 199
#define LX_rseq        334
#define LX_shmget       29
#define LX_shmat        30
#define LX_shmctl       31
#define LX_shmdt        67
#define LX_rt_sigqueueinfo   129
#define LX_splice      275
#define LX_tee         276
#define LX_sync_file_range 277
#define LX_preadv      295
#define LX_pwritev     296
#define LX_rt_tgsigqueueinfo 297
#define LX_syncfs      306
#define LX_process_vm_readv  310
#define LX_process_vm_writev 311
#define LX_renameat2   316
#define LX_seccomp     317
#define LX_bpf         321
#define LX_execveat    322
#define LX_membarrier  324
#define LX_mlock2      325
#define LX_preadv2     327
#define LX_pwritev2    328
#define LX_pkey_mprotect 329
#define LX_pkey_alloc  330
#define LX_pkey_free   331
#define LX_io_uring_setup    425
#define LX_io_uring_enter    426
#define LX_io_uring_register 427
#define LX_pidfd_open  434
#define LX_close_range 436
#define LX_openat2     437
#define LX_pidfd_getfd 438
#define LX_process_madvise 440
#define LX_epoll_pwait2 441
#define LX_mount_setattr 442
#define LX_quotactl_fd 443
#define LX_landlock_create_ruleset 444
#define LX_landlock_add_rule 445
#define LX_landlock_restrict_self 446
#define LX_memfd_secret 447
#define LX_process_mrelease 448
#define LX_futex_waitv 449
#define LX_set_mempolicy_home_node 450
#define LX_pidfd_send_signal 424
#define LX_open_tree   428
#define LX_move_mount  429
#define LX_fsopen      430
#define LX_fsconfig    431
#define LX_fsmount     432
#define LX_fspick      433
#define LX_cachestat   451
#define LX_fchmodat2   452
#define LX_map_shadow_stack 453
#define LX_futex_wake  454
#define LX_futex_wait  455
#define LX_futex_requeue 456
#define LX_statmount   457
#define LX_listmount   458
#define LX_lsm_get_self_attr 459
#define LX_lsm_set_self_attr 460
#define LX_lsm_list_modules 461
#define LX_mseal       462
#define LX_fanotify_init 300
#define LX_fanotify_mark 301
#define LX_name_to_handle_at 303
#define LX_open_by_handle_at 304
#define LX_clock_adjtime 305
#define LX_setns       308
#define LX_sched_setattr 314
#define LX_sched_getattr 315
#define LX_times        100
#define LX_syslog       103
#define LX_capget       125
#define LX_capset       126
#define LX_utime        132
#define LX_mknod        133
#define LX_personality  135
#define LX_getpriority  140
#define LX_setpriority  141
#define LX_sched_setparam 142
#define LX_sched_getparam 143
#define LX_sched_setscheduler 144
#define LX_sched_getscheduler 145
#define LX_sched_get_priority_max 146
#define LX_sched_get_priority_min 147
#define LX_sched_rr_get_interval 148
#define LX_mlock        149
#define LX_munlock      150
#define LX_mlockall     151
#define LX_munlockall   152
#define LX_chroot       161
#define LX_sync         162
#define LX_settimeofday 164
#define LX_mount        165
#define LX_umount2      166
#define LX_reboot       169
#define LX_sethostname  170
#define LX_setdomainname 171
#define LX_sched_setaffinity 203
#define LX_clock_settime 227
#define LX_ioprio_set   251
#define LX_ioprio_get   252
#define LX_mknodat      259
#define LX_get_robust_list 274
#define LX_getcpu       309
#define LX_rt_sigtimedwait 128
#define LX_waitid       247
#define LX_timer_create 222
#define LX_timer_settime 223
#define LX_timer_gettime 224
#define LX_timer_getoverrun 225
#define LX_timer_delete 226
#endif

#define LX_RLIMIT_CPU     0
#define LX_RLIMIT_FSIZE   1
#define LX_RLIMIT_DATA    2
#define LX_RLIMIT_STACK   3
#define LX_RLIMIT_CORE    4
#define LX_RLIMIT_RSS     5
#define LX_RLIMIT_NPROC   6
#define LX_RLIMIT_NOFILE  7
#define LX_RLIMIT_MEMLOCK 8
#define LX_RLIMIT_AS      9

#define ARCH_SET_GS 0x1001
#define ARCH_SET_FS 0x1002
#define ARCH_GET_FS 0x1003
#define ARCH_GET_GS 0x1004

static int g_verbose;
static int g_exit_status;
static int g_exiting;

/* The guest's thread pointer -- Linux's %fs base, which we keep in %gs.  0 means
   the guest has not set up TLS yet, so %gs is still Darwin's.  sig.c needs it
   too: the guest's signal handlers run with the guest's TLS installed. */
uint64_t ilx_guest_tp;

/* vfork: pipe whose write end the child holds until it execs (see LX_vfork) */
static int g_vfork_fd = -1;

/* Per-fd memfd seals (F_ADD_SEALS / F_GET_SEALS for Wayland/GTK4/Chromium). */
#define ILX_MAX_MEMFD_SEALS 128
static struct { int fd; unsigned int seals; int allow_sealing; } g_memfd_seals[ILX_MAX_MEMFD_SEALS];

static void memfd_seal_register(int fd, int allow_sealing)
{
    for (int i = 0; i < ILX_MAX_MEMFD_SEALS; i++) {
        if (g_memfd_seals[i].fd == fd || g_memfd_seals[i].fd == 0) {
            g_memfd_seals[i].fd = fd;
            g_memfd_seals[i].seals = allow_sealing ? 0U : 1U /* F_SEAL_SEAL */;
            g_memfd_seals[i].allow_sealing = allow_sealing;
            return;
        }
    }
}

static void memfd_seal_closed(int fd)
{
    for (int i = 0; i < ILX_MAX_MEMFD_SEALS; i++)
        if (g_memfd_seals[i].fd == fd) { g_memfd_seals[i].fd = 0; g_memfd_seals[i].seals = 0; }
}

/* Lightweight pidfd table (pidfd_open / clone3(CLONE_PIDFD) / pidfd_send_signal / waitid). */
#define ILX_MAX_PIDFDS 256
static struct { int fd; pid_t pid; } g_pidfds[ILX_MAX_PIDFDS];
static volatile int g_pidfd_lock;

static inline void pidfd_lock(void)
{
    while (__atomic_test_and_set(&g_pidfd_lock, __ATOMIC_ACQUIRE)) { }
}
static inline void pidfd_unlock(void)
{
    __atomic_clear(&g_pidfd_lock, __ATOMIC_RELEASE);
}

static int pidfd_register(int fd, pid_t pid)
{
    pidfd_lock();
    for (int i = 0; i < ILX_MAX_PIDFDS; i++) {
        if (g_pidfds[i].fd == 0 || g_pidfds[i].fd == fd) {
            g_pidfds[i].fd = fd;
            g_pidfds[i].pid = pid;
            pidfd_unlock();
            return 0;
        }
    }
    pidfd_unlock();
    return -1;
}

static pid_t pidfd_lookup(int fd)
{
    if (fd <= 0) return -1;
    pid_t out = -1;
    pidfd_lock();
    for (int i = 0; i < ILX_MAX_PIDFDS; i++) {
        if (g_pidfds[i].fd == fd) { out = g_pidfds[i].pid; break; }
    }
    pidfd_unlock();
    return out;
}

static void pidfd_closed(int fd)
{
    if (fd <= 0) return;
    pidfd_lock();
    for (int i = 0; i < ILX_MAX_PIDFDS; i++)
        if (g_pidfds[i].fd == fd) { g_pidfds[i].fd = 0; g_pidfds[i].pid = 0; }
    pidfd_unlock();
}

static void pidfd_dup(int oldfd, int newfd)
{
    if (oldfd <= 0 || newfd <= 0 || oldfd == newfd) return;
    pid_t p = pidfd_lookup(oldfd);
    if (p > 0) pidfd_register(newfd, p);
}

static void pidfd_fork_child(void)
{
    /* Darwin kqueues are not inherited across fork(). */
    g_pidfd_lock = 0;
    memset(g_pidfds, 0, sizeof g_pidfds);
}

static long pidfd_create_for_pid(pid_t pid, unsigned int fl)
{
    if (pid <= 0 || (fl & ~(0x800U /* PIDFD_NONBLOCK */ | 0x80U /* PIDFD_THREAD */)))
        return -ILX_EINVAL;
    if (kill(pid, 0) != 0 && errno == ESRCH) return -3 /* ESRCH */;
    int kq = kqueue();
    if (kq < 0) return -(long)errno;
    fcntl(kq, F_SETFD, FD_CLOEXEC);
    if (fl & 0x800U) fcntl(kq, F_SETFL, fcntl(kq, F_GETFL, 0) | O_NONBLOCK);
    struct kevent kev;
    EV_SET(&kev, (uintptr_t)pid, EVFILT_PROC, EV_ADD | EV_ENABLE | EV_ONESHOT, NOTE_EXIT, 0, NULL);
    if (kevent(kq, &kev, 1, NULL, 0, NULL) != 0) {
        int err = errno;
        if (err == ESRCH) {
            /* Process already exited (or zombie): mark kq readable immediately so poll() returns POLLIN once. */
            EV_SET(&kev, 1, EVFILT_USER, EV_ADD | EV_ENABLE, 0, 0, NULL);
            kevent(kq, &kev, 1, NULL, 0, NULL);
            EV_SET(&kev, 1, EVFILT_USER, 0, NOTE_TRIGGER, 0, NULL);
            kevent(kq, &kev, 1, NULL, 0, NULL);
        } else {
            close(kq);
            return -(long)err;
        }
    }
    if (pidfd_register(kq, pid) != 0) { close(kq); return -24 /* EMFILE */; }
    return kq;
}

/* Spinlock serializing address-less mmap region selection + kernel mapping and brk().
   Without this, concurrent threads in dpkg-deb (liblzma MT), mpv, OpenJDK, or Chromium
   can receive identical addresses from ilx_mmap_region() and clobber each other via MAP_FIXED! */
static volatile int g_mmap_lock;
static inline void mmap_lock(void)
{
    while (__atomic_test_and_set(&g_mmap_lock, __ATOMIC_ACQUIRE)) { }
}
static inline void mmap_unlock(void)
{
    __atomic_clear(&g_mmap_lock, __ATOMIC_RELEASE);
}

/*
 * The container's fake identity.  The guest starts as root and may "drop"
 * privileges; nothing real moves (the Mac user's credentials are what access
 * the files), but the values must be *recorded* because callers verify the
 * drop.  apt's sandbox does setgroups/setresgid/setresuid and then checks
 * getuid/getgid/getresuid/getresgid against the target -- with hardcoded 0s it
 * failed with "Could not switch group" and the http method died.
 */
static uint32_t g_fuid, g_feuid, g_fsuid;
static uint32_t g_fgid, g_fegid, g_fsgid;
static uint32_t g_fgroups[64];
static int      g_fngroups = -1;      /* -1: never set; report the Mac's groups */

/* The container is root until the guest drops; anything in /proc that reports
   an identity must use these, not the host's (the Mac user 502/staff), or
   status, stat and ps tell three different stories. */
void ilx_id_get(uint32_t out[6])
{
    out[0] = g_fuid;  out[1] = g_feuid; out[2] = g_fsuid;
    out[3] = g_fgid;  out[4] = g_fegid; out[5] = g_fsgid;
}


/* strict mode (ILX_STRICT=1): an unknown syscall aborts the guest instead of
   returning -ENOSYS.  Useful while bringing a guest up. */
static int g_strict;
void ilx_trap_set_strict(int v) { g_strict = v; }

/* ILX_TRACE=1: log every translated call.  Indispensable when a guest stops
   somewhere unexpected -- this is the strace of ilinux. */
static int g_trace;
void ilx_trap_set_trace(int v) { g_trace = v; }

#define SP(i) ((const char *)(uintptr_t)a[i])

#ifdef ILX_IOS
/* Probe the process's actual usable user VA ceiling on iOS.
 * With com.apple.developer.kernel.extended-virtual-addressing, A12+ iOS 14-17
 * opens 256 GB..1 TB of user VA above the legacy 64 GB cap; without it we
 * gracefully stay inside 64 GB.  Chromium's PartitionAlloc needs a 32 GB-aligned
 * 32 GB PROT_NONE reservation that only fits when extended VA is used. */
static uint64_t ilx_ios_va_ceiling(void)
{
    static volatile uint64_t cached;
    uint64_t v = __atomic_load_n(&cached, __ATOMIC_ACQUIRE);
    if (v) return v;
    const char *env = getenv("ILX_IOS_MAX_VA");
    if (env && env[0]) {
        uint64_t ev = (uint64_t)strtoull(env, NULL, 0);
        if (ev >= 0x1000000000ULL) {
            __atomic_store_n(&cached, ev, __ATOMIC_RELEASE);
            return ev;
        }
    }
    static const uint64_t probes[] = {
        0x0fc00000000ULL, /* 1008 GB (1 TB user VA)   */
        0x07fc0000000ULL, /*  511 GB (512 GB user VA) */
        0x06fc0000000ULL, /*  447 GB (448 GB iOS EVA) */
        0x03fc0000000ULL, /*  255 GB (256 GB iOS EVA) */
        0x01fc0000000ULL, /*  127 GB (128 GB iOS EVA) */
        0x01840000000ULL, /*   97 GB (98+ GB VA)      */
        0x01000000000ULL, /*   64 GB (stock iOS VA)   */
    };
    uint64_t best = 0x1000000000ULL;
    for (size_t i = 0; i < sizeof(probes) / sizeof(probes[0]); i++) {
        static const uint64_t offs[2] = { 0x100000ULL, 0x2000000ULL };
        int ok = 0;
        for (int k = 0; k < 2; k++) {
            mach_vm_address_t a = probes[i] - offs[k];
            if (mach_vm_allocate(mach_task_self(), &a, ILX_PAGE_SIZE, VM_FLAGS_FIXED) == KERN_SUCCESS) {
                mach_vm_deallocate(mach_task_self(), a, ILX_PAGE_SIZE);
                ok = 1;
                break;
            }
        }
        if (ok) { best = probes[i]; break; }
    }
    if (getenv("ILX_MMAPDBG"))
        dprintf(2, "[ilx] ios va ceiling = 0x%llx (%llu GB)\n",
                (unsigned long long)best, (unsigned long long)(best >> 30));
    __atomic_store_n(&cached, best, __ATOMIC_RELEASE);
    return best;
}

static uint64_t ilx_find_free_range(uint64_t lo, uint64_t hi, uint64_t *cursor,
                                    uint64_t len, uint64_t align)
{
    if (align < ILX_PAGE_SIZE) align = ILX_PAGE_SIZE;
    if (hi <= lo || len == 0 || len > hi - lo) return 0;
    uint64_t lo_al = (lo + align - 1) & ~(align - 1);
    if (lo_al < lo || lo_al + len > hi || lo_al + len < lo_al) return 0;

    uint64_t cur = *cursor;
    int wrapped = 0;
    if (cur < lo_al) {
        cur = lo_al;
    } else {
        uint64_t ca = (cur + align - 1) & ~(align - 1);
        if (ca < cur || ca + len > hi || ca + len < ca) {
            cur = lo_al;
            wrapped = 1;
        } else {
            cur = ca;
        }
    }

    for (int tries = 0; tries < 4096; tries++) {
        if (cur + len > hi || cur + len < cur) {
            if (wrapped) return 0;
            cur = lo_al;
            wrapped = 1;
        }
        mach_vm_address_t a = cur;
        mach_vm_size_t size = 0;
        vm_region_basic_info_data_64_t info;
        mach_msg_type_number_t cnt = VM_REGION_BASIC_INFO_COUNT_64;
        mach_port_t obj = MACH_PORT_NULL;
        kern_return_t kr = mach_vm_region(mach_task_self(), &a, &size,
                                          VM_REGION_BASIC_INFO_64,
                                          (vm_region_info_t)&info, &cnt, &obj);
        if (kr != KERN_SUCCESS || a >= cur + len) {
            uint64_t alen = (len + ILX_PAGE_MASK) & ~ILX_PAGE_MASK;
            *cursor = cur + alen;
            return cur;
        }
        uint64_t step_end = (uint64_t)a + (uint64_t)size;
        if (step_end < (uint64_t)a) {
            if (wrapped) return 0;
            cur = lo_al;
            wrapped = 1;
            continue;
        }
        uint64_t next_cur;
        if (align > ILX_PAGE_SIZE) {
            next_cur = (step_end + align - 1) & ~(align - 1);
        } else {
            next_cur = (step_end + 0xfffffULL) & ~0xfffffULL;
        }
        if (next_cur <= cur) next_cur = cur + align;
        cur = next_cur;
    }
    return 0;
}
#endif

/*
 * Hand out an address-less mapping inside our own Linux-like region.
 *
 * The guest's ld.so anchors its library placement to the first address the
 * kernel returns (+1 MB, measured), so it maps libraries *inside* this region.
 * A plain bump pointer would then hand out an address on top of them and
 * MAP_FIXED would wipe a library's code.  So ask the kernel what is already
 * mapped and step over it.
 */
uint64_t ilx_mmap_region(uint64_t len)
{
    static uint64_t next;
#ifdef ILX_IOS
    static uint64_t small_next;
    static uint64_t low_jumbo_next;
    static uint64_t hi_jumbo_next;
    static uint64_t jumbo_next;
#endif
    if (!next) {
        /* ILX_MMAP_BASE exists only for experiments: some guest programs
           (gcc's garbage collector above all) behave differently depending on
           where their anonymous mappings land, and this makes that variable
           testable without a rebuild. */
        const char *b = getenv("ILX_MMAP_BASE");
        if (b && b[0]) {
            next = (uint64_t)strtoull(b, NULL, 0);
        } else {
            /*
             * Randomize the base, as Linux randomizes mmap_base for every
             * process.  A fixed, page-aligned base gave every allocation the
             * same low address bits, and that regularity was enough to turn a
             * latent gcc bug into a reproducible ICE in compute_may_aliases
             * (see the comment on the advance below).  The region starts well
             * above 0x7f0000000000 (where the guest's ld-linux lives) and the
             * 256 GB window stays far below the guest stack.  Page granularity
             * keeps MAP_FIXED happy.
             */
#ifdef ILX_IOS
#ifdef __aarch64__
            /* iOS: keep normal small allocations (< 256 MB) in 0x580000000..0x600000000
               (2 GiB, modest 0..16 MB ASLR) so 0x600000000..0xeb0000000 (34.75 GiB)
               stays completely contiguous and unfragmented around 0x800000000 (32 GiB)
               for massive JS heap cages (Bun/JSC MarkedBlockCage, V8, PartitionAlloc). */
            small_next = 0x580000000ULL +
                         ((uint64_t)(arc4random() & 0x3ff) << 14);
            low_jumbo_next = 0x280000000ULL;
            next = 0x600000000ULL;
#else
            next = 0x600000000ULL /* ILX_IOS */ +
                   ((uint64_t)(arc4random() & 0x3ffffff) << 12);
#endif
#else
#ifdef __aarch64__
            next = 0x7f4000000000ULL +
                   ((uint64_t)(arc4random() & 0xffffff) << 14);
#else
            next = 0x7f4000000000ULL +
                   ((uint64_t)(arc4random() & 0x3ffffff) << 12);
#endif
#endif
        }
    }

#ifdef ILX_IOS
    const int dbt_mode      = ilx_dbt_active();
    const uint64_t small_lo = dbt_mode ? 0x280000000ULL : 0x580000000ULL;
    const uint64_t small_hi = dbt_mode ? 0x2c0000000ULL : 0x600000000ULL;
    const uint64_t ios_lo   = dbt_mode ? 0x2c0000000ULL : 0x600000000ULL;
    const uint64_t ios_hi   = dbt_mode ? 0xde0000000ULL : 0xeb0000000ULL;
    uint64_t va_max = ilx_ios_va_ceiling();
    uint64_t jumbo_lo = 0x1000000000ULL;
    uint64_t jumbo_hi = (va_max > jumbo_lo + 0x10000000ULL) ? (va_max - 0x10000000ULL) : 0;
    if (!jumbo_next) jumbo_next = jumbo_lo;
    if (small_next < small_lo || small_next >= small_hi)
        small_next = small_lo + ((uint64_t)(arc4random() & 0x1ff) << 14);
    if (!low_jumbo_next) low_jumbo_next = 0x280000000ULL;
    if (!hi_jumbo_next) hi_jumbo_next = 0x900000000ULL;

    uint64_t align = ILX_PAGE_SIZE;
    if (len >= (256ULL << 20)) {
        /* Naturally align power-of-2 jumbo reservations up to 32 GB so
           Bun MarkedBlockCage (32 GB), Chromium PartitionAlloc (32 GB), and
           V8/SpiderMonkey cages (4 GB) succeed cleanly. */
        if ((len & (len - 1)) == 0) {
            align = len;
            if (align > 0x800000000ULL) align = 0x800000000ULL;
            /* On 64 GB iOS VA, cap 8 GB over-allocations (e.g. 4 GB Gigacage
               + 4 GB) to 4 GB alignment so they pack at 0x300000000..0x500000000
               and trim to 0x300..0x400, preserving 39.5 GB contiguous above! */
            if (dbt_mode && jumbo_hi <= jumbo_lo && len == 0x200000000ULL)
                align = 0x100000000ULL;
        } else {
            align = (256ULL << 20);
        }
        if (jumbo_hi > jumbo_lo) {
            uint64_t r = ilx_find_free_range(jumbo_lo, jumbo_hi, &jumbo_next, len, align);
            if (r) return r;
            if (align > ILX_PAGE_SIZE) {
                r = ilx_find_free_range(jumbo_lo, jumbo_hi, &jumbo_next, len, ILX_PAGE_SIZE);
                if (r) return r;
            }
        }
        if (dbt_mode) {
            /* In DBT mode [0x2c0000000..0xde0000000) is a single 44.5 GiB band.
               Scan from ios_lo so rejected/unmapped probe slots are immediately
               reused and lower allocations pack tightly at the bottom, leaving
               up to 39.5 GiB contiguous across 0x800000000! */
            uint64_t pcur = ios_lo;
            uint64_t r = ilx_find_free_range(ios_lo, ios_hi, &pcur, len, align);
            if (r) return r;
            if (align > ILX_PAGE_SIZE) {
                pcur = ios_lo;
                r = ilx_find_free_range(ios_lo, ios_hi, &pcur, len, ILX_PAGE_SIZE);
                if (r) return r;
            }
            return 0;
        }
        /* For medium jumbos (256 MB .. 4 GB) on 64 GB iOS VA, try the free
           10..16 GB gap (contains 4 GB-aligned 0x300000000..0x400000000) first
           so Gigacage / V8 cages don't fragment the 34.75 GB span around 0x800000000! */
        if (len <= 0x100000000ULL) {
            uint64_t r = ilx_find_free_range(0x280000000ULL, 0x400000000ULL, &low_jumbo_next, len, align);
            if (r) return r;
            /* Also try above 36 GB (0x900000000..0xeb0000000) before touching 0x800000000. */
            r = ilx_find_free_range(0x900000000ULL, ios_hi, &hi_jumbo_next, len, align);
            if (r) return r;
        }
        uint64_t r = ilx_find_free_range(ios_lo, ios_hi, &next, len, align);
        if (r) return r;
        /* Fallback to page alignment for non-power-of-2 over-allocations
           like Bun's (size + 32 GiB) = 32.06..34.75 GiB straddling 0x800000000! */
        if (align > ILX_PAGE_SIZE) {
            uint64_t pcur = ios_lo;
            r = ilx_find_free_range(ios_lo, ios_hi, &pcur, len, ILX_PAGE_SIZE);
            if (r) return r;
        }
        return 0;
    }

    uint64_t r = ilx_find_free_range(small_lo, small_hi, &small_next, len, ILX_PAGE_SIZE);
    if (r) return r;
    if (!dbt_mode) {
        r = ilx_find_free_range(0x280000000ULL, 0x400000000ULL, &low_jumbo_next, len, ILX_PAGE_SIZE);
        if (r) return r;
    }
    r = ilx_find_free_range(ios_lo, ios_hi, &next, len, ILX_PAGE_SIZE);
    if (r) return r;
    if (jumbo_hi > jumbo_lo)
        return ilx_find_free_range(jumbo_lo, jumbo_hi, &jumbo_next, len, ILX_PAGE_SIZE);
    return 0;
#else
    for (int tries = 0; tries < 4096; tries++) {
        mach_vm_address_t a = next;
        mach_vm_size_t size = 0;
        vm_region_basic_info_data_64_t info;
        mach_msg_type_number_t cnt = VM_REGION_BASIC_INFO_COUNT_64;
        mach_port_t obj = MACH_PORT_NULL;
        kern_return_t kr = mach_vm_region(mach_task_self(), &a, &size,
                                          VM_REGION_BASIC_INFO_64,
                                          (vm_region_info_t)&info, &cnt, &obj);
        if (kr != KERN_SUCCESS) break;                 /* nothing there: free */
        if (a >= next + len) break;                    /* first hole is past us */
        next = (uint64_t)(a + size + 0xfffffULL) & ~0xfffffULL;
    }
    uint64_t got = next;
    /* Pack the mappings page by page, the way Linux does.  Rounding every
       allocation up to 1 MB (the old behaviour) gave every arena and every
       malloc'd chunk the same low 20 bits.  gcc's garbage collector and hash
       tables both key off addresses, and that artificial regularity was enough
       to turn a latent tree-form-bitmap bug into a reproducible ICE in
       compute_may_aliases -- the crash came and went with the region's base
       address, and the same binary on Linux (where mmap packs page by page)
       never hit it.  Keep the region start aligned, but advance by the
       mapping's own pages. */
    next += (len + ILX_PAGE_MASK) & ~ILX_PAGE_MASK;
    if (next & ILX_PAGE_MASK) next = (next + ILX_PAGE_MASK) & ~ILX_PAGE_MASK;
    return got;
#endif
}

static long g_my_pid;

/*
 * Trace output is assembled into one buffer and emitted with a single write().
 * One write per token turned a multi-process trace into interleaved garbage --
 * the parent and each child share fd 2, so every line has to be atomic.
 */
static char g_tb[1024];   /* the fault report dumps 24 instruction bytes */
static int  g_tn;

static void tp(const char *s) { while (*s && g_tn < (int)sizeof g_tb - 1) g_tb[g_tn++] = *s++; }
static void tdec(long v)
{
    char b[24]; int i = 23; b[i] = 0;
    int neg = v < 0; unsigned long u = neg ? (unsigned long)-v : (unsigned long)v;
    if (!u) b[--i] = '0';
    while (u) { b[--i] = (char)('0' + (u % 10)); u /= 10; }
    if (neg) b[--i] = '-';
    tp(&b[i]);
}
static void thex(uint64_t v)
{
    char b[19]; b[0] = '0'; b[1] = 'x';
    for (int i = 0; i < 16; i++) {
        int d = (int)((v >> ((15 - i) * 4)) & 0xf);
        b[2 + i] = (char)(d < 10 ? '0' + d : 'a' + d - 10);
    }
    b[18] = 0;
    tp(b);
}
static void tflush(void)
{
    if (!g_tn) return;
    /* ILX_TRACE_TS=1 prefixes each line with seconds since the trace began.
       Without it a trace says *what* happened but not how long anything took,
       which is exactly the question when something waits and never returns. */
    static int ts = -1;
    static struct timeval t0;
    char out[1100];
    int n = 0;
    if (ts < 0) {
        extern char **environ;
        ts = 0;
        for (char **e = environ; e && *e; e++)
            if (e[0][0] == 'I' && strncmp(*e, "ILX_TRACE_TS=", 13) == 0) { ts = 1; break; }
        gettimeofday(&t0, NULL);
    }
    if (ts) {
        struct timeval tv;
        gettimeofday(&tv, NULL);
        long ms = (tv.tv_sec - t0.tv_sec) * 1000 + (tv.tv_usec - t0.tv_usec) / 1000;
        char b[24]; int i = 0;
        long v = ms; char d[20]; int k = 19; d[k] = 0;
        if (!v) d[--k] = '0';
        while (v) { d[--k] = (char)('0' + (v % 10)); v /= 10; }
        b[i++] = '['; while (d[k]) b[i++] = d[k++]; b[i++] = ']'; b[i++] = ' ';
        int copy = i < (int)sizeof out - g_tn ? i : 0;
        memcpy(out, b, (size_t)copy);
        n = copy;
    }
    if (n + g_tn <= (int)sizeof out) {
        memcpy(out + n, g_tb, (size_t)g_tn);
        ilx_raw3(ILX_CLASS_UNIX | ILX_SYS_write, 2, (long)out, n + g_tn);
    } else {
        ilx_raw3(ILX_CLASS_UNIX | ILX_SYS_write, 2, (long)g_tb, g_tn);
    }
    g_tn = 0;
}

/* Which argument of which call is a path (or a string) worth showing? */
/*
 * A guest symlink whose target starts with '/' must not be stored verbatim:
 * the host would resolve it against the *Mac's* root.  Store the equivalent
 * relative path instead, computed in host space from the link's own directory
 * to the translated target -- so it works no matter whether the guest gave the
 * link path as absolute or relative.  apt builds its
 * /tmp/apt-dpkg-install-XXXXXX staging directory out of exactly such links
 * (`.../000-tzdata.deb -> /var/cache/apt/archives/...`), and dpkg's stat()
 * followed them to the Mac's /var/cache and failed with
 * "cannot stat pathname".
 *
 * readlink() then reports the relative spelling rather than the absolute one
 * the guest wrote.  Debian packages use relative links almost everywhere; the
 * exceptions (apt's staging links, openssl's /usr/lib/ssl/certs) are only ever
 * used as paths.
 */
static int lx_split_path(const char *p, char comp[][256], int max)
{
    int n = 0;
    while (*p && n < max) {
        while (*p == '/') p++;
        if (!*p) break;
        int k = 0;
        while (*p && *p != '/' && k < 255) comp[n][k++] = *p++;
        comp[n][k] = 0;
        n++;
    }
    return n;
}

static void lx_symlink_target(const char *linkhost, const char *target, char *out, size_t n)
{
    if (!target || target[0] != '/' || !ilx_fs_has_root()) {
        if (n) snprintf(out, n, "%s", target ? target : "");
        return;
    }
    char th[2048];
    if (ilx_fs_path(target, th, sizeof th) != 0) {
        if (n) snprintf(out, n, "%s", target);
        return;
    }
    char dir[4096], tmp[4096], rp[4096];
    snprintf(tmp, sizeof tmp, "%s", linkhost);
    char *slash = strrchr(tmp, '/');
    if (slash) *slash = 0; else snprintf(tmp, sizeof tmp, ".");
    if (!realpath(tmp, dir)) { if (n) snprintf(out, n, "%s", target); return; }
    if (realpath(th, rp)) snprintf(th, sizeof th, "%s", rp);

    char a[64][256], b[64][256];
    int na = lx_split_path(dir, a, 64);
    int nb = lx_split_path(th, b, 64);
    int common = 0;
    while (common < na && common < nb && strcmp(a[common], b[common]) == 0) common++;

    size_t o = 0;
    for (int i = common; i < na; i++) {
        if (o + 3 >= n) break;
        out[o++] = '.'; out[o++] = '.'; out[o++] = '/';
    }
    for (int i = common; i < nb; i++) {
        size_t len = strlen(b[i]);
        if (o + len + 2 >= n) break;
        memcpy(out + o, b[i], len); o += len;
        if (i + 1 < nb) out[o++] = '/';
    }
    if (o == 0) out[o++] = '.';
    out[o] = 0;
}

static int str_arg(uint64_t nr)
{
    switch ((long)nr) {
    case LX_open: case LX_stat: case LX_lstat: case LX_access: case LX_truncate:
    case LX_chdir: case LX_rename: case LX_mkdir: case LX_rmdir: case LX_creat:
    case LX_link: case LX_unlink: case LX_symlink: case LX_symlinkat: case LX_readlink:
    case LX_chmod: case LX_chown: case LX_lchown: case LX_mknod: case LX_execve:
        return 0;
    case LX_inotify_add_watch:
    case LX_openat: case LX_mkdirat: case LX_fchownat: case LX_newfstatat:
    case LX_unlinkat: case LX_renameat: case LX_linkat:
    case LX_readlinkat: case LX_fchmodat: case LX_fchmodat2: case LX_faccessat:
    case LX_utimensat: case LX_futimesat:
        return 1;
    default:
        return -1;
    }
}

static void tpc(char c) { if (g_tn < (int)sizeof g_tb - 1) g_tb[g_tn++] = c; }

static void tp_str(uint64_t ptr)
{
    const char *p = (const char *)(uintptr_t)ptr;
    if (!p) { tp("NULL"); return; }
    tpc('"');
    for (int i = 0; i < 120 && p[i]; i++) {
        unsigned char c = (unsigned char)p[i];
        tpc((c >= 32 && c < 127) ? (char)c : '?');
    }
    tpc('"');
}

static void trace_call(uint64_t nr, const uint64_t *a, long ret)
{
    tp("["); tdec(g_my_pid); tp("] ");
    tdec((long)nr);
    tp("(");
    int sa = str_arg(nr);
    for (int i = 0; i < 6; i++) {
        if (i) tp(", ");
        if (i == sa) tp_str(a[i]); else thex(a[i]);
    }
    tp(") = "); tdec(ret);
    /* symlink/rename carry a second path that the generic printer shows as hex;
       when one of them misbehaves the pair is the whole question. */
    if (((long)nr == LX_rename || (long)nr == LX_symlink) && a[1]) {
        tp(" 2nd="); tp_str(a[1]);
    } else if ((long)nr == LX_renameat && a[3]) {
        tp(" 2nd="); tp_str(a[3]);
    } else if ((long)nr == LX_symlinkat && a[2]) {
        tp(" 2nd="); tp_str(a[2]);
    }
    if (((long)nr == LX_poll || (long)nr == LX_ppoll) && ret > 0 && a[0]) {   /* show what came back ready */
        const unsigned char *p = (const unsigned char *)(uintptr_t)a[0];
        for (long i = 0; i < (long)a[1] && i < 4; i++) {
            tp("  {fd="); tdec(*(const int *)(const void *)(p + i * 8));
            tp(",ev="); thex(*(const unsigned short *)(const void *)(p + i * 8 + 4));
            tp(",rev="); thex(*(const unsigned short *)(const void *)(p + i * 8 + 6));
            tp("}");
        }
    }
    tp("\n");
    tflush();
}

/* (duplicate LX_* definitions consolidated at top of file) */

#define LX_RLIMIT_CPU     0
#define LX_RLIMIT_FSIZE   1
#define LX_RLIMIT_DATA    2
#define LX_RLIMIT_STACK   3
#define LX_RLIMIT_CORE    4
#define LX_RLIMIT_RSS     5
#define LX_RLIMIT_NPROC   6
#define LX_RLIMIT_NOFILE  7
#define LX_RLIMIT_MEMLOCK 8
#define LX_RLIMIT_AS      9

#define ARCH_SET_GS 0x1001
#define ARCH_SET_FS 0x1002
#define ARCH_GET_FS 0x1003
#define ARCH_GET_GS 0x1004

/* the guest's program break, in the Linux sense */
static uint64_t g_brk_base, g_brk_cur, g_brk_end;

/* --------------------------------------------------------- heap (brk) */

static uint64_t heap_init(void)
{
    if (!g_brk_base) {
        /* NOT right after the image, where Linux would put it: Darwin's own heap
           and our signal stack live there, and the guest takes its heap with
           MAP_FIXED.  See ilx_reserve_heap_area() in loader.c.
           ILX_BRK_BASE is an experiment knob: gcc's behaviour is sensitive to
           where its malloc heap lands, and this makes that variable testable
           without a rebuild. */
        const char *b = getenv("ILX_BRK_BASE");
        uint64_t def_brk = ILX_BRK_BASE;
#if defined(__aarch64__) && defined(ILX_IOS)
        /* In DBT mode on iOS, ld-linux sits at 0xde0000000 and stack at 0xe00000000
           (just below the 0xe00000000..0xf00000000 shadow window), so start brk at
           0xde1000000 (472 MB headroom) leaving 0x2c0000000..0xde0000000 contiguous! */
        if (ilx_dbt_active()) def_brk = 0xde1000000ULL;
#endif
        g_brk_base = b && b[0] ? (uint64_t)strtoull(b, NULL, 0) : def_brk;
        g_brk_cur = g_brk_base;
        g_brk_end = g_brk_base;
    }
    return g_brk_base;
}

static uint64_t sys_brk(uint64_t want)
{
    mmap_lock();
    if (!g_brk_base) heap_init();
    if (want == 0 || want < g_brk_base) {
        uint64_t cur = g_brk_cur;
        mmap_unlock();
        return cur;
    }
    if (want > g_brk_end) {
        uint64_t grow = (want - g_brk_end + 0xfffff) & ~0xfffffULL;
#ifdef ILX_IOS
        long r = ilx_ios_guest_mmap(g_brk_end, grow, PROT_READ | PROT_WRITE,
                                    MAP_PRIVATE | MAP_ANON | MAP_FIXED, -1, 0);
#else
        long r = ilx_raw(ILX_CLASS_UNIX | ILX_SYS_mmap, (long)g_brk_end, (long)grow,
                         PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON | MAP_FIXED, -1, 0);
#endif
        if (r < 0) {
            uint64_t cur = g_brk_cur;
            mmap_unlock();
            return cur;
        }
        g_brk_end += grow;
    }
    g_brk_cur = want;
    uint64_t cur = g_brk_cur;
    uint64_t base = g_brk_base;
    mmap_unlock();
    if (cur > base) ilx_maps_add(base, cur, 3 /*rw*/, 0, "[heap]");
    return cur;
}

/* ------------------------------------------------------------- mmap glue */

#define LX_MAP_SHARED     0x01
#define LX_MAP_PRIVATE    0x02
#define LX_MAP_FIXED      0x10
#define LX_MAP_ANONYMOUS  0x20
#define LX_MAP_GROWSDOWN  0x0100
#define LX_MAP_NORESERVE  0x4000
#define LX_MAP_POPULATE   0x8000
#define LX_MAP_STACK      0x20000
#define LX_MAP_FIXED_NOREPLACE 0x100000

#define DARWIN_MAP_ANON   0x1000        /* note: 0x1000 on Darwin, 0x20 on Linux */

#ifdef __aarch64__
#ifndef MAP_JIT
#define MAP_JIT 0x0800
#endif

/*
 * Apple Silicon JIT support (Hybrid MAP_JIT + Soft Demand W^X).
 *
 * macOS on arm64 enforces W^X on ordinary mappings, while allowing RWX on
 * non-fixed anonymous MAP_JIT mappings governed by per-thread hardware APRR
 * toggles (pthread_jit_write_protect_np).  We use:
 *   1. Hardware MAP_JIT for non-fixed anonymous RWX mmap (libffi, LuaJIT, etc.)
 *   2. Soft Demand W^X (RW initially, flipping 16 KB pages between RW and RX
 *      in ilx_fault on SIGBUS/SIGSEGV) for MAP_FIXED RWX mappings (e.g. V8
 *      code cages), file-backed RWX, and mprotect(..., PROT_WRITE|PROT_EXEC).
 */
#define ILX_JIT_MAX 4096
typedef struct {
    uint64_t lo;
    uint64_t hi;
    uint64_t last_wpg;
    int      is_map_jit;
} ilx_jit_region;

static ilx_jit_region g_jit_regions[ILX_JIT_MAX];
static volatile int g_jit_lock;

#ifdef ILX_IOS
static volatile int g_rwx_probe_lock;
static volatile int g_ios_rwx_state = -1; /* -1 untested, 0 soft W^X, 1 verified native RWX */

/* Probe once whether genuine non-MAP_JIT RWX pages actually execute and can be
 * rewritten in-place without trapping under this device's PPL/codesign policy.
 * Never trust mach_vm_protect(RWX) == 0 alone. */
static int ilx_ios_rwx_works(void)
{
    int st = __atomic_load_n(&g_ios_rwx_state, __ATOMIC_ACQUIRE);
    if (st >= 0) return st;

    while (__atomic_test_and_set(&g_rwx_probe_lock, __ATOMIC_ACQUIRE)) { }
    st = __atomic_load_n(&g_ios_rwx_state, __ATOMIC_ACQUIRE);
    if (st >= 0) {
        __atomic_clear(&g_rwx_probe_lock, __ATOMIC_RELEASE);
        return st;
    }

    int ok = 0;
    const char *force_soft = getenv("ILX_FORCE_SOFT_WX");
    if (!force_soft || !force_soft[0] || force_soft[0] == '0') {
        mach_vm_address_t pg = 0;
        if (mach_vm_allocate(mach_task_self(), &pg, ILX_PAGE_SIZE, VM_FLAGS_ANYWHERE) == KERN_SUCCESS) {
            if (mach_vm_protect(mach_task_self(), pg, ILX_PAGE_SIZE, FALSE,
                                VM_PROT_READ | VM_PROT_WRITE | VM_PROT_EXECUTE) == KERN_SUCCESS) {
                ok = ilx_probe_rwx_page((void *)(uintptr_t)pg);
            }
            mach_vm_deallocate(mach_task_self(), pg, ILX_PAGE_SIZE);
        }
    }
    if (getenv("ILX_MMAPDBG"))
        dprintf(2, "[ilx] ios rwx probe = %d (%s)\n", ok, ok ? "native RWX" : "Soft Demand W^X");
    __atomic_store_n(&g_ios_rwx_state, ok, __ATOMIC_RELEASE);
    __atomic_clear(&g_rwx_probe_lock, __ATOMIC_RELEASE);
    return ok;
}
#endif

static inline void jit_lock(void)
{
    while (__atomic_test_and_set(&g_jit_lock, __ATOMIC_ACQUIRE)) { }
}
static inline void jit_unlock(void)
{
    __atomic_clear(&g_jit_lock, __ATOMIC_RELEASE);
}

static void jit_region_remove_locked(uint64_t lo, uint64_t hi)
{
    for (int i = 0; i < ILX_JIT_MAX; i++) {
        uint64_t rlo = g_jit_regions[i].lo, rhi = g_jit_regions[i].hi;
        if (!rhi || hi <= rlo || lo >= rhi) continue;
        if (lo <= rlo && hi >= rhi) {
            g_jit_regions[i].lo = 0; g_jit_regions[i].hi = 0;
        } else if (lo <= rlo) {
            g_jit_regions[i].lo = hi;
        } else if (hi >= rhi) {
            g_jit_regions[i].hi = lo;
        } else {
            int mj = g_jit_regions[i].is_map_jit;
            g_jit_regions[i].hi = lo;
            for (int j = 0; j < ILX_JIT_MAX; j++) {
                if (!g_jit_regions[j].hi) {
                    g_jit_regions[j].lo = hi;
                    g_jit_regions[j].hi = rhi;
                    g_jit_regions[j].last_wpg = 0;
                    g_jit_regions[j].is_map_jit = mj;
                    break;
                }
            }
        }
    }
}

static void jit_region_add(uint64_t lo, uint64_t hi, int is_map_jit)
{
    lo &= ~ILX_PAGE_MASK;
    hi = (hi + ILX_PAGE_MASK) & ~ILX_PAGE_MASK;
    if (hi <= lo) return;
    jit_lock();
    jit_region_remove_locked(lo, hi);
    for (int i = 0; i < ILX_JIT_MAX; i++) {
        if (!g_jit_regions[i].hi) {
            g_jit_regions[i].lo = lo;
            g_jit_regions[i].hi = hi;
            g_jit_regions[i].last_wpg = lo;
            g_jit_regions[i].is_map_jit = is_map_jit;
            break;
        }
    }
    jit_unlock();
}

static void jit_region_remove(uint64_t lo, uint64_t hi)
{
    lo &= ~ILX_PAGE_MASK;
    hi = (hi + ILX_PAGE_MASK) & ~ILX_PAGE_MASK;
    if (hi <= lo) return;
    jit_lock();
    jit_region_remove_locked(lo, hi);
    jit_unlock();
}

static int jit_region_find(uint64_t addr, ilx_jit_region *out, int *idx_out)
{
    int found = 0;
    jit_lock();
    for (int i = 0; i < ILX_JIT_MAX; i++) {
        if (g_jit_regions[i].hi && addr >= g_jit_regions[i].lo && addr < g_jit_regions[i].hi) {
            if (out) *out = g_jit_regions[i];
            if (idx_out) *idx_out = i;
            found = 1;
            break;
        }
    }
    jit_unlock();
    return found;
}
#endif

/* Track non-private-anonymous mappings (MAP_SHARED and file-backed, including
 * iOS's pread-emulated MAP_FIXED file mappings) so LX_madvise(MADV_DONTNEED)
 * NEVER zeroes shared or file-backed pages, even when XNU reports
 * external_pager==0 or SM_PRIVATE (e.g. MAP_SHARED|MAP_ANON before fork). */
#define ILX_NOZERO_MAX 512
typedef struct { uint64_t lo, hi; int is_shared; } ilx_nozero_range;
static ilx_nozero_range g_nozero[ILX_NOZERO_MAX];
static volatile int g_nozero_lock;
static volatile int g_nozero_overflow;

static inline void nozero_lock(void)
{
    while (__atomic_test_and_set(&g_nozero_lock, __ATOMIC_ACQUIRE)) { }
}
static inline void nozero_unlock(void)
{
    __atomic_clear(&g_nozero_lock, __ATOMIC_RELEASE);
}

static void nozero_remove_locked(uint64_t lo, uint64_t hi)
{
    for (int i = 0; i < ILX_NOZERO_MAX; i++) {
        uint64_t rlo = g_nozero[i].lo, rhi = g_nozero[i].hi;
        if (!rhi || hi <= rlo || lo >= rhi) continue;
        if (lo <= rlo && hi >= rhi) {
            g_nozero[i].lo = 0; g_nozero[i].hi = 0; g_nozero[i].is_shared = 0;
        } else if (lo <= rlo) {
            g_nozero[i].lo = hi;
        } else if (hi >= rhi) {
            g_nozero[i].hi = lo;
        } else {
            int sh = g_nozero[i].is_shared;
            g_nozero[i].hi = lo;
            int placed = 0;
            for (int j = 0; j < ILX_NOZERO_MAX; j++) {
                if (!g_nozero[j].hi) {
                    g_nozero[j].lo = hi; g_nozero[j].hi = rhi; g_nozero[j].is_shared = sh;
                    placed = 1;
                    break;
                }
            }
            if (!placed) g_nozero_overflow = 1;
        }
    }
}

static void nozero_add(uint64_t lo, uint64_t hi, int is_shared)
{
    lo &= ~ILX_PAGE_MASK;
    hi = (hi + ILX_PAGE_MASK) & ~ILX_PAGE_MASK;
    if (hi <= lo) return;
    nozero_lock();
    nozero_remove_locked(lo, hi);
    int placed = 0;
    for (int i = 0; i < ILX_NOZERO_MAX; i++) {
        if (!g_nozero[i].hi) {
            g_nozero[i].lo = lo; g_nozero[i].hi = hi; g_nozero[i].is_shared = is_shared;
            placed = 1;
            break;
        }
    }
    if (!placed) g_nozero_overflow = 1;
    nozero_unlock();
}

static void nozero_remove(uint64_t lo, uint64_t hi)
{
    lo &= ~ILX_PAGE_MASK;
    hi = (hi + ILX_PAGE_MASK) & ~ILX_PAGE_MASK;
    if (hi <= lo) return;
    nozero_lock();
    nozero_remove_locked(lo, hi);
    nozero_unlock();
}

/* Check [s, e) against g_nozero.  If s itself is inside a nozero range, returns
 * 1 and sets *next_boundary to min(e, range.hi).  If a nozero range starts
 * later inside (s, e), returns 0 and clips *next_boundary to range.lo so the
 * caller processes only the clean prefix [s, range.lo). */
static int nozero_query(uint64_t s, uint64_t e, uint64_t *next_boundary)
{
    if (g_nozero_overflow) { *next_boundary = e; return 1; }
    uint64_t cut = e;
    int hit = 0;
    nozero_lock();
    for (int i = 0; i < ILX_NOZERO_MAX; i++) {
        uint64_t rlo = g_nozero[i].lo, rhi = g_nozero[i].hi;
        if (!rhi || rhi <= s || rlo >= e) continue;
        if (rlo <= s) {
            hit = 1;
            if (rhi < cut) cut = rhi;
        } else if (!hit && rlo < cut) {
            cut = rlo;
        }
    }
    nozero_unlock();
    *next_boundary = cut;
    return hit;
}

/* Linux <asm-generic/mman-common.h> MADV_* constants (differ from Darwin!). */
#define LX_MADV_NORMAL          0
#define LX_MADV_RANDOM          1
#define LX_MADV_SEQUENTIAL      2
#define LX_MADV_WILLNEED        3
#define LX_MADV_DONTNEED        4
#define LX_MADV_FREE            8
#define LX_MADV_REMOVE          9
#define LX_MADV_DONTFORK        10
#define LX_MADV_DOFORK          11
#define LX_MADV_MERGEABLE       12
#define LX_MADV_UNMERGEABLE     13
#define LX_MADV_HUGEPAGE        14
#define LX_MADV_NOHUGEPAGE      15
#define LX_MADV_DONTDUMP        16
#define LX_MADV_DODUMP          17
#define LX_MADV_WIPEONFORK      18
#define LX_MADV_KEEPONFORK      19
#define LX_MADV_COLD            20
#define LX_MADV_PAGEOUT         21
#define LX_MADV_POPULATE_READ   22
#define LX_MADV_POPULATE_WRITE  23
#define LX_MADV_DONTNEED_LOCKED 24

#define DW_MADV_DONTNEED        4
#define DW_MADV_FREE            5
#define DW_MADV_FREE_REUSABLE   7
#define DW_MADV_PAGEOUT         10
#define DW_VM_BEHAVIOR_ZERO     ((vm_behavior_t)12)

/* Fallback zeroing for older iOS kernels lacking VM_BEHAVIOR_ZERO (12):
 * zeroes ONLY pages currently resident in RAM (via mincore) so untouched sparse
 * reservations are never page-faulted in. */
static void zero_resident_fallback(uint64_t s, uint64_t slen, uint32_t swapped_out)
{
    if (swapped_out > 0)
        (void)ilx_raw3(ILX_CLASS_UNIX | 75 /* madvise */, (long)s, (long)slen, DW_MADV_FREE);
    unsigned char vec[256]; /* 256 * 16 KB = 4 MB per chunk */
    uint64_t cur = s, end = s + slen;
    while (cur < end) {
        uint64_t chunk = end - cur;
        uint64_t max_chunk = (uint64_t)sizeof(vec) * ILX_PAGE_SIZE;
        if (chunk > max_chunk) chunk = max_chunk;
        size_t npg = (size_t)(chunk / ILX_PAGE_SIZE);
        if (mincore((void *)(uintptr_t)cur, (size_t)chunk, (char *)vec) == 0) {
            for (size_t i = 0; i < npg; i++) {
                if (vec[i] & MINCORE_INCORE)
                    memset((void *)(uintptr_t)(cur + (uint64_t)i * ILX_PAGE_SIZE), 0, ILX_PAGE_SIZE);
            }
        }
        cur += chunk;
    }
}

static long sys_madvise(uint64_t addr, uint64_t len, int advice)
{
    if (addr & ILX_PAGE_MASK) return -ILX_EINVAL;
    if (len == 0) return 0;
    uint64_t end = (addr + len + ILX_PAGE_MASK) & ~ILX_PAGE_MASK;
    if (end <= addr) return -ILX_EINVAL;
    uint64_t alen = end - addr;

    switch (advice) {
    case LX_MADV_NORMAL:
    case LX_MADV_RANDOM:
    case LX_MADV_SEQUENTIAL:
    case LX_MADV_WILLNEED:
        return ilx_raw3(ILX_CLASS_UNIX | 75 /* madvise */, (long)addr, (long)alen, advice);

    case LX_MADV_POPULATE_READ:
    case LX_MADV_POPULATE_WRITE:
        return ilx_raw3(ILX_CLASS_UNIX | 75 /* madvise */, (long)addr, (long)alen, MADV_WILLNEED);

    case LX_MADV_COLD:
        /* Soft deactivation without discarding data -> Darwin MADV_DONTNEED (4). */
        (void)ilx_raw3(ILX_CLASS_UNIX | 75 /* madvise */, (long)addr, (long)alen, DW_MADV_DONTNEED);
        return 0;

    case LX_MADV_PAGEOUT:
        /* Try Darwin MADV_PAGEOUT (10); fall back to Darwin MADV_DONTNEED (4) if unsupported. */
        if (ilx_raw3(ILX_CLASS_UNIX | 75 /* madvise */, (long)addr, (long)alen, DW_MADV_PAGEOUT) < 0)
            (void)ilx_raw3(ILX_CLASS_UNIX | 75 /* madvise */, (long)addr, (long)alen, DW_MADV_DONTNEED);
        return 0;

    case LX_MADV_DONTFORK:
    case LX_MADV_DOFORK:
    case LX_MADV_MERGEABLE:
    case LX_MADV_UNMERGEABLE:
    case LX_MADV_HUGEPAGE:
    case LX_MADV_NOHUGEPAGE:
    case LX_MADV_DONTDUMP:
    case LX_MADV_DODUMP:
    case LX_MADV_KEEPONFORK:
        /* Linux-only advisory hints; never forward raw numbers (e.g. 10 = Darwin MADV_PAGEOUT!). */
        return 0;

    case LX_MADV_WIPEONFORK:
        /* Be honest: XNU does not wipe pages on fork; OpenSSL checks for EINVAL
           so it falls back to getpid() fork detection. */
        return -ILX_EINVAL;

    case LX_MADV_REMOVE:
        return -ILX_EINVAL;

    case LX_MADV_DONTNEED:
    case LX_MADV_DONTNEED_LOCKED:
    case LX_MADV_FREE: {
        int is_free_only = (advice == LX_MADV_FREE);
        int had_gap = 0;
        uint64_t cur = addr;
        while (cur < end) {
            mach_vm_address_t raddr = cur;
            mach_vm_size_t rsz = 0;
            vm_region_extended_info_data_t ext;
            mach_msg_type_number_t cnt = VM_REGION_EXTENDED_INFO_COUNT;
            mach_port_t obj = MACH_PORT_NULL;
            kern_return_t kr = mach_vm_region(mach_task_self(), &raddr, &rsz,
                                              VM_REGION_EXTENDED_INFO,
                                              (vm_region_info_t)&ext, &cnt, &obj);
            if (kr != KERN_SUCCESS || raddr >= end) {
                had_gap = 1;
                break;
            }
            if (raddr > cur) {
                had_gap = 1;
                cur = raddr;
            }
            uint64_t reg_end = raddr + rsz;
            if (reg_end > end) reg_end = end;
            if (reg_end <= cur) break;

            int xnu_priv_anon = (ext.external_pager == 0 &&
                                 ext.share_mode != SM_SHARED &&
                                 ext.share_mode != SM_TRUESHARED &&
                                 ext.share_mode != SM_SHARED_ALIASED);

            while (cur < reg_end) {
                uint64_t seg_end = reg_end;
                int nz = nozero_query(cur, reg_end, &seg_end);
                if (seg_end <= cur) seg_end = reg_end;
                uint64_t slen = seg_end - cur;

                if (xnu_priv_anon && !nz) {
                    if (is_free_only) {
                        /* Linux MADV_FREE: lazy discard of private anon pages
                           (no zero-fill guarantee) + drop iOS phys_footprint. */
                        if (ext.protection & VM_PROT_WRITE) {
                            if (ilx_raw3(ILX_CLASS_UNIX | 75, (long)cur, (long)slen, DW_MADV_FREE_REUSABLE) < 0)
                                (void)ilx_raw3(ILX_CLASS_UNIX | 75, (long)cur, (long)slen, DW_MADV_FREE);
                        }
                    } else {
                        /* Linux MADV_DONTNEED on private anon:
                           1. Zero existing resident/compressed pages without faulting
                              untouched pages (and safely COW-breaking after fork).
                           2. Mark MADV_FREE_REUSABLE so XNU immediately deducts them
                              from iOS jetsam phys_footprint. */
                        if (ext.protection & VM_PROT_WRITE) {
                            kern_return_t zkr = mach_vm_behavior_set(mach_task_self(), cur, slen,
                                                                     DW_VM_BEHAVIOR_ZERO);
                            if (zkr != KERN_SUCCESS &&
                                (ext.pages_resident > 0 || ext.pages_swapped_out > 0)) {
                                zero_resident_fallback(cur, slen, ext.pages_swapped_out);
                            }
                            if (ilx_raw3(ILX_CLASS_UNIX | 75, (long)cur, (long)slen, DW_MADV_FREE_REUSABLE) < 0)
                                (void)ilx_raw3(ILX_CLASS_UNIX | 75, (long)cur, (long)slen, DW_MADV_FREE);
                        } else if (ext.protection != VM_PROT_NONE) {
                            (void)ilx_raw3(ILX_CLASS_UNIX | 75, (long)cur, (long)slen, DW_MADV_FREE_REUSABLE);
                        }
                    }
                } else {
                    /* File-backed or MAP_SHARED: NEVER zero! */
                    if (is_free_only) return -ILX_EINVAL;
                    (void)ilx_raw3(ILX_CLASS_UNIX | 75, (long)cur, (long)slen, DW_MADV_DONTNEED);
                }
                cur = seg_end;
            }
        }
        return had_gap ? -ILX_ENOMEM : 0;
    }

    default:
        return -ILX_EINVAL;
    }
}

static long sys_mmap(uint64_t addr, uint64_t len, int prot, int flags, int fd, uint64_t off)
{
    int dflags = 0;
    if (flags & LX_MAP_SHARED)  dflags |= MAP_SHARED;
    if (flags & LX_MAP_PRIVATE) dflags |= MAP_PRIVATE;
    if (flags & LX_MAP_FIXED)   dflags |= MAP_FIXED;
    if (flags & LX_MAP_ANONYMOUS) dflags |= DARWIN_MAP_ANON;
    if (!dflags) dflags = MAP_PRIVATE;

#ifdef __aarch64__
    /* In non-PIE DBT mode, a MAP_FIXED / MAP_FIXED_NOREPLACE mapping below 4 GB
       maps into the 4 GB shadow window [low_base + addr] while returning the guest address! */
    if (ilx_dbt_active() && (flags & (LX_MAP_FIXED | LX_MAP_FIXED_NOREPLACE)) &&
        addr >= 0x10000ULL && addr < 0x100000000ULL) {
        uint64_t haddr = addr + ilx_dbt_low_base();
        int mprot = (prot & PROT_EXEC) ? (PROT_READ | PROT_WRITE) : prot;
        int allow_ov = (flags & LX_MAP_FIXED) ? 1 : 0;
        if (allow_ov) ilx_dbt_invalidate(addr, addr + len);
        mmap_lock();
#ifdef ILX_IOS
        long rr = ilx_ios_guest_mmap_ex(haddr, len, mprot, dflags | MAP_FIXED, fd, off, allow_ov);
#else
        long rr = ilx_ios_guest_mmap_ex(haddr, len, mprot, dflags | MAP_FIXED, fd, off, allow_ov);
#endif
        mmap_unlock();
        if (rr < 0) return rr;
        ilx_maps_add(addr, addr + len, prot, off, "");
        return (long)addr;
    }
#endif

#ifdef __aarch64__
    int is_rwx = ((prot & (PROT_WRITE | PROT_EXEC)) == (PROT_WRITE | PROT_EXEC));
    int need_patch = (fd >= 0 && len && (prot & 4 /* PROT_EXEC */) && !(flags & LX_MAP_SHARED));
#ifndef ILX_IOS
    /* macOS arm64: non-fixed anonymous RWX mmap -> hardware MAP_JIT (APRR).
       Do NOT use MAP_JIT on iOS because pthread_jit_write_protect_np does not
       exist there, leaving APRR stuck and trapping every JIT page into SIGSEGV. */
    if (is_rwx && (flags & LX_MAP_ANONYMOUS) && !(flags & LX_MAP_FIXED) && !(flags & LX_MAP_SHARED) && len) {
        mmap_lock();
        long rj = ilx_raw(ILX_CLASS_UNIX | ILX_SYS_mmap, (long)addr, (long)len,
                          PROT_READ | PROT_WRITE | PROT_EXEC,
                          (long)(MAP_PRIVATE | DARWIN_MAP_ANON | MAP_JIT), -1, 0);
        mmap_unlock();
        if (rj > 0) {
            jit_region_add((uint64_t)rj, (uint64_t)rj + len, 1);
            ilx_jit_write_protect(0);
            ilx_maps_add((uint64_t)rj, (uint64_t)rj + len, prot, 0, "");
            return rj;
        }
    }
#endif
    int can_rwx = 0;
#ifdef ILX_IOS
    /* Probe outside mmap_lock to prevent any lock nesting. */
    if (is_rwx && !need_patch && len)
        can_rwx = ilx_ios_rwx_works();
#endif
    int soft_wx = (is_rwx && !can_rwx);
#endif

    if (g_verbose) {
        ilx_rt_puts("[ilx] mmap(addr="); ilx_rt_hex(addr);
        ilx_rt_puts(", len="); ilx_rt_hex(len);
        ilx_rt_puts(", prot="); ilx_rt_dec(prot);
        ilx_rt_puts(", flags="); ilx_rt_hex((uint64_t)flags);
        ilx_rt_puts(", fd="); ilx_rt_dec(fd);
        ilx_rt_puts(")\n");
    }

    /* Serialize ALL guest vm_map mutations (address-less, hinted, MAP_FIXED,
       MAP_SHARED) with mmap_lock() so a hinted mmap() on one thread (LuaJIT,
       V8, musl) can never race with ilx_mmap_region() + MAP_FIXED on another
       thread and get silently overwritten. */
    mmap_lock();
    long r = -ILX_ENOMEM;
#ifdef ILX_IOS
    uint64_t orig_addr = addr;
    uint64_t va_max = ilx_ios_va_ceiling();
    if (!(flags & (LX_MAP_FIXED | LX_MAP_FIXED_NOREPLACE)) && addr &&
        (addr < 0x100000000ULL || addr >= va_max || addr + len > va_max ||
         addr + len < addr || (addr & ILX_PAGE_MASK)))
        addr = 0;

    int map_prot = prot;
#ifdef __aarch64__
    if (need_patch || soft_wx)
        map_prot = PROT_READ | PROT_WRITE;
#endif

    if ((flags & LX_MAP_FIXED_NOREPLACE) && !(flags & LX_MAP_SHARED) && len) {
        if (!addr || (addr & ILX_PAGE_MASK)) {
            r = -ILX_EINVAL;
        } else if (addr < 0x100000000ULL || addr >= va_max ||
                   addr + len > va_max || addr + len < addr) {
            r = -ILX_ENOMEM;
        } else {
            r = ilx_ios_guest_mmap_ex(addr, len, map_prot, dflags | MAP_FIXED,
                                      (int)fd, (uint64_t)off, 0);
#ifdef __aarch64__
            if (r == -EACCES && is_rwx && !soft_wx) {
                soft_wx = 1;
                map_prot = PROT_READ | PROT_WRITE;
                r = ilx_ios_guest_mmap_ex(addr, len, map_prot, dflags | MAP_FIXED,
                                          (int)fd, (uint64_t)off, 0);
            }
#endif
        }
    } else if (!(flags & LX_MAP_FIXED) && !(flags & LX_MAP_SHARED) && len) {
        int placed = 0;
        /* If guest passed a 32 GiB-aligned hint above iOS VA ceiling (e.g.
           Bun/JSC MarkedBlockCage probing 32 GiB-aligned slots), try our
           32 GiB-aligned slot 0x800000000 directly! */
        if (addr == 0 && orig_addr != 0 && (orig_addr & 0x7ffffffffULL) == 0 &&
            (flags & LX_MAP_ANONYMOUS) && prot == PROT_NONE &&
            len >= (64ULL << 20) && len <= 0x5e0000000ULL) {
            r = ilx_ios_guest_mmap_ex(0x800000000ULL, len, map_prot, dflags | MAP_FIXED,
                                      (int)fd, (uint64_t)off, 0);
            if (r > 0) placed = 1;
        }
        if (!placed && addr != 0) {
            /* Honour guest hint strictly without overwriting existing mappings. */
            r = ilx_ios_guest_mmap_ex(addr, len, map_prot, dflags | MAP_FIXED,
                                      (int)fd, (uint64_t)off, 0);
#ifdef __aarch64__
            if (r == -EACCES && is_rwx && !soft_wx) {
                soft_wx = 1;
                map_prot = PROT_READ | PROT_WRITE;
                r = ilx_ios_guest_mmap_ex(addr, len, map_prot, dflags | MAP_FIXED,
                                          (int)fd, (uint64_t)off, 0);
            }
#endif
            if (r != -EEXIST) placed = 1;
        }
        if (!placed) {
            for (int attempt = 0; attempt < 16; attempt++) {
                uint64_t cand = ilx_mmap_region(len);
                if (!cand) { r = -ILX_ENOMEM; break; }
                r = ilx_ios_guest_mmap_ex(cand, len, map_prot, dflags | MAP_FIXED,
                                          (int)fd, (uint64_t)off, 0);
#ifdef __aarch64__
                if (r == -EACCES && is_rwx && !soft_wx) {
                    soft_wx = 1;
                    map_prot = PROT_READ | PROT_WRITE;
                    r = ilx_ios_guest_mmap_ex(cand, len, map_prot, dflags | MAP_FIXED,
                                              (int)fd, (uint64_t)off, 0);
                }
#endif
                if (r != -EEXIST) break;
            }
            /* Final fallback for huge anonymous reservations (e.g. Chromium
               PartitionAlloc 32 GB / 64 GB pools) if fixed jumbo slots hit an
               OS carveout: let XNU's vm_map pick any free high VA range. */
            if (r < 0 && (flags & LX_MAP_ANONYMOUS) && len >= (64ULL << 20)) {
                mach_vm_address_t a = 0;
                mach_vm_size_t s = ((mach_vm_size_t)len + ILX_PAGE_MASK) & ~ILX_PAGE_MASK;
                if (s && mach_vm_allocate(mach_task_self(), &a, s, VM_FLAGS_ANYWHERE) == KERN_SUCCESS) {
                    if (a >= 0x100000000ULL && a + s < 0x800000000000ULL && a + s > a) {
                        vm_prot_t vp = VM_PROT_NONE;
                        if (map_prot & PROT_READ)  vp |= VM_PROT_READ;
                        if (map_prot & PROT_WRITE) vp |= VM_PROT_WRITE;
                        if (map_prot & PROT_EXEC)  vp |= VM_PROT_EXECUTE;
                        if (mach_vm_protect(mach_task_self(), a, s, FALSE, vp) == KERN_SUCCESS) {
                            r = (long)(uintptr_t)a;
                        } else {
                            mach_vm_deallocate(mach_task_self(), a, s);
                        }
                    } else {
                        mach_vm_deallocate(mach_task_self(), a, s);
                    }
                }
            }
        }
    } else {
        r = ilx_ios_guest_mmap_ex(addr, len, map_prot, dflags, (int)fd, (uint64_t)off, 1);
#ifdef __aarch64__
        if (r == -EACCES && is_rwx && !soft_wx) {
            soft_wx = 1;
            map_prot = PROT_READ | PROT_WRITE;
            r = ilx_ios_guest_mmap_ex(addr, len, map_prot, dflags, (int)fd, (uint64_t)off, 1);
        }
#endif
    }
    if (len >= (64ULL << 20) && getenv("ILX_MMAPDBG")) {
        dprintf(2, "[ilx-bigmmap] addr=%#llx len=%#llx (%llu MB) prot=%d flags=%#x fd=%d -> %#lx\n",
                (unsigned long long)orig_addr, (unsigned long long)len,
                (unsigned long long)(len >> 20), prot, flags, fd, r);
    }
#else /* !ILX_IOS */
    if (!(flags & LX_MAP_FIXED) && addr == 0 && len) {
        addr = ilx_mmap_region(len);
        dflags |= MAP_FIXED;
    }
#ifdef __aarch64__
    int map_prot = (need_patch || soft_wx) ? (PROT_READ | PROT_WRITE) : prot;
    r = ilx_raw(ILX_CLASS_UNIX | ILX_SYS_mmap, (long)addr, (long)len,
                (long)map_prot, (long)dflags, (long)fd, (long)off);
#else
    r = ilx_raw(ILX_CLASS_UNIX | ILX_SYS_mmap, (long)addr, (long)len,
                (long)prot, (long)dflags, (long)fd, (long)off);
#endif
#endif
    mmap_unlock();

    if (r > 0 && len) {
        char gp[512];
        if (fd >= 0 && fcntl((int)fd, F_GETPATH, gp) == 0) {
            char gname[512];
            ilx_fs_guest_path(gp, gname, sizeof gname);
            ilx_maps_add((uint64_t)r, (uint64_t)r + len, prot, off, gname);
        } else {
            ilx_maps_add((uint64_t)r, (uint64_t)r + len, prot, 0, "");
        }
        if ((flags & LX_MAP_SHARED) || fd >= 0) {
            nozero_add((uint64_t)r, (uint64_t)r + len, (flags & LX_MAP_SHARED) ? 1 : 0);
        } else if (flags & LX_MAP_FIXED) {
            nozero_remove((uint64_t)r, (uint64_t)r + len);
        }
#ifdef __aarch64__
        if (soft_wx) jit_region_add((uint64_t)r, (uint64_t)r + len, 0);
        else if (flags & LX_MAP_FIXED) jit_region_remove((uint64_t)r, (uint64_t)r + len);
#endif
    }
    if (r > 0 && fd >= 0 && len && (prot & 4 /* PROT_EXEC */) && !(flags & LX_MAP_SHARED)) {
        if (getenv("ILX_MMAPDBG")) dprintf(2, "[gm] patch_mapped start r=%#lx\n", r);
        long n = ilx_patch_mapped((int)fd, off, (uint64_t)r, len, prot);
        if (getenv("ILX_MMAPDBG")) dprintf(2, "[gm] patch_mapped done n=%ld\n", n);
#ifdef __aarch64__
        if (!soft_wx) {
            uint64_t alen = (len + ILX_PAGE_MASK) & ~ILX_PAGE_MASK;
            if (getenv("ILX_MMAPDBG")) dprintf(2, "[gm] raw mprotect r=%#lx alen=%#llx prot=%d\n", r, (unsigned long long)alen, prot);
            long mpr = ilx_raw3(ILX_CLASS_UNIX | ILX_SYS_mprotect, r, (long)alen, (long)prot);
            if (getenv("ILX_MMAPDBG")) dprintf(2, "[gm] raw mprotect -> %ld\n", mpr);
        }
#endif
        if (n && g_verbose) {
            ilx_rt_puts("[ilx] patched "); ilx_rt_dec(n);
            ilx_rt_puts(" item(s) in a library mapped at "); ilx_rt_hex((uint64_t)r);
            ilx_rt_puts("\n");
        }
    }
    return r;
}

/* -------------------------------------------------------------- uname */

struct lx_utsname { char sysname[65], nodename[65], release[65], version[65], machine[65], domainname[65]; };

static void fill_utsname(struct lx_utsname *u)
{
    const char *s;
    s = "Linux";            memcpy(u->sysname, s, strlen(s));
    s = "ilinux";           memcpy(u->nodename, s, strlen(s));
    memcpy(u->release, ILX_UTS_RELEASE, strlen(ILX_UTS_RELEASE));
    memcpy(u->version, ILX_UTS_VERSION, strlen(ILX_UTS_VERSION));
#ifdef __aarch64__
    s = "aarch64";          memcpy(u->machine, s, strlen(s));
#else
    s = "x86_64";           memcpy(u->machine, s, strlen(s));
#endif
    s = "(none)";           memcpy(u->domainname, s, strlen(s));
}

/* --------------------------------------------------------- getrandom */

static long sys_getrandom(void *buf, size_t len, unsigned flags)
{
    (void)flags;
    long fd = ilx_raw3(ILX_CLASS_UNIX | ILX_SYS_open, (long)"/dev/urandom", 0, 0);
    if (fd < 0) {
        /* fall back to something non-repeating enough to get a program started */
        static uint64_t seed = 0x2545f4914f6cdd1dULL;
        unsigned char *p = buf;
        for (size_t i = 0; i < len; i++) {
            seed ^= seed << 13; seed ^= seed >> 7; seed ^= seed << 17;
            p[i] = (unsigned char)seed;
        }
        return (long)len;
    }
    long got = ilx_raw3(ILX_CLASS_UNIX | ILX_SYS_read, fd, (long)buf, (long)len);
    ilx_raw1(ILX_CLASS_UNIX | ILX_SYS_close, fd);
    return got < 0 ? got : (long)len;
}

/* Linux struct statfs (120 bytes, all 8-byte fields) from Darwin's. */
/* Linux filesystem magic numbers that programs actually check for. */
#define LX_PROC_SUPER_MAGIC 0x9fa0
#define LX_TMPFS_MAGIC      0x01021994
#define LX_EXT4_MAGIC       0xEF53

void ilx_statfs_to_lx_typed(const struct statfs *d, int64_t *o, int64_t magic)
{
    ilx_statfs_to_lx(d, o);
    o[0] = magic;
}

void ilx_statfs_to_lx(const struct statfs *d, int64_t *o)
{
    memset(o, 0, 120);
    o[0]  = LX_EXT4_MAGIC;                            /* f_type: ext2/3/4 */
    o[1]  = d->f_bsize;
    o[2]  = (int64_t)d->f_blocks;
    o[3]  = (int64_t)d->f_bfree;
    o[4]  = (int64_t)d->f_bavail;
    o[5]  = (int64_t)d->f_files;
    o[6]  = (int64_t)d->f_ffree;
    memcpy(&o[7], &d->f_fsid, 8);                     /* f_fsid (8 bytes) */
    o[8]  = 255;                                      /* f_namelen */
    o[9]  = d->f_bsize;                               /* f_frsize  */
    o[10] = d->f_flags;                               /* f_flags   */
}

/* Linux struct sysinfo: what free/uptime/vmstat read. */
long ilx_sysinfo(void *out)
{
    unsigned char *b = (unsigned char *)out;
    memset(b, 0, 112);
    int64_t sec, nsec;
    ilx_clock_monotonic(&sec, &nsec);
    uint64_t total = 0, free_kb = 0, avail_kb = 0;
    ilx_host_mem(&total, &free_kb, &avail_kb);
    double l[3] = { 0, 0, 0 };
    getloadavg(l, 3);
    *(int64_t *)(b + 0)  = sec;
    *(uint64_t *)(b + 8)  = (uint64_t)(l[0] * 65536.0);
    *(uint64_t *)(b + 16) = (uint64_t)(l[1] * 65536.0);
    *(uint64_t *)(b + 24) = (uint64_t)(l[2] * 65536.0);
    *(uint64_t *)(b + 32) = total;
    *(uint64_t *)(b + 40) = free_kb * 1024;
    *(uint64_t *)(b + 56) = (total > avail_kb * 1024) ? total - avail_kb * 1024 : 0;
    *(uint16_t *)(b + 80) = (uint16_t)ilx_proc_count();
    *(uint64_t *)(b + 88) = total;
    *(uint64_t *)(b + 96) = avail_kb * 1024;
    *(uint32_t *)(b + 104) = 1;                       /* mem_unit */
    return 0;
}

/* One monotonic clock for the runtime (clock_gettime and /proc/uptime). */
void ilx_clock_monotonic(int64_t *sec, int64_t *nsec)
{
    static mach_timebase_info_data_t tb;
    if (!tb.denom) mach_timebase_info(&tb);
    uint64_t ns = mach_absolute_time() * (uint64_t)tb.numer / (uint64_t)tb.denom;
    *sec = (int64_t)(ns / 1000000000ULL);
    *nsec = (int64_t)(ns % 1000000000ULL);
}

/* ------------------------------------------------------------ dispatch */

/*
 * Translate a Darwin wait status into the Linux one a guest expects.  Two
 * things differ from the "same encoding" the exit code suggests:
 *
 *   - a child killed by a signal carries Darwin's signal number in the low
 *     bits (SIGUSR1 is 30 there, 10 here);
 *   - a *stopped* child also carries a signal number (in the high bits), and
 *     Darwin says "continued" by reporting a stop "by SIGCONT" -- status
 *     (0x13 << 8) | 0x7f -- where Linux uses 0xffff.  A shell reading that
 *     naively sees a child killed by an unknown signal.
 */
void ilx_wait_status_to_lx(int *status)
{
    int st = *status;
    if ((st & 0x7f) == 0x7f) {                   /* stopped or continued */
        int dsig = (st >> 8) & 0xff;
        if (dsig == 19 /* Darwin SIGCONT */) { *status = 0xffff; return; }
        int lx = ilx_sig_darwin_to_lx(dsig);
        *status = ((lx ? lx : dsig) << 8) | 0x7f;
        return;
    }
    int sig = st & 0x7f;
    if (sig == 0) return;                        /* exited normally */
    int lx = ilx_sig_darwin_to_lx(sig);
    if (lx) *status = (st & ~0x7f) | lx;
}

/* Nonzero while *this thread's* trap handler is executing.  A signal that
   arrives now is running nested in our own C context, so it may not be
   delivered into the guest from there -- sig.c queues it instead (see
   ilx_sig_async).  The state is per thread: a process-wide flag was cleared by
   any other thread's trap, and Go's concurrent signals then built a guest
   frame out of a runtime context. */
int ilx_in_trap(void) { return ilx_thread_in_trap(); }
volatile long ilx_trap_nr;   /* the syscall the trap handler is executing (debug) */
volatile uint64_t ilx_trap_guest_rsp;
long ilx_trap_current_nr(void) { return ilx_trap_nr; }
void ilx_runtime_enter(void) { ilx_thread_enter_trap(); }
void ilx_runtime_leave(void) { ilx_thread_leave_trap(); }

/*
 * Where a clone() child goes to pick up the stack its caller gave it, and where
 * it goes afterwards.  Read by _ilx_child_restack in raw.S, which is written by
 * hand for one reason: it must not clobber a single register.
 *
 * glibc's clone3 wrapper (sysdeps/unix/sysv/linux/x86_64/clone3.S) keeps the
 * function to call in %rdx and its argument in %r8 *across the syscall*, and its
 * child path goes straight to `call *%rdx` -- no stack preparation at all, just
 * the stack the caller handed over.  An earlier version of this stub was an
 * inline-asm statement with "r" operands, which lets the compiler choose the
 * registers; it chose %rdx, so the child called the *stack address* instead of
 * the function and died on it.
 *
 * Setting %rsp in the ucontext is not an option either: the trap epilogue always
 * writes %rip back to the instruction after the syscall, so nothing set in the
 * context survives it.
 */
uint64_t g_child_resume, g_child_stack;
/* the stub itself lives in raw.S */

/* Container-surface state (see the misc syscalls below). */
static unsigned long g_persona;      /* PER_LINUX; ADDR_NO_RANDOMIZE is sticky */
static uint64_t g_robust_list;       /* what set_robust_list registered (if anything) */
static char g_prctl_name[16] = "ilinux";
static int  g_prctl_dumpable = 1;
static int  g_prctl_no_new_privs = 0;
static int  g_prctl_pdeathsig = 0;

/* "Now" on a Linux clock id.  macOS 10.8 has no clock_gettime: CLOCK_REALTIME
   (0) is gettimeofday, everything else is mach_absolute_time.  Also used for
   clock_nanosleep's absolute deadlines, which are times on that clock, not
   durations. */
static int lx_clock_now(int clock, int64_t *sec, int64_t *nsec)
{
    if (clock == 0) {
        struct timeval tv;
        if (gettimeofday(&tv, NULL) != 0) return -1;
        *sec = tv.tv_sec;
        *nsec = (int64_t)tv.tv_usec * 1000;
        return 0;
    }
    static mach_timebase_info_data_t tb;
    if (!tb.denom) mach_timebase_info(&tb);
    uint64_t ns = mach_absolute_time() * (uint64_t)tb.numer / (uint64_t)tb.denom;
    *sec = (int64_t)(ns / 1000000000ULL);
    *nsec = (int64_t)(ns % 1000000000ULL);
    return 0;
}

/* Shorten a relative sleep so a POSIX timer deadline is reached on time; the
   caller returns EINTR when the shortened sleep ended because of the timer
   (its signal is queued and delivered at trap exit). */
static int sleep_cap_for_timer(struct timespec *req)
{
    int ms = ilx_posix_timer_next_ms();
    if (ms < 0) return 0;
    if (ms == 0) { req->tv_sec = 0; req->tv_nsec = 1; return 1; }
    struct timespec c;
    c.tv_sec = ms / 1000;
    c.tv_nsec = (long)(ms % 1000) * 1000000;
    if (c.tv_sec < req->tv_sec ||
        (c.tv_sec == req->tv_sec && c.tv_nsec < req->tv_nsec)) *req = c;
    return 1;
}

/* ------------------------------------------------------ waitid WNOWAIT -- */
/*
 * Linux's waitid(WNOWAIT) reports a child without reaping it; Darwin has no
 * equivalent.  The child is reaped by the host wait, its raw status is kept
 * here, and the next wait4/waitid that matches it consumes the entry.  Go's
 * os.Process.blockUntilWaitable calls waitid(WEXITED|WNOWAIT) and then does a
 * real Wait, so without this every Go child process failed with EINVAL.
 */
#define WAIT_SAVED_MAX 16
static struct { int used; int pid; int status; uint64_t rusage[18]; }
    g_wsaved[WAIT_SAVED_MAX];
static pthread_mutex_t g_wsaved_lock = PTHREAD_MUTEX_INITIALIZER;

static int wait_saved_match(int want, int have)
{
    if (want > 0) return want == have;
    return 1;                    /* -1/0/<-1 pgrp variants are rare here */
}

/* Return the saved child pid (>0) and copy its status; consume removes it. */
static int wait_saved_take(int want, int *status, int consume, uint64_t *rusage)
{
    int found = -1;
    pthread_mutex_lock(&g_wsaved_lock);
    for (int i = 0; i < WAIT_SAVED_MAX; i++) {
        if (!g_wsaved[i].used || !wait_saved_match(want, g_wsaved[i].pid)) continue;
        found = g_wsaved[i].pid;
        if (status) *status = g_wsaved[i].status;
        if (rusage) memcpy(rusage, g_wsaved[i].rusage, sizeof g_wsaved[i].rusage);
        if (consume) g_wsaved[i].used = 0;
        break;
    }
    pthread_mutex_unlock(&g_wsaved_lock);
    return found;
}

static void wait_saved_put(int pid, int status)
{
    pthread_mutex_lock(&g_wsaved_lock);
    int slot = -1;
    for (int i = 0; i < WAIT_SAVED_MAX; i++)
        if (!g_wsaved[i].used) { slot = i; break; }
    if (slot < 0) slot = 0;      /* full: overwrite one */
    g_wsaved[slot].used = 1;
    g_wsaved[slot].pid = pid;
    g_wsaved[slot].status = status;
    memset(g_wsaved[slot].rusage, 0, sizeof g_wsaved[slot].rusage);
    pthread_mutex_unlock(&g_wsaved_lock);
}

/* How many bytes starting at addr are readable (contiguous mapped prefix)? */
static uint64_t ilx_guest_readable_prefix(uint64_t addr, uint64_t len)
{
    uint64_t cur = addr;
    uint64_t end = addr + len;
    while (cur < end) {
        mach_vm_address_t q = cur & ~0xfffULL;
        mach_vm_size_t qs = 0;
        vm_region_basic_info_data_64_t info;
        mach_msg_type_number_t cnt = VM_REGION_BASIC_INFO_COUNT_64;
        mach_port_t obj = MACH_PORT_NULL;
        if (mach_vm_region(mach_task_self(), &q, &qs, VM_REGION_BASIC_INFO_64,
                           (vm_region_info_t)&info, &cnt, &obj) != KERN_SUCCESS)
            break;
        if (!(info.protection & VM_PROT_READ)) break;
        if (cur < q) break;
        uint64_t rend = q + qs;
        if (rend <= cur) break;
        cur = rend < end ? rend : end;
    }
    return cur - addr;
}

static long dispatch(uint64_t nr, uint64_t *a, uint64_t rip, ucontext_t *uc,
                     int *ctx_rewritten)
{
    uint64_t clone_pidfd_out = 0;
    *ctx_rewritten = 0;
    switch (nr) {
    case LX_write: {
        if (g_trace) { tp("[ilx] write fd="); tdec((long)a[0]); tp(" len="); tdec((long)a[2]); tp("\n"); tflush(); }
        long w;
        if (ilx_full_is((int)a[0])) w = -ILX_ENOSPC;      /* /dev/full */
#ifdef ILX_MOD_AUDIO
        else if (ilx_audio_is((int)a[0]))
            w = ilx_audio_write((int)a[0], (const void *)(uintptr_t)a[1], (size_t)a[2]);
#endif
        else if (ilx_net_nl_is((int)a[0]))
            w = ilx_net_nl_write((int)a[0], (const void *)(uintptr_t)a[1], (size_t)a[2]);
        else w = ilx_eventfd_is((int)a[0])
               ? ilx_eventfd_write((int)a[0], (const void *)(uintptr_t)a[1], (size_t)a[2])
               : ilx_raw3(ILX_CLASS_UNIX | ILX_SYS_write, (long)a[0], (long)a[1], (long)a[2]);
        if (g_trace) { tp("[ilx] write -> "); tdec(w); tp("\n"); tflush(); }
        return w;
    }

    case LX_read:
        if (ilx_signalfd_is((int)a[0]))
            return ilx_signalfd_read((int)a[0], (void *)(uintptr_t)a[1], (size_t)a[2]);
        if (ilx_timerfd_is((int)a[0]))
            return ilx_timerfd_read((int)a[0], (void *)(uintptr_t)a[1], (size_t)a[2]);
        if (ilx_eventfd_is((int)a[0]))
            return ilx_eventfd_read((int)a[0], (void *)(uintptr_t)a[1], (size_t)a[2]);
        if (ilx_inotify_is((int)a[0]))
            return ilx_inotify_read((int)a[0], (void *)(uintptr_t)a[1], (size_t)a[2]);
        {
            long r = ilx_raw3(ILX_CLASS_UNIX | ILX_SYS_read, (long)a[0], (long)a[1], (long)a[2]);
            if (r != -14 /*EFAULT*/ || !a[2]) return r;
            /* Linux copies as much as the Guest buffer allows: if it runs into an
               unmapped page, return the bytes that fit instead of EFAULT. */
            uint64_t safe = ilx_guest_readable_prefix(a[1], a[2]);
            if (safe == 0) return r;
            return ilx_raw3(ILX_CLASS_UNIX | ILX_SYS_read, (long)a[0], (long)a[1], (long)safe);
        }

    /* Darwin numbers: readv 120, writev 121, pread 153, pwrite 154.
       The iovec layout is identical on both systems. */
    case LX_readv:   return ilx_raw3(ILX_CLASS_UNIX | 120, (long)a[0], (long)a[1], (long)a[2]);
    case LX_writev:
#ifdef ILX_MOD_AUDIO
        if (ilx_audio_is((int)a[0]))
            return ilx_audio_writev((int)a[0], (const struct iovec *)(uintptr_t)a[1], (int)a[2]);
#endif
        return ilx_raw3(ILX_CLASS_UNIX | 121, (long)a[0], (long)a[1], (long)a[2]);
    case LX_pread64: return ilx_raw4(ILX_CLASS_UNIX | 153, (long)a[0], (long)a[1], (long)a[2], (long)a[3]);
    case LX_pwrite64:return ilx_raw4(ILX_CLASS_UNIX | 154, (long)a[0], (long)a[1], (long)a[2], (long)a[3]);
    case LX_preadv:
    case LX_preadv2:
    case LX_pwritev:
    case LX_pwritev2: {
        int is_write = (nr == LX_pwritev || nr == LX_pwritev2);
        int fd = (int)a[0];
        const struct { uint64_t base; uint64_t len; } *iov = (const void *)(uintptr_t)a[1];
        int iovcnt = (int)a[2];
        int64_t off = (int64_t)a[3];
        if (iovcnt < 0 || iovcnt > 1024) return -ILX_EINVAL;
        if (iovcnt == 0) return 0;
        if (!iov) return -ILX_EFAULT;
        if ((nr == LX_preadv2 || nr == LX_pwritev2) && off == -1)
            return ilx_raw3(ILX_CLASS_UNIX | (is_write ? 121 : 120), fd, (long)a[1], iovcnt);
        if (off < 0) return -ILX_EINVAL;
        long total = 0;
        for (int i = 0; i < iovcnt; i++) {
            if (iov[i].len == 0) continue;
            long n = ilx_raw4(ILX_CLASS_UNIX | (is_write ? 154 : 153),
                              fd, (long)iov[i].base, (long)iov[i].len, (long)(off + total));
            if (n < 0) return total > 0 ? total : n;
            total += n;
            if ((uint64_t)n < iov[i].len) break;
        }
        return total;
    }

    case LX_close_range: {
        unsigned int first = (unsigned int)a[0];
        unsigned int last  = (unsigned int)a[1];
        unsigned int flags = (unsigned int)a[2];
        if (first > last || (flags & ~6U)) return -ILX_EINVAL;
        struct rlimit rl;
        unsigned int lim = 4096;
        if (getrlimit(RLIMIT_NOFILE, &rl) == 0 && rl.rlim_cur > 0 && rl.rlim_cur < 65536)
            lim = (unsigned int)rl.rlim_cur;
        if (last >= lim) last = lim - 1;
        for (unsigned int fd = first; fd <= last; fd++) {
            if ((int)fd == g_vfork_fd) continue;
            if (flags & 4U /* CLOSE_RANGE_CLOEXEC */) {
                fcntl((int)fd, F_SETFD, FD_CLOEXEC);
            } else {
                ilx_fs_forget((int)fd);
                ilx_full_closed((int)fd);
                ilx_net_closed((int)fd);
                ilx_proc_closed((int)fd);
                ilx_epoll_closed((int)fd);
                ilx_eventfd_closed((int)fd);
                ilx_timerfd_closed((int)fd);
                ilx_signalfd_closed((int)fd);
                ilx_inotify_closed((int)fd);
                memfd_seal_closed((int)fd);
                pidfd_closed((int)fd);
#ifdef ILX_MOD_AUDIO
                ilx_audio_closed((int)fd);
#endif
                ilx_raw1(ILX_CLASS_UNIX | ILX_SYS_close, (long)fd);
            }
        }
        return 0;
    }

    case LX_close:
        if ((int)a[0] < 0) return -ILX_EBADF;
        ilx_fs_forget((int)a[0]);            /* release any DIR we were holding */
        ilx_full_closed((int)a[0]);          /* forget a /dev/full descriptor */
        ilx_net_closed((int)a[0]);           /* drop abstract name / passcred */
        ilx_proc_closed((int)a[0]);          /* remove a materialized /proc dir */
        ilx_epoll_closed((int)a[0]);         /* free an epoll handle */
        ilx_eventfd_closed((int)a[0]);       /* free an eventfd */
        ilx_timerfd_closed((int)a[0]);       /* free a timerfd */
        ilx_signalfd_closed((int)a[0]);      /* free a signalfd */
        ilx_inotify_closed((int)a[0]);       /* free an inotify instance */
        memfd_seal_closed((int)a[0]);
        pidfd_closed((int)a[0]);
#ifdef ILX_MOD_AUDIO
        ilx_audio_closed((int)a[0]);
#endif
        return ilx_raw1(ILX_CLASS_UNIX | ILX_SYS_close, (long)a[0]);

    case LX_mmap:
        return sys_mmap(a[0], a[1], (int)a[2], (int)a[3], (int)a[4], a[5]);

    case LX_mremap: {
        /*
         * Darwin has no mremap, and glibc's realloc reaches for it as soon as a
         * block outgrows what malloc can shuffle -- which is why python printed
         * "unimplemented Linux syscall 25" before every other line and then died
         * in the middle of its own startup.
         *
         * Shrinking is exact: the pages past the new end go away.  Growing
         * cannot be done in place (there is no way to ask Darwin for the pages
         * after a mapping), so the move is the whole implementation: a fresh
         * mapping of the new size, the old bytes copied into it, the old
         * mapping dropped.  glibc always passes MREMAP_MAYMOVE, and with it the
         * caller expects the address to be allowed to change.
         */
        uint64_t old_addr = a[0], old_size = a[1], new_size = a[2];
        long flags = (long)a[3];
        if (!old_addr || !new_size) return -22 /* EINVAL */;
        uint64_t old_pages = (old_size + ILX_PAGE_MASK) & ~ILX_PAGE_MASK;
        uint64_t new_pages = (new_size + ILX_PAGE_MASK) & ~ILX_PAGE_MASK;

        if (new_pages <= old_pages) {
            if (new_pages < old_pages) {
                mmap_lock();
#ifdef ILX_IOS
                ilx_ios_munmap(old_addr + new_pages, old_pages - new_pages);
#else
                ilx_raw3(ILX_CLASS_UNIX | ILX_SYS_munmap,
                         (long)(old_addr + new_pages), (long)(old_pages - new_pages), 0);
#endif
                mmap_unlock();
            }
            return (long)old_addr;
        }
        /* musl's pthread_getattr_np() probes the stack bottom by stepping down
           with mremap(p, PAGE, 2*PAGE, 0) until it sees EFAULT on an unmapped
           page.  Verify old_addr is actually mapped before returning ENOMEM. */
        {
            mach_vm_address_t ma = old_addr;
            mach_vm_size_t msz = 0;
            vm_region_basic_info_data_64_t minfo;
            mach_msg_type_number_t mcnt = VM_REGION_BASIC_INFO_COUNT_64;
            mach_port_t mobj = MACH_PORT_NULL;
            if (mach_vm_region(mach_task_self(), &ma, &msz, VM_REGION_BASIC_INFO_64,
                               (vm_region_info_t)&minfo, &mcnt, &mobj) != KERN_SUCCESS ||
                ma > old_addr)
                return -ILX_EFAULT;
        }
        /* MREMAP_MAYMOVE is 1 and MREMAP_FIXED is 2 (this test used to be 0x2
           -- the FIXED bit -- so every MREMAP_MAYMOVE grow answered ENOMEM,
           and apt's package cache could never grow past its 24 MB Cache-Start:
           "Dynamic MMap ran out of room"). */
        if (!(flags & 1 /* MREMAP_MAYMOVE */)) return -12 /* ENOMEM */;

        long n;
        if ((flags & 2 /* MREMAP_FIXED */) && a[4]) {
            n = sys_mmap((long)a[4], new_pages, 3 /* RW */,
                         LX_MAP_PRIVATE | LX_MAP_ANONYMOUS | LX_MAP_FIXED, -1, 0);
        } else {
            n = sys_mmap(0, new_pages, 3 /* RW */, LX_MAP_PRIVATE | LX_MAP_ANONYMOUS, -1, 0);
        }
        if (n < 0) return n;
        memcpy((void *)(uintptr_t)n, (const void *)(uintptr_t)old_addr, (size_t)old_size);
        mmap_lock();
#ifdef ILX_IOS
        ilx_ios_munmap(old_addr, old_pages);
#else
        ilx_raw3(ILX_CLASS_UNIX | ILX_SYS_munmap, (long)old_addr, (long)old_pages, 0);
#endif
        mmap_unlock();
        return n;
    }

    case LX_sync_file_range:   /* sync_file_range(fd, off, nbytes, flags) */
        /*
         * A write-back *hint*, by Linux's own documentation ("not necessary to
         * call ... this is not a guarantee"), and Darwin has nothing like it.
         * dpkg calls it as it unpacks each file; saying yes is the whole
         * implementation.
         */
        return 0;

    case LX_msync: {
        /* msync(addr, len, flags).  MS_ASYNC (1) and MS_INVALIDATE (2) agree;
           MS_SYNC is 4 on Linux and 0x10 on Darwin.  apt mmaps its package
           cache and calls this after writing it -- without it every apt run
           ended with "Unable to synchronize mmap - msync". */
        int f = (int)a[2], dw = f & 3;
        if (f & 4) dw |= 0x10;
        return ilx_raw3(ILX_CLASS_UNIX | 65 /* msync */, (long)a[0], (long)a[1], dw);
    }

    case LX_munmap: {
        ilx_maps_remove(a[0], a[0] + a[1]);
        nozero_remove(a[0], a[0] + a[1]);
#ifdef __aarch64__
        jit_region_remove(a[0], a[0] + a[1]);
        if (ilx_dbt_active()) ilx_dbt_invalidate(a[0], a[0] + a[1]);
        uint64_t uaddr = ilx_dbt_va_to_host(a[0]);
#else
        uint64_t uaddr = a[0];
#endif
        mmap_lock();
#ifdef ILX_IOS
        long mr = ilx_ios_munmap(uaddr, a[1]);
#else
        long mr = ilx_raw4(ILX_CLASS_UNIX | ILX_SYS_munmap, (long)uaddr, (long)a[1], 0, 0);
#endif
        mmap_unlock();
        return mr;
    }

    case LX_pkey_mprotect:
        if ((int)a[3] != 0) return -ILX_EINVAL;
        /* fall through */
    case LX_mprotect: {
        ilx_maps_protect(a[0], a[0] + a[1], (int)a[2]);
#ifdef __aarch64__
        if (a[1] == 0) return 0;
        if (ilx_dbt_active()) {
            ilx_dbt_invalidate(a[0], a[0] + a[1]);
            /* In DBT mode, guest code is NEVER executed directly from guest pages --
               the translator reads guest opcodes as data and executes from g_code_base.
               Keep PROT_EXEC pages readable as data (and strip PROT_EXEC so W^X never fails). */
            uint64_t base_a = (a[0] >= 0x10000ULL && a[0] < 0x100000000ULL)
                              ? (a[0] + ilx_dbt_low_base()) : a[0];
            uint64_t hlo = base_a & ~ILX_PAGE_MASK;
            uint64_t hhi = (base_a + a[1] + ILX_PAGE_MASK) & ~ILX_PAGE_MASK;
            int hprot = (int)a[2];
            if (hprot & PROT_EXEC) hprot = (hprot & ~PROT_EXEC) | PROT_READ;
            return ilx_raw3(ILX_CLASS_UNIX | ILX_SYS_mprotect, (long)hlo, (long)(hhi - hlo), (long)hprot);
        }
        int prot = (int)a[2];
        uint64_t lo = a[0] & ~ILX_PAGE_MASK;
        uint64_t hi = (a[0] + a[1] + ILX_PAGE_MASK) & ~ILX_PAGE_MASK;
        ilx_jit_region reg;
        int in_mj = jit_region_find(lo, &reg, NULL) && reg.is_map_jit;
        if ((prot & (PROT_WRITE | PROT_EXEC)) == (PROT_WRITE | PROT_EXEC)) {
            if (in_mj && hi <= reg.hi) return 0;
#ifdef ILX_IOS
            if (ilx_ios_rwx_works()) {
                long r_rwx = ilx_raw3(ILX_CLASS_UNIX | ILX_SYS_mprotect,
                                      (long)lo, (long)(hi - lo), PROT_READ | PROT_WRITE | PROT_EXEC);
                if (r_rwx == 0) {
                    jit_region_remove(lo, hi);
                    __builtin___clear_cache((char *)(uintptr_t)lo, (char *)(uintptr_t)hi);
                    return 0;
                }
            }
#endif
            long r = ilx_raw3(ILX_CLASS_UNIX | ILX_SYS_mprotect,
                              (long)lo, (long)(hi - lo), PROT_READ | PROT_WRITE);
            if (r == 0) jit_region_add(lo, hi, 0);
            return r;
        }
        if (in_mj) {
            if (prot == PROT_NONE) {
                long r = ilx_raw3(ILX_CLASS_UNIX | ILX_SYS_mprotect,
                                  (long)a[0], (long)a[1], PROT_NONE);
                if (r == 0) jit_region_remove(lo, hi);
                return r;
            }
            if (prot & PROT_EXEC) {
                __builtin___clear_cache((char *)(uintptr_t)lo, (char *)(uintptr_t)hi);
                ilx_jit_write_protect(1);
            } else if (prot & PROT_WRITE) {
                ilx_jit_write_protect(0);
            }
            return 0;
        }
        jit_region_remove(lo, hi);
        long r = ilx_raw3(ILX_CLASS_UNIX | ILX_SYS_mprotect, (long)a[0], (long)a[1], (long)prot);
        if (r == 0 && (prot & PROT_EXEC) && (prot & PROT_READ)) {
            /* The Guest may have written code into this range and is only now
               making it executable: rewrite svc / tpidr instructions, then put
               the requested protection back. */
            int rw = (prot & PROT_WRITE) ? prot : (PROT_READ | PROT_WRITE);
            ilx_raw3(ILX_CLASS_UNIX | ILX_SYS_mprotect, (long)lo, (long)(hi - lo), rw);
            ilx_patch_memory(lo, hi - lo);
            if (rw != prot)
                ilx_raw3(ILX_CLASS_UNIX | ILX_SYS_mprotect, (long)lo, (long)(hi - lo), prot);
            __builtin___clear_cache((char *)(uintptr_t)lo, (char *)(uintptr_t)hi);
        }
        return r;
#else
        return ilx_raw3(ILX_CLASS_UNIX | ILX_SYS_mprotect, (long)a[0], (long)a[1], (long)a[2]);
#endif
    }

    case LX_brk:
        return (long)sys_brk(a[0]);

    case LX_uname: {
        struct lx_utsname u;
        memset(&u, 0, sizeof u);
        fill_utsname(&u);
        memcpy((void *)(uintptr_t)a[0], &u, sizeof u);
        return 0;
    }

    case LX_getdents64:
        return ilx_fs_getdents64((int)a[0], (void *)(uintptr_t)a[1], (size_t)a[2]);

    case LX_prctl:
        switch ((int)a[0]) {
        case 1 /* PR_SET_PDEATHSIG */:
            g_prctl_pdeathsig = (int)a[1];
            return 0;
        case 2 /* PR_GET_PDEATHSIG */:
            if (a[1]) *(int *)(uintptr_t)a[1] = g_prctl_pdeathsig;
            return 0;
        case 3 /* PR_GET_DUMPABLE */:
            return g_prctl_dumpable;
        case 4 /* PR_SET_DUMPABLE */:
            g_prctl_dumpable = (int)a[1] ? 1 : 0;
            return 0;
        case 15 /* PR_SET_NAME */:
            if (a[1]) {
                strncpy(g_prctl_name, (const char *)(uintptr_t)a[1], sizeof(g_prctl_name) - 1);
                g_prctl_name[sizeof(g_prctl_name) - 1] = 0;
            }
            return 0;
        case 16 /* PR_GET_NAME */:
            if (a[1]) {
                memcpy((char *)(uintptr_t)a[1], g_prctl_name, sizeof(g_prctl_name));
            }
            return 0;
        case 21 /* PR_GET_SECCOMP */:
            return 0;
        case 23 /* PR_CAPBSET_READ */:
            return 1;
        case 30 /* PR_GET_TIMERSLACK */:
            return 50000;
        case 38 /* PR_SET_NO_NEW_PRIVS */:
            if (a[1] != 1 || a[2] || a[3] || a[4]) return -ILX_EINVAL;
            g_prctl_no_new_privs = 1;
            return 0;
        case 39 /* PR_GET_NO_NEW_PRIVS */:
            return g_prctl_no_new_privs;
        default:
            return 0;
        }

    case LX_statx: {
        /* statx(dirfd, pathname, flags, mask, buf).  The form that matters is
           statx(fd, "", AT_EMPTY_PATH, ...): that is how Rust's std (and newer
           coreutils) stats a descriptor it already has open.  Treating the
           empty path as a path made sqv open its signature file successfully
           and then declare it missing -- the whole apt signature check died on
           this one call. */
        const char *path = (const char *)(uintptr_t)a[1];
        void *buf = (void *)(uintptr_t)a[4];
        if (!buf) return -ILX_EFAULT;
        if (!path) return -ILX_EFAULT;
        if ((a[2] & 0x1000 /* AT_EMPTY_PATH */) && !*path)
            return ilx_fs_statx_fd((int)a[0], buf);
        int kind = (a[2] & 0x100 /* AT_SYMLINK_NOFOLLOW */) ? 1 : 0;
        if ((int)a[0] != -100 /* AT_FDCWD */)
            return ilx_fs_statx_at((int)a[0], path, buf, kind);
        return ilx_fs_statx(path, buf, kind);
    }

    case LX_copy_file_range: {
        /*
         * copy_file_range(fd_in, off_in, fd_out, off_out, len, flags): a bounded
         * copy between two descriptors, at explicit offsets when they are given.
         * Darwin has no equivalent that both honours the offsets and works on any
         * descriptor, so this is the loop Linux itself falls back to.
         */
        int fin = (int)a[0], fout = (int)a[2];
        int64_t *oino = (int64_t *)(uintptr_t)a[1], *oout = (int64_t *)(uintptr_t)a[3];
        size_t left = (size_t)a[4];
        char buf[65536];
        long total = 0;
        while (left) {
            size_t chunk = left < sizeof buf ? left : sizeof buf;
            long r = oino
                   ? ilx_raw4(ILX_CLASS_UNIX | 153 /* pread */, fin, (long)(uintptr_t)buf,
                              (long)chunk, (long)*oino)
                   : ilx_raw3(ILX_CLASS_UNIX | ILX_SYS_read, fin, (long)(uintptr_t)buf, (long)chunk);
            if (r <= 0) {
                if (total) break;                 /* a short copy is legal */
                return r;
            }
            long w = oout
                   ? ilx_raw4(ILX_CLASS_UNIX | 154 /* pwrite */, fout, (long)(uintptr_t)buf,
                              r, (long)*oout)
                   : ilx_raw3(ILX_CLASS_UNIX | ILX_SYS_write, fout, (long)(uintptr_t)buf, r);
            if (w != r) return total ? total : (w < 0 ? w : 0);
            if (oino)  *oino  += r;
            if (oout)  *oout += r;
            total += r;
            left  -= (size_t)r;
        }
        return total;
    }

    case LX_inotify_init:
    case LX_inotify_init1:
        return ilx_inotify_init(nr == LX_inotify_init1 ? (int)a[0] : 0);

    case LX_inotify_add_watch:
        return ilx_inotify_add_watch((int)a[0], SP(1), (uint32_t)a[2]);

    case LX_inotify_rm_watch:
        return ilx_inotify_rm_watch((int)a[0], (int)a[1]);

    case LX_memfd_create: {
        /*
         * Darwin has no memfd, but an unlinked file in the temporary directory is
         * the same thing for every use that matters: anonymous, shareable
         * through its fd, and mmap-able (including MAP_SHARED, which is how
         * glibc and python use it).  The name is only a label on Linux too.
         */
        const char *tmp = getenv("TMPDIR");
        if (!tmp || !tmp[0]) tmp = "/tmp";
        char path[1024];
        snprintf(path, sizeof path, "%s/ilx-memfd-XXXXXX", tmp);
        int fd = mkstemp(path);
        if (fd < 0) return -(long)errno;
        unlink(path);
        if (a[1] & 1 /* MFD_CLOEXEC */) fcntl(fd, F_SETFD, FD_CLOEXEC);
        memfd_seal_register(fd, (a[1] & 2 /* MFD_ALLOW_SEALING */) != 0);
        return fd;
    }

    case LX_getrandom:
        return sys_getrandom((void *)(uintptr_t)a[0], (size_t)a[1], (unsigned)a[2]);

    /* ---- processes ---------------------------------------------------- */
    case LX_vfork: {
        /* Real vfork semantics: the parent stays suspended until the child
           either execs or exits.  Emulated with a pipe -- the child inherits the
           write end, the parent blocks reading it, and execve() closes it.
           Without this, the busybox shell races with its own children. */
        /* Both calls go through libc, for the two reasons that cost the most
           time in this file: Darwin's raw pipe returns success *without writing
           the descriptors* (so the child here closed whatever fd happened to be
           in the array -- sometimes 0, which is how `tar czf` ended up with gzip
           reporting "standard input: Bad file descriptor"), and the raw fork
           leaves the child's libsystem state stale. */
        int fds[2];
        if (pipe(fds) != 0) return -ILX_ENOMEM;
        long me  = ilx_raw0(ILX_CLASS_UNIX | 20 /* getpid */);
        pid_t raw = fork();
        long now = ilx_raw0(ILX_CLASS_UNIX | 20);
        int  child = (raw == 0) || (now != me);
        long pid = child ? 0 : raw;
        g_my_pid = now;
        if (raw < 0) {
            ilx_raw1(ILX_CLASS_UNIX | ILX_SYS_close, fds[0]);
            ilx_raw1(ILX_CLASS_UNIX | ILX_SYS_close, fds[1]);
            return raw;
        }
        if (child) {                          /* child */
            ilx_raw1(ILX_CLASS_UNIX | ILX_SYS_close, fds[0]);
            /* If this process is itself the child of an outer vfork(), the
               pipe it holds belongs to *that* parent.  This fork must not
               leave a copy of the write end in the new process: the outer
               parent wakes when its own child execs or exits, not when some
               descendant that happened to inherit the descriptor goes away. */
            if (g_vfork_fd >= 0) {
                ilx_raw1(ILX_CLASS_UNIX | ILX_SYS_close, g_vfork_fd);
                g_vfork_fd = -1;
            }
            g_vfork_fd = fds[1];
#ifdef __aarch64__
            ilx_thread_fork_child(uc ? uc->uc_mcontext->__ss.__sp : 0);
#else
            ilx_thread_fork_child(uc ? uc->uc_mcontext->__ss.__rsp : 0);
#endif
            ilx_sig_fork_child();                    /* the altstack is per thread */
            ilx_ptrace_fork_child();
            ilx_posix_timer_fork_child();
            g_nozero_lock = 0;
            g_mmap_lock = 0;
            ilx_maps_fork_child();
            pidfd_fork_child();
#ifdef ILX_MOD_AUDIO
            ilx_audio_fork_child();
#endif
#ifdef __aarch64__
            g_jit_lock = 0;
            ilx_dbt_fork_child();
#ifdef ILX_IOS
            g_rwx_probe_lock = 0;
#endif
#endif
#ifdef ILX_IOS
            ilx_ios_raise_jetsam();
#endif
            return ILX_FORK_CHILD;
        }
        ilx_raw1(ILX_CLASS_UNIX | ILX_SYS_close, fds[1]);   /* parent: wait it out */
        char b;
        while (ilx_raw3(ILX_CLASS_UNIX | ILX_SYS_read, fds[0], (long)&b, 1) > 0) { }
        ilx_raw1(ILX_CLASS_UNIX | ILX_SYS_close, fds[0]);
        return pid;
    }

    case LX_clone3: {
        /*
         * clone3(struct clone_args *args, size_t size) -- the same cloning with
         * its arguments in a struct instead of six registers, and with two
         * differences that matter: the stack is given as base + size (the child's
         * %rsp is their sum, where plain clone() takes the top directly), and a
         * size below the 64 bytes of the first version is rejected.
         *
         * glibc uses this for pthread_create on any kernel that has it, and
         * falls back to clone() only on ENOSYS.  Python's threading and make's
         * recipes both died on "unimplemented Linux syscall 435".
         */
        const uint64_t *ca = (const uint64_t *)(uintptr_t)a[0];
        if ((uint64_t)a[1] < 64) return -22;              /* EINVAL */
        if (ca[0] & 0x1000ULL /* CLONE_PIDFD */) clone_pidfd_out = ca[1];
        uint64_t stack = ca[5] ? ca[5] + ca[6] : 0;       /* base + size = top */
        /* Fold it into the clone form below and fall through: the flags, the
           thread pointer, the tids and the vfork/spawn handling are identical. */
        a[0] = ca[0];                                     /* flags            */
        a[1] = stack;
        a[2] = ca[3];                                     /* parent_tid       */
#ifdef __aarch64__
        /* Linux aarch64 uses CONFIG_CLONE_BACKWARDS: a[3] = tls, a[4] = child_tid */
        a[3] = ca[7];                                     /* tls              */
        a[4] = ca[2];                                     /* child_tid        */
#else
        a[3] = ca[2];                                     /* child_tid        */
        a[4] = ca[7];                                     /* tls              */
#endif
        a[5] = 0;
        nr = LX_clone;
    }
    /* fall through */
    case LX_fork:
    case LX_clone: {
        /* Only fork-like clones (no new stack) are supported: a clone with a
           stack means "thread", which needs its own %gs TLS and a Mach thread.
           The child returns from the trap with %rax = 0, exactly like Linux. */
        /*
         * clone() with a stack is two different things.  With CLONE_THREAD it is
         * a thread, which needs its own %gs TLS and a Mach thread -- not
         * implemented.  Without it, it is vfork/posix_spawn: glibc's
         * posix_spawn passes CLONE_VM|CLONE_VFORK and a stack, and that is how
         * two programs out of three start a child (tar running gzip, xz, ...).
         * Refusing that is why `tar czf` came back with "Broken pipe" and gzip
         * with "standard input: Bad file descriptor".
         *
         * Emulating it with fork() is sound for the spawn case: the child is
         * handed the given stack and the caller only waits for it to exec
         * (a real vfork shares memory, but nothing in the spawn path depends on
         * writes being visible to the parent before the exec).
         */
        uint64_t stack = (nr == LX_clone) ? a[1] : 0;
        uint64_t flags0 = a[0];
        if (stack && (flags0 & 0x00010000 /*CLONE_THREAD*/)) {
            uint64_t cur_rsp = ILX_UC_SP(uc);
#ifdef __aarch64__
            uint64_t regs[32];
            if (uc) {
                arm_thread_state64_t *rs = &uc->uc_mcontext->__ss;
                for (int i = 0; i < 29; i++) regs[i] = rs->__x[i];
                regs[29] = rs->__fp;
                regs[30] = rs->__lr;
                regs[31] = (uint64_t)rs->__cpsr;
            } else memset(regs, 0, sizeof regs);
            return ilx_thread_spawn(flags0, stack, ilx_thread_guest_tp(cur_rsp),
                                    ilx_sig_mask_for_rsp(cur_rsp),
                                    rip + 4, 0, regs,
                                    (int *)(uintptr_t)a[4],   /* clear_child_tid */
                                    (int *)(uintptr_t)a[2],   /* parent_tid      */
                                    (int *)(uintptr_t)a[4],   /* child_tid       */
                                    a[3]);                    /* the new TLS     */
#else
            uint64_t regs[16];
            if (uc) {
                x86_thread_state64_t *rs = &uc->uc_mcontext->__ss;
                regs[0] = rs->__rbx;  regs[1] = rs->__rbp;  regs[2] = rs->__r12;
                regs[3] = rs->__r13;  regs[4] = rs->__r14;  regs[5] = rs->__r15;
                regs[6] = rs->__rdi;  regs[7] = rs->__rsi;  regs[8] = rs->__rdx;
                regs[9] = rs->__rcx;  regs[10] = rs->__r8;  regs[11] = rs->__r9;
                regs[12] = rs->__r10; regs[13] = rs->__r11; regs[14] = rs->__rflags;
                regs[15] = 0;
            } else memset(regs, 0, sizeof regs);
            return ilx_thread_spawn(flags0, stack, ilx_thread_guest_tp(cur_rsp),
                                    ilx_sig_mask_for_rsp(cur_rsp),
                                    rip + 1, 0, regs,
                                    (int *)(uintptr_t)a[3],   /* clear_child_tid */
                                    (int *)(uintptr_t)a[2],   /* parent_tid      */
                                    (int *)(uintptr_t)a[3],   /* child_tid       */
                                    a[4]);                    /* the new TLS     */
#endif
        }
        /*
         * Go through libc's fork(), not the raw syscall.  The raw one returns
         * the pid to the child as well (measured on 10.8, see the TRAP trace in
         * README.md), but worse, it skips everything libsystem does for a new
         * process: the child's TSD, its malloc state, its Mach port caches.
         * A child from the raw call eventually fails inside libsystem with
         * "(ipc/send) invalid destination port" -- it inherits cached ports
         * that describe the *parent's* thread.
         *
         * The child is still identified by comparing getpid() across the call,
         * because the raw return value cannot be trusted either way.
         */
        /*
         * CLONE_VFORK means the parent is suspended until the child execs or
         * exits, and glibc's posix_spawn depends on it: it mmaps a stack for the
         * child, clones, and then munmaps that stack in the parent -- because
         * with a real vfork the child has already exec'd and nothing can still be
         * using it.  A plain fork() does not give that ordering: the parent ran
         * on, unmapped the stack under the child, and the child faulted on it
         * ("fault 11 in guest code, addr = the stack top").  That is what hung
         * `os.system`, python's subprocess and make's recipes -- and it is why
         * the failure moved around: whichever use of the stack came first was the
         * one that died.
         *
         * So the parent waits on the same pipe the vfork() path uses: the child
         * holds the write end in g_vfork_fd, execve() closes it on the way to the
         * new program, and the child exiting closes it too.  The parent reads
         * until EOF, which is exactly when a vfork parent would wake up.
         */
        int vfds[2] = { -1, -1 };
        int vforking = (a[0] & 0x00004000 /* CLONE_VFORK */) && pipe(vfds) == 0;
        if (!vforking) vfds[0] = vfds[1] = -1;

        long me  = ilx_raw0(ILX_CLASS_UNIX | 20 /* getpid */);
        pid_t raw = fork();
        long now = ilx_raw0(ILX_CLASS_UNIX | 20);
        if (raw < 0) {
            if (vforking) { ilx_raw1(ILX_CLASS_UNIX | ILX_SYS_close, vfds[0]);
                            ilx_raw1(ILX_CLASS_UNIX | ILX_SYS_close, vfds[1]); }
            return -(long)errno;
        }
        int  child = (raw == 0) || (now != me);
        long pid   = child ? 0 : raw;
        g_my_pid = now;
        if (child) {
            /* POSIX resets the alternate signal stack in the child of fork(), and
               Darwin does: every handler here is SA_ONSTACK, so without this the
               child's first trap runs its handler on whatever stack the guest
               happened to be on -- the stack posix_spawn allocated for it.  Put
               the runtime's own stack back before the child goes anywhere. */
            /* Only the calling thread survives: drop the dead siblings'
               identities and runtime signal stacks, and re-key this process's
               main thread to its new kernel id. */
#ifdef __aarch64__
            ilx_thread_fork_child(uc ? uc->uc_mcontext->__ss.__sp : 0);
#else
            ilx_thread_fork_child(uc ? uc->uc_mcontext->__ss.__rsp : 0);
#endif
            ilx_sig_fork_child();
            /* A traced parent's channel is not the child's: Linux follows a
               fork only with PTRACE_O_TRACEFORK, which is not emulated. */
            ilx_ptrace_fork_child();
            ilx_posix_timer_fork_child();   /* POSIX timers are not inherited */
            g_nozero_lock = 0;
            g_mmap_lock = 0;
            ilx_maps_fork_child();
            pidfd_fork_child();
#ifdef ILX_MOD_AUDIO
            ilx_audio_fork_child();
#endif
#ifdef __aarch64__
            g_jit_lock = 0;
            ilx_dbt_fork_child();
#ifdef ILX_IOS
            g_rwx_probe_lock = 0;
#endif
#endif
#ifdef ILX_IOS
            ilx_ios_raise_jetsam();
#endif
            /*
             * Drop the inherited vfork write end.  The waiting parent is
             * released by its own child's execve()/exit, not by an arbitrary
             * descendant that inherited the descriptor: busybox timeout()
             * vforks and the child then daemonizes by forking a grandchild,
             * so the grandchild's copy kept the parent blocked for the whole
             * timeout (and then the grandchild killed it) instead of the
             * parent exec'ing the command at once.
             */
            if (g_vfork_fd >= 0) {
                ilx_raw1(ILX_CLASS_UNIX | ILX_SYS_close, g_vfork_fd);
                g_vfork_fd = -1;
            }
        }
        if (child && vforking) {
            ilx_raw1(ILX_CLASS_UNIX | ILX_SYS_close, vfds[0]);
            g_vfork_fd = vfds[1];              /* execve() closes it: see above */
        }

        if (g_trace) {
            tp("["); tdec(now); tp("] clone: "); tdec(raw);
            tp(" from "); thex(rip);
            tp(child ? "  <- CHILD\n" : "  <- parent\n"); tflush();
        }
        /* glibc fork() asks the kernel to publish the child tid in the child
           memory (CLONE_CHILD_SETTID); do the same or THREAD_SELF stays stale. */
        if (child && stack) {
            g_child_stack  = stack;
#ifdef __aarch64__
            g_child_resume = rip + 4;
#else
            g_child_resume = rip + 1;
#endif
            return ILX_RESTACK_CHILD;      /* the epilogue points the child at it */
        }
        uint64_t flags = (nr == LX_clone) ? a[0] : 0;
#ifdef __aarch64__
        if (child && (flags & 0x01000000) && a[4]) *(int *)(uintptr_t)a[4] = (int)now;
#else
        if (child && (flags & 0x01000000) && a[3]) *(int *)(uintptr_t)a[3] = (int)now;
#endif
        if (!child && (flags & 0x00100000) && a[2] &&
            !(clone_pidfd_out == 0 && (flags & 0x1000ULL)))
            *(int *)(uintptr_t)a[2] = (int)pid;
        if (!child && (flags & 0x1000ULL /* CLONE_PIDFD */)) {
            uint64_t pfd_ptr = clone_pidfd_out ? clone_pidfd_out : a[2];
            if (pfd_ptr) {
                long pfd = pidfd_create_for_pid((pid_t)pid, 0);
                *(int *)(uintptr_t)pfd_ptr = (pfd >= 0) ? (int)pfd : -1;
            }
        }
        if (child) return ILX_FORK_CHILD;
        if (vforking) {                       /* the parent: wait the child out */
            ilx_raw1(ILX_CLASS_UNIX | ILX_SYS_close, vfds[1]);
            char b;
            while (ilx_raw3(ILX_CLASS_UNIX | ILX_SYS_read, vfds[0], (long)&b, 1) > 0) { }
            ilx_raw1(ILX_CLASS_UNIX | ILX_SYS_close, vfds[0]);
        }
        return pid;
    }

    case LX_wait4: {
        /* Darwin's wait4 has the same argument order and the same status
           encoding (exit code in bits 8..15).

           The difference is what happens when a signal arrives while it blocks.
           Linux reaps a child that is already reapable *first* and only then
           reports EINTR; Darwin returns EINTR without looking.  Now that a
           signal handler can interrupt a blocking call here (see sig.c), a
           shell with a SIGCHLD handler would see wait() fail with EINTR even
           though the child is sitting there as a zombie -- which is exactly
           what "unhandled signal kills" turned into: a wait that never reaped.
           So on EINTR, look once more without blocking. */
        /* WCONTINUED is 8 on Linux and 0x10 on Darwin (WNOHANG/WUNTRACED agree).
           Reporting a stopped child only works if the flag arrives translated. */
        long lx_opts = (long)a[2];
        int want_cont = (lx_opts & 8) != 0;
        long opts = lx_opts & ~0xe0000000L;          /* strip Linux __WCLONE/__WALL/__WNOTHREAD */
        if (opts & 8) opts = (opts & ~8L) | 0x10;    /* Linux WCONTINUED (8) -> Darwin (0x10) */
        /* A child reported earlier by waitid(WNOWAIT) was reaped to learn its
           status; hand that saved status over now. */
        {   int sst = 0;
            long sp = wait_saved_take((int)a[0], &sst, 1, NULL);
            if (sp > 0) {
                ilx_wait_status_to_lx(&sst);
                if (a[1]) *(int *)(uintptr_t)a[1] = sst;
                if (a[3]) memset((void *)(uintptr_t)a[3], 0, 144);
                return sp;
            }
        }
        long r = 0;
        if ((int)a[0] > 0) {
            int tp = (int)a[0];
            /*
             * A traced child's stop is not an OS state: the tracee reports it
             * over its channel (ptrace.c).  The child may not have called
             * PTRACE_TRACEME yet when this wait starts, though -- looking for
             * the channel once and falling back to a kernel wait would race and
             * hang forever, because a synthetic stop never wakes wait4.  Look
             * for a kernel state or the channel for a short grace period first.
             */
            for (int i = 0; i < 50; i++) {
                r = ilx_raw4(ILX_CLASS_UNIX | 7, tp, (long)a[1],
                             opts | 1 /* WNOHANG */, (long)a[3]);
                if (r > 0 && a[1]) {
                    int raw = *(int *)(uintptr_t)a[1];
                    int dsig = (raw & 0x7f) == 0x7f ? ((raw >> 8) & 0xff) : -1;
                    if ((!want_cont && dsig == 19) || dsig == 0) { r = 0; continue; }
                }
                if (r != 0) break;
                if (ilx_ptrace_is_child(tp)) {
                    int st = 0, real = 0;
                    long pr = ilx_ptrace_wait(tp, (int)lx_opts, &st, &real);
                    if (pr > 0) { if (a[1]) *(int *)(uintptr_t)a[1] = st; return pr; }
                    if (!real) return pr;   /* WNOHANG with nothing pending */
                    break;                  /* really exiting: reap below */
                }
                if (opts & 1 /* WNOHANG */) return 0;
                struct timespec ts = { 0, 200000 };
                nanosleep(&ts, NULL);
            }
            while (r == 0) {
                r = ilx_raw4(ILX_CLASS_UNIX | 7, tp, (long)a[1],
                             opts, (long)a[3]);
                if (r > 0 && a[1]) {
                    int raw = *(int *)(uintptr_t)a[1];
                    int dsig = (raw & 0x7f) == 0x7f ? ((raw >> 8) & 0xff) : -1;
                    if ((!want_cont && dsig == 19) || dsig == 0) { r = 0; continue; }
                }
                break;
            }
        } else if ((int)a[0] == -1) {
            int st = 0, wpid = 0, real = 0, kern = 0;
            long pr = ilx_ptrace_wait_any((int)lx_opts, &st, &wpid, &real, &kern);
            if (pr > 0) {
                /* A synthetic ptrace stop is already in Linux's encoding; a
                   status the Darwin kernel wrote is not (its SIGTSTP is 18,
                   which Linux reads as SIGCONT -- that is how a stopped job
                   got reported as "Continued"). */
                if (kern) ilx_wait_status_to_lx(&st);
                if (a[1]) *(int *)(uintptr_t)a[1] = st;
                return pr;
            }
            if (!real) return pr == 0 ? 0 : pr;
            /* a real exit is pending: reap it with the kernel below */
            r = ilx_raw4(ILX_CLASS_UNIX | 7, -1, (long)a[1],
                         opts, (long)a[3]);
        } else {
            for (;;) {
                r = ilx_raw4(ILX_CLASS_UNIX | 7, (long)(int)a[0], (long)a[1],
                             opts, (long)a[3]);
                if (r > 0 && a[1]) {
                    int raw = *(int *)(uintptr_t)a[1];
                    int dsig = (raw & 0x7f) == 0x7f ? ((raw >> 8) & 0xff) : -1;
                    if ((!want_cont && dsig == 19) || dsig == 0) {
                        if (opts & 1) return 0;
                        continue;
                    }
                }
                break;
            }
        }
        if (r == -4 /* EINTR */ && !(opts & 1 /* WNOHANG */)) {
            long r2 = ilx_raw4(ILX_CLASS_UNIX | 7, (long)(int)a[0],
                               (long)a[1], opts | 1, (long)a[3]);
            if (r2 > 0 && a[1]) {
                int raw = *(int *)(uintptr_t)a[1];
                int dsig = (raw & 0x7f) == 0x7f ? ((raw >> 8) & 0xff) : -1;
                if ((!want_cont && dsig == 19) || dsig == 0) r2 = 0;
            }
            if (r2 != 0) r = r2;         /* a child was there after all */
        }
        /* The signal that killed or stopped a child is in Darwin's numbering
           here and has to be in Linux's (SIGUSR1 is 30 there, 10 here), or a
           shell reports the wrong death. */
        if (r > 0 && a[1]) {
            int raw = *(int *)(uintptr_t)a[1];
            ilx_wait_status_to_lx((int *)(uintptr_t)a[1]);
            if (g_trace) {
                tp("[ilx] wait4 pid="); tdec((long)r);
                tp(" raw="); thex((uint64_t)(uint32_t)raw);
                tp(" -> "); thex((uint64_t)(uint32_t)*(int *)(uintptr_t)a[1]);
                tp("\n"); tflush();
            }
        }
        return r;
    }

    case LX_waitid: {
        /* waitid(idtype, id, siginfo, options, rusage).  idtype: P_ALL 0,
           P_PID 1, P_PGID 2.  options: WNOHANG 1, WSTOPPED 2, WEXITED 4,
           WCONTINUED 8, WNOWAIT 0x01000000.  WNOWAIT is emulated: the child is
           reaped and its status saved for the next wait (see g_wsaved). */
        int idtype = (int)a[0];
        long id = (long)a[1];
        int options = (int)a[3];
        int wnowait = (options & 0x01000000) != 0;
        if (!(options & (4 | 2 | 8))) return -ILX_EINVAL;
        long wpid;
        switch (idtype) {
        case 0: wpid = -1; break;                   /* P_ALL */
        case 1: wpid = id; break;                   /* P_PID */
        case 2: wpid = id > 0 ? -id : 0; break;     /* P_PGID */
        case 3: {                                   /* P_PIDFD */
            pid_t p = pidfd_lookup((int)id);
            if (p <= 0) return -ILX_EBADF;
            wpid = p;
            break;
        }
        default: return -ILX_EINVAL;
        }
        int st = 0;
        uint64_t ru[18];
        memset(ru, 0, sizeof ru);
        /* A previous WNOWAIT already reaped this child; report it again
           (WNOWAIT) or consume it (a normal wait). */
        long r = wait_saved_take((int)wpid, &st, wnowait ? 0 : 1, ru);
        if (r <= 0) {
            long wopts = 0;
            if (options & 1) wopts |= 1;            /* WNOHANG */
            if (options & 2) wopts |= 2;            /* WSTOPPED -> WUNTRACED */
            if (options & 8) wopts |= 0x10;         /* WCONTINUED (Darwin) */
            r = ilx_raw4(ILX_CLASS_UNIX | 7, wpid, (long)&st, wopts, 0);
            if (r == 0 && idtype == 3 && (options & 1 /* WNOHANG */)) {
                /* Darwin's EVFILT_PROC NOTE_EXIT can fire a few microseconds
                   before the child becomes reapable by wait4(WNOHANG). If the
                   pidfd kqueue already signalled exit, wait briefly so GLib
                   g_child_watch_source never sees EAGAIN/0 after POLLIN. */
                struct pollfd pf = { .fd = (int)id, .events = POLLIN, .revents = 0 };
                if (poll(&pf, 1, 0) > 0 && (pf.revents & POLLIN)) {
                    for (int retry = 0; retry < 25 && r == 0; retry++) {
                        struct timespec ts = { 0, 1000000 }; /* 1 ms */
                        nanosleep(&ts, NULL);
                        r = ilx_raw4(ILX_CLASS_UNIX | 7, wpid, (long)&st, wopts, 0);
                    }
                }
            }
            if (r < 0) return r;
            if (r == 0) {
                if (a[2]) memset((void *)(uintptr_t)a[2], 0, 128);
                return 0;                           /* WNOHANG: none ready */
            }
            /* Exits are reaped by the host; a stop is not, so it must not be
               saved or the next wait would report it twice. */
            if (wnowait && !WIFSTOPPED(st)) wait_saved_put((int)r, st);
        }
        /* The status now speaks Linux's numbering (SIGUSR1 10, not 30). */
        ilx_wait_status_to_lx(&st);
        unsigned char *si = (unsigned char *)(uintptr_t)a[2];
        if (si) {
            memset(si, 0, 128);
            int code, status;
            if (WIFEXITED(st)) { code = 1; status = WEXITSTATUS(st); }
            else if (WIFSIGNALED(st)) {
                code = WCOREDUMP(st) ? 3 : 2;
                status = WTERMSIG(st);
            } else if (WIFSTOPPED(st)) {
                code = 5;
                status = WSTOPSIG(st);
            } else { code = 6; status = 18 /* SIGCONT */; }
            *(int32_t *)(si + 0) = 17;              /* SIGCHLD */
            *(int32_t *)(si + 4) = 0;               /* si_errno */
            *(int32_t *)(si + 8) = code;
            *(int32_t *)(si + 16) = (int32_t)r;     /* si_pid */
            *(uint32_t *)(si + 20) = 0;             /* si_uid: container root */
            *(int32_t *)(si + 24) = status;         /* si_status */
        }
        if (a[4]) memcpy((void *)(uintptr_t)a[4], ru, sizeof ru);   /* rusage */
        return 0;
    }

    case LX_ptrace: {
        /* see src/ptrace.c: the tracee and the tracer are both this runtime,
           and the channel between them is a pair of FIFOs */
        return ilx_ptrace((int)a[0], (int)a[1], (void *)(uintptr_t)a[2],
                          (void *)(uintptr_t)a[3]);
    }

    case LX_execveat: {
        int dirfd = (int)a[0];
        const char *p = (const char *)(uintptr_t)a[1];
        int flags = (int)a[4];
        static char execat_host[2048];
        if ((flags & 0x1000 /* AT_EMPTY_PATH */) && (!p || !p[0])) {
            if (fcntl(dirfd, F_GETPATH, execat_host) < 0) return -(long)errno;
        } else {
            if (!p) return -ILX_EFAULT;
            int e = ilx_fs_path_at_ex(dirfd, p, execat_host, sizeof execat_host,
                                      (flags & 0x100 /* AT_SYMLINK_NOFOLLOW */) ? 0 : 1);
            if (e != 0) return e;
        }
        a[0] = (uint64_t)(uintptr_t)execat_host;
        a[1] = a[2];
        a[2] = a[3];
        a[5] = 1;  /* sentinel: a[0] is already a host path */
        /* fall through to LX_execve */
    }
    case LX_execve: {
        /*
         * The only way to give the new program a *clean* address space -- fresh
         * mappings, no stale %gs, CLOEXEC honoured, signal dispositions reset --
         * is a real exec.  We cannot exec an ELF, but ilinux itself is a Mach-O:
         * exec *ourselves* with the new guest path, and the new instance loads it
         * from scratch exactly as it would from the command line.  The pid is
         * preserved, so the shell's fork/wait bookkeeping stays correct.
         *
         * (Earlier this loaded the image in-process; the exec'd program then
         * started on top of the old program's leftovers and died in ash's
         * startup -- see the rip=0x4a9367 note in README.md.)
         */
        const char *path = (const char *)(uintptr_t)a[0];
        char **argv = (char **)(uintptr_t)a[1];
        if (!path) return -ILX_EFAULT;

        char me[1024];
        uint32_t mesz = sizeof me;
        if (_NSGetExecutablePath(me, &mesz) != 0) return -(long)ENAMETOOLONG;

        /* Hand the new instance a path it can open: /proc/self/exe only makes
           sense in *this* process, so translate through the root first.  The
           result must be *absolute*: a relative one ("./busybox" is what busybox
           execs itself as) is resolved by the next instance against *its*
           current directory, which by then may be anywhere. */
        char host[2048], abs[4096];
        if (nr == LX_execveat && a[5] == 1) {
            snprintf(host, sizeof host, "%s", path);
        } else {
            if (ilx_fs_path(path, host, sizeof host) != 0) return -ILX_ENOENT;
        }
        /* The file must be there and executable, or execvp's PATH search cannot
           work at all: every candidate would "succeed", the new instance would
           then fail to open it and die, and the search would never reach the
           next directory (that is why `tar czf` could not find gzip). */
        if (access(host, X_OK) != 0) return -(long)errno;
        if (host[0] != '/' && realpath(host, abs)) {
            size_t n = strlen(abs);
            if (n < sizeof host) memcpy(host, abs, n + 1);
        }

        /*
         * Count the whole argument vector, not the first 128 entries.
         *
         * The cap used to be 128, which silently dropped the tail of every
         * long command line: split-include runs `find * -maxdepth 0 -printf
         * ...` in include/config, where `*` expands to 502 names, so `find`
         * lost its options and fell back to its default recursive -print.
         * Directories then appeared in the list of "files", and the build
         * died with "split-include: add: Is a directory".
         *
         * Linux's own limit is the size of the argument block (2 MB); the
         * matching cap here is 2 MB of pointers, and the stack builder in
         * loader.c is the one that enforces the byte limit.  Truncating is
         * never right: answer E2BIG instead.
         */
        int argc = 0;
        while (argv && argv[argc]) {
            if (argc == 262144) return -ILX_E2BIG;      /* 2 MB of pointers */
            /* Linux rejects a single argument/env string longer than
               MAX_ARG_STRLEN (32 pages = 128 KiB) with E2BIG. */
            if (strlen(argv[argc]) + 1 > 131072u) return -ILX_E2BIG;
            argc++;
        }

        /*
         * A script is executed by its interpreter; the kernel does this by
         * reading the "#!" line, so we have to as well.  dpkg runs
         * /usr/sbin/dpkg-preconfigure, a perl script, and without this every
         * `apt install` died with "dpkg-preconfigure: not an ELF file".
         *
         * Linux hands the interpreter: argv = {interp, [one optional arg],
         * path-as-given, original argv[1..]}.  The script path in that list is
         * the *guest's* name for it, not the host path we load from.
         */
        char interp[512] = "", interp_opt[256] = "";
        {
            int fd = open(host, O_RDONLY);
            if (fd < 0) return -(long)errno;
            char line[400];
            ssize_t n = read(fd, line, sizeof line - 1);
            close(fd);
            if (n >= 2 && line[0] == '#' && line[1] == '!') {
                line[n] = 0;
                char *s = line + 2;
                while (*s == ' ' || *s == '\t') s++;
                char *e = s;
                while (*e && *e != ' ' && *e != '\t' && *e != '\n' && *e != '\r') e++;
                size_t k = (size_t)(e - s);
                if (k > 0 && k < sizeof interp) {
                    memcpy(interp, s, k); interp[k] = 0;
                    while (*e == ' ' || *e == '\t') e++;
                    char *o = e;
                    while (*o && *o != '\n' && *o != '\r') o++;
                    while (o > e && (o[-1] == ' ' || o[-1] == '\t')) o--;
                    size_t m = (size_t)(o - e);
                    if (m && m < sizeof interp_opt) {
                        memcpy(interp_opt, e, m); interp_opt[m] = 0;
                    }
                }
            } else if (n < 4 || memcmp(line, "\x7f""ELF", 4) != 0) {
                /* Neither a #! script nor an ELF binary: return ENOEXEC so
                   bash/sh fall back to running shebang-less scripts via /bin/sh
                   instead of launching ilinux on a plain text file. */
                return -8 /* ENOEXEC */;
            }
        }

        const char *load_host = host;
        char interp_host[2048];
        if (interp[0]) {
            if (ilx_fs_path(interp, interp_host, sizeof interp_host) != 0)
                return -ILX_ENOENT;
            if (interp_host[0] != '/' && realpath(interp_host, abs)) {
                size_t n = strlen(abs);
                if (n < sizeof interp_host) memcpy(interp_host, abs, n + 1);
            }
            load_host = interp_host;
        }

        char **nargv = calloc((size_t)argc + 5, sizeof *nargv);
        if (!nargv) return -ILX_ENOMEM;
        nargv[0] = me;                       /* our own Mach-O                */
        nargv[1] = strdup(load_host);        /* what to load, already rebased */
        if (interp[0]) {
            int j = 2;
            if (interp_opt[0]) nargv[j++] = strdup(interp_opt);
            nargv[j++] = (char *)path;       /* the script, as the guest named it */
            for (int i = 1; i < argc; i++) nargv[j++] = argv[i];
            nargv[j] = NULL;
            setenv("ILX_ARGV0", interp, 1);
        } else {
            for (int i = 1; i < argc; i++) nargv[i + 1] = argv[i];
            nargv[argc + 1] = NULL;
            /* The guest's argv[0] need not equal the path it exec'd, so pass it
               separately; main.c substitutes it when building the new stack. */
            if (argv && argv[0]) setenv("ILX_ARGV0", argv[0], 1);
        }
        /* The translated path must survive translation-free: see main.c. */
        setenv("ILX_EXECHOST", load_host, 1);

        if (g_trace) {
            tp("["); tdec(g_my_pid); tp("] execve -> re-exec self for "); tp(path);
            tp("\n"); tflush();
        }
        if (g_vfork_fd >= 0) {              /* release a waiting vfork parent */
            ilx_raw1(ILX_CLASS_UNIX | ILX_SYS_close, g_vfork_fd);
            g_vfork_fd = -1;
        }

        /*
         * The new program must inherit the *guest's* environment, which is the
         * envp it passed to execve -- not `environ`, which is still the array
         * this process started with.  glibc's setenv updated the guest's copy
         * only, so anything the old program set right before exec was silently
         * dropped.  That is how apt lost DPKG_FRONTEND_LOCKED=1 on its way to
         * dpkg: dpkg then tried to take the frontend lock a second time, saw
         * apt holding it, and every install ended with
         * "dpkg frontend lock was locked by /usr/bin/dpkg process with pid N".
         *
         * As on Linux the environment is copied (the pointers are the guest's,
         * and the kernel copies the strings during exec), with our two private
         * variables appended.
         */
        char **genv = (char **)(uintptr_t)a[2];
        int envc = 0;
        while (genv && genv[envc] && envc < 4096) envc++;
        /* Our own ILX_* variables live in the *host* environment (main.c keeps
           them out of the guest's, which is why the guest env passed to execve
           has none of them); they still have to reach the next instance --
           ILX_ROOT above all, or a re-exec after a chdir into the root would
           resolve "root" against the new directory and open "root/root/lib...". */
        int hostv = 0;
        while (environ[hostv] && hostv < 4096) hostv++;
        char **nenv = calloc((size_t)envc + (size_t)hostv + 8, sizeof *nenv);
        if (!nenv) return -ILX_ENOMEM;
        int j = 0;
        for (int i = 0; i < envc; i++) {
            if (strncmp(genv[i], "ILX_ARGV0=", 10) == 0 ||
                strncmp(genv[i], "ILX_EXECHOST=", 13) == 0) continue;
            nenv[j++] = genv[i];
        }
        for (int i = 0; i < hostv; i++) {
            if (strncmp(environ[i], "ILX_", 4) != 0) continue;
            if (strncmp(environ[i], "ILX_ARGV0=", 10) == 0 ||
                strncmp(environ[i], "ILX_EXECHOST=", 13) == 0) continue;
            nenv[j++] = environ[i];
        }
        char ev[4096];
        /* If the tracer saw this execve's entry stop, it expects the pair to be
           completed: Linux reports execve's exit stop after the exec event, and
           that stop has to come from the *new* image (the old one is gone).
           The flag rides through exec and main() reports the stop. */
        if (ilx_ptrace_traced()) {
            char eo[64];
            if (ilx_ptrace_entry_stopped() && ilx_ptrace_mode() == 1 /* M_SYSCALL */)
                nenv[j++] = "ILX_PTRACE_EXEC_ENTRY=1";
            snprintf(eo, sizeof eo, "ILX_PTRACE_OPTS=%d", ilx_ptrace_options());
            nenv[j++] = strdup(eo);
        }
        snprintf(ev, sizeof ev, "ILX_ARGV0=%s", getenv("ILX_ARGV0") ? getenv("ILX_ARGV0") : path);
        nenv[j++] = strdup(ev);
        snprintf(ev, sizeof ev, "ILX_EXECHOST=%s", load_host);
        nenv[j++] = strdup(ev);
        nenv[j] = NULL;

        execve(me, nargv, nenv);
        return -(long)errno;                /* only on failure */
    }

    /* dup is easy to forget and shells lean on it heavily: busybox's ash saves
       a descriptor with dup() before redirecting, and without it the save
       silently fails and the restore clobbers fd 0. */
    case LX_dup: {
        int r = dup((int)a[0]);
        if (r >= 0 && ilx_full_is((int)a[0])) ilx_full_register(r);
        if (r >= 0) {
            ilx_net_dup((int)a[0], r);
            pidfd_dup((int)a[0], r);
#ifdef ILX_MOD_AUDIO
            ilx_audio_dup((int)a[0], r);
#endif
        }
        return r < 0 ? -(long)errno : r;
    }
    case LX_dup2: {
        if (g_trace) {
            long ok0 = ilx_raw3(ILX_CLASS_UNIX | 92 /* fcntl F_GETFD */, (long)a[0], 1, 0);
            long ok1 = ilx_raw3(ILX_CLASS_UNIX | 92, (long)a[1], 1, 0);
            tp("["); tdec(g_my_pid); tp("] dup2("); tdec((long)a[0]); tp(",");
            tdec((long)a[1]); tp(") oldfd "); tp(ok0 < 0 ? "BAD" : "ok");
            tp(", newfd "); tp(ok1 < 0 ? "BAD" : "ok"); tp("\n"); tflush();
        }
        int was_full = ilx_full_is((int)a[0]);   /* a[0]==a[1] is legal */
        int same = ((int)a[0] == (int)a[1]);
        long r = ilx_raw3(ILX_CLASS_UNIX | 90 /* dup2 */, (long)a[0], (long)a[1], 0);
        if (r >= 0 && !same) {
            /* dup2 closes newfd first, then makes it a duplicate of oldfd --
               and the /dev/full, abstract-socket and pidfd identities follow. */
            ilx_full_closed((int)a[1]);
            if (was_full) ilx_full_register((int)a[1]);
            ilx_net_closed((int)a[1]);
            ilx_net_dup((int)a[0], (int)a[1]);
            pidfd_closed((int)a[1]);
            pidfd_dup((int)a[0], (int)a[1]);
#ifdef ILX_MOD_AUDIO
            ilx_audio_closed((int)a[1]);
            ilx_audio_dup((int)a[0], (int)a[1]);
#endif
        }
        return r;
    }
    case LX_dup3: {
        /* Linux dup3: oldfd == newfd is EINVAL, and the flags carry O_CLOEXEC
           (0x80000). Darwin's dup2 has neither, so the flag has to be applied
           by hand -- glibc uses dup3(..., O_CLOEXEC) for posix_spawn's fds. */
        if ((int)a[0] == (int)a[1]) return -22 /* EINVAL */;
        if (a[2] & ~0x80000ULL /* only O_CLOEXEC is legal */) return -22 /* EINVAL */;
        int was_full = ilx_full_is((int)a[0]);
        long r = ilx_raw3(ILX_CLASS_UNIX | 90, (long)a[0], (long)a[1], 0);
        if (r >= 0) {
            ilx_full_closed((int)a[1]);
            if (was_full) ilx_full_register((int)a[1]);
            ilx_net_closed((int)a[1]);
            ilx_net_dup((int)a[0], (int)a[1]);
            pidfd_closed((int)a[1]);
            pidfd_dup((int)a[0], (int)a[1]);
#ifdef ILX_MOD_AUDIO
            ilx_audio_closed((int)a[1]);
            ilx_audio_dup((int)a[0], (int)a[1]);
#endif
            ilx_raw3(ILX_CLASS_UNIX | 92 /* fcntl */, (long)a[1], 2 /* F_SETFD */,
                     (a[2] & 0x80000 /* O_CLOEXEC */) ? 1 : 0);
        }
        return r;
    }
    case LX_pipe:
    case LX_pipe2: {
        /* NOT the raw syscall: Darwin's pipe (42) returned success without
           writing the two descriptors, which silently wrecked the shell's fd
           bookkeeping (close(0), dup2(0,1): EBADF).  libc knows the real ABI. */
        int fds[2];
        if (pipe(fds) != 0) return -(long)errno;
        if (g_trace) {
            tp("["); tdec(g_my_pid); tp("] pipe -> ["); tdec(fds[0]); tp(", ");
            tdec(fds[1]); tp("]\n"); tflush();
        }
        if (nr == LX_pipe2 && (a[1] & 0x80000)) {          /* O_CLOEXEC */
            ilx_raw3(ILX_CLASS_UNIX | 92 /* fcntl */, fds[0], 2 /* F_SETFD */, 1);
            ilx_raw3(ILX_CLASS_UNIX | 92, fds[1], 2, 1);
        }
        if (nr == LX_pipe2 && (a[1] & 0x800)) {            /* O_NONBLOCK, Linux's bit */
            for (int i = 0; i < 2; i++) {
                long fl = ilx_raw3(ILX_CLASS_UNIX | 92, fds[i], 3 /* F_GETFL */, 0);
                if (fl >= 0) ilx_raw3(ILX_CLASS_UNIX | 92, fds[i], 4 /* F_SETFL */, fl | O_NONBLOCK);
            }
        }
        ((int *)(uintptr_t)a[0])[0] = fds[0];
        ((int *)(uintptr_t)a[0])[1] = fds[1];
        return 0;
    }

    case LX_readlinkat:
        return ilx_fs_readlink_at((int)a[0], (const char *)(uintptr_t)a[1],
                                  (void *)(uintptr_t)a[2], (size_t)a[3]);

    case LX_time: {
        /* Linux time(2) may be given NULL or a pointer to store into. */
        long t = (long)time(NULL);
        if (a[0]) *(int64_t *)(uintptr_t)a[0] = t;
        return t;
    }

    /* ---- filesystem writes -------------------------------------------------
       Everything here is a thin wrapper over libc: the trap handler runs with
       Darwin's %gs restored, so libc is safe, and it already knows the Darwin
       syscall ABI and struct layouts.  The only real work is translating the
       guest path through the root and, where the two systems disagree, the
       constants. */
    case LX_mkdir:     { char h[2048]; int e = ilx_fs_path_nofollow(SP(0), h, sizeof h); if (e) return e;
                         ilx_fs_case_create(h, sizeof h); return mkdir(h, (mode_t)a[1]) ? -(long)errno : 0; }
    case LX_mkdirat:   { char h[2048]; int e = ilx_fs_path_at_ex((int)a[0], SP(1), h, sizeof h, 0); if (e) return e;
                         ilx_fs_case_create(h, sizeof h); return mkdir(h, (mode_t)a[2]) ? -(long)errno : 0; }
    case LX_rmdir:     { char h[2048]; int e = ilx_fs_path_nofollow(SP(0), h, sizeof h); if (e) return e;
                         if (ilx_fs_case_exact(h) == 0) return -ILX_ENOENT;
                         return rmdir(h) ? -(long)errno : 0; }
    case LX_unlink:    { char h[2048]; int e = ilx_fs_path_nofollow(SP(0), h, sizeof h); if (e) return e;
                         if (ilx_fs_case_exact(h) == 0) return -ILX_ENOENT;
                         return unlink(h) ? -(long)errno : 0; }
    case LX_unlinkat:  {
        char h[2048];
        /* The *at calls take a directory descriptor, and `rm -rf` really uses
           it: it opens the directory once and then unlinks names against that
           descriptor.  Resolving the name against the process's own directory
           instead made every removal look for the file somewhere else -- which
           is why rm reported "Directory not empty" for a directory it had just
           emptied. */
        int e = ilx_fs_path_at_ex((int)a[0], SP(1), h, sizeof h, 0);
        if (e) return e;
        /* Only the exact spelling may be removed (case-insensitive disk). */
        if (ilx_fs_case_exact(h) == 0) return -ILX_ENOENT;
        /* The third argument decides between removing a file and removing a
           directory: AT_REMOVEDIR means rmdir.  Ignoring it made every `rm -rf`
           of a directory fail with EPERM -- which is exactly where `dpkg -i`
           stopped, cleaning up its unpack directory. */
        if ((int)a[2] & 0x200 /* AT_REMOVEDIR */) return rmdir(h) ? -(long)errno : 0;
        return unlink(h) ? -(long)errno : 0;
    }
    case LX_rename:    { char h1[2048], h2[2048]; int e1 = ilx_fs_path_nofollow(SP(0), h1, sizeof h1); if (e1) return e1;
                         int e2 = ilx_fs_path_nofollow(SP(1), h2, sizeof h2); if (e2) return e2;
                         ilx_fs_case_create(h2, sizeof h2);
                         return rename(h1, h2) ? -(long)errno : 0; }
    case LX_renameat2: {   /* renameat2(dirfd1, path1, dirfd2, path2, flags) */
        int rf = (int)a[4];
        if (rf & 2 /* RENAME_EXCHANGE */) return -ILX_ENOSYS;
        char h1[2048], h2[2048];
        int e1 = ilx_fs_path_at_ex((int)a[0], SP(1), h1, sizeof h1, 0); if (e1) return e1;
        int e2 = ilx_fs_path_at_ex((int)a[2], SP(3), h2, sizeof h2, 0); if (e2) return e2;
        ilx_fs_case_create(h2, sizeof h2);
        if ((rf & 1 /* RENAME_NOREPLACE */) && access(h2, F_OK) == 0) return -17 /* EEXIST */;
        return rename(h1, h2) ? -(long)errno : 0;
    }

    case LX_renameat:  { char h1[2048], h2[2048]; int e1 = ilx_fs_path_at_ex((int)a[0], SP(1), h1, sizeof h1, 0); if (e1) return e1;
                         int e2 = ilx_fs_path_at_ex((int)a[2], SP(3), h2, sizeof h2, 0); if (e2) return e2;
                         ilx_fs_case_create(h2, sizeof h2);
                         return rename(h1, h2) ? -(long)errno : 0; }
    case LX_symlink:   { char h1[2048], h2[2048]; int e = ilx_fs_path_nofollow(SP(1), h2, sizeof h2); if (e) return e;
                         ilx_fs_case_create(h2, sizeof h2);
                         lx_symlink_target(h2, SP(0), h1, sizeof h1);
                         return symlink(h1, h2) ? -(long)errno : 0; }
    case LX_symlinkat: { char h1[2048], h2[2048]; int e = ilx_fs_path_at_ex((int)a[1], SP(2), h2, sizeof h2, 0); if (e) return e;
                         ilx_fs_case_create(h2, sizeof h2);
                         lx_symlink_target(h2, SP(0), h1, sizeof h1);
                         return symlink(h1, h2) ? -(long)errno : 0; }
    case LX_link:      { char h1[2048], h2[2048]; int e1 = ilx_fs_path_nofollow(SP(0), h1, sizeof h1); if (e1) return e1;
                         int e2 = ilx_fs_path_nofollow(SP(1), h2, sizeof h2); if (e2) return e2;
                         ilx_fs_case_create(h2, sizeof h2);
                         return link(h1, h2) ? -(long)errno : 0; }
    case LX_linkat: {
        char h1[2048], h2[2048];
        int flags = (int)a[4];
        if ((flags & 0x1000 /* AT_EMPTY_PATH */) && (!SP(1) || !SP(1)[0])) {
            if (fcntl((int)a[0], F_GETPATH, h1) < 0) return -(long)errno;
        } else {
            int e1 = ilx_fs_path_at_ex((int)a[0], SP(1), h1, sizeof h1,
                                       (flags & 0x400 /* AT_SYMLINK_FOLLOW */) ? 1 : 0);
            if (e1) return e1;
        }
        int e2 = ilx_fs_path_at_ex((int)a[2], SP(3), h2, sizeof h2, 0);
        if (e2) return e2;
        ilx_fs_case_create(h2, sizeof h2);
        return link(h1, h2) ? -(long)errno : 0;
    }
    case LX_chmod:     { char h[2048]; if (ilx_fs_path(SP(0), h, sizeof h)) return -ILX_ENOENT; return chmod(h, (mode_t)a[1]) ? -(long)errno : 0; }
    case LX_fchmod:    return fchmod((int)a[0], (mode_t)a[1]) ? -(long)errno : 0;
    case LX_fchmodat:  { char h[2048]; if (ilx_fs_path_at((int)a[0], SP(1), h, sizeof h)) return -ILX_ENOENT; return chmod(h, (mode_t)a[2]) ? -(long)errno : 0; }
    case LX_fchmodat2: {
        int fl = (int)a[3];
        if (fl & ~0x1100) return -ILX_EINVAL;
        if ((fl & 0x1000 /* AT_EMPTY_PATH */) && (!SP(1) || !SP(1)[0]))
            return fchmod((int)a[0], (mode_t)a[2]) ? -(long)errno : 0;
        char h[2048];
        int e = ilx_fs_path_at_ex((int)a[0], SP(1), h, sizeof h, (fl & 0x100) ? 0 : 1);
        if (e) return e;
        if (fl & 0x100 /* AT_SYMLINK_NOFOLLOW */)
            return lchmod(h, (mode_t)a[2]) ? -(long)errno : 0;
        return chmod(h, (mode_t)a[2]) ? -(long)errno : 0;
    }
    /*
     * chown() succeeds and does nothing.
     *
     * The files are the Mac user's, and that is what protects them from a guest
     * that thinks it is root; telling dpkg the truth ("Operation not permitted")
     * only makes it refuse to install.  The fiction is consistent with the rest:
     * stat reports owner 0, so after this the file looks exactly as the guest
     * asked for.
     */
    case LX_chown:
    case LX_lchown:
    case LX_fchown:
    case LX_fchownat:
        return 0;
    case LX_truncate:  { char h[2048]; if (ilx_fs_path(SP(0), h, sizeof h)) return -ILX_ENOENT; return truncate(h, (off_t)a[1]) ? -(long)errno : 0; }
    case LX_ftruncate: return ftruncate((int)a[0], (off_t)a[1]) ? -(long)errno : 0;
    case LX_fallocate: {
        /* Linux fallocate.  Darwin's F_PREALLOCATE reserves the blocks without
           moving the size, so plain mode follows it with ftruncate;
           FALLOC_FL_KEEP_SIZE stops there.  PUNCH_HOLE zeroes the range (the
           blocks are not released; 10.8 has no F_PUNCHHOLE). */
        int fd = (int)a[0];
        int mode = (int)a[1];
        long long off = (long long)a[2], len = (long long)a[3];
        if (off < 0 || len <= 0) return -ILX_EINVAL;
        if (mode & ~0x03) return -95 /* EOPNOTSUPP */;
        if (mode & 0x02) {                          /* FALLOC_FL_PUNCH_HOLE */
            static char zeros[4096];
            long long at = off, left = len;
            while (left > 0) {
                size_t n = left > (long long)sizeof zeros ? sizeof zeros : (size_t)left;
                if (pwrite(fd, zeros, n, (off_t)at) != (ssize_t)n) return -(long)errno;
                at += (long long)n; left -= (long long)n;
            }
            return 0;
        }
        fstore_t fs;
        memset(&fs, 0, sizeof fs);
        fs.fst_flags = F_ALLOCATECONTIG;
        fs.fst_posmode = F_PEOFPOSMODE;
        fs.fst_offset = 0;
        fs.fst_length = (off_t)(off + len);
        if (fcntl(fd, F_PREALLOCATE, &fs) != 0) {
            fs.fst_flags = F_ALLOCATEALL;
            if (fcntl(fd, F_PREALLOCATE, &fs) != 0) return -(long)errno;
        }
        if (!(mode & 0x01)) {                       /* FALLOC_FL_KEEP_SIZE */
            struct stat st;
            if (fstat(fd, &st) == 0 && (long long)st.st_size < off + len &&
                ftruncate(fd, (off_t)(off + len)) != 0)
                return -(long)errno;
        }
        return 0;
    }
    case LX_fsync:     return fsync((int)a[0]) ? -(long)errno : 0;
    case LX_fdatasync: return fsync((int)a[0]) ? -(long)errno : 0;
    case LX_syncfs: {
        if (fcntl((int)a[0], F_GETFD) < 0) return -ILX_EBADF;
        sync();
        return 0;
    }
    case LX_umask:     return (long)umask((mode_t)a[0]);          /* Linux returns the old mask */

    case LX_utimensat: {   /* (dirfd, path, struct timespec[2] {atime, mtime}, flags) */
        struct timespec ts[2];
        const int64_t *g = (const int64_t *)(uintptr_t)a[2];
        if (g) {
            ts[0].tv_sec = g[0]; ts[0].tv_nsec = g[1];
            ts[1].tv_sec = g[2]; ts[1].tv_nsec = g[3];
        }
        /* utimensat() only reached macOS in 10.13, so go through utimes(). */
        struct timeval tv[2];
        struct timeval *tvp = NULL;
        if (g) {
            tv[0].tv_sec = ts[0].tv_sec; tv[0].tv_usec = (int)(ts[0].tv_nsec / 1000);
            tv[1].tv_sec = ts[1].tv_sec; tv[1].tv_usec = (int)(ts[1].tv_nsec / 1000);
            tvp = tv;
        }
        /*
         * A NULL pathname means the descriptor itself (Linux: "if pathname is
         * NULL, then fd refers to a file").  glibc compiles futimens() into
         * exactly this call, and GNU tar uses it to give each file it has just
         * written its archived mtime -- after opening and writing the file it
         * still holds the descriptor, so the NULL form is the natural one.
         * Treating NULL as a path made every extraction die with
         * "tar: ./control: Cannot utime: No such file or directory" for a file
         * that was plainly there (seen in ILX_TRACE as utimensat(3, NULL) = -2).
         */
        if (!SP(1))
            return futimes((int)a[0], tvp) ? -(long)errno : 0;
        /* Against the directory descriptor, not the process's own directory:
           this is how tar restores the mtimes of what it has just unpacked --
           it opens the destination once and names the entries against it. */
        char h[2048];
        int ue = ilx_fs_path_at_ex((int)a[0], SP(1), h, sizeof h,
                                   (a[3] & 0x100 /* AT_SYMLINK_NOFOLLOW */) ? 0 : 1);
        if (ue) return ue;
        /*
         * AT_SYMLINK_NOFOLLOW stamps the link itself.  dpkg unpacks a symlink
         * as "libform.so.6.dpkg-new" and sets its times before the target it
         * points at has been extracted; following the link then fails with
         * ENOENT ("error setting timestamps of ...dpkg-new").  Darwin spells
         * this lutimes().
         */
        if (a[3] & 0x100 /* AT_SYMLINK_NOFOLLOW */)
            return lutimes(h, tvp) ? -(long)errno : 0;
        return utimes(h, tvp) ? -(long)errno : 0;
    }
    case LX_utimes: {      /* (path, struct timeval[2]) */
        char h[2048]; if (ilx_fs_path(SP(0), h, sizeof h)) return -ILX_ENOENT;
        struct timeval tv[2];
        const int64_t *g = (const int64_t *)(uintptr_t)a[1];
        if (g) { tv[0].tv_sec = g[0]; tv[0].tv_usec = (int)g[1];
                 tv[1].tv_sec = g[2]; tv[1].tv_usec = (int)g[3]; }
        return utimes(h, g ? tv : NULL) ? -(long)errno : 0;
    }
    case LX_futimesat: {   /* (dirfd, path, struct timeval[2]) */
        char h[2048];
        int fe = ilx_fs_path_at((int)a[0], SP(1), h, sizeof h);
        if (fe) return fe;
        struct timeval tv[2];
        const int64_t *g = (const int64_t *)(uintptr_t)a[2];
        if (g) { tv[0].tv_sec = g[0]; tv[0].tv_usec = (int)g[1];
                 tv[1].tv_sec = g[2]; tv[1].tv_usec = (int)g[3]; }
        return utimes(h, g ? tv : NULL) ? -(long)errno : 0;
    }

    /* ---- time -------------------------------------------------------------- */
    case LX_gettimeofday: {
        struct timeval tv;
        if (gettimeofday(&tv, NULL) != 0) return -(long)errno;
        if (a[0]) { int64_t *o = (int64_t *)(uintptr_t)a[0]; o[0] = tv.tv_sec; o[1] = tv.tv_usec; }
        if (a[1]) { int64_t *o = (int64_t *)(uintptr_t)a[1]; o[0] = 0; o[1] = 0; }
        return 0;
    }
    case LX_clock_gettime: {
        /* Linux clock ids: 0 REALTIME, 1 MONOTONIC, 2/3 process/thread CPU
           time, 4 MONOTONIC_RAW, 6 BOOTTIME.  lx_clock_now() covers the first
           two; the rest report the monotonic clock. */
        int64_t sec, nsec;
        if (lx_clock_now((int)a[0], &sec, &nsec) != 0) return -(long)errno;
        int64_t *o = (int64_t *)(uintptr_t)a[1];
        o[0] = sec; o[1] = nsec;
        return 0;
    }
    case LX_clock_getres: {
        int64_t *o = (int64_t *)(uintptr_t)a[1];
        o[0] = 0; o[1] = 1;                    /* 1 ns */
        return 0;
    }
    case LX_pause: {
        /* Linux pause() sleeps until a signal is delivered and then returns
           EINTR.  Darwin's pause() is the same mechanism, and the guest's
           handlers are already installed on the Darwin side, so let it do the
           waiting.  (It used to be ENOSYS, and a guest's `for(;;) pause()`
           turned into a four-million-syscall busy loop.) */
        pause();
        return -4 /* EINTR */;
    }

    case LX_nanosleep: {
        struct timespec req, rem;
        const int64_t *g = (const int64_t *)(uintptr_t)a[0];
        req.tv_sec = g[0]; req.tv_nsec = g[1];
        int capped = sleep_cap_for_timer(&req);
        if (nanosleep(&req, &rem) == 0) {
            if (capped && ilx_posix_timer_next_ms() == 0) {
                if (a[1]) { int64_t *o = (int64_t *)(uintptr_t)a[1]; o[0] = 0; o[1] = 0; }
                return -4 /* EINTR: the timer signal is delivered at trap exit */;
            }
            return 0;
        }
        if (a[1]) { int64_t *o = (int64_t *)(uintptr_t)a[1]; o[0] = rem.tv_sec; o[1] = rem.tv_nsec; }
        return -(long)errno;
    }

    /* ---- interval timers -------------------------------------------------
       SIGALRM is 14 on both systems, so the alarm a guest sets with setitimer
       is delivered by Darwin straight into the guest's handler.  Only the
       struct differs: Linux timeval is {long, long}, Darwin's {long, int}.
       Linux's alarm() is setitimer(ITIMER_REAL) in disguise. */
    case LX_setitimer:
    case LX_getitimer: {
        const int64_t *in = (const int64_t *)(uintptr_t)a[1];
        int64_t *out = (int64_t *)(uintptr_t)a[2];
        struct { struct timeval iv, v; } d_in, d_out;
        if (nr == LX_setitimer && in) {
            d_in.iv.tv_sec  = in[0]; d_in.iv.tv_usec = (int)in[1];
            d_in.v.tv_sec   = in[2]; d_in.v.tv_usec  = (int)in[3];
        }
        long r = ilx_raw3(ILX_CLASS_UNIX | (nr == LX_setitimer ? 83 : 86),
                          (long)a[0], in ? (long)&d_in : 0, out ? (long)&d_out : 0);
        if (r < 0) return r;
        if (out) {
            out[0] = d_out.iv.tv_sec; out[1] = (int64_t)d_out.iv.tv_usec;
            out[2] = d_out.v.tv_sec;  out[3] = (int64_t)d_out.v.tv_usec;
        }
        return 0;
    }
    case LX_alarm: {
        struct { struct timeval iv, v; } in, out;
        in.iv.tv_sec = 0; in.iv.tv_usec = 0;
        in.v.tv_sec  = (long)a[0]; in.v.tv_usec = 0;
        long r = ilx_raw3(ILX_CLASS_UNIX | 83 /* setitimer */, 0 /* ITIMER_REAL */,
                          (long)&in, (long)&out);
        if (r < 0) return r;
        return out.v.tv_sec + (out.v.tv_usec ? 1 : 0);   /* Linux rounds up */
    }
    case LX_clock_nanosleep: {
        /* (clockid, flags, req, rem).  TIMER_ABSTIME is not optional: CPython
           computes a deadline on CLOCK_MONOTONIC and passes it absolutely
           (Modules/timemodule.c, pysleep).  Treating that deadline as a
           duration asks to sleep for the machine's uptime, which is why
           python's time.sleep() never returned.  clock_nanosleep also differs
           from nanosleep in not using rem: POSIX leaves the remaining time to
           the caller to recompute from the same absolute deadline. */
        int clockid = (int)a[0];
        int flags = (int)a[1];
        if (flags & ~1 /* TIMER_ABSTIME */) return -22 /* EINVAL */;
        const int64_t *g = (const int64_t *)(uintptr_t)a[2];
        if (!g) return -ILX_EFAULT;
        struct timespec req;
        req.tv_sec = (time_t)g[0];
        req.tv_nsec = (long)g[1];
        if (flags & 1) {
            int64_t sec, nsec;
            if (lx_clock_now(clockid, &sec, &nsec) != 0) return -(long)errno;
            int64_t ds = (int64_t)req.tv_sec - sec;
            int64_t dn = (int64_t)req.tv_nsec - nsec;
            if (dn < 0) { dn += 1000000000; ds--; }
            if (ds < 0 || (ds == 0 && dn == 0)) return 0;   /* already expired */
            req.tv_sec = (time_t)ds;
            req.tv_nsec = (long)dn;
        }
        int capped = sleep_cap_for_timer(&req);
        if (nanosleep(&req, NULL) == 0) {
            if (capped && ilx_posix_timer_next_ms() == 0)
                return -4 /* EINTR: the timer signal runs at trap exit */;
            return 0;
        }
        return -(long)errno;
    }

    case LX_sched_yield: return sched_yield() ? -(long)errno : 0;
    case LX_mincore: {
        /* Linux reports one byte per page, bit 0 = resident; Darwin's mincore
           has the same shape but takes char*.  */
        size_t pages = ((size_t)a[1] + 4095) / 4096;
        unsigned char *vec = (unsigned char *)(uintptr_t)a[2];
        /*
         * glibc probes the address space for free holes by mincore()ing it in
         * 4 MB steps from the top down -- which on Linux stops almost
         * immediately (the first unmapped byte makes the kernel return ENOMEM)
         * but here has to walk millions of steps, each one a signal round trip
         * through this handler.  That turned "grep one file" into a seven-minute
         * scan.  Handing back ENOMEM for ranges this large is what Linux does
         * whenever part of the range is unmapped, and it stops the scan at once.
         */
        if (a[1] > (1u << 20)) return -ILX_ENOMEM;
        /* The *clamped* length must be what Darwin is told to fill: passing the
           guest's original length let it write thousands of bytes past this
           buffer, which smashed the trap handler's return address (the guest
           then jumped into padding: rip in a run of nops, addr=0x28). */
        char tmp[4096];
        size_t n = pages > sizeof tmp ? sizeof tmp : pages;
        if (n) {
            if (mincore((void *)(uintptr_t)a[0], n * 4096, tmp) != 0) return -(long)errno;
            for (size_t i = 0; i < n; i++) vec[i] = (unsigned char)(tmp[i] & 1);
        }
        for (size_t i = n; i < pages; i++) vec[i] = 1;   /* beyond what we asked: assume resident */
        return 0;
    }

    case LX_creat: {   /* creat(path, mode) == open(path, O_CREAT|O_WRONLY|O_TRUNC) */
        char h[2048];
        if (ilx_fs_path(SP(0), h, sizeof h)) return -ILX_ENOENT;
        ilx_fs_case_create(h, sizeof h);
        int fd = open(h, O_CREAT | O_WRONLY | O_TRUNC, (mode_t)a[1]);
        return fd < 0 ? -(long)errno : fd;
    }
    case LX_faccessat2:      /* the same call with flags; nothing here needs them */
    case LX_faccessat:
        return ilx_fs_access_at((int)a[0], SP(1), (int)a[2]);
    case LX_fstatfs: {                 /* the same, on an open descriptor */
        struct statfs ds;
        if (fstatfs((int)a[0], &ds) != 0) return -(long)errno;
        int64_t magic = LX_EXT4_MAGIC;
        const char *pd = ilx_proc_dir_path((int)a[0]);
        if (pd) {
            if (strncmp(pd, "/proc", 5) == 0) magic = LX_PROC_SUPER_MAGIC;
            else if (strncmp(pd, "/sys", 4) == 0) magic = 0x62656572 /* SYSFS_MAGIC */;
        }
        ilx_statfs_to_lx_typed(&ds, (int64_t *)(uintptr_t)a[1], magic);
        return 0;
    }
    case LX_setsid:    return setsid() < 0 ? -(long)errno : (long)ilx_raw0(ILX_CLASS_UNIX | 20);
    case LX_getgroups: {   /* (size, list) */
        gid_t g[64];
        int n;
        if (g_fngroups >= 0) {
            n = g_fngroups;
            for (int i = 0; i < n; i++) g[i] = (gid_t)g_fgroups[i];
        } else {
            n = getgroups(32, g);
            if (n < 0) return -(long)errno;
        }
        if (a[0] == 0) return n;
        if ((long)a[0] < n) return -ILX_EINVAL;
        /* Linux gid_t is 4 bytes, same as Darwin */
        memcpy((void *)(uintptr_t)a[1], g, (size_t)n * sizeof(gid_t));
        return n;
    }
    case LX_getrusage: {   /* layouts match field for field; only maxrss units differ */
        struct rusage ru;
        if (getrusage((int)a[0], &ru) != 0) return -(long)errno;
        ru.ru_maxrss /= 1024;                 /* Darwin reports bytes, Linux KiB */
        memcpy((void *)(uintptr_t)a[1], &ru, sizeof ru);
        return 0;
    }
    case LX_getrlimit: {
        /* Linux struct rlimit64 { cur, max }; translate resource number. */
        int dw_res = -1;
        switch ((int)a[0]) {
        case LX_RLIMIT_CPU:     dw_res = RLIMIT_CPU; break;
        case LX_RLIMIT_FSIZE:   dw_res = RLIMIT_FSIZE; break;
        case LX_RLIMIT_DATA:    dw_res = RLIMIT_DATA; break;
        case LX_RLIMIT_STACK:   dw_res = RLIMIT_STACK; break;
        case LX_RLIMIT_CORE:    dw_res = RLIMIT_CORE; break;
        case LX_RLIMIT_RSS:     dw_res = RLIMIT_RSS; break;
        case LX_RLIMIT_NPROC:   dw_res = RLIMIT_NPROC; break;
        case LX_RLIMIT_NOFILE:  dw_res = RLIMIT_NOFILE; break;
        case LX_RLIMIT_MEMLOCK: dw_res = RLIMIT_MEMLOCK; break;
        case LX_RLIMIT_AS:      dw_res = RLIMIT_AS; break;
        }
        struct rlimit rl;
        if (dw_res < 0 || getrlimit(dw_res, &rl) != 0)
            { rl.rlim_cur = rl.rlim_max = RLIM_INFINITY; }
        uint64_t *o = (uint64_t *)(uintptr_t)a[1];
        o[0] = rl.rlim_cur; o[1] = rl.rlim_max;
        return 0;
    }
    case LX_setrlimit: return 0;              /* accept, nothing to enforce */

    /* ---- the small container surface ------------------------------------
       Calls a normal container answers but an emulator is tempted to leave
       ENOSYS.  busybox mkfifo/mknod, sync, nice, ionice, chroot and gdb's
       disable-randomization all failed on these.  The Linux semantics are the
       ones iSH implements (its fs.c/time.c/resource.c), adapted to the real
       Darwin process underneath. */
    case LX_times: {
        /* struct tms is four clock_t (8 bytes each on x86_64); USER_HZ = 100,
           Darwin's rusage is in microseconds. */
        long *o = (long *)(uintptr_t)a[0];
        if (o) {
            struct rusage ru, cu;
            if (getrusage(RUSAGE_SELF, &ru) != 0) memset(&ru, 0, sizeof ru);
            if (getrusage(RUSAGE_CHILDREN, &cu) != 0) memset(&cu, 0, sizeof cu);
            o[0] = ru.ru_utime.tv_sec * 100 + ru.ru_utime.tv_usec / 10000;
            o[1] = ru.ru_stime.tv_sec * 100 + ru.ru_stime.tv_usec / 10000;
            o[2] = cu.ru_utime.tv_sec * 100 + cu.ru_utime.tv_usec / 10000;
            o[3] = cu.ru_stime.tv_sec * 100 + cu.ru_stime.tv_usec / 10000;
        }
        int64_t sec, nsec;
        lx_clock_now(1 /* CLOCK_MONOTONIC */, &sec, &nsec);
        return (long)(sec * 100 + nsec / 10000000);
    }
    case LX_utime: {
        char h[2048];
        if (ilx_fs_path(SP(0), h, sizeof h)) return -ILX_ENOENT;
        const int64_t *u = (const int64_t *)(uintptr_t)a[1];
        struct timeval tv[2];
        if (u) {
            tv[0].tv_sec = u[0]; tv[0].tv_usec = 0;
            tv[1].tv_sec = u[1]; tv[1].tv_usec = 0;
        }
        return utimes(h, u ? tv : NULL) ? -(long)errno : 0;
    }
    case LX_personality: {
        /* The kernel's argument is a 32-bit unsigned int; callers pass the
           query as either 0xffffffff or sign-extended -1, so truncate. */
        uint32_t p = (uint32_t)a[0];
        if (p == 0xffffffffU) return (long)g_persona;
        if ((p & 0xff) != 0 /* PER_LINUX */) return -ILX_EINVAL;
        unsigned long old = g_persona;
        /* ADDR_NO_RANDOMIZE cannot be cleared once set; the rest is remembered
           so a query returns what the caller asked for.  gdb sets this to turn
           ASLR off and warns when the call is missing. */
        g_persona = (old & 0x40000UL) | ((unsigned long)p & ~0xffUL);
        return (long)old;
    }
    case LX_getpriority: {
        int which = (int)a[0];
        if (which < 0 || which > 2) return -ILX_EINVAL;
        /* Use the real process nice value: it must survive exec (busybox
           `nice -n 5 prog` sets it and execs) and be seen by children, which a
           runtime-global could not do.  Raw Linux semantics: 20 - nice. */
        errno = 0;
        int p = getpriority(which == 0 ? PRIO_PROCESS :
                            which == 1 ? PRIO_PGRP : PRIO_USER, (id_t)a[1]);
        if (p == -1 && errno) return -(long)errno;
        return 20 - p;
    }
    case LX_setpriority: {
        int which = (int)a[0], prio = (int)a[2];
        if (which < 0 || which > 2) return -ILX_EINVAL;
        if (prio < -20) prio = -20;
        if (prio > 19) prio = 19;
        if (setpriority(which == 0 ? PRIO_PROCESS :
                        which == 1 ? PRIO_PGRP : PRIO_USER, (id_t)a[1], prio) != 0)
            return -(long)errno;
        return 0;
    }
    case LX_sched_setaffinity: return 0;
    case LX_sched_setparam:    return 0;
    case LX_sched_setscheduler: return 0;
    case LX_sched_getscheduler: return 0;              /* SCHED_OTHER */
    case LX_sched_getparam: {
        int *o = (int *)(uintptr_t)a[1];
        if (o) *o = 0;
        return 0;
    }
    case LX_sched_get_priority_max:
    case LX_sched_get_priority_min:
        if ((int)a[0] == 1 || (int)a[0] == 2)          /* SCHED_FIFO / RR */
            return (nr == LX_sched_get_priority_max) ? 99 : 1;
        return 0;
    case LX_sched_rr_get_interval: {
        int64_t *o = (int64_t *)(uintptr_t)a[1];
        if (o) { o[0] = 0; o[1] = 0; }
        return 0;
    }
    case LX_capget: {
        uint32_t *hdr = (uint32_t *)(uintptr_t)a[0];
        uint32_t *data = (uint32_t *)(uintptr_t)a[1];
        if (!hdr) return -ILX_EFAULT;
        /* _LINUX_CAPABILITY_VERSION_3 / V2 / V1.  Unknown versions are answered
           with the preferred one and EINVAL, as Linux does. */
        if (hdr[0] != 0x20080522 && hdr[0] != 0x20071026 && hdr[0] != 0x19980330) {
            hdr[0] = 0x20080522;
            return -ILX_EINVAL;
        }
        if (data) {
            int n = (hdr[0] == 0x20080522) ? 2 : 1;
            for (int i = 0; i < n * 3; i++) data[i] = 0;
        }
        return 0;
    }
    case LX_capset: return 0;                   /* nothing here is privileged */
    case LX_chroot: {
        char host[2048];
        int rc = ilx_fs_path((const char *)(uintptr_t)a[0], host, sizeof host);
        if (rc != 0) return rc;
        struct stat st;
        if (stat(host, &st) != 0) return -(long)errno;
        if (!S_ISDIR(st.st_mode)) return -(long)ENOTDIR;
        /* Virtual chroot: rebase ilinux's root prefix so unprivileged OpenSSH
           privsep (chroot("/var/empty") + chdir("/")) succeeds cleanly! */
        ilx_fs_init(host);
        return 0;
    }
    case LX_sethostname:
    case LX_setdomainname:
    case LX_settimeofday:
    case LX_clock_settime:
    case LX_mount:
    case LX_umount2:
        return -ILX_EPERM;
    case LX_sync:
        sync();
        return 0;
    case LX_mlock: case LX_mlock2: case LX_munlock:
    case LX_mlockall: case LX_munlockall:
        return 0;                               /* pages are already resident */
    case LX_get_robust_list: {
        uint64_t *head = (uint64_t *)(uintptr_t)a[1];
        uint64_t *len = (uint64_t *)(uintptr_t)a[2];
        if (head) *head = g_robust_list;
        if (len) *len = 24;                     /* robust_list_head, x86_64 */
        return 0;
    }
    case LX_ioprio_set: return 0;
    case LX_ioprio_get: return 0;               /* IOPRIO_CLASS_NONE */
    case LX_syslog: return ilx_syslog((int)a[0], (char *)(uintptr_t)a[1], (int)a[2]);
    case LX_getcpu: {
        uint32_t *cpu = (uint32_t *)(uintptr_t)a[0];
        uint32_t *node = (uint32_t *)(uintptr_t)a[1];
        if (cpu) *cpu = 0;
        if (node) *node = 0;
        return 0;
    }
    case LX_reboot: {
        if ((unsigned)a[0] != 0xfee1deadU || ((int)a[1] != 672274793 &&
            (int)a[1] != 85072278 && (int)a[1] != 369367448 &&
            (int)a[1] != 537993216)) return -ILX_EINVAL;
        unsigned cmd = (unsigned)a[2];
        if (cmd == 0 || cmd == 0x89abcdefU) return 0; /* CAD_OFF / CAD_ON */
        if (cmd == 0x01234567U /* LINUX_REBOOT_CMD_RESTART */ ||
            cmd == 0xa1b2c3d4U /* LINUX_REBOOT_CMD_RESTART2 */) {
            /* Signal iLinux.app to clean up and respawn a fresh shell session,
               then kill every other guest ilinux process and exit with 199. */
            char marker[2048];
            if (ilx_fs_path("/tmp/.ilx_reboot", marker, sizeof marker) == 0) {
                int mfd = open(marker, O_CREAT | O_WRONLY | O_TRUNC, 0644);
                if (mfd >= 0) { (void)write(mfd, "1\n", 2); close(mfd); }
            }
            ilx_proc_kill_all_others();
            _exit(199);
        }
        if (cmd == 0xcdef0123U /* LINUX_REBOOT_CMD_HALT */ ||
            cmd == 0x4321fedcU /* LINUX_REBOOT_CMD_POWER_OFF */) {
            ilx_proc_kill_all_others();
            _exit(0);
        }
        return -ILX_EINVAL;
    }
    case LX_mknod:
    case LX_mknodat: {
        int mndirfd = (nr == LX_mknodat) ? (int)a[0] : -100;
        const char *mnp = (const char *)(uintptr_t)(nr == LX_mknodat ? a[1] : a[0]);
        uint32_t mnmode = (uint32_t)(nr == LX_mknodat ? a[2] : a[1]);
        char h[2048];
        int me = ilx_fs_path_at_ex(mndirfd, mnp, h, sizeof h, 0);
        if (me) return me;
        ilx_fs_case_create(h, sizeof h);
        switch (mnmode & 0170000) {
        case 0010000:                           /* FIFO */
            return mkfifo(h, mnmode & 07777) ? -(long)errno : 0;
        case 0100000: {                         /* regular file */
            int fd = open(h, O_CREAT | O_EXCL | O_WRONLY, mnmode & 07777);
            if (fd < 0) return -(long)errno;
            close(fd);
            return 0;
        }
        case 0140000:                           /* socket node */
            return mknod(h, (mode_t)mnmode, 0) ? -(long)errno : 0;
        default:
            /* Character/block nodes need real privilege, and Darwin's dev_t is
               not Linux's numbering; an unprivileged container answers EPERM. */
            return -ILX_EPERM;
        }
    }

    /* POSIX timers (src/posixtimer.c): threadless deadlines, signalled at the
       next trap exit; the waits below are capped to the nearest one. */
    case LX_timer_create:     return ilx_timer_create(a);
    case LX_timer_settime:    return ilx_timer_settime(a);
    case LX_timer_gettime:    return ilx_timer_gettime(a);
    case LX_timer_getoverrun: return ilx_timer_getoverrun(a);
    case LX_timer_delete:     return ilx_timer_delete(a);

    /* ---- signals ---------------------------------------------------------
       The guest's alt stack is its own (sig.c keeps it); Darwin's is used for
       our handlers only, never for the guest's, so the two cannot collide. */
    case LX_sigaltstack:   return ilx_sig_altstack(a, ILX_UC_SP(uc));
    case LX_kill:
        /* A traced process stopping itself with SIGSTOP (raise(SIGSTOP) after
           TRACEME) is the classic tracer handshake.  Darwin would stop the
           process in the kernel, where the ptrace channel cannot report it;
           make it a synthetic stop instead (ptrace.c). */
        if (ilx_ptrace_traced() && (int)a[1] == 19 /*SIGSTOP*/ &&
            (int)a[0] == (int)ilx_raw0(ILX_CLASS_UNIX | 20 /*getpid*/))
            return ilx_ptrace_stop(uc, 3 /*R_SIGNAL*/, 19, 0);
        return ilx_sig_kill(a, 0);
    case LX_tgkill: {
        if (g_trace) {
            tp("["); tdec(g_my_pid); tp("] tgkill("); tdec((long)a[0]); tp(",");
            tdec((long)a[1]); tp(","); tdec((long)a[2]); tp(")\n"); tflush();
        }
        if (ilx_ptrace_traced() && (int)a[2] == 19 /*SIGSTOP*/) {
            long me = ilx_raw0(ILX_CLASS_UNIX | 20);
            if ((int)a[0] == (int)me || (int)a[1] == (int)me)
                return ilx_ptrace_stop(uc, 3 /*R_SIGNAL*/, 19, 0);
        }
        /* A signal to one thread of this process is pthread_kill; anything else
           is a real kill. */
        int tid = (int)a[1];
        int d = ilx_sig_lx_to_darwin((int)a[2]);
        if (d && tid != (int)getpid() && ilx_thread_owns_tid(tid)) {
            ilx_sig_mark_thread_directed((int)a[2]);
            return ilx_thread_kill(tid, d);
        }
        return ilx_sig_kill(a, 1);
    }
    case LX_tkill: {   /* tkill(tid, sig): the same, with the process implied */
        int tid = (int)a[0];
        int d = ilx_sig_lx_to_darwin((int)a[1]);
        if (d && tid != (int)getpid() && ilx_thread_owns_tid(tid)) {
            ilx_sig_mark_thread_directed((int)a[1]);
            return ilx_thread_kill(tid, d);
        }
        uint64_t ka[3] = { (uint64_t)tid, (uint64_t)tid, a[1] };
        return ilx_sig_kill(ka, 1);
    }
    case LX_rt_sigpending: return ilx_sig_pending(a);
    case LX_rt_sigtimedwait: return ilx_sig_timedwait(a);
    case LX_rt_sigreturn:
        /* The guest handler `ret`ed into its restorer, whose `syscall` we
           rewrote into int3.  ilx_sig_return() has put the interrupted context
           back into the ucontext; the caller's per-trap flag tells ilx_trap
           not to overwrite it with the syscall's return value.  (A global
           flag here was reset by other threads' traps and corrupted
           concurrent Go signals.) */
        *ctx_rewritten = 1;
        return ilx_sig_return(uc) == 0 ? 0 : -ILX_EINVAL;

    case LX_getdents: {   /* pre-64-bit dirent: no d_type field */
        unsigned char tmp[8192];
        long got = ilx_fs_getdents64((int)a[0], tmp, sizeof tmp);
        if (got < 0) return got;
        unsigned char *out = (unsigned char *)(uintptr_t)a[1];
        size_t used = 0;
        for (long off = 0; off + 19 <= got; ) {
            uint64_t ino = *(uint64_t *)(tmp + off);
            uint16_t reclen = *(uint16_t *)(tmp + off + 16);
            const char *name = (const char *)(tmp + off + 19);
            if (!reclen || off + reclen > got) break;
            size_t nl = strnlen(name, reclen - 19);
            size_t need = (19 + nl + 1 + 7) & ~7UL;      /* header + name, aligned */
            unsigned char *e = out + used;
            *(uint64_t *)(e + 0) = ino;
            *(int64_t  *)(e + 8) = (int64_t)(used + need);
            *(uint16_t *)(e + 16) = (uint16_t)need;
            memcpy(e + 18, name, nl); e[18 + nl] = 0;
            memset(e + 19 + nl, 0, need - (19 + nl));
            used += need; off += reclen;
        }
        return (long)used;
    }

    /* ---- extended attributes ----------------------------------------------
       macOS's Darwin layer has no Linux-style xattr interface we can borrow
       cheaply, but returning ENOSYS makes glibc *and* ls -l treat it as an error
       (ls asks with llistxattr to decide whether to print '@').  A filesystem
       without xattrs answers "empty list" / ENODATA, which is what we do. */
    case LX_listxattr: case LX_llistxattr: case LX_flistxattr:
        return 0;                                   /* no attributes */
    case LX_getxattr: case LX_lgetxattr: case LX_fgetxattr: {
        /* (path|fd, name, value, size) */
        size_t idx = (nr == LX_fgetxattr) ? 1 : 1;
        (void)idx;
        return -61;                                 /* ENODATA */
    }
    case LX_setxattr: case LX_lsetxattr: case LX_fsetxattr:
    case LX_removexattr: case LX_lremovexattr: case LX_fremovexattr:
        return -45;                                 /* EOPNOTSUPP */

    case LX_chdir: {   /* fts/find walk a tree by chdir()ing into each directory */
        const char *p = SP(0);
        /* A synthetic /proc directory has no host counterpart to chdir into: the
           guest is left in a materialized (empty) tree and its own view of the
           directory is remembered instead, so that relative paths -- `top` reads
           ./stat, ./meminfo, ... after chdir("/proc") -- are joined back onto
           /proc and reach the synthesizer.  See ilx_fs_set_proc_cwd(). */
        if (p && p[0] == '/' && ilx_proc_match(p)) {
            long fd = ilx_proc_open(p, 0200000 /* O_DIRECTORY */, 0);
            if (fd >= 0) {
                int r = fchdir((int)fd);
                ilx_fs_set_proc_cwd(p);
                ilx_fs_set_proc_cwd_fd((int)fd);
                return r ? -(long)errno : 0;
            }
            if (fd != -2) return fd;
        }
        char h[2048];
        if (ilx_fs_path(p, h, sizeof h)) return -ILX_ENOENT;
        ilx_fs_set_proc_cwd(NULL);
        return chdir(h) ? -(long)errno : 0;
    }
    case LX_fchdir:    /* guest fds are host fds, so this maps straight onto libc */
        ilx_fs_set_proc_cwd(NULL);
        return fchdir((int)a[0]) ? -(long)errno : 0;

    case LX_arch_prctl:
        /* This is where Linux TLS is born.  The guest built its thread pointer
           and asks for it to become the %fs base; since the loader rewrote every
           %fs prefix to %gs, pointing the gs base at that same address makes all
           of the guest's TLS accesses work.  The trap handler swaps %gs back to
           the Darwin TCB around its own work (see ilx_trap). */
        if (a[0] == ARCH_SET_FS) {
            /* Record it, but do NOT switch %gs here: the rest of this handler
               still calls libc (dispatch, tracing, the signal delivery check),
               and with the guest's thread pointer installed those calls read
               Darwin's TCB out of guest memory -- a lock pointer of 0x10 and a
               fault inside OSSpinLockLock.  The trap epilogue installs it on
               the way back to the guest, which is soon enough (and is what a
               real kernel does). */
            ilx_guest_tp = a[1];
            ilx_thread_set_main_tp(a[1]);
            if (g_verbose) { ilx_rt_puts("[ilx] arch_prctl(SET_FS, "); ilx_rt_hex(a[1]); ilx_rt_puts(") recorded\n"); }
            return 0;
        }
        if (a[0] == ARCH_GET_FS) { if (a[1]) *(uint64_t *)(uintptr_t)a[1] = ilx_guest_tp; return 0; }
        if (a[0] == ARCH_SET_GS) return 0;              /* guest %gs is unused */
        if (a[0] == ARCH_GET_GS) { if (a[1]) *(uint64_t *)(uintptr_t)a[1] = 0; return 0; }
        return -ILX_EINVAL;

    case LX_set_tid_address:
        /* glibc hands us the word to clear when this thread exits; a
           pthread_join on the main thread waits for exactly that. */
        ilx_thread_set_clear_tid((int *)(uintptr_t)a[0]);
        return ilx_thread_tid_of_self();
    case LX_set_robust_list:  g_robust_list = a[0]; return 0;
    /* Real Darwin pids: the guest now forks, so "always 1" would confuse sh. */
    case LX_getpid:           return ilx_raw0(ILX_CLASS_UNIX | 20 /* getpid */);
    case LX_gettid:           return ilx_thread_tid_of_self();
    case LX_getppid:          return ilx_raw0(ILX_CLASS_UNIX | 39 /* getppid */);
    /* Job control: the guest's processes are real processes with real process
       groups, so these are the real calls -- a shell that puts a job in its own
       group and hands it the terminal only works if the groups actually move. */
    case LX_getpgrp:          return (long)getpgrp();
    case LX_getpgid:          { pid_t r = getpgid((pid_t)a[0]); return r < 0 ? -(long)errno : (long)r; }
    case LX_getsid:           { pid_t r = getsid((pid_t)a[0]); return r < 0 ? -(long)errno : (long)r; }
    case LX_setpgid:          { int r = setpgid((pid_t)a[0], (pid_t)a[1]); return r < 0 ? -(long)errno : 0; }
    case LX_setuid: {
        uint32_t u = (uint32_t)a[0];
        if (g_feuid != 0) {
            if (u != g_fuid && u != g_feuid && u != g_fsuid) return -ILX_EPERM;
            g_feuid = u;
            return 0;
        }
        g_fuid = g_feuid = g_fsuid = u;
        return 0;
    }
    case LX_setgid: {
        uint32_t g = (uint32_t)a[0];
        if (g_feuid != 0) {
            if (g != g_fgid && g != g_fegid && g != g_fsgid) return -ILX_EPERM;
            g_fegid = g;
            return 0;
        }
        g_fgid = g_fegid = g_fsgid = g;
        return 0;
    }
    case LX_setgroups: {                        /* apt's sandbox calls this first */
        uint32_t n = (uint32_t)a[0];
        const uint32_t *g = (const uint32_t *)(uintptr_t)a[1];
        if (n > 64) n = 64;
        for (uint32_t i = 0; i < n; i++) g_fgroups[i] = g ? g[i] : 0;
        g_fngroups = (int)n;
        return 0;
    }
    case LX_rseq:             return -ILX_ENOSYS;   /* glibc copes without it */

    case LX_sysinfo: return ilx_sysinfo((void *)(uintptr_t)a[0]);
    case LX_flock:   return ilx_fs_flock((int)a[0], (int)a[1]);

    /* ---- the rest of the uid/gid family --------------------------------
       The recorded values are what getuid() & co. report afterwards, so a
       program that drops privileges and then checks (apt's sandbox does) sees
       the drop it asked for.  setfsuid/setfsgid return the previous value
       without changing anything: "am I root?" is written as
       `r = setfsuid(0); setfsuid(r); if (r == 0) ...` and htop asks that way. */
    case LX_setfsuid: return (long)g_fuid;
    case LX_setfsgid: return (long)g_fgid;
    case LX_setresuid: {
        int32_t r = (int32_t)a[0], e = (int32_t)a[1], s = (int32_t)a[2];
        if (g_feuid != 0) {
            if (r != -1 && (uint32_t)r != g_fuid && (uint32_t)r != g_feuid && (uint32_t)r != g_fsuid) return -ILX_EPERM;
            if (e != -1 && (uint32_t)e != g_fuid && (uint32_t)e != g_feuid && (uint32_t)e != g_fsuid) return -ILX_EPERM;
            if (s != -1 && (uint32_t)s != g_fuid && (uint32_t)s != g_feuid && (uint32_t)s != g_fsuid) return -ILX_EPERM;
        }
        if (r != -1) g_fuid  = (uint32_t)r;
        if (e != -1) g_feuid = (uint32_t)e;
        if (s != -1) g_fsuid = (uint32_t)s;
        return 0;
    }
    case LX_setresgid: {
        int32_t r = (int32_t)a[0], e = (int32_t)a[1], s = (int32_t)a[2];
        if (g_feuid != 0) {
            if (r != -1 && (uint32_t)r != g_fgid && (uint32_t)r != g_fegid && (uint32_t)r != g_fsgid) return -ILX_EPERM;
            if (e != -1 && (uint32_t)e != g_fgid && (uint32_t)e != g_fegid && (uint32_t)e != g_fsgid) return -ILX_EPERM;
            if (s != -1 && (uint32_t)s != g_fgid && (uint32_t)s != g_fegid && (uint32_t)s != g_fsgid) return -ILX_EPERM;
        }
        if (r != -1) g_fgid  = (uint32_t)r;
        if (e != -1) g_fegid = (uint32_t)e;
        if (s != -1) g_fsgid = (uint32_t)s;
        return 0;
    }
    case LX_setreuid: {
        int32_t r = (int32_t)a[0], e = (int32_t)a[1];
        if (g_feuid != 0) {
            if (r != -1 && (uint32_t)r != g_fuid && (uint32_t)r != g_feuid) return -ILX_EPERM;
            if (e != -1 && (uint32_t)e != g_fuid && (uint32_t)e != g_feuid && (uint32_t)e != g_fsuid) return -ILX_EPERM;
        }
        if (r != -1) g_fuid  = (uint32_t)r;
        if (e != -1) g_feuid = (uint32_t)e;
        if (r != -1 || (e != -1 && (uint32_t)e != g_fuid)) g_fsuid = g_feuid;
        return 0;
    }
    case LX_setregid: {
        int32_t r = (int32_t)a[0], e = (int32_t)a[1];
        if (g_feuid != 0) {
            if (r != -1 && (uint32_t)r != g_fgid && (uint32_t)r != g_fegid) return -ILX_EPERM;
            if (e != -1 && (uint32_t)e != g_fgid && (uint32_t)e != g_fegid && (uint32_t)e != g_fsgid) return -ILX_EPERM;
        }
        if (r != -1) g_fgid  = (uint32_t)r;
        if (e != -1) g_fegid = (uint32_t)e;
        if (r != -1 || (e != -1 && (uint32_t)e != g_fgid)) g_fsgid = g_fegid;
        return 0;
    }
    case LX_getresuid:
        if (a[0]) *(uint32_t *)(uintptr_t)a[0] = g_fuid;
        if (a[1]) *(uint32_t *)(uintptr_t)a[1] = g_feuid;
        if (a[2]) *(uint32_t *)(uintptr_t)a[2] = g_fsuid;
        return 0;
    case LX_getresgid:
        if (a[0]) *(uint32_t *)(uintptr_t)a[0] = g_fgid;
        if (a[1]) *(uint32_t *)(uintptr_t)a[1] = g_fegid;
        if (a[2]) *(uint32_t *)(uintptr_t)a[2] = g_fsgid;
        return 0;

    /* ---- event loops (src/epoll.c) ---- */
    case LX_epoll_create:  return ilx_epoll_create(0);
    case LX_epoll_create1: return ilx_epoll_create((int)a[0]);
    case LX_epoll_ctl:     return ilx_epoll_ctl((int)a[0], (int)a[1], (int)a[2],
                                                (const void *)(uintptr_t)a[3]);
    case LX_epoll_wait:    return ilx_epoll_wait((int)a[0], (void *)(uintptr_t)a[1],
                                                 (int)a[2], (int)a[3], NULL);
    case LX_epoll_pwait:   return ilx_epoll_wait((int)a[0], (void *)(uintptr_t)a[1],
                                                 (int)a[2], (int)a[3], NULL);
    case LX_epoll_pwait2: {
        int timeout_ms = -1;
        const int64_t *ts = (const int64_t *)(uintptr_t)a[3];
        if (ts) {
            if (ts[0] < 0 || ts[1] < 0 || ts[1] >= 1000000000LL) return -ILX_EINVAL;
            int64_t ms = ts[0] * 1000 + (ts[1] + 999999) / 1000000;
            timeout_ms = ms > 2147483647LL ? 2147483647 : (int)ms;
        }
        return ilx_epoll_wait((int)a[0], (void *)(uintptr_t)a[1], (int)a[2], timeout_ms, NULL);
    }
    case LX_eventfd:       return ilx_eventfd_create((unsigned)a[0], 0);
    case LX_eventfd2:      return ilx_eventfd_create((unsigned)a[0], (int)a[1]);

    /* timerfd: a deadline in a table; poll/select cap their waits to it. */
    case LX_timerfd_create:  return ilx_timerfd_create((int)a[0], (int)a[1]);
    case LX_timerfd_settime: return ilx_timerfd_settime((int)a[0], (int)a[1],
                                    (const int64_t *)(uintptr_t)a[2],
                                    (int64_t *)(uintptr_t)a[3]);
    case LX_timerfd_gettime: return ilx_timerfd_gettime((int)a[0], (int64_t *)(uintptr_t)a[1]);

    /* signalfd: blocked signals the guest wants to read() as records */
    case LX_signalfd:  return ilx_signalfd((int)a[0], (const uint64_t *)(uintptr_t)a[1], 0);
    case LX_signalfd4: return ilx_signalfd((int)a[0], (const uint64_t *)(uintptr_t)a[1], (int)a[3]);

    /* ---- data movement and hints -----------------------------------------
       sendfile: what cp, tar and every file-serving program uses to avoid a
       bounce through user space.  Darwin has one, but with a different
       signature and a header/trailer structure we have no use for, so this is
       a straight read/write loop -- correct, and the kernel still does the
       copy in big chunks. */
    case LX_sendfile: {
        int out = (int)a[0], in = (int)a[1];
        int64_t *offp = (int64_t *)(uintptr_t)a[2];
        size_t left = (size_t)a[3];
        static char buf[256 * 1024];
        long total = 0;
        while (left > 0) {
            size_t want = left < sizeof buf ? left : sizeof buf;
            long n = offp ? ilx_raw4(ILX_CLASS_UNIX | 153 /* pread */, in,
                                     (long)(uintptr_t)buf, (long)want, *offp)
                          : ilx_raw3(ILX_CLASS_UNIX | ILX_SYS_read, in, (long)(uintptr_t)buf, (long)want);
            if (n < 0) return total ? total : n;
            if (n == 0) break;
            long w = ilx_raw3(ILX_CLASS_UNIX | ILX_SYS_write, out, (long)(uintptr_t)buf, n);
            if (w < 0) return total ? total : w;
            total += w;
            left -= (size_t)w;
            if (offp) *offp += w;
            if (w < n) break;
        }
        return total;
    }
    case LX_splice: {
        /* splice(fd_in, off_in, fd_out, off_out, len, flags) */
        int in = (int)a[0], out = (int)a[2];
        int64_t *off_in  = (int64_t *)(uintptr_t)a[1];
        int64_t *off_out = (int64_t *)(uintptr_t)a[3];
        size_t left = (size_t)a[4];
        size_t total = 0;
        static unsigned char spbuf[65536];
        while (left > 0) {
            size_t chunk = left > sizeof spbuf ? sizeof spbuf : left;
            ssize_t r = off_in ? pread(in, spbuf, chunk, (off_t)*off_in)
                               : read(in, spbuf, chunk);
            if (r < 0) return total ? (long)total : -(long)errno;
            if (r == 0) break;
            size_t off = 0;
            while (off < (size_t)r) {
                ssize_t w = off_out ? pwrite(out, spbuf + off, (size_t)r - off, (off_t)(*off_out))
                                    : write(out, spbuf + off, (size_t)r - off);
                if (w < 0) return total ? (long)total : -(long)errno;
                if (off_out) *off_out += w;
                off += (size_t)w;
            }
            if (off_in) *off_in += r;
            total += (size_t)r;
            left -= (size_t)r;
            if ((size_t)r < chunk) break;
        }
        return (long)total;
    }

    case LX_tee: {
        /* tee(fd_in, fd_out, len, flags) -- minimal pipe/fd duplication copy. */
        int in = (int)a[0], out = (int)a[1];
        size_t want = (size_t)a[2];
        if (want == 0) return 0;
        if (want > 65536) want = 65536;
        static unsigned char tbuf[65536];
        ssize_t r = read(in, tbuf, want);
        if (r <= 0) return r < 0 ? -(long)errno : 0;
        ssize_t w = write(out, tbuf, (size_t)r);
        return w < 0 ? -(long)errno : (long)w;
    }

    case LX_shmget: return ilx_shmget((int)a[0], (size_t)a[1], (int)a[2]);
    case LX_shmat:  return ilx_shmat((int)a[0], (const void *)(uintptr_t)a[1], (int)a[2]);
    case LX_shmdt:  return ilx_shmdt((const void *)(uintptr_t)a[0]);
    case LX_shmctl: return ilx_shmctl((int)a[0], (int)a[1], (void *)(uintptr_t)a[2]);

    case LX_fadvise64: case LX_readahead: return 0;   /* hints, not requirements */

    /* sigsuspend: install the mask and wait for a signal.  Darwin's sigsuspend
       does exactly that -- our handler runs (nested, so it is queued), the call
       returns EINTR, and the queued signal is delivered on the way back out to
       the guest, which is what Linux does too. */
    case LX_rt_sigsuspend: {
        if (a[1] != 8) return -ILX_EINVAL;
        uint64_t my_rsp = ILX_UC_SP(uc);
        uint64_t lxmask = *(const uint64_t *)(uintptr_t)a[0];
        uint64_t saved = ilx_sig_blocked_for(my_rsp);

        /* A signal that arrived earlier is already queued here, and Darwin's
           sigsuspend would have nothing left to wait for -- it would block
           forever (measured: the trace shows "arrived in trap -> queued" before
           the sigsuspend trap and then nothing).  Linux runs the handler in
           that case, so arrange for the pending ones to be delivered on the way
           out even though the caller's mask will be back in place by then. */
        if (ilx_sig_has_pending(lxmask)) {
            ilx_sig_force_pending(~lxmask);
            return -4;                   /* EINTR: the handler runs at trap exit */
        }
        ilx_sig_set_blocked_for(my_rsp, lxmask);
        sigset_t dw;
        sigemptyset(&dw);
        for (int i = 1; i <= 31; i++) {
            int d = ilx_sig_lx_to_darwin(i);
            if (d > 0 && (lxmask & (1ULL << (i - 1)))) sigaddset(&dw, d);
        }
        long r = ilx_raw3(ILX_CLASS_UNIX | 111 /* sigsuspend */, (long)(uintptr_t)&dw, 0, 0);
        ilx_sig_set_blocked_for(my_rsp, saved);
        /* Forced are the ones the *temporary* mask left unblocked -- that is
           what Linux would have delivered while sigsuspend was running.  Using
           the saved mask here (as the first version did) forces everything
           *except* the signal we are waiting for. */
        ilx_sig_force_pending(~lxmask);
        (void)r;
        return -4;                       /* EINTR, always: a signal ended the wait */
    }

    case LX_prlimit64: {
        /* prlimit64(pid, resource, new_limit, old_limit) */
        struct { uint64_t cur, max; } *old = (void *)(uintptr_t)a[3];
        if (old) {
            int res = (int)a[1];
            if (res == LX_RLIMIT_STACK) { old->cur = old->max = 8u << 20; }
            else if (res == LX_RLIMIT_NOFILE) {
                struct rlimit rl;
                if (getrlimit(RLIMIT_NOFILE, &rl) == 0 && rl.rlim_cur > 0 && rl.rlim_cur < 1048576) {
                    old->cur = rl.rlim_cur;
                    old->max = (rl.rlim_max == RLIM_INFINITY || rl.rlim_max > 1048576) ? 1048576 : rl.rlim_max;
                } else {
                    old->cur = 1024; old->max = 4096;
                }
            }
            else { old->cur = old->max = ~0ULL; }
        }
        return 0;
    }

    /* rt_sigaction(signum, act, oldact, sigsetsize) -- the size is arg 4, not
       arg 3.  Checking the wrong one made every probe fail with EINVAL, which
       left the guest with a NULL handler it later called through (crash at
       rip=0x4a9367, addr=0xd78). */
    case LX_rt_sigaction:   return ilx_sig_sigaction(a, ILX_UC_SP(uc));
    case LX_rt_sigprocmask: return ilx_sig_procmask(a, ILX_UC_SP(uc));

    /* ---- sockets (src/net.c) ---- */
    case LX_socket:     return ilx_net_socket((int)a[0], (int)a[1], (int)a[2]);
    case LX_socketpair: return ilx_net_socketpair((int)a[0], (int)a[1], (int)a[2], (int *)(uintptr_t)a[3]);
    case LX_bind:       return ilx_net_bind((int)a[0], (const void *)(uintptr_t)a[1], (int)a[2]);
    case LX_listen:     return ilx_net_listen((int)a[0], (int)a[1]);
    case LX_connect:    return ilx_net_connect((int)a[0], (const void *)(uintptr_t)a[1], (int)a[2]);
    case LX_accept:     return ilx_net_accept((int)a[0], (void *)(uintptr_t)a[1], (int *)(uintptr_t)a[2], 0);
    case LX_accept4:    return ilx_net_accept((int)a[0], (void *)(uintptr_t)a[1], (int *)(uintptr_t)a[2], (int)a[3]);
    case LX_getsockname:return ilx_net_getname((int)a[0], (void *)(uintptr_t)a[1], (int *)(uintptr_t)a[2], 0);
    case LX_getpeername:return ilx_net_getname((int)a[0], (void *)(uintptr_t)a[1], (int *)(uintptr_t)a[2], 1);
    case LX_shutdown:   return ilx_net_shutdown((int)a[0], (int)a[1]);
    case LX_setsockopt: return ilx_net_setsockopt((int)a[0], (int)a[1], (int)a[2],
                                                  (const void *)(uintptr_t)a[3], (unsigned)a[4]);
    case LX_getsockopt: return ilx_net_getsockopt((int)a[0], (int)a[1], (int)a[2],
                                                  (void *)(uintptr_t)a[3], (unsigned *)(uintptr_t)a[4]);
    case LX_sendto:     return ilx_net_sendto((int)a[0], (const void *)(uintptr_t)a[1], (size_t)a[2],
                                              (int)a[3], (const void *)(uintptr_t)a[4], (int)a[5]);
    case LX_recvfrom:   return ilx_net_recvfrom((int)a[0], (void *)(uintptr_t)a[1], (size_t)a[2],
                                                (int)a[3], (void *)(uintptr_t)a[4], (int *)(uintptr_t)a[5]);
    case LX_sendmsg:    return ilx_net_sendmsg((int)a[0], (const void *)(uintptr_t)a[1], (int)a[2]);
    case LX_recvmsg:    return ilx_net_recvmsg((int)a[0], (void *)(uintptr_t)a[1], (int)a[2]);
    case LX_sendmmsg:   return ilx_net_sendmmsg((int)a[0], (void *)(uintptr_t)a[1], (unsigned)a[2], (int)a[3]);
    case LX_recvmmsg:   return ilx_net_recvmmsg((int)a[0], (void *)(uintptr_t)a[1], (unsigned)a[2],
                                                (int)a[3], (const int64_t *)(uintptr_t)a[4]);

    /* ---- waiting for I/O (src/event.c) ---- */
    case LX_poll:
        if (g_trace) {
            tp("[ilx] poll entry nfds="); tdec((long)a[1]);
            tp(" timeout="); tdec((long)(int)a[2]);
            tp(" fd="); tdec(a[0] ? (long)(int)*(const int *)(uintptr_t)a[0] : -1);
            tp("\n"); tflush();
        }
        return ilx_event_poll((void *)(uintptr_t)a[0], (unsigned long)a[1], (int)a[2]);
    case LX_select:    return ilx_event_select((int)a[0], (uint64_t *)(uintptr_t)a[1],
                                               (uint64_t *)(uintptr_t)a[2],
                                               (uint64_t *)(uintptr_t)a[3],
                                               (int64_t *)(uintptr_t)a[4]);
    case LX_pselect6:  return ilx_event_pselect6((int)a[0], (uint64_t *)(uintptr_t)a[1],
                                                 (uint64_t *)(uintptr_t)a[2],
                                                 (uint64_t *)(uintptr_t)a[3],
                                                 (const int64_t *)(uintptr_t)a[4],
                                                 (const uint64_t *)(uintptr_t)a[5]);
    case LX_ppoll:     return ilx_event_ppoll((void *)(uintptr_t)a[0], (unsigned long)a[1],
                                              (const int64_t *)(uintptr_t)a[2],
                                              (const uint64_t *)(uintptr_t)a[3]);

    case LX_ioctl: {
        /* Terminals: isatty() is ioctl(TCGETS), so without the translation below
           every program believes its stdin is not a terminal -- which is why a
           shell never enabled line editing or job control.  Anything we do not
           translate stays ENOTTY, as it was. */
        /* Linux's ioctl(2) takes an *unsigned int* request: the upper 32 bits
           of the register are ignored. Callers that pass a constant >INT_MAX
           through a signed 32-bit path (e.g. Python's fcntl.ioctl) arrive
           sign-extended (0xffffffff80045430); truncate like Linux does. */
        uint64_t req = a[1] & 0xffffffffULL;
#ifdef ILX_MOD_AUDIO
        if (ilx_audio_is((int)a[0])) return ilx_audio_ioctl((int)a[0], req, a[2]);
#endif
        long r = ilx_tty_ioctl((int)a[0], req, a[2]);
        if (r == -38 /*ENOSYS*/) r = ilx_net_ioctl((int)a[0], req, a[2]);
        return r == -38 /*ENOSYS*/ ? -25 /*ENOTTY*/ : r;
    }

    case LX_fcntl:
        /* F_DUPFD/F_GETFD/F_SETFD have the same numbers on Darwin; F_GETFL and
           F_SETFL do too, but the *flags they carry* do not: Linux's
           O_NONBLOCK is 0x800 and Darwin's is 0x4, O_APPEND is 0x400 against
           0x8, and the async/sync bits differ as well.  Passing them through
           made every guest attempt to go non-blocking a no-op -- and since the
           kernel ignored the unknown bit, the descriptor stayed blocking.  That
           is what made apt's http method sit fifteen seconds inside connect()
           (the timestamped trace says 15004 ms to return from a call that
           should have said EINPROGRESS at once). */
        switch ((int)a[1]) {
        case 0: {                            /* F_DUPFD */
            long nfd = ilx_raw3(ILX_CLASS_UNIX | 92 /* fcntl */, (long)a[0], 0, (long)a[2]);
            if (nfd >= 0) {
                if (ilx_full_is((int)a[0])) ilx_full_register((int)nfd);
                ilx_net_dup((int)a[0], (int)nfd);
                pidfd_dup((int)a[0], (int)nfd);
            }
            return nfd;
        }
        case 1: case 2:
            return ilx_raw3(ILX_CLASS_UNIX | 92 /* fcntl */, (long)a[0], (long)a[1], (long)a[2]);
        case 3: {                            /* F_GETFL */
            long r = ilx_raw3(ILX_CLASS_UNIX | 92, (long)a[0], 3, 0);
            if (r < 0) return r;
            int lx = (int)r & 3;             /* access mode matches */
            if (r & O_APPEND)   lx |= 0x400;      /* LX_O_APPEND */
            if (r & O_NONBLOCK) lx |= 0x800;      /* LX_O_NONBLOCK */
            if (r & O_ASYNC)    lx |= 0x2000;     /* LX_O_ASYNC */
            if (r & O_DSYNC)    lx |= 0x1000;     /* LX_O_DSYNC */
            if (r & O_SYNC)     lx |= 0x101000;   /* LX_O_SYNC */
            return lx;
        }
        case 4: {                            /* F_SETFL */
            int lx = (int)a[2];
            int dw = lx & 3;
            if (lx & 0x400)  dw |= O_APPEND;
            if (lx & 0x800)  dw |= O_NONBLOCK;
            if (lx & 0x2000) dw |= O_ASYNC;
            if (lx & 0x1000) dw |= O_DSYNC;
            if ((lx & 0x101000) == 0x101000) dw |= O_SYNC;
            return ilx_raw3(ILX_CLASS_UNIX | 92, (long)a[0], 4, dw);
        }
        case 1030: {                         /* F_DUPFD_CLOEXEC */
            long nfd = ilx_raw3(ILX_CLASS_UNIX | 92, (long)a[0], 0, (long)a[2]);
            if (nfd >= 0) {
                ilx_raw3(ILX_CLASS_UNIX | 92, nfd, 2 /* F_SETFD */, 1 /* FD_CLOEXEC */);
                if (ilx_full_is((int)a[0])) ilx_full_register((int)nfd);
                ilx_net_dup((int)a[0], (int)nfd);
                pidfd_dup((int)a[0], (int)nfd);
            }
            return nfd;
        }
        case 1031:                           /* F_SETPIPE_SZ */
            return (long)(a[2] ? a[2] : 65536);
        case 1032:                           /* F_GETPIPE_SZ */
            return 65536;
        case 1033: {                         /* F_ADD_SEALS */
            int fd = (int)a[0];
            unsigned int add = (unsigned int)a[2];
            for (int i = 0; i < ILX_MAX_MEMFD_SEALS; i++) {
                if (g_memfd_seals[i].fd == fd) {
                    if (g_memfd_seals[i].seals & 1U /* F_SEAL_SEAL */) return -ILX_EPERM;
                    g_memfd_seals[i].seals |= add;
                    return 0;
                }
            }
            return -ILX_EINVAL;
        }
        case 1034: {                         /* F_GET_SEALS */
            int fd = (int)a[0];
            for (int i = 0; i < ILX_MAX_MEMFD_SEALS; i++)
                if (g_memfd_seals[i].fd == fd) return (long)g_memfd_seals[i].seals;
            return -ILX_EINVAL;
        }
        case 5: case 6: case 7:              /* F_GETLK / F_SETLK / F_SETLKW */
            /* Darwin numbers these differently and `struct flock` is a
               different shape; see ilx_fs_fcntl_lock. */
            return ilx_fs_fcntl_lock((int)a[0], (int)a[1], a[2]);
        default:
            return -ILX_EINVAL;
        }

    case LX_lseek:
        if (a[1] == 0 && a[2] == 0) ilx_fs_rewind_dir((int)a[0]);
        return ilx_raw3(ILX_CLASS_UNIX | 199 /* lseek */, (long)a[0], (long)a[1], (long)a[2]);

    /* ---- files, through the guest root ---- */
    case LX_openat2: {   /* openat2(dirfd, path, struct open_how *, size) */
        /*
         * struct open_how { __u64 flags; __u64 mode; __u64 resolve; }.  With no
         * resolve constraints it is openat(); with any, we do not implement the
         * resolution restrictions and say ENOSYS, which is the documented way
         * for a caller to fall back (sshd, python and xz all probe it).
         */
        const uint64_t *how = (const uint64_t *)(uintptr_t)a[2];
        if (!how || a[3] < 0x18) return -ILX_EINVAL;
        if (how[2]) return -ILX_ENOSYS;
        return ilx_fs_open_at((int)a[0], (const char *)(uintptr_t)a[1], (int)how[0], (int)how[1]);
    }

    case LX_open:   return ilx_fs_open((const char *)(uintptr_t)a[0], (int)a[1], (int)a[2]);
    case LX_openat:
        /* AT_FDCWD (-100) only for now; dirfd-relative paths need a fd table */
        return ilx_fs_open_at((int)a[0], (const char *)(uintptr_t)a[1], (int)a[2], (int)a[3]);

    case LX_stat:   return ilx_fs_stat((const char *)(uintptr_t)a[0], (void *)(uintptr_t)a[1], 0, 0);
    case LX_lstat:  return ilx_fs_stat((const char *)(uintptr_t)a[0], (void *)(uintptr_t)a[1], 1, 0);
    case LX_fstat:  return ilx_fs_stat(NULL, (void *)(uintptr_t)a[1], 2, (int)a[0]);
    case LX_newfstatat:
        if (a[3] & 0x1000 /* AT_EMPTY_PATH */) return ilx_fs_stat(NULL, (void *)(uintptr_t)a[2], 2, (int)a[0]);
        return ilx_fs_stat_at((int)a[0], (const char *)(uintptr_t)a[1], (void *)(uintptr_t)a[2],
                              (a[3] & 0x100 /* AT_SYMLINK_NOFOLLOW */) ? 1 : 0);

    case LX_readlink: return ilx_fs_readlink((const char *)(uintptr_t)a[0], (void *)(uintptr_t)a[1], (size_t)a[2]);
    case LX_access:   return ilx_fs_access((const char *)(uintptr_t)a[0], (int)a[1]);

    case LX_statfs: {
        /* Linux struct statfs is 120 bytes of 8-byte fields; Darwin's statfs is
           a different animal (32-bit sizes first, char arrays for the names), so
           this translates the real numbers field by field. */
        struct statfs ds;
        char host[2048];
        int e = ilx_fs_path(SP(0), host, sizeof host);
        if (e) return e;
        const char *g = SP(0);
        if (statfs(host, &ds) != 0) {
            if (g && (strncmp(g, "/proc", 5) == 0 || strncmp(g, "/sys", 4) == 0)) {
                const char *rt = ilx_fs_root();
                if (statfs((rt && rt[0]) ? rt : "/", &ds) != 0) return -(long)errno;
            } else {
                return -(long)errno;
            }
        }
        /* /proc must *say* it is procfs, /sys must say sysfs, /tmp tmpfs. */
        int64_t magic = LX_EXT4_MAGIC;
        if (g && strncmp(g, "/proc", 5) == 0) magic = LX_PROC_SUPER_MAGIC;
        else if (g && strncmp(g, "/sys", 4) == 0) magic = 0x62656572 /* SYSFS_MAGIC */;
        else if (g && strcmp(g, "/dev") == 0) magic = 0x0000;   /* devfs */
        else if (g && strncmp(g, "/tmp", 4) == 0) magic = LX_TMPFS_MAGIC;
        ilx_statfs_to_lx_typed(&ds, (int64_t *)(uintptr_t)a[1], magic);
        return 0;
    }

    case LX_getcwd: {
        /* The kernel's answer is a *host* path, and the guest must not see one:
           git resolved its repository to /Users/tom/Documents/ilinux/root/tmp and
           then failed to stat /Users.  Strip the root the same way getcwd's
           sibling /proc/self/cwd does. */
        const char *pcwd = ilx_fs_proc_cwd();
        if (pcwd) {                       /* standing in a synthetic /proc dir */
            size_t n = strlen(pcwd) + 1;
            if (n > (size_t)a[1]) return -34 /* ERANGE */;
            memcpy((void *)(uintptr_t)a[0], pcwd, n);
            return (long)n;
        }
        char buf[2048];
        if (getcwd(buf, sizeof buf)) {
            char guest[2048];
            ilx_fs_guest_path(buf, guest, sizeof guest);
            size_t n = strlen(guest) + 1;
            if (n > a[1]) return -34 /*ERANGE*/;
            memcpy((void *)(uintptr_t)a[0], guest, n);
            return (long)n;
        }
        return -(long)errno;
    }

    /* Root, in the way a container is root: the answer is the identity the guest
       is told it has, and the kernel enforces the Mac's own for everything it
       actually happens to touch.  It is also what makes apt and dpkg willing to
       run. */
    case LX_getuid:  return (long)g_fuid;
    case LX_geteuid: return (long)g_feuid;
    case LX_getgid:  return (long)g_fgid;
    case LX_getegid: return (long)g_fegid;

    case LX_madvise:
        return sys_madvise(a[0], a[1], (int)a[2]);

    case LX_sched_getaffinity: {
        /* One count for everything that asks: cpuinfo, /proc/status and this.
           It used to say 2 while /proc/cpuinfo printed 8 and the status mask
           said 1, so nproc and lscpu disagreed with both. */
        int nc = ilx_cpu_count();
        if (a[1] < 8) return -ILX_EINVAL;
        *(uint64_t *)(uintptr_t)a[2] = nc >= 64 ? ~0ULL : ((1ULL << nc) - 1);
        return 8;
    }

    case LX_futex: {
        /*
         * FUTEX_WAIT / WAIT_BITSET block (thread.c), WAKE / WAKE_BITSET wake.
         *
         * Two details are load-bearing.  The bitset argument (arg 6) only
         * exists for the BITSET forms; for plain WAIT/WAKE the register holds
         * whatever the caller left there, and using it as a filter made a
         * wake invisible to the waiter.  And FUTEX_CLOCK_REALTIME (0x100)
         * says whether the absolute deadline is REALTIME or MONOTONIC --
         * glibc's pthread_cond_timedwait uses REALTIME.
         */
        uint32_t *uaddr = (uint32_t *)(uintptr_t)a[0];
        int rawop = (int)a[1];
        int op = rawop & 0x7f;
        uint32_t bitset = (op == 9 /*WAIT_BITSET*/ || op == 10 /*WAKE_BITSET*/)
                          ? (uint32_t)a[5] : 0xffffffffU;
        int realtime = (rawop & 0x100) != 0;

        if (op == 0 /*WAIT*/ || op == 9 /*WAIT_BITSET*/) {
            if (!uaddr) return -ILX_EFAULT;
            const int64_t *abs = NULL;
            int64_t tmp[2];
            if (op == 9 && a[3]) {
                abs = (const int64_t *)(uintptr_t)a[3];   /* absolute deadline */
            } else if (op == 0 && a[3]) {
                /* FUTEX_WAIT takes a *relative* timeout; make it absolute on
                   the monotonic clock, which is what ilx_futex_wait expects. */
                const int64_t *rel = (const int64_t *)(uintptr_t)a[3];
                int64_t ms, mns;
                ilx_clock_monotonic(&ms, &mns);
                int64_t ns = mns + rel[1];
                tmp[0] = ms + rel[0] + ns / 1000000000LL;
                tmp[1] = ns % 1000000000LL;
                abs = tmp;
                realtime = 0;
            }
            return ilx_futex_wait(uaddr, (uint32_t)a[2], abs, bitset, realtime);
        }
        if (op == 1 /*WAKE*/ || op == 10 /*WAKE_BITSET*/)
            return ilx_futex_wake(uaddr, (int)a[2], bitset);
        if (op == 3 /*REQUEUE*/ || op == 4 /*CMP_REQUEUE*/)
            return ilx_futex_requeue(uaddr, (int)a[2], (uint32_t *)(uintptr_t)a[4],
                                     (int)a[3], op == 4, (uint32_t)a[5]);
        if (op == 5 /*WAKE_OP*/)
            return ilx_futex_wake_op(uaddr, (int)a[2], (uint32_t *)(uintptr_t)a[4],
                                     (int)a[3], (uint32_t)a[5]);
        if (op == 2 /*FD*/) return 0;
        /* Priority-inheritance futex ops (6=LOCK_PI, 7=UNLOCK_PI, 8=TRYLOCK_PI,
           11=WAIT_REQUEUE_PI, 12=CMP_REQUEUE_PI, 13=LOCK_PI2): musl/glibc
           pthread_mutexattr_setprotocol(PTHREAD_PRIO_INHERIT) probes FUTEX_LOCK_PI
           and expects ENOTSUP (Linux 95, Darwin 45) rather than ENOSYS (38), which
           PulseAudio (Blender/mpv) asserts on! */
        if (op == 6 || op == 7 || op == 8 || op == 11 || op == 12 || op == 13)
            return -45 /* ENOTSUP -> Linux -95 */;
        return -ILX_ENOSYS;
    }

    case LX_exit:
        /* Linux: exit(2) ends the calling thread.  In the main thread -- or in a
           program that never made one -- that is the process, so the
           single-threaded behaviour is unchanged. */
        if (!ilx_thread_is_main()) return ILX_EXIT_THREAD;
        g_exit_status = (int)a[0];
        g_exiting = 1;
        return 0;

    case LX_exit_group:
        g_exit_status = (int)a[0];
        g_exiting = 1;
        return 0;

    case LX_rt_sigqueueinfo: {
        uint64_t ka[3] = { a[0], a[1], 0 };
        return ilx_sig_kill(ka, 0);
    }
    case LX_rt_tgsigqueueinfo: {
        uint64_t ka[3] = { a[0], a[1], a[2] };
        return ilx_sig_kill(ka, 1);
    }

    case LX_pidfd_open:
        return pidfd_create_for_pid((pid_t)a[0], (unsigned int)a[1]);

    case LX_pidfd_send_signal: {
        if (a[3] != 0) return -ILX_EINVAL;
        pid_t pid = pidfd_lookup((int)a[0]);
        if (pid <= 0) return -ILX_EBADF;
        uint64_t ka[3] = { (uint64_t)pid, a[1], 0 };
        return ilx_sig_kill(ka, 0);
    }

    case LX_sched_setattr:
        if (!a[1] || a[2] != 0) return -ILX_EINVAL;
        return 0;

    case LX_sched_getattr: {
        if (!a[1] || a[2] < 48 || a[3] != 0) return -ILX_EINVAL;
        size_t sz = (size_t)a[2];
        if (sz > 128) sz = 128;
        memset((void *)(uintptr_t)a[1], 0, sz);
        *(uint32_t *)(uintptr_t)a[1] = (uint32_t)(sz < 56 ? sz : 56);
        return 0;
    }

    case LX_cachestat: {
        if (a[3] != 0) return -ILX_EINVAL;
        if (!a[1] || !a[2]) return -ILX_EFAULT;
        struct stat st;
        if (fstat((int)a[0], &st) != 0) return -(long)errno;
        memset((void *)(uintptr_t)a[2], 0, 40);
        return 0;
    }

    case LX_ilx_hostcall: {
        /* Returns the direct userland hostcall trampoline function pointer. */
        uint64_t fn = ilx_hostcall_trampoline_addr();
        return fn ? (long)fn : -ILX_ENOSYS;
    }

    case LX_membarrier: {
        /* Implement membarrier(2) so multi-threaded musl libc dlopen() does not
           fall back to __synccall() (SIGSYNCCALL=34 broadcast), which would
           deadlock worker threads on Darwin where RT signals have no host signal. */
        int cmd = (int)a[0];
        unsigned int flags = (unsigned int)a[1];
        if (flags != 0) return -ILX_EINVAL;
        if (cmd == 0 /* MEMBARRIER_CMD_QUERY */)
            return (1 | 2 | 4 | 8 | 16);
        if (cmd == 1 || cmd == 2 || cmd == 4 || cmd == 8 || cmd == 16) {
            __sync_synchronize();
            return 0;
        }
        return -ILX_EINVAL;
    }

    /* Filesystem handle probes (systemd/udev/GLib/Debian 13 glibc 2.41): */
    case LX_name_to_handle_at:
        return -45 /* EOPNOTSUPP -> Linux -95 */;

    /* Optional Linux-only kernel feature probes: return ENOSYS cleanly
       without polluting stderr (Node.js/libuv, strace, glibc 2.41+, Debian 13,
       Rust, Go all probe these and have standard fallbacks). */
    case LX_remap_file_pages:
    case LX_mbind:
    case LX_get_mempolicy:
    case LX_set_mempolicy:
    case LX_migrate_pages:
    case LX_move_pages:
    case LX_fanotify_init:
    case LX_fanotify_mark:
    case LX_open_by_handle_at:
    case LX_clock_adjtime:
    case LX_setns:
    case LX_process_vm_readv:
    case LX_process_vm_writev:
    case LX_seccomp:
    case LX_bpf:
    case LX_pkey_alloc:
    case LX_pkey_free:
    case LX_io_uring_setup:
    case LX_io_uring_enter:
    case LX_io_uring_register:
    case LX_open_tree:
    case LX_move_mount:
    case LX_fsopen:
    case LX_fsconfig:
    case LX_fsmount:
    case LX_fspick:
    case LX_pidfd_getfd:
    case LX_process_madvise:
    case LX_mount_setattr:
    case LX_quotactl_fd:
    case LX_landlock_create_ruleset:
    case LX_landlock_add_rule:
    case LX_landlock_restrict_self:
    case LX_memfd_secret:
    case LX_process_mrelease:
    case LX_futex_waitv:
    case LX_set_mempolicy_home_node:
    case LX_map_shadow_stack:
    case LX_futex_wake:
    case LX_futex_wait:
    case LX_futex_requeue:
    case LX_statmount:
    case LX_listmount:
    case LX_lsm_get_self_attr:
    case LX_lsm_set_self_attr:
    case LX_lsm_list_modules:
    case LX_mseal:
        return -ILX_ENOSYS;

    default:
        ilx_rt_puts("[ilx] unimplemented Linux syscall ");
        ilx_rt_dec((long)nr);
        ilx_rt_puts(" at rip="); ilx_rt_hex(rip);
        ilx_rt_puts(g_strict ? "\n" : " -> ENOSYS\n");
        if (g_strict) { g_exit_status = 127; g_exiting = 1; }
        return -ILX_ENOSYS;
    }
}

/* --------------------------------------------------------------- trap */

#ifdef __aarch64__
static void ilx_trap(int sig, siginfo_t *si, void *vctx)
{
    (void)sig; (void)si;
    ucontext_t *uc = (ucontext_t *)vctx;
    arm_thread_state64_t *r = &uc->uc_mcontext->__ss;
    uint64_t guest_rsp = r->__sp;
    uint64_t pc = r->__pc;
    uint64_t resume = pc + 4;

    ilx_thread *self = ilx_thread_current(guest_rsp);
    uint32_t insn = *(uint32_t *)(uintptr_t)pc;

    /* Patched `msr tpidr_el0, xRt` -> `brk #(0x40 + Rt)`: set guest TLS in
       tpidrro_el0 without touching Darwin libc or swapping TCBs. */
    if ((insn & 0xfffffc1fu) == 0xd4200800u) {
        unsigned rt = (insn >> 5) & 0x1fu;
        uint64_t val = 0;
        if (rt < 29) val = r->__x[rt];
        else if (rt == 29) val = r->__fp;
        else if (rt == 30) val = r->__lr;
        if (val) {
            ilx_gs_base_set(val);
            if (self) {
                ilx_thread_set_tp(self, val);
                if (self == ilx_thread_main()) ilx_guest_tp = val;
            } else {
                ilx_guest_tp = val;
            }
        }
        r->__pc = resume;
        return;
    }

    /* Fast path for pure raw / cached syscalls (skip both tpidrro_el0 swaps). */
    if (!g_trace && !ilx_ptrace_traced() && insn == 0xd4200220u) {
        uint64_t nr = r->__x[8];
        long fast_ret = 0;
        int handled = 1;
        switch (nr) {
        case LX_getpid:  fast_ret = g_my_pid ? g_my_pid : ilx_raw0(ILX_CLASS_UNIX | 20); break;
        case LX_gettid:  fast_ret = self ? (long)ilx_thread_get_tid(self) : g_my_pid; break;
        case LX_getuid:  fast_ret = (long)g_fuid;  break;
        case LX_geteuid: fast_ret = (long)g_feuid; break;
        case LX_getgid:  fast_ret = (long)g_fgid;  break;
        case LX_getegid: fast_ret = (long)g_fegid; break;
        case LX_lseek:
            if (r->__x[1] == 0 && r->__x[2] == 0 && ilx_fs_is_dir_cached((int)r->__x[0])) {
                handled = 0; break;
            }
            fast_ret = ilx_raw3(ILX_CLASS_UNIX | 199, (long)r->__x[0], (long)r->__x[1], (long)r->__x[2]);
            break;
        case LX_pread64:
            if (self) ilx_thread_set_in_trap(self, 1); else ilx_runtime_enter();
            fast_ret = ilx_raw4(ILX_CLASS_UNIX | 153, (long)r->__x[0], (long)r->__x[1], (long)r->__x[2], (long)r->__x[3]);
            if (self) ilx_thread_set_in_trap(self, 0); else ilx_runtime_leave();
            break;
        case LX_pwrite64:
            if (self) ilx_thread_set_in_trap(self, 1); else ilx_runtime_enter();
            fast_ret = ilx_raw4(ILX_CLASS_UNIX | 154, (long)r->__x[0], (long)r->__x[1], (long)r->__x[2], (long)r->__x[3]);
            if (self) ilx_thread_set_in_trap(self, 0); else ilx_runtime_leave();
            break;
        case LX_readv:
            if (self) ilx_thread_set_in_trap(self, 1); else ilx_runtime_enter();
            fast_ret = ilx_raw3(ILX_CLASS_UNIX | 120, (long)r->__x[0], (long)r->__x[1], (long)r->__x[2]);
            if (self) ilx_thread_set_in_trap(self, 0); else ilx_runtime_leave();
            break;
        case LX_writev: {
#ifdef ILX_MOD_AUDIO
            if (ilx_audio_is((int)r->__x[0])) { handled = 0; break; }
#endif
            if (self) ilx_thread_set_in_trap(self, 1); else ilx_runtime_enter();
            fast_ret = ilx_raw3(ILX_CLASS_UNIX | 121, (long)r->__x[0], (long)r->__x[1], (long)r->__x[2]);
            if (self) ilx_thread_set_in_trap(self, 0); else ilx_runtime_leave();
            break;
        }
        case LX_read: {
            int fd = (int)r->__x[0];
            if (ilx_eventfd_is(fd) || ilx_timerfd_is(fd) || ilx_signalfd_is(fd) || ilx_inotify_is(fd)) {
                handled = 0;
            } else {
                if (self) ilx_thread_set_in_trap(self, 1); else ilx_runtime_enter();
                fast_ret = ilx_raw3(ILX_CLASS_UNIX | ILX_SYS_read, fd, (long)r->__x[1], (long)r->__x[2]);
                if (fast_ret == -14 /*EFAULT*/) handled = 0;  /* dispatch does Linux's short copy */
                if (self) ilx_thread_set_in_trap(self, 0); else ilx_runtime_leave();
            }
            break;
        }
        case LX_write: {
            int fd = (int)r->__x[0];
            if (ilx_eventfd_is(fd) || ilx_full_is(fd) || ilx_net_nl_is(fd)
#ifdef ILX_MOD_AUDIO
                || ilx_audio_is(fd)
#endif
            ) {
                handled = 0;
            } else {
                if (self) ilx_thread_set_in_trap(self, 1); else ilx_runtime_enter();
                fast_ret = ilx_raw3(ILX_CLASS_UNIX | ILX_SYS_write, fd, (long)r->__x[1], (long)r->__x[2]);
                if (self) ilx_thread_set_in_trap(self, 0); else ilx_runtime_leave();
            }
            break;
        }
        default:
            handled = 0;
            break;
        }
        if (handled) {
            if (fast_ret < 0 && fast_ret > -4096) {
                int lx = ilx_errno_dw_to_lx((int)-fast_ret);
                if (lx != (int)-fast_ret) fast_ret = -(long)lx;
            }
            r->__x[0] = (uint64_t)fast_ret;
            r->__pc   = resume;
            if (ilx_posix_timer_has_active() || ilx_sig_pending_ready()) {
                if (ilx_guest_tp) ilx_gs_base_set(ilx_thread_get_host_tcb(self));
                if (self) ilx_thread_set_in_trap(self, 1); else ilx_runtime_enter();
                ilx_posix_timer_reap();
                ilx_sig_deliver_ready(uc);
                ilx_sig_apply_tty_ucontext_mask(uc);
                uint64_t back = ilx_thread_get_guest_tp(self);
                if (!back) back = ilx_guest_tp;
                if (back) ilx_gs_base_set(back);
                if (self) ilx_thread_set_in_trap(self, 0); else ilx_runtime_leave();
            }
            return;
        }
    }

    if (ilx_guest_tp) ilx_gs_base_set(ilx_thread_get_host_tcb(self));
    if (self) ilx_thread_set_in_trap(self, 1); else ilx_runtime_enter();
    ilx_trap_nr = (long)r->__x[8];
    ilx_trap_guest_rsp = guest_rsp;

    if (g_trace) {
        tp("["); tdec(g_my_pid); tp("] TRAP at "); thex(pc);
        tp(" (syscall "); tdec((long)r->__x[8]); tp(", insn "); thex(insn);
        tp(")\n"); tflush();
    }

    if (insn != 0xd4200220u) {
        if (ilx_ptrace_traced()) {
            ilx_ptrace_stop(uc, 3 /*R_SIGNAL*/, 5 /*SIGTRAP*/, 0);
        } else {
            tp("["); tdec(g_my_pid); tp("] SIGTRAP at "); thex(pc);
            tp(" insn="); thex(insn); tp(" (not brk #0x11)\n"); tflush();
            ilx_siginfo sinfo;
            memset(&sinfo, 0, sizeof sinfo);
            sinfo.lx_sig = 5 /* SIGTRAP */;
            sinfo.code = 0x80 /* SI_KERNEL */;
            int delivered = 0;
            if (!ilx_sig_in_delivery()) {
                if (ilx_dbt_active()) {
                    if (ilx_dbt_in_code_cache(pc) && r->__x[26]) {
                        uint64_t ctx_ptr = r->__x[26];
                        uint64_t gx[3];
                        ilx_dbt_ctx_read_gx(ctx_ptr, gx);
                        ucontext_t guc = *uc;
                        _STRUCT_MCONTEXT64 gmc = *uc->uc_mcontext;
                        guc.uc_mcontext = &gmc;
                        gmc.__ss.__x[26] = gx[0];
                        gmc.__ss.__x[27] = gx[1];
                        gmc.__ss.__x[28] = gx[2];
                        gmc.__ss.__pc    = ilx_dbt_host_pc_to_guest(pc);
                        if (ilx_sig_deliver(&sinfo, &guc, 0) == 0) {
                            uint64_t new_gx[3] = { gmc.__ss.__x[26], gmc.__ss.__x[27], gmc.__ss.__x[28] };
                            ilx_dbt_ctx_write_gx(ctx_ptr, new_gx);
                            for (int i = 0; i < 26; i++) r->__x[i] = gmc.__ss.__x[i];
                            r->__fp    = gmc.__ss.__fp;
                            r->__lr    = gmc.__ss.__lr;
                            r->__sp    = gmc.__ss.__sp;
                            r->__cpsr  = gmc.__ss.__cpsr;
                            r->__x[26] = ctx_ptr;
                            r->__x[27] = gmc.__ss.__pc;
                            r->__pc    = ilx_dbt_indirect_stub();
                            delivered = 1;
                        }
                    }
                } else if (ilx_sig_deliver(&sinfo, uc, 0) == 0) {
                    delivered = 1;
                }
            }
            if (!delivered) {
                uint64_t back = ilx_thread_guest_tp(guest_rsp);
                if (!back) back = ilx_guest_tp;
                if (back) ilx_gs_base_set(back);
                g_exit_status = 133;
                g_exiting = 1;
            }
        }
    } else {
        if (ilx_ptrace_traced()) ilx_ptrace_note_nr(r->__x[8]);
        if (ilx_ptrace_traced() && ilx_ptrace_mode() == 1 /*M_SYSCALL*/) {
            ilx_ptrace_stop(uc, 1 /*R_ENTRY*/, 0, 0);
        }

        uint64_t a[6];
        for (int i = 0; i < 6; i++) a[i] = r->__x[i];

        int ctx_rewritten = 0;
        long ret = dispatch(r->__x[8], a, pc, uc, &ctx_rewritten);

        if ((ret == ILX_RESTACK_CHILD || ret == ILX_FORK_CHILD) && uc) {
            arm_thread_state64_t *rs = &uc->uc_mcontext->__ss;
            uint64_t child_sp = (ret == ILX_RESTACK_CHILD) ? g_child_stack : rs->__sp;
            uint64_t child_pc = (ret == ILX_RESTACK_CHILD) ? g_child_resume : resume;
            uint64_t regs[34];
            for (int i = 0; i < 29; i++) regs[i] = rs->__x[i];
            regs[0]  = 0;                       /* fork/clone returns 0 in child */
            regs[29] = rs->__fp;
            regs[30] = rs->__lr;
            regs[31] = child_sp;
            regs[32] = child_pc;
            regs[33] = (uint64_t)rs->__cpsr;

            if (g_trace) trace_call(r->__x[8], a, 0);

            {   sigset_t empty;
                sigemptyset(&empty);
                sigprocmask(SIG_SETMASK, &empty, NULL);
                ilx_sig_apply_tty_mask_now(ilx_sig_blocked());
            }

            {   uint64_t back = ilx_thread_guest_tp(guest_rsp);
                if (!back) back = ilx_guest_tp;
                ilx_gs_note(2, back, child_sp, 0);
                if (back) ilx_gs_base_set(back);
            }
            ilx_runtime_leave();
            ilx_fork_resume(regs, &uc->uc_mcontext->__ns);
            for (;;) { }
        }

        if (ret == ILX_EXIT_THREAD && uc) {
            arm_thread_state64_t *rs = &uc->uc_mcontext->__ss;
            uint64_t esp = ilx_thread_exit_stack(self);
            rs->__x[0] = (uint64_t)(uint32_t)a[0];
            rs->__pc   = (uint64_t)(uintptr_t)ilx_thread_exit_stub;
            rs->__sp   = esp ? esp : ((rs->__sp - 256) & ~15ULL);
            if (self) ilx_thread_set_in_trap(self, 0); else ilx_runtime_leave();
            return;
        }

        if (g_trace) trace_call(r->__x[8], a, ret);

        if (ret < 0 && ret > -4096) {
            int lx = ilx_errno_dw_to_lx((int)-ret);
            if (lx != (int)-ret) ret = -(long)lx;
        }

        if (!ctx_rewritten) {
            r->__x[0] = (uint64_t)ret;
            r->__pc   = resume;
        }
        if (!g_exiting && ilx_ptrace_traced() && ilx_ptrace_mode() == 1 /*M_SYSCALL*/ &&
            ilx_ptrace_entry_stopped())
            ilx_ptrace_stop(uc, 2 /*R_EXIT*/, 0, 0);
    }

    if (g_exiting) {
        ilx_ptrace_exit_event(g_exit_status);
        ilx_ptrace_exit_stop(g_exit_status);
        if (g_trace) { tp("["); tdec(g_my_pid); tp("] real exit "); tdec(g_exit_status);
                       tp("\n"); tflush(); }
        if (g_verbose) {
            ilx_rt_puts("["); ilx_rt_dec(g_my_pid);
            ilx_rt_puts("] guest exited with status "); ilx_rt_dec(g_exit_status);
            ilx_rt_puts("\n");
        }
        ilx_raw1(ILX_CLASS_UNIX | ILX_SYS_exit, g_exit_status);
        for (;;) { }
    }

    if (!g_exiting) {
        ilx_posix_timer_reap();
        if (!ilx_dbt_active())
            ilx_sig_deliver_ready(uc);
        ilx_sig_apply_tty_ucontext_mask(uc);
    }

    {   uint64_t back = ilx_thread_get_guest_tp(self);
        if (!back) back = ilx_guest_tp;
        ilx_gs_note(2, back, guest_rsp, 0);
        if (back) ilx_gs_base_set(back);
    }
    if (self) ilx_thread_set_in_trap(self, 0); else ilx_runtime_leave();
}

static void ilx_fault(int sig, siginfo_t *si, void *vctx)
{
    ucontext_t *uc = (ucontext_t *)vctx;
    arm_thread_state64_t *r = &uc->uc_mcontext->__ss;
    ilx_probe_fault(sig);
    int was_in_runtime = ilx_in_trap();
    uint64_t guest_rsp = r->__sp;
    if (ilx_guest_tp) ilx_gs_base_set(ilx_thread_host_tcb(guest_rsp));
    ilx_fault_tls *ft = ilx_thread_fault_tls(guest_rsp);
    int depth = ft->fault_depth++;

    if (depth > 2) { ilx_raw1(ILX_CLASS_UNIX | ILX_SYS_exit, 128 + sig); for (;;) { } }
    ilx_runtime_enter();

    /* Emulate Linux-visible EL0 system register reads that XNU traps with SIGILL
       (most notably `mrs xRt, ctr_el0` used by libgcc/libffi/V8 __clear_cache). */
    if (!was_in_runtime && sig == SIGILL && !(r->__pc & 3) &&
        r->__pc >= 0x10000 && r->__pc < 0x800000000000ULL) {
        uint32_t insn = *(uint32_t *)(uintptr_t)r->__pc;
        uint32_t op = insn & 0xffffffe0u;
        unsigned rt = insn & 0x1fu;
        int emu = 0;
        uint64_t val = 0;
        if (op == 0xd53b0020u) {
            /* mrs xRt, ctr_el0: 64-byte DminLine/IminLine (safe for 64B & 128B lines) */
            val = 0x8444c004ULL;
            emu = 1;
        } else if (op == 0xd53b00e0u) {
            /* mrs xRt, dczid_el0: DZP=1 if trapped */
            val = 0x10ULL;
            emu = 1;
        } else if (op == 0xd5380000u) {
            /* mrs xRt, midr_el1: Apple implementer 0x61 */
            val = 0x61000000ULL;
            emu = 1;
        }
        if (emu) {
            if (ilx_dbt_in_code_cache(r->__pc) && rt >= 26 && rt <= 28) {
                uint64_t gx[3];
                ilx_dbt_ctx_read_gx(r->__x[26], gx);
                gx[rt - 26] = val;
                ilx_dbt_ctx_write_gx(r->__x[26], gx);
            } else if (rt < 29) r->__x[rt] = val;
            else if (rt == 29) r->__fp = val;
            else if (rt == 30) r->__lr = val;
            r->__pc += 4;
            ft->fault_depth = depth;
            uint64_t back = ilx_thread_guest_tp(guest_rsp);
            if (!back) back = ilx_guest_tp;
            if (back) ilx_gs_base_set(back);
            ilx_runtime_leave();
            return;
        }
    }

    /* Demand W^X for Apple Silicon JIT regions (MAP_JIT APRR or soft mprotect). */
    if (!was_in_runtime && (sig == SIGBUS || sig == SIGSEGV)) {
        uint64_t faddr = (uint64_t)(uintptr_t)si->si_addr;
        /* DBT code-cache W^X race safety net: if another thread flipped a code
           page RW->RX during code_commit(), synchronize and retry cleanly. */
        if (ilx_dbt_active() && faddr == r->__pc && ilx_dbt_in_code_cache(r->__pc)) {
            if (r->__pc == ft->jit_last_pc && faddr == ft->jit_last_addr) ft->jit_rep++;
            else { ft->jit_last_pc = r->__pc; ft->jit_last_addr = faddr; ft->jit_rep = 1; }
            if (ft->jit_rep < 64 && ilx_dbt_wx_race_recover(r->__pc)) {
                ft->fault_depth = depth;
                ilx_runtime_leave();
                return;
            }
        }
        ilx_jit_region jreg;
        int jidx = -1;
        if (jit_region_find(faddr, &jreg, &jidx)) {
            if (r->__pc == ft->jit_last_pc && faddr == ft->jit_last_addr) ft->jit_rep++;
            else { ft->jit_last_pc = r->__pc; ft->jit_last_addr = faddr; ft->jit_rep = 1; }
            if (ft->jit_rep < 2048) {
                uint64_t pg = faddr & ~ILX_PAGE_MASK;
                int is_exec_fault = (r->__pc == faddr);
                if (jreg.is_map_jit) {
                    if (is_exec_fault) {
                        if (jreg.hi - jreg.lo <= (1ULL << 20)) {
                            __builtin___clear_cache((char *)(uintptr_t)jreg.lo,
                                                    (char *)(uintptr_t)jreg.hi);
                        } else {
                            __builtin___clear_cache((char *)(uintptr_t)pg,
                                                    (char *)(uintptr_t)(pg + ILX_PAGE_SIZE));
                            if (jreg.last_wpg >= jreg.lo && jreg.last_wpg < jreg.hi &&
                                jreg.last_wpg != pg)
                                __builtin___clear_cache((char *)(uintptr_t)jreg.last_wpg,
                                                        (char *)(uintptr_t)(jreg.last_wpg + ILX_PAGE_SIZE));
                        }
                        ilx_jit_write_protect(1);
                    } else {
                        if (jidx >= 0) g_jit_regions[jidx].last_wpg = pg;
                        ilx_jit_write_protect(0);
                    }
                } else {
                    if (is_exec_fault) {
                        ilx_raw3(ILX_CLASS_UNIX | ILX_SYS_mprotect,
                                 (long)pg, (long)ILX_PAGE_SIZE, PROT_READ | PROT_EXEC);
                        __builtin___clear_cache((char *)(uintptr_t)pg,
                                                (char *)(uintptr_t)(pg + ILX_PAGE_SIZE));
                    } else {
                        ilx_raw3(ILX_CLASS_UNIX | ILX_SYS_mprotect,
                                 (long)pg, (long)ILX_PAGE_SIZE, PROT_READ | PROT_WRITE);
                    }
                }
                ft->fault_depth = depth;
                uint64_t back = ilx_thread_guest_tp(guest_rsp);
                if (!back) back = ilx_guest_tp;
                if (back) ilx_gs_base_set(back);
                ilx_runtime_leave();
                return;
            }
        }
    }

    uint64_t faddr = (uint64_t)(uintptr_t)si->si_addr;
    ilx_siginfo sinfo;
    memset(&sinfo, 0, sizeof sinfo);
    sinfo.lx_sig = ilx_sig_darwin_to_lx(sig);
    sinfo.code = si->si_code;
    sinfo.addr = si->si_addr;

    /* Darwin raises SIGBUS (KERN_PROTECTION_FAILURE) for PROT_NONE safepoint/guard
       pages, writes to read-only pages, and NX instruction fetches, whereas Linux
       raises SIGSEGV (SEGV_ACCERR / SEGV_MAPERR). HotSpot JVM safepoint polls,
       V8 Wasm trap handlers, and stack-overflow probes depend on receiving SIGSEGV
       with a valid si_code > 0 so siginfo->si_addr is populated. */
    if (!was_in_runtime && (sig == SIGBUS || sig == SIGSEGV)) {
        int mp = 0; uint64_t mo = 0; const char *mpath = NULL;
        int found = ilx_maps_lookup(faddr, &mp, &mo, &mpath);
        if (sig == SIGBUS) {
            int is_file = (found && mpath && mpath[0] && mpath[0] != '[');
            int is_real_align = (si->si_code == BUS_ADRALN && found &&
                                 (mp & 3) == 3 && (faddr & 7) != 0);
            if (!is_real_align && (!found || !is_file || mp == 0 ||
                (faddr == r->__pc && !(mp & 4)) || !(mp & 2))) {
                sinfo.lx_sig = 11 /* SIGSEGV */;
                sinfo.code   = found ? 2 /* SEGV_ACCERR */ : 1 /* SEGV_MAPERR */;
            }
        }
        if (sinfo.code <= 0)
            sinfo.code = found ? 2 /* SEGV_ACCERR */ : 1 /* SEGV_MAPERR */;
    }

    {
        if (r->__pc == ft->fault_last_pc && faddr == ft->fault_last_addr) {
            if (++ft->fault_rep >= 8) {
                tp("["); tdec(g_my_pid);
                tp("] the same guest fault 8 times: pc="); thex(r->__pc);
                tp(" addr="); thex(faddr);
                tp(" -- giving up\n"); tflush();
                ilx_raw1(ILX_CLASS_UNIX | ILX_SYS_exit, 128 + sig);
                for (;;) { }
            }
        } else { ft->fault_last_pc = r->__pc; ft->fault_last_addr = faddr; ft->fault_rep = 1; }
    }

    if (!was_in_runtime && sinfo.lx_sig && ilx_ptrace_traced() && uc) {
        int rsig = ilx_ptrace_fault_stop(uc, sinfo.lx_sig);
        if (rsig == 0) {
            ft->fault_depth = depth;
            uint64_t back = ilx_thread_guest_tp(guest_rsp);
            if (!back) back = ilx_guest_tp;
            if (back) ilx_gs_base_set(back);
            ilx_runtime_leave();
            return;
        }
        sinfo.lx_sig = rsig;
    }

    if (!was_in_runtime && sinfo.lx_sig) {
        int delivered = 0;
        if (ilx_dbt_active() && ilx_dbt_in_code_cache(r->__pc) && r->__x[26]) {
            /* Fault inside DBT-translated guest code: build a clean guest
               ucontext (with virtualized x26..x28 and guest PC/addr), deliver
               to the guest handler, and bounce through g_indirect_stub so the
               hardware CPU NEVER executes a raw < 4 GB guest handler PC! */
            uint64_t ctx_ptr = r->__x[26];
            uint64_t gx[3];
            ilx_dbt_ctx_read_gx(ctx_ptr, gx);
            ucontext_t guc = *uc;
            _STRUCT_MCONTEXT64 gmc = *uc->uc_mcontext;
            guc.uc_mcontext = &gmc;
            gmc.__ss.__x[26] = gx[0];
            gmc.__ss.__x[27] = gx[1];
            gmc.__ss.__x[28] = gx[2];
            gmc.__ss.__pc    = ilx_dbt_host_pc_to_guest(r->__pc);
            uint64_t lb = ilx_dbt_low_base();
            uint64_t fa = (uint64_t)(uintptr_t)sinfo.addr;
            if (lb && fa >= lb && fa < lb + 0x100000000ULL)
                sinfo.addr = (void *)(uintptr_t)(fa - lb);
            if (ilx_sig_deliver(&sinfo, &guc, 1) == 0) {
                uint64_t new_gx[3] = { gmc.__ss.__x[26], gmc.__ss.__x[27], gmc.__ss.__x[28] };
                ilx_dbt_ctx_write_gx(ctx_ptr, new_gx);
                for (int i = 0; i < 26; i++) r->__x[i] = gmc.__ss.__x[i];
                r->__fp    = gmc.__ss.__fp;
                r->__lr    = gmc.__ss.__lr;
                r->__sp    = gmc.__ss.__sp;
                r->__cpsr  = gmc.__ss.__cpsr;
                r->__x[26] = ctx_ptr;
                r->__x[27] = gmc.__ss.__pc;              /* guest handler PC */
                r->__pc    = ilx_dbt_indirect_stub();    /* RX host DBT stub */
                delivered = 1;
            }
        } else if (!ilx_dbt_active() && ilx_sig_deliver(&sinfo, uc, 1) == 0) {
            delivered = 1;
        }
        if (delivered) {
            ft->fault_depth = depth;
            uint64_t back = ilx_thread_guest_tp(guest_rsp);
            if (!back) back = ilx_guest_tp;
            if (back) ilx_gs_base_set(back);
            ilx_runtime_leave();
            return;
        }
    }

    tp("["); tdec(g_my_pid); tp("] ");
    if (was_in_runtime) tp("fault in the RUNTIME, not the guest: ");
    else tp("guest ");
    tp(sig == SIGBUS ? "SIGBUS" : (sig == SIGILL ? "SIGILL" :
                                   (sig == SIGFPE ? "SIGFPE" : "SIGSEGV")));
    tp(" at pc="); thex(r->__pc);
    tp(" addr="); thex((uint64_t)(uintptr_t)si->si_addr);
    tp("\n    x0="); thex(r->__x[0]);
    tp(" x1="); thex(r->__x[1]);
    tp(" x2="); thex(r->__x[2]);
    tp(" x3="); thex(r->__x[3]);
    tp("\n    x8="); thex(r->__x[8]);
    tp(" sp="); thex(r->__sp);
    tp(" fp="); thex(r->__fp);
    tp(" lr="); thex(r->__lr);
    if (!depth && r->__pc >= 0x10000 && r->__pc < 0x800000000000ULL && !(r->__pc & 3)) {
        uint64_t w = 0;
        if (ilx_mem_read(r->__pc, &w) == 0) { tp("\n    insn@pc="); thex(w & 0xffffffffULL); }
    }
    tp("\n"); tflush();
    ilx_gs_dump();
    ilx_raw1(ILX_CLASS_UNIX | ILX_SYS_exit, 128 + sig);
    for (;;) { }
}

/* ----------------------------------------------------- DBT syscall bridge */

static inline void dbt_tr_ptr(uint64_t *p)
{
    if (*p >= 0x10000ULL && *p < 0x100000000ULL)
        *p = ilx_dbt_va_to_host(*p);
}

/* Called directly on the host stack from dbt_arm64.c when a non-PIE guest
   executes SVC #0. Translates any < 4 GB guest pointers in syscall arguments
   into shadow-window host addresses, runs the normal dispatch(), and syncs
   register state back to the DBT context. */
long ilx_trap_dispatch_dbt(uint64_t nr, uint64_t *a_in, uint64_t guest_pc,
                           uint64_t *regs_x, uint64_t *vregs, uint64_t *nzcv_io,
                           uint64_t *sp_io, uint64_t *pc_io, uint64_t *tpidr_io,
                           int *exited_out, int *exit_code_out)
{
    uint64_t a[6] = { a_in[0], a_in[1], a_in[2], a_in[3], a_in[4], a_in[5] };
    struct iovec iov_local[64];
    char *argv_local[256];
    char *envp_local[512];

    /* Translate pointer arguments that may reside in the low-4GB ET_EXEC image
       (.rodata strings, .data/.bss globals, static structs). */
    switch (nr) {
    case LX_read: case LX_write: case LX_pread64: case LX_pwrite64:
    case LX_getdents64:
        dbt_tr_ptr(&a[1]);
        break;
    case LX_readv: case LX_writev: case LX_preadv: case LX_pwritev:
    case LX_preadv2: case LX_pwritev2: {
        dbt_tr_ptr(&a[1]);
        int iovcnt = (int)a[2];
        if (a[1] && iovcnt > 0 && iovcnt <= 64) {
            const struct iovec *src = (const struct iovec *)(uintptr_t)a[1];
            for (int i = 0; i < iovcnt; i++) {
                iov_local[i].iov_base = (void *)(uintptr_t)ilx_dbt_va_to_host((uint64_t)(uintptr_t)src[i].iov_base);
                iov_local[i].iov_len  = src[i].iov_len;
            }
            a[1] = (uint64_t)(uintptr_t)iov_local;
        }
        break;
    }
    case LX_openat: case LX_faccessat: case LX_faccessat2:
    case LX_mkdirat: case LX_unlinkat: case LX_fchmodat: case LX_fchmodat2:
    case LX_fchownat: case LX_mknodat:
        dbt_tr_ptr(&a[1]);
        break;
    case LX_newfstatat: case LX_utimensat:
        dbt_tr_ptr(&a[1]); dbt_tr_ptr(&a[2]);
        break;
    case LX_statx:
        dbt_tr_ptr(&a[1]); dbt_tr_ptr(&a[4]);
        break;
    case LX_readlinkat:
        dbt_tr_ptr(&a[1]); dbt_tr_ptr(&a[2]);
        break;
    case LX_renameat: case LX_renameat2: case LX_linkat:
        dbt_tr_ptr(&a[1]); dbt_tr_ptr(&a[3]);
        break;
    case LX_symlinkat:
        dbt_tr_ptr(&a[0]); dbt_tr_ptr(&a[2]);
        break;
    case LX_fstat: case LX_fstatfs: case LX_statfs:
        dbt_tr_ptr(&a[0]); dbt_tr_ptr(&a[1]);
        break;
    case LX_getcwd: case LX_chdir: case LX_chroot: case LX_truncate:
    case LX_uname: case LX_sysinfo: case LX_times:
    case LX_set_tid_address: case LX_set_robust_list:
    case LX_pipe2: case LX_getrandom: case LX_sched_getaffinity: case LX_sched_setaffinity:
    case LX_getgroups: case LX_setgroups:
        dbt_tr_ptr(&a[0]);
        break;
    case LX_getrusage: case LX_gettimeofday: case LX_clock_gettime: case LX_clock_getres:
    case LX_nanosleep: case LX_sigaltstack:
        dbt_tr_ptr(&a[0]); dbt_tr_ptr(&a[1]);
        break;
    case LX_clock_nanosleep:
        dbt_tr_ptr(&a[2]); dbt_tr_ptr(&a[3]);
        break;
    case LX_prlimit64:
        dbt_tr_ptr(&a[2]); dbt_tr_ptr(&a[3]);
        break;
    case LX_rt_sigaction: case LX_rt_sigprocmask:
        dbt_tr_ptr(&a[1]); dbt_tr_ptr(&a[2]);
        break;
    case LX_futex:
        dbt_tr_ptr(&a[0]); dbt_tr_ptr(&a[3]); dbt_tr_ptr(&a[4]);
        break;
    case LX_ppoll:
        dbt_tr_ptr(&a[0]); dbt_tr_ptr(&a[2]); dbt_tr_ptr(&a[3]);
        break;
    case LX_pselect6:
        dbt_tr_ptr(&a[1]); dbt_tr_ptr(&a[2]); dbt_tr_ptr(&a[3]); dbt_tr_ptr(&a[4]); dbt_tr_ptr(&a[5]);
        break;
    case LX_epoll_ctl:
        dbt_tr_ptr(&a[3]);
        break;
    case LX_epoll_pwait: case LX_epoll_pwait2:
        dbt_tr_ptr(&a[1]); dbt_tr_ptr(&a[4]);
        break;
    case LX_ioctl: case LX_fcntl:
        dbt_tr_ptr(&a[2]);
        break;
    case LX_socketpair:
        dbt_tr_ptr(&a[3]);
        break;
    case LX_bind: case LX_connect:
        dbt_tr_ptr(&a[1]);
        break;
    case LX_accept: case LX_accept4: case LX_getsockname: case LX_getpeername:
        dbt_tr_ptr(&a[1]); dbt_tr_ptr(&a[2]);
        break;
    case LX_sendto: case LX_recvfrom:
        dbt_tr_ptr(&a[1]); dbt_tr_ptr(&a[4]); dbt_tr_ptr(&a[5]);
        break;
    case LX_setsockopt: case LX_getsockopt:
        dbt_tr_ptr(&a[3]); dbt_tr_ptr(&a[4]);
        break;
    case LX_sendmsg: case LX_recvmsg:
        dbt_tr_ptr(&a[1]);
        break;
    case LX_wait4:
        dbt_tr_ptr(&a[1]); dbt_tr_ptr(&a[3]);
        break;
    case LX_waitid:
        dbt_tr_ptr(&a[2]); dbt_tr_ptr(&a[4]);
        break;
    case LX_prctl:
        dbt_tr_ptr(&a[1]); dbt_tr_ptr(&a[2]);
        break;
    case LX_clone:
        dbt_tr_ptr(&a[2]); dbt_tr_ptr(&a[4]);
        break;
    case LX_execve: {
        dbt_tr_ptr(&a[0]);
        if (a[1]) {
            uint64_t *gargv = (uint64_t *)(uintptr_t)ilx_dbt_va_to_host(a[1]);
            int n = 0;
            while (n < 255 && gargv[n]) {
                argv_local[n] = (char *)(uintptr_t)ilx_dbt_va_to_host(gargv[n]);
                n++;
            }
            argv_local[n] = NULL;
            a[1] = (uint64_t)(uintptr_t)argv_local;
        }
        if (a[2]) {
            uint64_t *genvp = (uint64_t *)(uintptr_t)ilx_dbt_va_to_host(a[2]);
            int n = 0;
            while (n < 511 && genvp[n]) {
                envp_local[n] = (char *)(uintptr_t)ilx_dbt_va_to_host(genvp[n]);
                n++;
            }
            envp_local[n] = NULL;
            a[2] = (uint64_t)(uintptr_t)envp_local;
        }
        break;
    }
    case LX_madvise:
        dbt_tr_ptr(&a[0]);
        break;
    default:
        break;
    }

    /* Build a synthetic ucontext_t so clone/fork/sigreturn inside dispatch()
       can inspect or rewrite guest registers cleanly. */
    ucontext_t synth_uc;
    _STRUCT_MCONTEXT64 synth_mc;
    memset(&synth_uc, 0, sizeof synth_uc);
    memset(&synth_mc, 0, sizeof synth_mc);
    synth_uc.uc_mcontext = &synth_mc;
    for (int i = 0; i < 29; i++) synth_mc.__ss.__x[i] = regs_x[i];
    synth_mc.__ss.__fp = regs_x[29];
    synth_mc.__ss.__lr = regs_x[30];
    synth_mc.__ss.__sp = *sp_io;
    synth_mc.__ss.__pc = guest_pc;
    if (nzcv_io) synth_mc.__ss.__cpsr = (uint32_t)*nzcv_io;
    if (vregs) memcpy(synth_mc.__ns.__v, vregs, 512);

    /* Keep thread table guest_tp in sync for clone/fork. */
    if (*tpidr_io) ilx_guest_tp = *tpidr_io;

    int ctx_rewritten = 0;
    g_exiting = 0;
    long ret = dispatch(nr, a, guest_pc, &synth_uc, &ctx_rewritten);

    if (g_exiting) {
        *exited_out    = 1;
        *exit_code_out = g_exit_status;
        return ret;
    }
    if (ret == ILX_EXIT_THREAD) {
        ilx_thread_exit_stub((int)a[0]);
        for (;;) { }
    }
    if (ret == ILX_FORK_CHILD) {
        ret = 0;
    } else if (ret == ILX_RESTACK_CHILD) {
        *sp_io = g_child_stack;
        *pc_io = g_child_resume;
        ret = 0;
    } else {
        if (ret < 0 && ret > -4096) {
            int lx = ilx_errno_dw_to_lx((int)-ret);
            if (lx != (int)-ret) ret = -(long)lx;
        }
        if (!ctx_rewritten) {
            /* Deliver any queued async Linux signals at this clean syscall boundary
               so the handler runs 100% through the DBT! */
            synth_mc.__ss.__x[0] = (uint64_t)ret;
            synth_mc.__ss.__sp   = *sp_io;
            synth_mc.__ss.__pc   = *pc_io;
            ilx_posix_timer_reap();
            if (ilx_sig_deliver_ready(&synth_uc))
                ctx_rewritten = 1;
        }
    }
    if (ctx_rewritten) {
        for (int i = 0; i < 29; i++) regs_x[i] = synth_mc.__ss.__x[i];
        regs_x[29] = synth_mc.__ss.__fp;
        regs_x[30] = synth_mc.__ss.__lr;
        *sp_io     = synth_mc.__ss.__sp;
        *pc_io     = synth_mc.__ss.__pc;
        if (nzcv_io) *nzcv_io = (uint64_t)synth_mc.__ss.__cpsr;
        if (vregs) memcpy(vregs, synth_mc.__ns.__v, 512);
        ret        = (long)synth_mc.__ss.__x[0];
    }
    return ret;
}
#else /* __x86_64__ */
static void ilx_trap(int sig, siginfo_t *si, void *vctx)
{
    (void)sig; (void)si;
    ucontext_t *uc = (ucontext_t *)vctx;
    x86_thread_state64_t *r = &uc->uc_mcontext->__ss;
    uint64_t guest_rsp = r->__rsp;
    uint64_t resume = r->__rip + 1;

    /* Look up this thread's record ONCE per trap (O(1), 0 syscalls when
       single-threaded; 1 thread_selfid syscall instead of 6+ when MT). */
    ilx_thread *self = ilx_thread_current(guest_rsp);

    /* Fast path for pure raw / cached syscalls: skip BOTH %gs swaps (2x
       thread_fast_set_cthread_self64 syscalls) and the full dispatch path
       whenever tracing, ptrace, and pending signals/timers are inactive. */
    if (!g_trace && !ilx_ptrace_traced() &&
        *(unsigned char *)(uintptr_t)(r->__rip - 1) == 0xcc &&
        *(unsigned char *)(uintptr_t)(r->__rip) == 0x90) {
        uint64_t nr = r->__rax;
        long fast_ret = 0;
        int handled = 1;
        switch (nr) {
        case LX_getpid:  fast_ret = g_my_pid ? g_my_pid : ilx_raw0(ILX_CLASS_UNIX | 20); break;
        case LX_gettid:  fast_ret = self ? (long)ilx_thread_get_tid(self) : g_my_pid; break;
        case LX_getuid:  fast_ret = (long)g_fuid;  break;
        case LX_geteuid: fast_ret = (long)g_feuid; break;
        case LX_getgid:  fast_ret = (long)g_fgid;  break;
        case LX_getegid: fast_ret = (long)g_fegid; break;
        case LX_lseek:
            if (r->__rsi == 0 && r->__rdx == 0 && ilx_fs_is_dir_cached((int)r->__rdi)) {
                handled = 0; break;
            }
            fast_ret = ilx_raw3(ILX_CLASS_UNIX | 199, (long)r->__rdi, (long)r->__rsi, (long)r->__rdx);
            break;
        case LX_pread64:
            if (self) ilx_thread_set_in_trap(self, 1); else ilx_runtime_enter();
            fast_ret = ilx_raw4(ILX_CLASS_UNIX | 153, (long)r->__rdi, (long)r->__rsi, (long)r->__rdx, (long)r->__r10);
            if (self) ilx_thread_set_in_trap(self, 0); else ilx_runtime_leave();
            break;
        case LX_pwrite64:
            if (self) ilx_thread_set_in_trap(self, 1); else ilx_runtime_enter();
            fast_ret = ilx_raw4(ILX_CLASS_UNIX | 154, (long)r->__rdi, (long)r->__rsi, (long)r->__rdx, (long)r->__r10);
            if (self) ilx_thread_set_in_trap(self, 0); else ilx_runtime_leave();
            break;
        case LX_readv:
            if (self) ilx_thread_set_in_trap(self, 1); else ilx_runtime_enter();
            fast_ret = ilx_raw3(ILX_CLASS_UNIX | 120, (long)r->__rdi, (long)r->__rsi, (long)r->__rdx);
            if (self) ilx_thread_set_in_trap(self, 0); else ilx_runtime_leave();
            break;
        case LX_writev: {
#ifdef ILX_MOD_AUDIO
            if (ilx_audio_is((int)r->__rdi)) { handled = 0; break; }
#endif
            if (self) ilx_thread_set_in_trap(self, 1); else ilx_runtime_enter();
            fast_ret = ilx_raw3(ILX_CLASS_UNIX | 121, (long)r->__rdi, (long)r->__rsi, (long)r->__rdx);
            if (self) ilx_thread_set_in_trap(self, 0); else ilx_runtime_leave();
            break;
        }
        case LX_read: {
            int fd = (int)r->__rdi;
            if (ilx_eventfd_is(fd) || ilx_timerfd_is(fd) || ilx_signalfd_is(fd) || ilx_inotify_is(fd)) {
                handled = 0;
            } else {
                if (self) ilx_thread_set_in_trap(self, 1); else ilx_runtime_enter();
                fast_ret = ilx_raw3(ILX_CLASS_UNIX | ILX_SYS_read, fd, (long)r->__rsi, (long)r->__rdx);
                if (self) ilx_thread_set_in_trap(self, 0); else ilx_runtime_leave();
            }
            break;
        }
        case LX_write: {
            int fd = (int)r->__rdi;
            if (ilx_eventfd_is(fd) || ilx_full_is(fd) || ilx_net_nl_is(fd)
#ifdef ILX_MOD_AUDIO
                || ilx_audio_is(fd)
#endif
            ) {
                handled = 0;
            } else {
                if (self) ilx_thread_set_in_trap(self, 1); else ilx_runtime_enter();
                fast_ret = ilx_raw3(ILX_CLASS_UNIX | ILX_SYS_write, fd, (long)r->__rsi, (long)r->__rdx);
                if (self) ilx_thread_set_in_trap(self, 0); else ilx_runtime_leave();
            }
            break;
        }
        default:
            handled = 0;
            break;
        }
        if (handled) {
            if (fast_ret < 0 && fast_ret > -4096) {
                int lx = ilx_errno_dw_to_lx((int)-fast_ret);
                if (lx != (int)-fast_ret) fast_ret = -(long)lx;
            }
            r->__rax = (uint64_t)fast_ret;
            r->__rcx = resume;
            r->__r11 = r->__rflags;
            r->__rip = resume;
            if (ilx_posix_timer_has_active() || ilx_sig_pending_ready()) {
                if (ilx_guest_tp) ilx_gs_base_set(ilx_thread_get_host_tcb(self));
                if (self) ilx_thread_set_in_trap(self, 1); else ilx_runtime_enter();
                ilx_posix_timer_reap();
                ilx_sig_deliver_ready(uc);
                ilx_sig_apply_tty_ucontext_mask(uc);
                uint64_t back = ilx_thread_get_guest_tp(self);
                if (!back) back = ilx_guest_tp;
                if (back) ilx_gs_base_set(back);
                if (self) ilx_thread_set_in_trap(self, 0); else ilx_runtime_leave();
            }
            return;
        }
    }

    /* Guest code runs with %gs on the Linux TLS block.  Everything below is our
       own runtime, which is written to survive without a Darwin TCB -- but any
       future call into libc needs the real one, so hand it back for the duration
       of the handler and restore the guest's before returning.  (Wine does the
       same thing around its PE/unix boundary.) */
    if (ilx_guest_tp) ilx_gs_base_set(ilx_thread_get_host_tcb(self));
    if (self) ilx_thread_set_in_trap(self, 1); else ilx_runtime_enter();
    ilx_trap_nr = (long)r->__rax;
    ilx_trap_guest_rsp = guest_rsp;

    if (g_trace) {
        tp("["); tdec(g_my_pid); tp("] TRAP at "); thex(r->__rip - 1);
        tp(" (syscall "); tdec((long)r->__rax); tp(", code "); tdec(si->si_code);
        tp(")\n"); tflush();
    }

    /* A trap is one of ours only if it is the two bytes we wrote: int3 + nop.
       Without the nop check a genuine int3 (compilers emit them as padding) or a
       trap at a bailed-out site gets dispatched as a syscall -- with whatever
       happened to be in %rax as the "number" -- and then resumes one byte into
       the next instruction, which lands the guest somewhere invalid. */
    if (*(unsigned char *)(uintptr_t)(r->__rip - 1) != 0xcc ||
        *(unsigned char *)(uintptr_t)(r->__rip) != 0x90) {
        /* A real int3 in guest code (compilers emit them as padding, and a
           breakpoint is one) -- i.e. the guest's own SIGTRAP.  Deliver it to
           the guest's handler if it has one, exactly as Linux would. */
        /* Always, not only when tracing: a trap we do not recognise is the
           loudest thing this runtime can learn, and this branch used to keep it
           to itself whenever the trace was on -- which is exactly when someone
           is looking. */
        tp("["); tdec(g_my_pid); tp("] SIGTRAP at "); thex(r->__rip - 1);
        tp(" but bytes are "); thex(*(unsigned char *)(uintptr_t)(r->__rip - 1));
        tp(" "); thex(*(unsigned char *)(uintptr_t)(r->__rip));
        tp(" (not int3;nop) -- not a patched syscall\n"); tflush();
        if (ilx_ptrace_traced() && ilx_ptrace_mode() == 2 /*M_STEP*/ &&
            (r->__rflags & 0x100)) {
            /* The trap flag fired after one instruction: this is a
               single-step stop, not a signal for the guest. */
            r->__rflags &= ~0x100ULL;
            ilx_ptrace_stop(uc, 6 /*R_STEP*/, 5 /*SIGTRAP*/, 0);
            if (ilx_guest_tp) ilx_gs_base_set(ilx_thread_guest_tp(guest_rsp));
            ilx_runtime_leave();
            return;
        }
        /* A traced process reports the SIGTRAP to its tracer *first* -- that is
           the only way a debugger ever sees a breakpoint (gdb writes 0xcc into
           guest code).  Linux delivers the signal only if the tracer resumes
           with it; a resume with 0 suppresses it and execution continues where
           the tracer's SETREGS put rip (gdb rewinds to the int3 and steps it). */
        if (ilx_ptrace_traced()) {
            ilx_ptrace_stop(uc, 3 /*R_SIGNAL*/, 5 /*SIGTRAP*/, 0);
            if (ilx_guest_tp) ilx_gs_base_set(ilx_thread_guest_tp(guest_rsp));
            ilx_runtime_leave();
            return;
        }
        ilx_siginfo sinfo;
        memset(&sinfo, 0, sizeof sinfo);
        sinfo.lx_sig = 5 /* SIGTRAP */;
        sinfo.code = 0x80 /* SI_KERNEL */;
        if (ilx_sig_in_delivery() ||
            ilx_sig_deliver(&sinfo, uc, 0) != 0) {
            if (ilx_guest_tp) ilx_gs_base_set(ilx_thread_guest_tp(guest_rsp));
            g_exit_status = 133;
            g_exiting = 1;
        }
    } else {
        uint64_t a[6];
        a[0] = r->__rdi; a[1] = r->__rsi; a[2] = r->__rdx;
        a[3] = r->__r10; a[4] = r->__r8;  a[5] = r->__r9;

        if (ilx_ptrace_traced()) ilx_ptrace_note_nr(r->__rax);
        /* A traced process stops at syscall entry: the tracer reads the
           registers through the channel (ptrace.c). */
        if (ilx_ptrace_traced() && ilx_ptrace_mode() == 1 /*M_SYSCALL*/) {
            uint64_t keep = r->__rip;
            r->__rip = resume;                  /* what Linux shows: after syscall */
            ilx_ptrace_stop(uc, 1 /*R_ENTRY*/, 0, 0);
            r->__rip = keep;
        }

        /* rt_sigreturn restored the whole context; the flag is local to this
           trap so another thread's trap cannot clear it (a process-wide flag
           did, and concurrent Go signals then resumed at the restorer's
           int3). */
        int ctx_rewritten = 0;
        long ret = dispatch(r->__rax, a, r->__rip - 1, uc, &ctx_rewritten);

        /*
         * A guest thread called exit(2).  Ending it means pthread_exit(), which
         * runs the thread's destructors and a Mach call -- and a Mach call made
         * from inside a signal handler is the deadlock documented in gs.c, so it
         * cannot happen here.  The thread is sent to a stub in our own image
         * instead, where it runs *after* this handler has returned, with no
         * handler on the stack, and can take its Darwin TCB back and end itself.
         *
         * (This was hidden for a long time: while every guest thread shared the
         * main thread's TLS, pthread_self() answered the main thread's port for
         * all of them, ilx_thread_is_main() said yes, and the whole process was
         * torn down instead -- which is why it never hung.)
         */
        if ((ret == ILX_RESTACK_CHILD || ret == ILX_FORK_CHILD) && uc) {
            /* Resume the forked child directly in guest code rather than
               returning through Darwin's _sigtramp/sigreturn.  On macOS 11+,
               XNU rotates the per-process sigreturn token in fork(), so
               sigreturn() in the child fails with EINVAL and _sigtramp aborts
               with ud2 (SIGILL). */
            x86_thread_state64_t *rs = &uc->uc_mcontext->__ss;
            uint64_t child_rsp = (ret == ILX_RESTACK_CHILD) ? g_child_stack : rs->__rsp;
            uint64_t child_rip = (ret == ILX_RESTACK_CHILD) ? g_child_resume : resume;
            uint64_t rflags = rs->__rflags & ~0x100ULL;
            uint64_t regs[17];
            regs[0]  = rs->__rbx;
            regs[1]  = rs->__rbp;
            regs[2]  = rs->__r12;
            regs[3]  = rs->__r13;
            regs[4]  = rs->__r14;
            regs[5]  = rs->__r15;
            regs[6]  = rs->__rdi;
            regs[7]  = rs->__rsi;
            regs[8]  = rs->__rdx;
            regs[9]  = rs->__r8;
            regs[10] = rs->__r9;
            regs[11] = rs->__r10;
            regs[12] = rflags;
            regs[13] = rflags;
            regs[14] = child_rip;
            regs[15] = child_rsp;
            regs[16] = 0;                     /* fork/vfork/clone returns 0 */

            unsigned char fx[512] __attribute__((aligned(16)));
            memcpy(fx, &uc->uc_mcontext->__fs.__fpu_fcw, sizeof fx);
            {   uint32_t mask = *(uint32_t *)(fx + 28);
                *(uint32_t *)(fx + 24) &= mask ? mask : 0xffbfU; }

            if (g_trace) trace_call(r->__rax, a, 0);

            /* Reset Darwin's thread signal mask to our empty+TTIN/TTOU model. */
            {   sigset_t empty;
                sigemptyset(&empty);
                sigprocmask(SIG_SETMASK, &empty, NULL);
                ilx_sig_apply_tty_mask_now(ilx_sig_blocked());
            }

            {   uint64_t back = ilx_thread_guest_tp(guest_rsp);
                if (!back) back = ilx_guest_tp;
                ilx_gs_note(2, back, child_rsp, 0);
                if (back) ilx_gs_base_set(back);
            }
            ilx_runtime_leave();
            ilx_fork_resume(regs, fx);
            for (;;) { }
        }

        if (ret == ILX_EXIT_THREAD && uc) {
            x86_thread_state64_t *rs = &uc->uc_mcontext->__ss;
            rs->__rdi = (uint64_t)(uint32_t)a[0];          /* the exit status */
            rs->__rip = (uint64_t)(uintptr_t)ilx_thread_exit_stub;
            /* A frame of its own, aligned the way the ABI requires at a
               function's first instruction (rsp % 16 == 8: the stub is entered
               by a jump, not a call, so it has to look like a call just
               returned).  Getting this wrong makes the compiler's aligned SSE
               spills fault, with si_addr reported as 0. */
            rs->__rsp = ((rs->__rsp - 256) & ~15ULL) - 8;
            r->__rax = 0;
            r->__rcx = rs->__rip;
            r->__r11 = rs->__rflags;
            r->__rip = rs->__rip;
            return;
        }

        if (g_trace) trace_call(r->__rax, a, ret);

        /* One place where Darwin's errno becomes Linux's: 74 of the 122 values
           agree, but the network ones do not (EAGAIN 35/11, EINPROGRESS 36/115,
           ECONNREFUSED 61/111), and neither does ENOSYS (78/38).  Everything
           the runtime returns is in Darwin's numbering, so this is the seam. */
        if (ret < 0 && ret > -4096) {
            int lx = ilx_errno_dw_to_lx((int)-ret);
            if (lx != (int)-ret) ret = -(long)lx;
        }

        /* rt_sigreturn rewrote the whole context; anything we wrote here would
           land on top of the state it just restored. */
        if (!ctx_rewritten) {
            r->__rax = (uint64_t)ret;
            r->__rcx = resume;              /* syscall ABI clobbers rcx ... */
            r->__r11 = r->__rflags;         /* ... and r11 with the flags    */
            r->__rip = resume;
        }

        /* Only a syscall whose entry was reported gets an exit stop.  A
           signal-delivery stop inside a syscall (raise(SIGSTOP)) is not part
           of Linux's entry/exit pair, and reporting a second stop for it left
           strace waiting for a syscall that never entered. */
        if (!g_exiting && ilx_ptrace_traced() && ilx_ptrace_mode() == 1 /*M_SYSCALL*/ &&
            ilx_ptrace_entry_stopped())
            ilx_ptrace_stop(uc, 2 /*R_EXIT*/, 0, 0);

        /* A signal that arrived while the guest had it blocked is delivered
           below in the single shared epilogue (avoiding double work). */
    }

    if (g_exiting) {
        /* A traced process tells its tracer it is leaving before the real
           exit; after that the tracer's wait4 falls through to the kernel to
           reap it.  With PTRACE_O_TRACEEXIT the tracer first gets the
           PTRACE_EVENT_EXIT stop, where it can still read the victim
           (strace prints the pending syscall's "= ?" from there). */
        ilx_ptrace_exit_event(g_exit_status);
        ilx_ptrace_exit_stop(g_exit_status);
        if (g_trace) { tp("["); tdec(g_my_pid); tp("] real exit "); tdec(g_exit_status);
                       tp("\n"); tflush(); }
        if (!g_trace) { ilx_raw1(ILX_CLASS_UNIX | ILX_SYS_exit, g_exit_status); }
        if (g_verbose) {
            ilx_rt_puts("[");
            ilx_rt_dec(g_my_pid);
            ilx_rt_puts("] guest exited with status ");
            ilx_rt_dec(g_exit_status);
            ilx_rt_puts("\n");
        }
        ilx_raw1(ILX_CLASS_UNIX | ILX_SYS_exit, g_exit_status);
        for (;;) { }
    }
    /* Deliver whatever became deliverable during the syscall.  A signal that
       arrives after this point but before sigreturn restores the context is
       handled by ilx_sig_async on the runtime's signal stack; it cannot get a
       guest frame there, so it is queued instead (see sig.c) and the waits
       consult ilx_sig_pending_ready() so they never sleep through it. */
    if (!g_exiting) {
        ilx_posix_timer_reap();
        if (!ilx_dbt_active())
            ilx_sig_deliver_ready(uc);
        ilx_sig_apply_tty_ucontext_mask(uc);
    }

    /* Back to *this thread's* Linux TLS -- not the process-wide one, which is
       the main thread's.  Restoring the global here meant that the first
       syscall a guest thread made moved its %gs onto the main thread's thread
       pointer, so every thread then shared one TLS block: pthread_self() and
       __thread variables answered identically everywhere (python: "non-NULL
       old thread state").
       The lookup can come up empty -- a guest that runs on its own sigaltstack,
       or a stack pointer that has wandered -- and then the process-wide value is
       still the right answer for the main thread, so it is the fallback.  It
       must be a fallback and not nothing: %gs = 0 takes the guest's TLS away
       from it entirely, which is a crash in every program that touches errno. */
    {   uint64_t back = ilx_thread_get_guest_tp(self);
        if (!back) back = ilx_guest_tp;
        ilx_gs_note(2, back, guest_rsp, 0);
        if (back) ilx_gs_base_set(back);
        else if (g_trace) { tp("[ilx] no thread for rsp="); thex(guest_rsp);
                            tp(" and no process-wide thread pointer\n"); tflush(); }
    }
    /* Last: until the guest's registers and TLS are back, a signal arriving here
       describes *our* context and may not be delivered from it. */
    if (self) ilx_thread_set_in_trap(self, 0); else ilx_runtime_leave();
}

/*
 * A fault inside guest code: SIGSEGV/SIGBUS/SIGILL/SIGFPE, i.e. the signals the
 * guest cannot be allowed to own on the Darwin side, because they are also how
 * a *guest* fault reaches us.
 *
 * If the guest installed a handler, it runs, with a Linux frame carrying the
 * faulting context and si_addr -- a program with its own crash handler sees
 * exactly what Linux would give it, and if that handler returns, the faulting
 * instruction is re-executed (and faults again), which is also what Linux does.
 * Otherwise report where it happened: address, rip and the registers that
 * usually identify the culprit.
 */
/* How many reports are on the stack.  A fault that arrives with this already
   set is the reporter itself faulting (it reads memory -- the faulting code, the
   stack -- which is exactly the memory that may not be there), so the second
   report says what little it safely can and stops.  It must not simply give up:
   a silent exit looks like a hang, and it was a silent exit that hid the cause
   the first time this happened. */
static void ilx_fault(int sig, siginfo_t *si, void *vctx)
{
    ucontext_t *uc = (ucontext_t *)vctx;
    x86_thread_state64_t *r = &uc->uc_mcontext->__ss;
    /* A guarded probe (PTRACE_PEEK/POKE) turning a bad tracer address into
       EIO instead of a runtime crash.  Nothing has been touched yet, so the
       longjmp lands exactly where the probe started. */
    ilx_probe_fault(sig);
    int was_in_runtime = ilx_in_trap();      /* sampled before we enter it */
    uint64_t guest_rsp = r->__rsp;
    if (ilx_guest_tp) ilx_gs_base_set(ilx_thread_host_tcb(guest_rsp));
    ilx_fault_tls *ft = ilx_thread_fault_tls(guest_rsp);
    int depth = ft->fault_depth++;

    if (depth > 2) { ilx_raw1(ILX_CLASS_UNIX | ILX_SYS_exit, 128 + sig); for (;;) { } }
    if (depth) { tp("[ilx] the report itself faulted -- the rest of it is missing\n"); tflush(); }

    ilx_runtime_enter();

    uint64_t faddr = (uint64_t)(uintptr_t)si->si_addr;
    /* Darwin's exception state carries what Linux puts in trapno/err/cr2. */
    ilx_siginfo sinfo;
    memset(&sinfo, 0, sizeof sinfo);
    sinfo.lx_sig = ilx_sig_darwin_to_lx(sig);
    sinfo.code = si->si_code;
    sinfo.addr = si->si_addr;
    if (!was_in_runtime && (sig == SIGBUS || sig == SIGSEGV)) {
        int mp = 0; uint64_t mo = 0; const char *mpath = NULL;
        int found = ilx_maps_lookup(faddr, &mp, &mo, &mpath);
        if (sig == SIGBUS) {
            int is_file = (found && mpath && mpath[0] && mpath[0] != '[');
            int is_real_align = (si->si_code == BUS_ADRALN && found &&
                                 (mp & 3) == 3 && (faddr & 7) != 0);
            if (!is_real_align && (!found || !is_file || mp == 0 ||
                (faddr == r->__rip && !(mp & 4)) || !(mp & 2))) {
                sinfo.lx_sig = 11 /* SIGSEGV */;
                sinfo.code   = found ? 2 /* SEGV_ACCERR */ : 1 /* SEGV_MAPERR */;
            }
        }
        if (sinfo.code <= 0)
            sinfo.code = found ? 2 /* SEGV_ACCERR */ : 1 /* SEGV_MAPERR */;
    }

    {
        if (r->__rip == ft->fault_last_pc && faddr == ft->fault_last_addr) {
            if (++ft->fault_rep >= 8) {
                tp("["); tdec(g_my_pid);
                tp("] the same guest fault 8 times: rip="); thex(r->__rip);
                tp(" addr="); thex(faddr);
                tp(" -- giving up\n"); tflush();
                ilx_raw1(ILX_CLASS_UNIX | ILX_SYS_exit, 128 + sig);
                for (;;) { }
            }
        } else { ft->fault_last_pc = r->__rip; ft->fault_last_addr = faddr; ft->fault_rep = 1; }
    }

    if (g_trace) {                     /* name it even when a handler takes it */
        tp("[ilx] fault "); tdec(sig);
        tp(" in "); tp(was_in_runtime ? "the runtime" : "guest code");
        tp(": rip="); thex(r->__rip);
        tp(" addr="); thex((uint64_t)(uintptr_t)si->si_addr);
        tp(" handler="); thex(ilx_sig_handler_for(sinfo.lx_sig));
        tp("\n"); tflush();
        /* Which mapping is which side of the fault in?  A SIGBUS on an
           instruction fetch is what an NX page looks like on Darwin, and the
           prot/path of the mapping says so at a glance. */
        for (int w = 0; w < 2; w++) {
            uint64_t a = w ? r->__rip : (uint64_t)(uintptr_t)si->si_addr;
            int mp; uint64_t mo; const char *mpath;
            tp(w ? "      rip  in: " : "      addr in: ");
            if (ilx_maps_lookup(a, &mp, &mo, &mpath))
                { tp("[prot="); tdec(mp); tp(" off="); thex(mo); tp(" ");
                  tp(mpath && *mpath ? mpath : "(anon)"); tp("]"); }
            else tp("(unmapped)");
            tp("\n"); tflush();
        }
        { tp("      rip words:");
          for (int i = -1; i < 3; i++) {
              uint64_t v;
              if (ilx_mem_read((r->__rip & ~7ULL) + (uint64_t)(i * 8), &v) == 0)
                  { tp(" "); thex(v); }
              else tp(" <bad>");
          }
          tp("\n"); tflush();
        }
        { tp("      stack@"); thex(r->__rsp); tp(":");
          for (int i = 0; i < 32; i++) {
              uint64_t v;
              if (ilx_mem_read((r->__rsp & ~7ULL) + (uint64_t)(i * 8), &v) == 0)
                  { tp(" "); thex(v); }
              else { tp(" <bad>"); break; }
          }
          tp("\n"); tflush();
        }
        /* Full register set, and the first words at %rdi: when the fault is a
           NULL field inside a data structure (gcc's bitmap_set_bit, for
           example) the argument pointer and its contents say which object it
           was, and the argument list says why. */
        tp("      regs: rax="); thex(r->__rax);
        tp(" rbx="); thex(r->__rbx);
        tp(" rcx="); thex(r->__rcx);
        tp(" rdx="); thex(r->__rdx);
        tp(" rsi="); thex(r->__rsi);
        tp(" rdi="); thex(r->__rdi);
        tp(" rbp="); thex(r->__rbp);
        tp(" r8="); thex(r->__r8);
        tp(" r9="); thex(r->__r9);
        tp(" r10="); thex(r->__r10);
        tp(" r11="); thex(r->__r11);
        tp(" r12="); thex(r->__r12);
        tp(" r13="); thex(r->__r13);
        tp(" r14="); thex(r->__r14);
        tp(" r15="); thex(r->__r15);
        tp("\n");
        if (r->__rdi >= 0x10000 && r->__rdi < 0x800000000000ULL) {
            tp("      [rdi]:");
            for (int i = 0; i < 4; i++) {
                uint64_t v;
                if (ilx_mem_read((r->__rdi & ~7ULL) + (uint64_t)(i * 8), &v) == 0)
                    { tp(" "); thex(v); }
                else tp(" <bad>");
            }
            tp("\n");
        }
        /* A fault inside a lookup (a bitmap's splay tree, for instance) means
           the object the lookup started from was corrupted.  Find it: scan the
           guest stack for a word V whose field at +8 equals the value just
           loaded (%rdi), and print V and its first four words.  If V is the
           bitmap head, whether the other fields are still sane says whether a
           single field was overwritten or the whole object was reused. */
        if (r->__rdi >= 0x10000 && r->__rdi < 0x800000000000ULL &&
            r->__rsp >= 0x10000 && r->__rsp < 0x800000000000ULL) {
            uint64_t lim = r->__rsp + (256 << 10);
            for (uint64_t sp2 = r->__rsp & ~7ULL; sp2 < lim; sp2 += 8) {
                uint64_t v, f1;
                if (ilx_mem_read(sp2, &v) != 0) break;      /* unmapped stack top */
                if (v < 0x10000 || v >= 0x800000000000ULL) continue;
                if (ilx_mem_read(v + 8, &f1) != 0 || f1 != r->__rdi) continue;
                tp("      object@"); thex(v); tp(":");
                for (int i = 0; i < 4; i++) {
                    uint64_t w; tp(" ");
                    if (ilx_mem_read(v + (uint64_t)(i * 8), &w) == 0) thex(w);
                    else tp("<bad>");
                }
                tp("\n"); tflush();
                break;
            }
        }
        tflush();
    }

    /* A fault inside the runtime itself (or while building a frame) must not be
       handed to a guest handler: the context it would resume into is ours. */
    if (!was_in_runtime && sinfo.lx_sig && ilx_ptrace_traced() && uc) {
        /* Linux stops a traced process on a synchronous fault and lets the
           tracer decide whether the signal is delivered; the faulting
           instruction stays pending.  gdb's NX self-test expects exactly
           this stop (with SIGSEGV, see above) before it kills the probe. */
        int rsig = ilx_ptrace_fault_stop(uc, sinfo.lx_sig);
        if (rsig) {
            /* The tracer resumed with the signal: deliver it now, at the
               point of the fault, as Linux would.  SIGKILL and SIGSTOP are
               not deliverable through a handler; take the kill path. */
            if (rsig == 9 /*SIGKILL*/ || rsig == 19 /*SIGSTOP*/) {
                int d = ilx_sig_lx_to_darwin(rsig);
                if (d) ilx_raw3(ILX_CLASS_UNIX | 37 /*kill*/,
                                ilx_raw0(ILX_CLASS_UNIX | 20), (long)d, 0);
            } else {
                ilx_siginfo d;
                memset(&d, 0, sizeof d);
                d.lx_sig = rsig;              /* code 0 = SI_USER */
                if (!ilx_sig_in_delivery() && ilx_sig_deliver(&d, uc, 0) == 0) {
                    ft->fault_depth = depth;
                    uint64_t back = ilx_thread_guest_tp(guest_rsp);
                    if (!back) back = ilx_guest_tp;
                    if (back) ilx_gs_base_set(back);
                    ilx_runtime_leave();
                    return;
                }
                ilx_raw1(ILX_CLASS_UNIX | ILX_SYS_exit, 128 + rsig);
                for (;;) { }
            }
        }
        ft->fault_depth = depth;
        uint64_t back = ilx_thread_guest_tp(guest_rsp);
        if (!back) back = ilx_guest_tp;
        if (back) ilx_gs_base_set(back);
        ilx_runtime_leave();
        return;                    /* suppressed: retry the instruction */
    }

    if (!was_in_runtime && sinfo.lx_sig &&
        ilx_sig_deliver(&sinfo, uc, 1 /* a synchronous fault is never blocked */) == 0) {
        ft->fault_depth = depth;
        uint64_t back = ilx_thread_guest_tp(guest_rsp);
        if (!back) back = ilx_guest_tp;
        if (back) ilx_gs_base_set(back);
        ilx_runtime_leave();
        return;
    }

    tp("["); tdec(g_my_pid); tp("] ");
    if (was_in_runtime) tp("fault in the RUNTIME, not the guest: ");
    else tp("guest ");
    tp(sig == SIGBUS ? "SIGBUS" : (sig == SIGILL ? "SIGILL" :
                                   (sig == SIGFPE ? "SIGFPE" : "SIGSEGV")));
    tp(" at rip="); thex(r->__rip);
    tp(" addr="); thex((uint64_t)(uintptr_t)si->si_addr);
    tp("\n    rax="); thex(r->__rax);
    tp(" rbx="); thex(r->__rbx);
    tp(" rcx="); thex(r->__rcx);
    tp(" rdi="); thex(r->__rdi);
    tp(" rsi="); thex(r->__rsi);
    tp(" rsp="); thex(r->__rsp);
    tp(" rbp="); thex(r->__rbp);
    /* Only from an address that could be code, and only in the outermost report:
       at rip=0 this reads 0xfffffffffffffff8..0x10, which is unmapped, so the
       *report* faults -- the hang, hiding its own cause. */
    if (!depth && r->__rip >= 0x20000 && r->__rip < 0x800000000000ULL) {
        tp("\n    bytes @rip-8:");
        for (int i = -8; i < 16; i++) { tp(" "); thex(*(unsigned char *)(uintptr_t)(r->__rip + i)); }
    }
    /* Where we came from.  A fault reported as "in the guest" can still be one
       of *our* calls into Darwin (the abort above only knows whether the trap
       handler is on the stack, and during startup it is not).  The word at %rsp
       is the return address of the faulting call, so it names the caller: guest
       code lives at 0x400000 / 0x7f0000000000, our runtime at 0x10000..0x2d000,
       and Darwin above 0x7fff0000000000. */
    if (!depth && r->__rsp >= 0x10000 && r->__rsp < 0x800000000000ULL) {
        uint64_t *sp = (uint64_t *)(uintptr_t)r->__rsp;
        tp("\n    at rsp:");
        for (int i = 0; i < 8; i++) { tp(" "); thex(sp[i]); }
        uint64_t bp = r->__rbp;
        tp("\n    frames:");
        for (int i = 0; i < 6; i++) {
            /* only ever walk up the page range the live stack must occupy */
            if (bp < r->__rsp || bp > r->__rsp + (64 << 10) || (bp & 7)) break;
            uint64_t *fr = (uint64_t *)(uintptr_t)bp;
            tp(" "); thex(fr[1]);
            if (fr[0] <= bp) break;
            bp = fr[0];
        }
    }
    tp("\n"); tflush();
    ilx_gs_dump();
    ilx_raw1(ILX_CLASS_UNIX | ILX_SYS_exit, 128 + sig);
    for (;;) { }
}
#endif /* __aarch64__ */

void ilx_trap_install(ilx_image *img)
{
    (void)img;
    g_my_pid = ilx_raw0(ILX_CLASS_UNIX | 20 /* getpid */);

    /* The runtime's own alt stack first: every handler below runs on it, so a
       guest that faults with a wrecked %rsp still gets reported properly.  It
       also means the SIGTRAP handler no longer borrows the guest's stack, which
       used to clobber up to a hundred bytes below the guest's %rsp on every
       syscall. */
    ilx_sig_init();

    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_sigaction = ilx_trap;
    sa.sa_flags = SA_SIGINFO | SA_NODEFER | SA_ONSTACK;
    /* Everything else stays blocked while we translate a syscall, so a signal
       that arrives mid-syscall is delivered on the way back out -- with the
       guest's post-syscall context, which is the moment Linux would pick too. */
    if (sigaction(SIGTRAP, &sa, NULL) != 0) {
        ilx_rt_puts("[ilx] cannot install SIGTRAP handler\n");
        ilx_raw1(ILX_CLASS_UNIX | ILX_SYS_exit, 1);
    }
    struct sigaction fa;
    memset(&fa, 0, sizeof fa);
    fa.sa_sigaction = ilx_fault;
    /* SA_NODEFER: the reporter reads guest memory, and a read of memory that
       is not there must be able to arrive as a nested SIGSEGV so the probe in
       ilx_mem_read() can longjmp back.  Without it the synchronous fault stays
       blocked and the handler hangs instead of reporting. */
    fa.sa_flags = SA_SIGINFO | SA_ONSTACK | SA_NODEFER;
    sigaction(SIGSEGV, &fa, NULL);
    sigaction(SIGBUS,  &fa, NULL);
    sigaction(SIGILL,  &fa, NULL);
    sigaction(SIGFPE,  &fa, NULL);
#ifdef ILX_IOS
    (void)ilx_ios_va_ceiling();
#endif
}

int ilx_trace_on(void) { return g_trace; }

void ilx_trap_set_verbose(int v) { g_verbose = v; }

/* The loader tells us where the guest image ends; brk() starts there, the same
   place Linux would put it. */
void ilx_heap_init(void) { heap_init(); }
