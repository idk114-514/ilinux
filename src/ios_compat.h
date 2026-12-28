#pragma once
/*
 * ios_compat.h -- iOS SDK shims for the arm64 runtime.
 *
 * Two macOS-only SDK headers are used by the upstream (macOS arm64) code:
 *   - mach/mach_vm.h : the iOS SDK ships it as `#error mach_vm.h unsupported`
 *     even though the mach_vm_* traps exist on iOS;
 *   - libproc.h      : not shipped for iOS, but proc_pidinfo() is exported.
 * And pthread_jit_write_protect_np is marked unavailable on iOS (there is no
 * MAP_JIT there, so the call is a no-op unless the symbol happens to exist).
 */
#include <mach/mach.h>
#include <mach/vm_region.h>
#include <mach/vm_types.h>
#include <sys/types.h>
#include <sys/sysctl.h>
#include <dlfcn.h>
#include <errno.h>
#include <sys/mman.h>
#include <unistd.h>
#include <string.h>
#include <stdio.h>
#include <stdlib.h>

#ifdef __aarch64__
#define ILX_IOS_PAGE_MASK 0x3fffULL
#else
#define ILX_IOS_PAGE_MASK 0xfffULL
#endif
#define ILX_IOS_PAGE_SIZE (ILX_IOS_PAGE_MASK + 1ULL)

#ifdef ILX_IOS
#ifdef __cplusplus
extern "C" {
#endif

kern_return_t mach_vm_region(vm_map_t target_task, mach_vm_address_t *address,
                             mach_vm_size_t *size, vm_region_flavor_t flavor,
                             vm_region_info_t info, mach_msg_type_number_t *infoCnt,
                             mach_port_t *object_name);
kern_return_t mach_vm_allocate(vm_map_t target_task, mach_vm_address_t *address,
                               mach_vm_size_t size, int flags);
kern_return_t mach_vm_deallocate(vm_map_t target_task, mach_vm_address_t address,
                                 mach_vm_size_t size);
kern_return_t mach_vm_protect(vm_map_t target_task, mach_vm_address_t address,
                              mach_vm_size_t size, boolean_t set_max,
                              vm_prot_t new_prot);
kern_return_t mach_vm_behavior_set(vm_map_t target_task, mach_vm_address_t address,
                                   mach_vm_size_t size, vm_behavior_t new_behavior);
kern_return_t mach_vm_remap(vm_map_t target_task, mach_vm_address_t *target_address,
                            mach_vm_size_t size, mach_vm_offset_t mask, int flags,
                            vm_map_t src_task, mach_vm_address_t src_address,
                            boolean_t copy, vm_prot_t *cur_protection,
                            vm_prot_t *max_protection, vm_inherit_t inheritance);

int proc_pidinfo(int pid, int flavor, uint64_t arg, void *buffer, int buffersize);

#ifdef __cplusplus
}
#endif
#else
#include <mach/mach_vm.h>
#include <libproc.h>
#endif

/* Set a SAFE, high-watermarked per-process iOS XNU jetsam ceiling AND low jetsam
 * priority for ilinux-ios child processes.
 *
 * Key safety mechanism against iOS kernel panics (launchd SIGABRT):
 *   1. Explicitly lower this child's jetsam priority to JETSAM_PRIORITY_BACKGROUND
 *      (30) -- far below iLinux.app (FOREGROUND=100), SpringBoard (HOME=160), and
 *      system daemons (CRITICAL=190).  If the device ever hits real physical+
 *      compressed RAM exhaustion, XNU Jetsam kills ONLY the runaway Linux process
 *      first and NEVER touches SpringBoard or launchd.
 *   2. Set both active and inactive limits to total_mb + 2048 MB (e.g. ~6 GB on
 *      4 GB iPhones) as soft highwatermarks (attr=0, matching jetsamctl) so heavy
 *      apps like GIMP opening 300 MB PSDs (~1.8-2.4 GB compressed footprint) are
 *      never prematurely killed at the old 1.8 GB inactive cap. */
