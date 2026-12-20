# ilinux

Run unmodified Linux x86_64 binaries directly on Intel macOS — **no VM, no hypervisor, no kernel extension (kext)**.

`ilinux` is a userland Linux ELF loader and ABI compatibility layer for Intel Macs (from **OS X 10.8 Mountain Lion** through **macOS 13+**). It supports both **glibc** (e.g. Debian) and **musl** (e.g. Alpine) root filesystems, including package managers (`apt`, `apk`), HTTPS, multithreading, `python3`, `node`, `gcc`, and X11 GUI apps via XQuartz.

## Requirements

- Intel (x86_64) Mac running OS X 10.8 or later
- Xcode or Command Line Tools (`xcrun clang`)

## Build

```sh
# macOS 10.15 – 13+
make

# OS X 10.8
xcrun make

# Quick smoke test (runs bundled static Linux binary)
make check
```

The compiled binary is at `build/ilinux`.

## Getting Started

This repository does **not** include a Linux root filesystem. By default, `ilinux` looks for one in `./root` (or the directory specified by `ILX_ROOT`).

### Option 1: Alpine Linux (fastest, ~4 MB)

```sh
mkdir -p root
curl -fsSL https://dl-cdn.alpinelinux.org/alpine/latest-stable/releases/x86_64/alpine-minirootfs-3.25.1-x86_64.tar.gz \
  | tar -xz -C root --exclude='./dev/*'
echo "nameserver 1.1.1.1" > root/etc/resolv.conf

# Start a shell
./build/ilinux /bin/sh

# Install packages
./build/ilinux /sbin/apk update
./build/ilinux /sbin/apk add --no-cache curl python3
```

### Option 2: Debian / Ubuntu (or any x86_64 rootfs)

Extract any x86_64 Linux rootfs (for example from `debootstrap` or `docker export`) into `./root`, or point `ILX_ROOT` to it:

```sh
ILX_ROOT=/path/to/debian-rootfs ./build/ilinux /bin/sh
```

Inside the guest, your macOS host filesystem is accessible under `/host`.

## Useful Options

- **Pre-patch binaries for faster startup** (optional, reversible):
  ```sh
  ./build/ilinux --patch ./root/lib ./root/usr/lib
  ./build/ilinux --unpatch ./root/lib ./root/usr/lib
  ```
- **Run X11 GUI apps**: start [XQuartz](https://www.xquartz.org/) on macOS, then run with `DISPLAY` set:
  ```sh
  DISPLAY=:0 ./build/ilinux /usr/bin/xeyes
  ```
- **Environment variables**:
  - `ILX_ROOT` — path to the Linux rootfs (default: `root`)
  - `ILX_TRACE=1` — log Linux syscalls to stderr
  - `ILX_VERBOSE=1` — print loader diagnostics
  - `ILX_NO_VDSO=1` — disable the synthetic vDSO (`clock_gettime` / `gettimeofday`)

## How It Works

1. **Native ELF execution**: Loads the Linux executable and its dynamic linker (`PT_INTERP`) directly into the macOS process address space — CPU instructions run natively on Intel hardware.
2. **On-the-fly instruction rewriting**: Uses the compact HDE64 decoder to patch Linux `syscall` instructions into `int3` traps and rewrite `%fs:` TLS accesses to `%gs:`.
3. **Syscall & filesystem translation**: Translates Linux syscalls, signals, threads, sockets, `epoll`, SysV SHM, `/proc`, and root-jailed paths/symlinks onto macOS/Darwin APIs, plus a synthetic vDSO for fast `RDTSC`-based clock calls.

## Limitations

- **Intel x86_64 macOS only** (not compatible with Apple Silicon / ARM64).
- Non-vDSO syscalls trap through `SIGTRAP`, so syscall-heavy workloads are slower than native Linux (compute-bound code runs near native speed).
- Linux-specific kernel features such as namespaces, cgroups, `io_uring`, eBPF, seccomp, and KVM are not supported.

## AI Disclosure & Credits

- Portions of this project — including modern macOS compatibility fixes, extended syscall/X11/SHM support, vDSO & fast-path optimizations, symlink resolution fixes, and documentation — were developed and refined with the assistance of AI tools.
- Uses the BSD-licensed HDE64 x86_64 instruction decoder in [src/hde/](src/hde/) (see [src/hde/LICENSE.txt](src/hde/LICENSE.txt)).
