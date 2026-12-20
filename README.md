# ilinux

A pure userland **Linux x86_64 ELF ABI compatibility layer** for Intel macOS — **no VM, no hypervisor, no kernel extension (kext)**.

`ilinux` loads unmodified Linux x86_64 ELF binaries directly into a macOS process, rewrites `syscall` and `%fs` TLS instructions on the fly, and translates Linux system calls and filesystem semantics onto Darwin. It builds and runs across a wide span of Intel macOS versions, from **OS X 10.8 Mountain Lion** through **macOS 13+ (Xcode 14/15+)**.

---

## Features & Compatibility

- **Wide macOS support**: Builds cleanly with both legacy OS X 10.8 SDK (`xcrun make`) and modern Xcode / Command Line Tools (`-Wl,-ld_classic`, `-Wl,-no_fixup_chains`, `__ILX_LOW` reservation, `_ilx_fork_resume` bypassing macOS 11+ `sigreturn` token checks, `%gs` pointer-mangling safe `setjmp`/`longjmp`).
- **Distro-agnostic x86_64 Linux guests**: Works with both **glibc** and **musl** root filesystems — dynamically reads `PT_INTERP` from each ELF rather than hardcoding a loader.
  - Verified with **Debian 13 (trixie, glibc 2.41)**: `apt-get` (HTTP & HTTPS), `dpkg`, `gcc`/`g++`, `python3`, `node` v20, `strace`, `x11-apps` (`xeyes`).
  - Verified with **Alpine Linux 3.25 (musl)**: `busybox`, `apk` (HTTPS), `curl` (HTTP/2), `python3` 3.14 (including musl `pthread_create` multithreading & `subprocess`).
- **Near-native compute speed + fast vDSO**:
  - Guest CPU instructions execute natively on the Intel CPU (no JIT/interpreter).
  - Synthetic 1-page Linux **vDSO** (`clock_gettime`, `gettimeofday`, `time`, `getcpu` via invariant `RDTSC`, with both SysV `DT_HASH` and `DT_VERDEF` `"LINUX_2.6"`) cuts `clock_gettime` latency from ~13.6 µs down to **~14 ns** (~970× faster).
  - Zero-`%gs`-swap fast path for common syscalls (`getpid`, `gettid`, `getuid`/`getgid`, `lseek`, `read`/`write`, `pread64`/`pwrite64`, `readv`/`writev`).
- **Rich Linux kernel emulation**:
  - **Filesystem**: Virtual root (`ILX_ROOT`), root-jailed absolute & relative symlink resolution (preserving `ELOOP`, `O_NOFOLLOW`, `AT_SYMLINK_NOFOLLOW`), case-insensitive APFS/HFS+ collision mangling (`.ilxcase-*`), synthetic `/proc`, explicit `/host` escape hatch, and working-directory sharing.
  - **Concurrency & IPC**: `fork`/`vfork`/`clone`/`clone3`, pthreads up to **1024** threads, `futex`, `epoll`/`ppoll`/`pselect6` (backed by `kqueue`), `eventfd`, `timerfd`, `signalfd`, `inotify`, POSIX timers, `memfd_create` + seals, `splice`/`tee`, and hybrid **System V SHM** (`shmget`/`shmat`/`shmctl`/`shmdt` — native Darwin SHM with automatic file-backed fallback beyond macOS limits).
  - **Signals, TTY & Debugging**: Full Linux signal frames & `rt_sigreturn`, PTYs (`openpty`/`TIOCGPTN`), `ptrace` (enough to run Linux `strace` and `gdb`).
  - **Networking & GUI**: Linux-to-Darwin socket/errno translation (TCP/UDP/Unix/IPv6/HTTPS), plus automatic **X11 / XQuartz** (`/tmp/.X11-unix/X*`, launchd sockets, `XAUTHORITY`) and VirGL socket forwarding.

---

## Building

Requires Intel macOS with Xcode or Command Line Tools (`xcrun clang`).

```sh
# Modern macOS (10.15 – 13+, Xcode 14/15+)
make
cp build/ilinux ./ilinux

# OS X 10.8 Mountain Lion (Xcode 4/5)
xcrun make
cp build/ilinux ./ilinux

# Smoke test (static hello guest)
make check
```

> **Note on binary size**: `ilinux` links non-PIE at `0x10000` with a zero-file-size `__ILX_LOW` reservation segment at `0x400000..0x10000000` so non-PIE Linux binaries can occupy `0x400000` cleanly. Keep `CFLAGS` without `-g` so `__TEXT + __DATA` stays well below `0x400000`.

---

## Quick Start

### 1. Run with the default Debian rootfs (`./root`)

```sh
# Interactive shell
./ilinux /bin/sh

# Run Python, Node.js, GCC, or APT directly
./ilinux /usr/bin/python3 -c "import sys; print(sys.version)"
./ilinux /usr/bin/node -v
./ilinux /usr/bin/cc --version
./ilinux /usr/bin/apt-get update
```

### 2. Run with Alpine Linux (or any other x86_64 rootfs)