static inline void ilx_ios_raise_jetsam(void) {
#ifdef ILX_IOS
    typedef int (*ilx_memstatus_fn)(uint32_t, int32_t, uint32_t, void *, size_t);
    struct ilx_memprio_props {
        int32_t  priority;
        uint64_t user_data;
    };
    struct ilx_memlimit_props {
        int32_t  memlimit_active;
        uint32_t memlimit_active_attr;
        int32_t  memlimit_inactive;
        uint32_t memlimit_inactive_attr;
    };
    uint64_t memsize = 0;
    size_t sz = sizeof memsize;
    int32_t total_mb = 3800;
    if (sysctlbyname("hw.memsize", &memsize, &sz, NULL, 0) == 0 && memsize > 0) {
        total_mb = (int32_t)(memsize / (1024ULL * 1024ULL));
    }
    int32_t limit_mb = total_mb + 2048; /* e.g. ~6 GB on 4 GB iPhone (leverages XNU RAM compressor) */
    if (limit_mb < 4096) limit_mb = 4096;

    const char *env = getenv("ILX_JETSAM_MB");
    if (env && env[0]) {
        int32_t v = (int32_t)atoi(env);
        if (v <= 0) return;
        limit_mb = v;
        if (limit_mb > total_mb + 4096) limit_mb = total_mb + 4096;
    } else {
        const char *ml = getenv("ILX_MEM_LIMIT_MB");
        int32_t soft_mb = (ml && ml[0]) ? (int32_t)atoi(ml) : 0;
        if (soft_mb + 1024 > limit_mb) {
            limit_mb = soft_mb + 1024;
            if (limit_mb > total_mb + 4096) limit_mb = total_mb + 4096;
        }
    }
    int32_t inactive_mb = limit_mb; /* priority=30 uses inactive limit; never shrink below active */

    ilx_memstatus_fn fn = (ilx_memstatus_fn)dlsym(RTLD_DEFAULT, "memorystatus_control");
    if (!fn) return;
    pid_t me = getpid();

    /* Step 1: Put guest process in JETSAM_PRIORITY_BACKGROUND (30) -- above IDLE (0)
       so it isn't evicted when RAM is free, but well below Foreground (100) /
       SpringBoard (160) / system daemons (190) so Jetsam kills only the guest on OOM. */
    struct ilx_memprio_props prio;
    prio.priority  = 30; /* JETSAM_PRIORITY_BACKGROUND */
    prio.user_data = 0;
    (void)fn(2 /* MEMORYSTATUS_CMD_SET_PRIORITY_PROPERTIES */, (int32_t)me, 0, &prio, sizeof prio);

    /* Step 2: Apply high active/inactive soft highwatermark limits (attr=0) so GIMP/
       Blender/Firefox can use compressed RAM headroom without per-process SIGKILL. */
    struct ilx_memlimit_props props;
    props.memlimit_active        = limit_mb;
    props.memlimit_active_attr   = 0; /* soft highwatermark (jetsamctl style) */
    props.memlimit_inactive      = inactive_mb;
    props.memlimit_inactive_attr = 0; /* soft highwatermark */
    (void)fn(7 /* MEMORYSTATUS_CMD_SET_MEMLIMIT_PROPERTIES */, (int32_t)me, 0, &props, sizeof props);
#endif
}

/* XNU's struct proc_taskinfo (libproc.h is macOS-only). Layout must match. */
#define ILX_PROC_PIDTASKINFO 4
struct ilx_proc_taskinfo {
    uint64_t pti_virtual_size;
    uint64_t pti_resident_size;
    uint64_t pti_total_user;
    uint64_t pti_total_system;
    uint64_t pti_threads_user;
    uint64_t pti_threads_system;
    int32_t pti_policy;
    int32_t pti_faults;
    int32_t pti_pageins;
    int32_t pti_cow_faults;
    int32_t pti_messages_sent;
    int32_t pti_messages_received;
    int32_t pti_syscalls_mach;
    int32_t pti_syscalls_unix;
    int32_t pti_csw;
    int32_t pti_threadnum;
    int32_t pti_numrunning;
    int32_t pti_priority;
};

/* iOS kills the process on mmap(MAP_FIXED) at these addresses (measured: a
 * plain PROT_NONE reservation at 0x400000000 dies with SIGKILL), while
 * mach_vm_allocate(VM_FLAGS_FIXED) succeeds. Map a fixed anonymous range the
 * way the kernel wants. Replaces any existing mapping, like MAP_FIXED. */
