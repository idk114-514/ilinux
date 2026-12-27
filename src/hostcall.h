/*
 * hostcall.h - Modular zero-copy Host-Call Bus for ilinux.
 *
 * Allows Linux guests running inside ilinux to invoke native Darwin hardware
 * acceleration & I/O modules directly (outside signal handlers, on the real
 * Darwin TCB and pthread stack) with zero memory copy.
 *
 * Compile-time module toggles (Makefile):
 *   ILX_MOD_AMX=1   Accelerate.framework (Apple AMX / SME BLAS & vDSP)
 *   ILX_MOD_GPU=1   Metal.framework (Apple GPU compute & device info)
 *   ILX_MOD_USB=1   USB-Serial (/dev/ttyUSB*, DTR/RTS, IOSSIOSPEED) & libusb
 *
 * For iOS/iPhone ports, build with ILX_MOD_USB=0 to omit USB cleanly while
 * keeping AMX + Metal GPU intact.
 */
#ifndef ILX_HOSTCALL_H
#define ILX_HOSTCALL_H

#include <stdint.h>
#include <stddef.h>

/* Custom Linux-unused syscall number that returns the direct userland
   trampoline function pointer (uint64_t)ilx_hostcall_trampoline. */
#define LX_ilx_hostcall       900

/* Module IDs */
#define ILX_HC_MOD_CORE       0
#define ILX_HC_MOD_AMX        1
#define ILX_HC_MOD_GPU        2
#define ILX_HC_MOD_USB        3
#define ILX_HC_MOD_GLES       4
#define ILX_HC_MOD_AUDIO      5
#define ILX_HC_MOD_MAX        8

/* Capability bitmask returned by (ILX_HC_MOD_CORE, ILX_HC_CORE_CAPS) */
#define ILX_HC_CAP_CORE       (1ULL << 0)
#define ILX_HC_CAP_AMX        (1ULL << 1)
#define ILX_HC_CAP_GPU        (1ULL << 2)
#define ILX_HC_CAP_USB        (1ULL << 3)
#define ILX_HC_CAP_GLES       (1ULL << 4)
#define ILX_HC_CAP_AUDIO      (1ULL << 5)

/* CORE module ops */
#define ILX_HC_CORE_ABI_VER   0
#define ILX_HC_CORE_CAPS      1
#define ILX_HC_CORE_MOD_NAME  2   /* a0=mod_id, a1=buf, a2=buflen */

/* AMX / Accelerate module ops */
#define ILX_HC_AMX_INFO       0   /* returns 1 if Accelerate loaded */
#define ILX_HC_AMX_SGEMM      1   /* a0 = const ilx_cblas_sgemm_args * */
#define ILX_HC_AMX_DGEMM      2   /* a0 = const ilx_cblas_dgemm_args * */
#define ILX_HC_AMX_SGEMV      3   /* a0 = const ilx_cblas_sgemv_args * */
#define ILX_HC_AMX_VDSP_VADD  4   /* a0=A, a1=B, a2=C, a3=n (float) */
#define ILX_HC_AMX_VDSP_VMUL  5   /* a0=A, a1=B, a2=C, a3=n (float) */

typedef struct {
    int32_t     order;            /* 101=RowMajor, 102=ColMajor */
    int32_t     transA;           /* 111=NoTrans, 112=Trans, 113=ConjTrans */
    int32_t     transB;
    int32_t     M, N, K;
    float       alpha;
    float       beta;
    uint64_t    A;                /* const float * */
    int32_t     lda;
    int32_t     ldb;
    uint64_t    B;                /* const float * */
    uint64_t    C;                /* float * */
    int32_t     ldc;
    int32_t     _pad;
} ilx_cblas_sgemm_args;

typedef struct {
    int32_t     order;
    int32_t     transA;
    int32_t     transB;
    int32_t     M, N, K;
    double      alpha;
    double      beta;
    uint64_t    A;                /* const double * */
    int32_t     lda;
    int32_t     ldb;
    uint64_t    B;                /* const double * */
    uint64_t    C;                /* double * */
    int32_t     ldc;
    int32_t     _pad;
} ilx_cblas_dgemm_args;

typedef struct {
    int32_t     order;
    int32_t     transA;
    int32_t     M, N;
    float       alpha;
    float       beta;
    uint64_t    A;
    int32_t     lda;
    int32_t     incX;
    uint64_t    X;
    uint64_t    Y;
    int32_t     incY;
    int32_t     _pad;
} ilx_cblas_sgemv_args;

/* GPU / Metal + Vulkan ICD module ops */
#define ILX_HC_GPU_INFO         0 /* a0 = ilx_gpu_info * */
#define ILX_HC_GPU_COMPUTE      1 /* a0 = ilx_gpu_compute_req * */
#define ILX_HC_GPU_VK_NEGOTIATE 2 /* a0 = uint32_t *pSupportedVersion */
#define ILX_HC_GPU_VK_GIPA      3 /* a0 = VkInstance, a1 = const char *name -> wrapped fn */
#define ILX_HC_GPU_VK_GDPA      4 /* a0 = VkDevice,   a1 = const char *name -> wrapped fn */
#define ILX_HC_GPU_VK_PDEV_GIPA 5 /* a0 = VkInstance, a1 = const char *name -> wrapped fn */