Point `ILX_ROOT` at any extracted Linux x86_64 rootfs directory:

```sh
# Download Alpine minirootfs (~3.7 MB)
mkdir -p alpine-root
curl -fsSL https://dl-cdn.alpinelinux.org/alpine/latest-stable/releases/x86_64/alpine-minirootfs-3.25.1-x86_64.tar.gz \
  | tar -xz -C alpine-root --exclude='./dev/*'
echo "nameserver 1.1.1.1" > alpine-root/etc/resolv.conf

# Boot Alpine shell and install packages via apk (HTTPS)
ILX_ROOT=./alpine-root ./ilinux /bin/sh
ILX_ROOT=./alpine-root ./ilinux /sbin/apk update
ILX_ROOT=./alpine-root ./ilinux /sbin/apk add --no-cache curl python3
```

### 3. Pre-patch binaries for faster startup (optional)

By default, `ilinux` patches `syscall` and `%fs` instructions in memory as each executable/shared library is mapped. You can pre-patch an entire rootfs on disk (reversible with `--unpatch`) to avoid repeated disassembly on startup:

```sh
ILX_ROOT=./alpine-root ./ilinux --patch ./alpine-root/lib ./alpine-root/usr/lib
# To restore original ELF bytes:
ILX_ROOT=./alpine-root ./ilinux --unpatch ./alpine-root/lib ./alpine-root/usr/lib
```

### 4. Run Linux GUI (X11) apps via XQuartz

1. Launch **XQuartz** on macOS (for OpenGL/GLX, start XQuartz with Indirect GLX enabled).
2. Run a Linux X11 app with `DISPLAY` set:

```sh
DISPLAY=:0 ./ilinux /usr/bin/xeyes
```

`ilinux` forwards both XQuartz launchd sockets and `/tmp/.X11-unix/X*` sockets (while still letting a guest-side `Xvnc`/`Xvfb` take precedence if started inside `$ILX_ROOT/tmp`), and native Darwin SysV SHM allows MIT-SHM acceleration with XQuartz.

---

## How It Works

1. **Address Space Setup (`main.c`, `loader.c`, `raw.S`)**
   `ilinux` is linked at `0x10000` and reserves `0x400000..0x10000000` via `__ILX_LOW` before `dyld` and `libmalloc` initialize. The ELF loader maps the guest executable, its `PT_INTERP` dynamic linker (at `0x7f0000000000`), a Linux initial stack + `auxv` (including `AT_SYSINFO_EHDR` pointing to the synthetic vDSO), and jumps to guest entry.

2. **Instruction Rewriting (`dis.c`, `hde/hde64.c`, `loader.c`)**
   Using the compact HDE64 decoder, executable code pages are scanned for:
   - `syscall` (`0f 05`) → patched to `int3; nop` (`cc 90`), trapped by `SIGTRAP` into `ilx_trap()`.
   - `%fs:` segment prefix (`64`, Linux TLS) → rewritten to `%gs:` (`65`), because Darwin reserves `%gs` for its own thread-local TCB and does not expose userland `%fs` base switching.

3. **TLS / `%gs` Switching & Syscall Dispatch (`gs.c`, `trap.c`, `raw.S`)**
   Guest threads run with `%gs` pointing to their Linux TCB. On a trapped syscall:
   - Fast-path syscalls (`getpid`, `gettid`, `read`/`write`, `pread`/`pwrite`, `lseek`, etc.) execute raw Darwin syscalls directly without swapping `%gs` or touching Darwin libc.
   - General syscalls swap `%gs` back to the Darwin TCB via `thread_fast_set_cthread_self64`, execute the translated handler in C, translate Darwin errnos to Linux errnos, and restore guest `%gs` on return.
   - Forked children resume via `_ilx_fork_resume` (restoring `FXSAVE`, `rflags`, and all GPRs) instead of returning through Darwin's `_sigtramp`/`sigreturn`, avoiding macOS 11+ `p_sigreturn_token` rejections.

4. **Filesystem Virtualization (`fs.c`, `proc.c`)**
   Paths inside `$ILX_ROOT` are walked component-by-component so absolute symlinks (such as `/usr/lib/ssl/cert.pem -> /etc/ssl/certs/ca-certificates.crt` or `/usr/bin/awk -> /etc/alternatives/awk -> /usr/bin/mawk`) stay jailed inside `$ILX_ROOT` instead of leaking to macOS `/`. Case collisions on HFS+/APFS are transparently stored under deterministic `.ilxcase-<fnv1a>-<name>` twins and decoded back in `getdents64`.

---

## Environment Variables

