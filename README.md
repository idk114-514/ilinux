# ilinux (`arm64` — Apple Silicon)

Run unmodified Linux `aarch64` PIE binaries directly on **Apple Silicon macOS (M1/M2/M3/M4+)** — **no VM, no hypervisor, no kernel extension, no entitlements**.

> For Intel x86_64 Macs (OS X 10.8 – macOS 13+), see the `main` branch.

`ilinux` (`arm64`) supports both **musl** (Alpine) and **glibc** (Debian/Ubuntu) root filesystems, including `apk`, HTTPS, multithreading (`clone`/`clone3` + `futex`), `python3`, `luajit`, **Node.js v22 (V8 + WebAssembly JIT)**, `openssl`, `perl`, and `xz`.

## Requirements

- Apple Silicon (`arm64`) Mac running macOS 11+
- Xcode or Command Line Tools (`xcrun clang`)

## Build

```sh
# Full macOS build (AMX + Metal GPU + USB modules)
make

# Modular build (e.g. without USB module for headless / future iOS port)
make ILX_MOD_USB=0
```

Available compile-time module toggles:
- `ILX_MOD_AMX=1` — Apple `Accelerate.framework` (AMX / SME `cblas` & `vDSP`)
- `ILX_MOD_GPU=1` — Apple `Metal.framework` compute & device info
- `ILX_MOD_USB=1` — USB-Serial (`/dev/ttyUSB*` / `/dev/ttyACM*`, DTR/RTS, `IOSSIOSPEED`)

## Getting Started

This repository does **not** include a Linux root filesystem. By default, `ilinux` looks for one in `./root` (or `ILX_ROOT`).

### Alpine Linux (`aarch64`, ~4 MB)

```sh
mkdir -p root
curl -fsSL https://dl-cdn.alpinelinux.org/alpine/v3.21/releases/aarch64/alpine-minirootfs-3.21.3-aarch64.tar.gz \
  | tar -xz -C root --exclude='./dev/*'
echo "nameserver 1.1.1.1" > root/etc/resolv.conf

./build/ilinux /bin/sh
./build/ilinux /sbin/apk add --no-cache curl python3 nodejs luajit
```

Inside the guest:
- Host macOS files are accessible under `/host`.
- Distro-independent hardware bridge libraries (`guest-libs/`) are mounted at `/ilx/lib` (or `ILX_LIBS`).

## Distro-Independent Bridge Libraries (`guest-libs/`)

Build libc-free (`DT_NEEDED` empty, works on both musl and glibc) Linux `aarch64` `.so` libraries:

```sh
cd guest-libs && make
```

- `/ilx/lib/libilx_cblas.so` — CBLAS & Fortran BLAS (`cblas_sgemm`, `cblas_dgemm`, `sgemm_`, `dgemm_`) → Apple AMX / SME (`Accelerate.framework`)
- `/ilx/lib/libilx_gpu.so` — Zero-copy Unified Memory Metal GPU compute (`ilx_gpu_get_info`, `ilx_gpu_compute`, `ilx_gpu_vec_fma`, `ilx_gpu_matmul_f32`)

## Key ARM64 Features

- **Dynamic hardware capability passthrough**: Queries `sysctlbyname("hw.optional.arm.FEAT_*")` at runtime to populate `AT_HWCAP` / `AT_HWCAP2` and `/proc/cpuinfo` (no hardcoded chip model; enables hardware AES/SHA2/SHA3/PMULL/Atomics/DotProd on M1 and BF16/I8MM on M2+).
- **Hybrid Apple Silicon JIT**: Non-fixed anonymous RWX `mmap` uses hardware `MAP_JIT` (APRR demand W^X); `MAP_FIXED` RWX and `mprotect(RWX)` (e.g. V8 code cages) use per-page Soft Demand W^X + EL0 `mrs ctr_el0` emulation.
- **ARM64 vDSO**: `cntvct_el0`-based `clock_gettime` / `gettimeofday`.
- **Zero-copy Host-Call Bus**: Direct userland `BLR` trampoline switching `tpidrro_el0` and Darwin pthread stack outside signal handlers.

## Limitations

- XNU enforces a 4 GB `__PAGEZERO` on `arm64`, so **PIE (`ET_DYN`)** binaries are required (non-PIE `ET_EXEC` linked at `0x400000` cannot map below 4 GB).
- Linux-only kernel subsystems (namespaces, cgroups, `io_uring`, eBPF, seccomp, KVM) are not supported.

## AI Disclosure

Portions of this project — including the Apple Silicon `arm64` port, hybrid `MAP_JIT`/W^X JIT support, dynamic `AT_HWCAP` passthrough, modular Host-Call Bus, and libc-free guest bridge libraries — were developed and refined with the assistance of AI tools.

## Vulkan & OpenGL (Mesa Zink) GPU Acceleration

Place a native arm64 macOS Vulkan-on-Metal ICD (`libMoltenVK.dylib` or Mesa's `libvulkan_kosmickrisp.dylib`) at `../moltenvk/libMoltenVK.dylib` or point `ILX_VULKAN_ICD` to it, then run standard Linux Vulkan / OpenGL apps with our libc-free `/ilx/lib/libilx_vk_icd.so`:

```sh
# Vulkan (identifies Apple Silicon GPU via MoltenVK / KosmicKrisp)
VK_ICD_FILENAMES=/ilx/lib/ilx_vk_icd.json ./build/ilinux /usr/bin/vulkaninfo --summary

# OpenGL / OpenGL ES via Mesa Zink over Vulkan
VK_ICD_FILENAMES=/ilx/lib/ilx_vk_icd.json GALLIUM_DRIVER=zink MESA_LOADER_DRIVER_OVERRIDE=zink \
  ./build/ilinux /usr/bin/eglinfo -B -p surfaceless
```