/* Is [addr, addr+len) already fully covered by existing VM regions? */
static inline int ilx_ios_full_mapped(uint64_t addr, uint64_t len) {
    uint64_t cur = addr & ~ILX_IOS_PAGE_MASK;
    uint64_t end = (addr + len + ILX_IOS_PAGE_MASK) & ~ILX_IOS_PAGE_MASK;
    while (cur < end) {
        mach_vm_address_t q = cur;
        mach_vm_size_t qs = 0;
        vm_region_basic_info_data_64_t info;
        mach_msg_type_number_t cnt = VM_REGION_BASIC_INFO_COUNT_64;
        mach_port_t obj = MACH_PORT_NULL;
        if (mach_vm_region(mach_task_self(), &q, &qs, VM_REGION_BASIC_INFO_64,
                           (vm_region_info_t)&info, &cnt, &obj) != KERN_SUCCESS)
            return 0;
        if (q > cur) return 0;
        uint64_t next = q + qs;
        if (next <= cur) return 0;
        cur = next;
    }
    return 1;
}

static inline void *ilx_ios_map_fixed_ex(uint64_t addr, size_t len, int prot, int allow_overwrite) {
    mach_vm_address_t a = addr;
    mach_vm_size_t s = len;
    int fresh_alloc = 0;
    if (allow_overwrite && ilx_ios_full_mapped(addr, len)) {
        /* Already mapped: reuse it (deallocate+reallocate of dirty RX pages
           fails with KERN_NO_SPACE on iOS, and OVERWRITE kills). */
        a = addr;
        goto protect;
    }
    kern_return_t kr = mach_vm_allocate(mach_task_self(), &a, s, VM_FLAGS_FIXED);
    if (kr != KERN_SUCCESS) {
        if (getenv("ILX_MMAPDBG"))
            dprintf(2, "[mf] fixed %llx+%llx ov=%d -> kr=%d\n",
                    (unsigned long long)addr, (unsigned long long)len, allow_overwrite, (int)kr);
        if (!allow_overwrite) {
            errno = (kr == KERN_NO_SPACE) ? EEXIST : ENOMEM;
            return MAP_FAILED;
        }
        /* MAP_FIXED replaces what is there: VM_FLAGS_OVERWRITE does exactly
           that in one call. Never call mach_vm_deallocate() blindly first --
           on iOS that KILLS the process (measured, even for an unmapped
           address). */
        a = addr;
        kr = mach_vm_allocate(mach_task_self(), &a, s, VM_FLAGS_FIXED | 0x4000 /* VM_FLAGS_OVERWRITE */);
        if (getenv("ILX_MAPDBG")) dprintf(2, "[mf] overwrite %llx+%llx -> kr=%d\n", (unsigned long long)addr, (unsigned long long)len, (int)kr);
        if (kr != KERN_SUCCESS) {
            errno = ENOMEM;
            return MAP_FAILED;
        }
    } else {
        fresh_alloc = 1;
    }
protect:;
    vm_prot_t vp = VM_PROT_NONE;
    if (prot & PROT_READ) vp |= VM_PROT_READ;
    if (prot & PROT_WRITE) vp |= VM_PROT_WRITE;
    if (prot & PROT_EXEC) vp |= VM_PROT_EXECUTE;
    if (mach_vm_protect(mach_task_self(), a, s, FALSE, vp) != KERN_SUCCESS) {
        if (fresh_alloc) mach_vm_deallocate(mach_task_self(), a, s);
        errno = EACCES;
        return MAP_FAILED;
    }
    return (void *)(uintptr_t)a;
}

static inline void *ilx_ios_map_fixed(uint64_t addr, size_t len, int prot) {
    return ilx_ios_map_fixed_ex(addr, len, prot, 1);
}

/* Generic mmap() replacement: MAP_FIXED goes through the mach shim (iOS kills
 * the process on mmap(MAP_FIXED) -- see ilx_ios_map_fixed). File-backed fixed
 * mappings are emulated as anon memory filled with pread(), which is what the
 * loader/guest mmap paths do anyway. */
#undef mmap
static inline void *ilx_ios_mmap(void *addr, size_t len, int prot, int flags, int fd, off_t off) {
    if (!(flags & MAP_FIXED)) return mmap(addr, len, prot, flags, fd, off);
    void *p;
    if (fd < 0) {
        p = ilx_ios_map_fixed((uint64_t)(uintptr_t)addr, len, prot);
        return p;
    }
    p = ilx_ios_map_fixed((uint64_t)(uintptr_t)addr, len, PROT_READ | PROT_WRITE);
    if (p == MAP_FAILED) return MAP_FAILED;
    char *d = (char *)p;
    size_t done = 0;
    while (done < len) {
        ssize_t n = pread(fd, d + done, len - done, (off_t)(off + (off_t)done));
        if (n <= 0) break;
        done += (size_t)n;
    }
    if (done < len) memset(d + done, 0, len - done);
    if (prot != (PROT_READ | PROT_WRITE) && mprotect(p, len, prot) != 0) return MAP_FAILED;
    return p;
}
#ifdef ILX_IOS
#define mmap ilx_ios_mmap
#endif