| Variable | Description |
| --- | --- |
| `ILX_ROOT` | Path to the Linux guest rootfs directory (default: `root`) |
| `ILX_NO_VDSO` | Set to disable the synthetic vDSO (`clock_gettime` falls back to trapped syscalls) |
| `ILX_TRACE` | Log every trapped Linux syscall and return value to stderr |
| `ILX_STRICT` | Abort on unimplemented syscalls instead of returning `-ENOSYS` |
| `ILX_VERBOSE` | Print loader, mapping, and runtime diagnostic messages |
| `ILX_SIGTRACE` | Trace signal delivery and `rt_sigreturn` |
| `ILX_SIGCHLD_DEBUG` | Trace `SIGCHLD` / `wait4` process-reaping events |
| `ILX_TTY_DEBUG` | Trace TTY / PTY `ioctl` translations |
| `ILX_MMAP_BASE` | Override the guest anonymous `mmap` base address (hex) |
| `ILX_BRK_BASE` | Override the guest `brk` heap base address (hex) |
| `DISPLAY` / `XAUTHORITY` | Forwarded to XQuartz for X11 GUI applications |

---

## Performance Snapshot (macOS 13, Intel x86_64)

| Operation | Latency | Notes |
| --- | --- | --- |
| `clock_gettime` | **~0.014 µs (14 ns)** | Synthetic vDSO (`RDTSC`), ~970× faster than trapped |
| `gettimeofday` | **~0.018 µs (18 ns)** | Synthetic vDSO (`RDTSC`) |
| `getpid` | **~7.5 µs** | Zero-`%gs`-swap fast path in `ilx_trap` |
| `pipe` read + write | **~7.9 µs** | Fast-path raw Darwin syscalls |
| Pure CPU compute | **~1.0× native** | Direct x86_64 execution |

---

## Source Layout

| File | Responsibility |
| --- | --- |
| [src/main.c](src/main.c) | CLI entry, `--patch`/`--unpatch`, address-space reservation, env setup |
| [src/loader.c](src/loader.c) | ELF64 loader, `PT_INTERP`, `auxv`/stack builder, runtime & offline patcher |
| [src/dis.c](src/dis.c), [src/hde/hde64.c](src/hde/hde64.c) | x86_64 decoder and `syscall` / `%fs` rewriter |
| [src/raw.S](src/raw.S) | Raw Darwin syscall stubs, `_ilx_fork_resume`, `__ILX_LOW`, vDSO machine code |
| [src/trap.c](src/trap.c) | `SIGTRAP` handler, fast-path dispatch, Linux syscall table |
| [src/vdso.c](src/vdso.c) | Synthetic 4 KB Linux `ET_DYN` vDSO builder and TSC calibration |
| [src/gs.c](src/gs.c) | `%gs` base management (`thread_fast_set_cthread_self64`) |
| [src/fs.c](src/fs.c) | Virtual rootfs, root-jailed symlink resolver, case-mangling, `stat`/`getdents64`/locks |
| [src/proc.c](src/proc.c) | Synthetic `/proc` (`/proc/self/*`, `cpuinfo`, `meminfo`, `mounts`, `stat`, etc.) |
| [src/thread.c](src/thread.c) | `clone`/`clone3` threading (up to 1024 slots) and `futex` wait queues |
| [src/sig.c](src/sig.c) | Linux signal translation, rt-signal queues, guest signal frames, altstacks |
| [src/net.c](src/net.c) | BSD/Linux socket, `sockaddr`, `cmsghdr`, `sockopt`, and errno translation |
| [src/epoll.c](src/epoll.c), [src/event.c](src/event.c) | `epoll`, `eventfd`, `poll`/`ppoll`, `select`/`pselect6` |
| [src/inotify.c](src/inotify.c), [src/timerfd.c](src/timerfd.c), [src/signalfd.c](src/signalfd.c), [src/posixtimer.c](src/posixtimer.c) | Linux fd-based notification & timer subsystems |
| [src/shm.c](src/shm.c) | Hybrid System V shared memory (native Darwin + file-backed fallback) |
| [src/tty.c](src/tty.c) | Termios translation and PTY master/slave management |
| [src/ptrace.c](src/ptrace.c) | `ptrace` emulation for Linux `strace` and `gdb` |

---

## Known Limitations

- **Intel x86_64 macOS only**: Relies on native x86_64 execution and Mach-O x86_64 `%gs` TCB switching (not portable to ARM64 macOS / iOS without a new ARM64 backend).
- **Trapped syscall overhead**: Non-vDSO syscalls go through `int3` → `SIGTRAP` (~7.5 µs per call), so syscall-heavy workloads are slower than native Linux while compute-heavy workloads run at native speed.
- **No Linux-only kernel subsystems**: Namespaces (`unshare`/`setns`), cgroups, `io_uring`, eBPF, seccomp filters, KVM, and kernel DRM/KMS are not implemented (returned as `ENOSYS` or benignly stubbed where safe).

---

## AI Disclosure & Credits

- **AI-Assisted Development**: Parts of this project — including modern macOS (10.15–13+ / Xcode 15+) compatibility fixes, extended Linux syscall / SysV SHM / X11 forwarding support, the synthetic vDSO and fast-path optimizations, root-jailed symlink resolution, Alpine/musl verification, and documentation — were developed, debugged, and refactored with the assistance of AI coding tools.
- **Third-Party Components**: Includes the compact BSD-licensed HDE64 x86_64 instruction length decoder in [src/hde/](src/hde/) (see [src/hde/LICENSE.txt](src/hde/LICENSE.txt)).