typedef struct {
    char        name[128];
    uint64_t    recommended_max_working_set;
    uint64_t    max_threads_per_group_x;
    uint64_t    max_threads_per_group_y;
    uint64_t    max_threads_per_group_z;
    uint32_t    has_unified_memory;
    uint32_t    has_moltenvk;
} ilx_gpu_info;

#define ILX_GPU_BUF_READ      1U  /* host -> GPU */
#define ILX_GPU_BUF_WRITE     2U  /* GPU -> host */
#define ILX_GPU_REQ_NOCOPY    1U  /* request zero-copy when 16KB-aligned */

typedef struct {
    uint64_t    msl_source;       /* const char * (Metal Shading Language) */
    uint64_t    fn_name;          /* const char * (kernel entry name) */
    uint32_t    nbufs;            /* 1..8 */
    uint32_t    grid_x;           /* total threads in X */
    uint32_t    grid_y;           /* total threads in Y (0 or 1 for 1D) */
    uint32_t    flags;            /* ILX_GPU_REQ_* */
    uint64_t    buf_ptrs[8];      /* guest virtual pointers */
    uint64_t    buf_sizes[8];     /* byte lengths */
    uint32_t    buf_flags[8];     /* ILX_GPU_BUF_READ | ILX_GPU_BUF_WRITE */
    uint64_t    out_gpu_ns;       /* filled with pure GPU commit->complete ns */
    uint32_t    out_nocopy_mask;  /* bit i=1 if buffer i used zero-copy UMA */
    uint32_t    _pad;
} ilx_gpu_compute_req;

/* USB module ops */
#define ILX_HC_USB_INFO       0   /* bit0=serial, bit1=libusb_dylib */
#define ILX_HC_USB_LIST_TTY   1   /* a0=buf, a1=buflen -> "ttyUSB0=/dev/cu...\n" */

/* Native OpenGL ES / EGL module ops (independent from Vulkan/MoltenVK) */
#define ILX_HC_GLES_INFO         0 /* returns 1 if native GLES/GL loaded */
#define ILX_HC_GLES_GET_PROC     1 /* a0 = const char *name -> wrapped guest fn */
#define ILX_HC_GLES_CREATE_CTX   2 /* a0 = major (2|3), a1 = share_ctx -> ctx_id */
#define ILX_HC_GLES_DESTROY_CTX  3 /* a0 = ctx_id -> 0 */
#define ILX_HC_GLES_CREATE_SURF  4 /* a0 = kind(0=pb,1=x11), a1=win, a2=w, a3=h -> surf_id */
#define ILX_HC_GLES_DESTROY_SURF 5 /* a0 = surf_id -> 0 */
#define ILX_HC_GLES_MAKE_CURRENT 6 /* a0 = ctx_id, a1 = draw_surf, a2 = read_surf -> 0 */
#define ILX_HC_GLES_SWAP_BUFFERS 7 /* a0 = surf_id -> 0 */
#define ILX_HC_GLES_QUERY_SURF   8 /* a0 = surf_id, a1 = uint32_t *w, a2 = uint32_t *h -> 0 */
#define ILX_HC_GLES_X11_INFO     9 /* a0 = uint32_t *visual_id, a1 = uint32_t *depth -> 0 */

/* Hostcall module dispatch signature */
typedef int64_t (*ilx_hc_mod_fn)(uint64_t op, uint64_t a0, uint64_t a1,
                                 uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5);

/* Core hostcall API (hostcall.c + raw.S) */
void     ilx_hostcall_init(void);
void     ilx_hostcall_set_main_sp(uint64_t host_sp);
uint64_t ilx_hostcall_trampoline_addr(void);
int      ilx_hostcall_register(uint64_t mod_id, const char *name, ilx_hc_mod_fn fn);
#ifdef __aarch64__
void    *ilx_hc_wrap_fn(void *host_fn);
#endif

/* Assembly entry point in raw.S */
extern int64_t ilx_hostcall_trampoline(uint64_t mod_id, uint64_t op_id,
                                       uint64_t a0, uint64_t a1,
                                       uint64_t a2, uint64_t a3,
                                       uint64_t a4, uint64_t a5);

/* Optional pluggable module initializers */
#ifdef ILX_MOD_AMX
void ilx_mod_amx_init(void);
#endif
#ifdef ILX_MOD_GPU
void ilx_mod_gpu_init(void);
#endif
#ifdef ILX_MOD_USB
void ilx_mod_usb_init(void);
int  ilx_usb_resolve_dev(const char *guest, char *out, size_t outsz);
long ilx_usb_tty_ioctl(int fd, uint64_t req, uint64_t arg);
#endif
#ifdef ILX_MOD_GLES
void ilx_mod_gles_init(void);
#endif
#ifdef ILX_MOD_AUDIO
struct iovec;
void ilx_mod_audio_init(void);
int  ilx_audio_match_path(const char *guest);
int  ilx_audio_is(int fd);
long ilx_audio_open(const char *guest, int lxflags);
void ilx_audio_closed(int fd);
void ilx_audio_dup(int oldfd, int newfd);
void ilx_audio_fork_child(void);
long ilx_audio_write(int fd, const void *buf, size_t len);
long ilx_audio_writev(int fd, const struct iovec *iov, int iovcnt);
long ilx_audio_ioctl(int fd, uint64_t req, uint64_t arg);
#endif

#endif /* ILX_HOSTCALL_H */