/* iOS kills the process on munmap() of an unmapped range (measured). Linux
 * allows it, so walk the region map and only drop what is actually mapped. */
static inline int ilx_ios_munmap(uint64_t addr, uint64_t len) {
    if (len == 0) return 0;
#ifndef ILX_IOS
    return munmap((void *)(uintptr_t)addr, (size_t)len);
#else
    uint64_t cur = addr & ~ILX_IOS_PAGE_MASK;
    uint64_t end = (addr + len + ILX_IOS_PAGE_MASK) & ~ILX_IOS_PAGE_MASK;
    while (cur < end) {
        mach_vm_address_t q = cur;
        mach_vm_size_t qs = 0;
        vm_region_basic_info_data_64_t info;
        mach_msg_type_number_t cnt = VM_REGION_BASIC_INFO_COUNT_64;
        mach_port_t obj = MACH_PORT_NULL;
        if (mach_vm_region(mach_task_self(), &q, &qs, VM_REGION_BASIC_INFO_64,
                           (vm_region_info_t)&info, &cnt, &obj) != KERN_SUCCESS)
            break;
        if (q >= end) break;
        uint64_t lo = q > cur ? q : cur;
        uint64_t hi = (q + qs) < end ? (q + qs) : end;
        if (hi > lo) mach_vm_deallocate(mach_task_self(), lo, hi - lo);
        uint64_t next = q + qs;
        if (next <= cur) break;
        cur = next;
    }
    return 0;
#endif
}

/* Guest-facing mmap (trap.c uses the raw Darwin mmap syscall). On iOS a
 * MAP_FIXED mapping -- anonymous or file-backed, as ld.so does for segments --
 * must go through mach_vm_allocate; the raw syscall fails or even kills the
 * process. When allow_overwrite == 0 (for non-LX_MAP_FIXED allocations placed
 * by ilx_mmap_region or hinted by the guest), an occupied range returns
 * -EEXIST instead of overwriting an existing mapping. */
static inline long ilx_ios_guest_mmap_ex(uint64_t addr, uint64_t len, int prot, int flags,
                                         int fd, uint64_t off, int allow_overwrite) {
#ifndef ILX_IOS
    if ((flags & MAP_FIXED) && !allow_overwrite) {
        /* Non-overwriting fixed placement: probe with hint first or verify unmapped. */
        void *r = mmap((void *)(uintptr_t)addr, (size_t)len, prot, flags & ~MAP_FIXED, fd, (off_t)off);
        if (r == MAP_FAILED) return -(long)(errno ? errno : ENOMEM);
        if ((uintptr_t)r != (uintptr_t)addr) {
            munmap(r, (size_t)len);
            return -EEXIST;
        }
        return (long)(uintptr_t)r;
    }
    void *r = mmap((void *)(uintptr_t)addr, (size_t)len, prot, flags, fd, (off_t)off);
    if (r == MAP_FAILED) return -(long)(errno ? errno : ENOMEM);
    return (long)(uintptr_t)r;
#else
    int dbg = getenv("ILX_MMAPDBG") != NULL;
#ifdef ILX_IOS
    /* MAP_SHARED must remain a genuine kernel mapping: a mach_vm_allocate
       region is private and becomes copy-on-write after fork (the Guest's
       shared-memory tests: fork-shared). Use the plain mmap with the address
       as a hint. */
    if (flags & MAP_SHARED) {
        void *r = ilx_ios_mmap((void *)(uintptr_t)addr, (size_t)len, prot, flags & ~MAP_FIXED,
                               fd, (off_t)off);
        if (r == MAP_FAILED) {
            int e = errno ? errno : ENOMEM;
            if (dbg) dprintf(2, "[gmmap] SHARED %llx+%llx p=%d f=%x fd=%d -> FAIL e=%d\n",
                             (unsigned long long)addr, (unsigned long long)len, prot, flags, fd, e);
            return -(long)e;
        }
        if ((flags & MAP_FIXED) && (uintptr_t)r != (uintptr_t)addr) {
            munmap(r, (size_t)len);
            if (dbg) dprintf(2, "[gmmap] SHARED fixed at %llx unavailable (got %p)\n",
                             (unsigned long long)addr, r);
            return -(long)EINVAL;
        }
        if (dbg) dprintf(2, "[gmmap] SHARED %llx+%llx p=%d f=%x fd=%d -> %p\n",
                         (unsigned long long)addr, (unsigned long long)len, prot, flags, fd, r);
        return (long)(uintptr_t)r;
    }
#endif
    if (!(flags & MAP_FIXED)) {
        void *r = ilx_ios_mmap((void *)(uintptr_t)addr, (size_t)len, prot, flags, fd, (off_t)off);
        if (dbg) dprintf(2, "[gmmap] %llx+%llx p=%d f=%x fd=%d off=%llx -> %p e=%d\n",
                         (unsigned long long)addr, (unsigned long long)len, prot, flags, fd,
                         (unsigned long long)off, r, r == MAP_FAILED ? errno : 0);
        if (r == MAP_FAILED) return -(long)(errno ? errno : ENOMEM);
        return (long)(uintptr_t)r;
    }
    if (fd < 0) {
        int reuse = allow_overwrite ? ilx_ios_full_mapped(addr, len) : 0;
        void *r = ilx_ios_map_fixed_ex(addr, (size_t)len, prot, allow_overwrite);
        if (r != MAP_FAILED && reuse && (prot & PROT_WRITE)) memset(r, 0, len);
        if (dbg) dprintf(2, "[gmmap] FIXED %llx+%llx p=%d anon ov=%d reuse=%d -> %p e=%d\n",
                         (unsigned long long)addr, (unsigned long long)len, prot, allow_overwrite,
                         reuse, r, r == MAP_FAILED ? errno : 0);
        if (r == MAP_FAILED) return -(long)(errno ? errno : ENOMEM);
        return (long)(uintptr_t)r;
    }
    void *p = ilx_ios_map_fixed_ex(addr, (size_t)len, PROT_READ | PROT_WRITE, allow_overwrite);
    if (p == MAP_FAILED) {
        int e = errno ? errno : ENOMEM;
        if (dbg) dprintf(2, "[gmmap] FIXED file alloc fail %llx ov=%d e=%d\n",
                         (unsigned long long)addr, allow_overwrite, e);
        return -(long)e;
    }
    char *d = (char *)p;
    size_t done = 0;
    while (done < len) {
        ssize_t n = pread(fd, d + done, len - done, (off_t)(off + done));
        if (n <= 0) break;
        done += (size_t)n;
    }
    if (done < len) memset(d + done, 0, len - done);
    int mr = (prot != (PROT_READ | PROT_WRITE)) ? mprotect(p, len, prot) : 0;
    if (dbg) dprintf(2, "[gmmap] FIXED file %llx+%llx p=%d fd=%d off=%llx ov=%d read=%zu mprot=%d e=%d\n",
                     (unsigned long long)addr, (unsigned long long)len, prot, fd,
                     (unsigned long long)off, allow_overwrite, done, mr, mr ? errno : 0);
    if (mr != 0) {
        int e = errno ? errno : EACCES;
        if (!allow_overwrite) {
            mach_vm_size_t s = ((mach_vm_size_t)len + ILX_IOS_PAGE_MASK) & ~ILX_IOS_PAGE_MASK;
            if (s == 0) s = ILX_IOS_PAGE_SIZE;
            mach_vm_deallocate(mach_task_self(), (mach_vm_address_t)(uintptr_t)p, s);
        }
        return -(long)e;
    }
    return (long)(uintptr_t)p;
#endif
}

static inline long ilx_ios_guest_mmap(uint64_t addr, uint64_t len, int prot, int flags,
                                      int fd, uint64_t off) {
    return ilx_ios_guest_mmap_ex(addr, len, prot, flags, fd, off, 1);
}

/* pthread_jit_write_protect_np is unavailable on iOS. There is no MAP_JIT
 * there, so the runtime's JIT regions are plain RWX pages and the toggle is a
 * no-op; resolve the symbol lazily in case a future iOS exposes it. */
static inline void ilx_jit_write_protect(int enable) {
    static int (*fn)(int);
    static int looked;
    if (!looked) {
        fn = (int (*)(int))(void *)dlsym(RTLD_DEFAULT, "pthread_jit_write_protect_np");
        looked = 1;
    }
    if (fn) fn(enable);
}
