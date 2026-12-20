/*
 * libilx_gpu.c - Distro- & libc-independent Linux aarch64 Metal GPU bridge
 * (via ilinux Host-Call -> Metal.framework with zero-copy UMA buffers).
 *
 * Built with -nostdlib -ffreestanding -shared -fPIC (DT_NEEDED is EMPTY).
 * Works identically on Alpine (musl), Debian/Ubuntu (glibc), Arch, Fedora, etc.
 */
#include <stdint.h>

#define LX_ilx_hostcall    900
#define ILX_HC_MOD_GPU     2
#define ILX_HC_GPU_INFO    0
#define ILX_HC_GPU_COMPUTE 1

#define ILX_GPU_BUF_READ   1U
#define ILX_GPU_BUF_WRITE  2U
#define ILX_GPU_REQ_NOCOPY 1U

typedef int64_t (*ilx_hc_fn)(uint64_t, uint64_t, uint64_t, uint64_t,
                             uint64_t, uint64_t, uint64_t, uint64_t);

typedef struct {
    char     name[128];
    uint64_t recommended_max_working_set;
    uint64_t max_threads_per_group_x;
    uint64_t max_threads_per_group_y;
    uint64_t max_threads_per_group_z;
    uint32_t has_unified_memory;
    uint32_t has_moltenvk;
} ilx_gpu_info;

typedef struct {
    uint64_t msl_source;
    uint64_t fn_name;
    uint32_t nbufs;
    uint32_t grid_x;
    uint32_t grid_y;
    uint32_t flags;
    uint64_t buf_ptrs[8];
    uint64_t buf_sizes[8];
    uint32_t buf_flags[8];
    uint64_t out_gpu_ns;
    uint32_t out_nocopy_mask;
    uint32_t _pad;
} ilx_gpu_compute_req;

static ilx_hc_fn g_hc;

static inline ilx_hc_fn ilx_get_hc(void)
{
    if (g_hc) return g_hc;
    register uint64_t x8 __asm__("x8") = LX_ilx_hostcall;
    register int64_t  x0 __asm__("x0") = 0;
    __asm__ volatile("svc #0" : "=r"(x0) : "r"(x8) : "memory");
    if (x0 > 0) g_hc = (ilx_hc_fn)(uintptr_t)x0;
    return g_hc;
}

static void zero_bytes(void *p, uint64_t n)
{
    volatile unsigned char *b = (volatile unsigned char *)p;
    for (uint64_t i = 0; i < n; i++) b[i] = 0;
}

int ilx_gpu_get_info(ilx_gpu_info *out)
{
    ilx_hc_fn hc = ilx_get_hc();
    if (!hc || !out) return -38;
    return (int)hc(ILX_HC_MOD_GPU, ILX_HC_GPU_INFO, (uint64_t)(uintptr_t)out, 0, 0, 0, 0, 0);
}

int ilx_gpu_available(void)
{
    ilx_gpu_info info;
    return ilx_gpu_get_info(&info) == 0 ? 1 : 0;
}

int ilx_gpu_compute(ilx_gpu_compute_req *req)
{
    ilx_hc_fn hc = ilx_get_hc();
    if (!hc || !req) return -38;
    return (int)hc(ILX_HC_MOD_GPU, ILX_HC_GPU_COMPUTE, (uint64_t)(uintptr_t)req, 0, 0, 0, 0, 0);
}

static const char g_msl_fma[] =
    "#include <metal_stdlib>\n"
    "using namespace metal;\n"
    "kernel void ilx_vec_fma(device const float* a [[buffer(0)]],\n"
    "                        device const float* b [[buffer(1)]],\n"
    "                        device float* out [[buffer(2)]],\n"
    "                        constant float& bias [[buffer(3)]],\n"
    "                        uint id [[thread_position_in_grid]]) {\n"
    "    out[id] = a[id] * b[id] + bias;\n"
    "}\n";

int ilx_gpu_vec_fma(const float *a, const float *b, float *out,
                    float bias, uint32_t n, uint64_t *gpu_ns_out)
{
    ilx_gpu_compute_req req;
    zero_bytes(&req, sizeof req);
    req.msl_source   = (uint64_t)(uintptr_t)g_msl_fma;
    req.fn_name      = (uint64_t)(uintptr_t)"ilx_vec_fma";
    req.nbufs        = 4;
    req.grid_x       = n;
    req.grid_y       = 1;
    req.flags        = ILX_GPU_REQ_NOCOPY;
    req.buf_ptrs[0]  = (uint64_t)(uintptr_t)a;
    req.buf_sizes[0] = (uint64_t)n * 4ULL;
    req.buf_flags[0] = ILX_GPU_BUF_READ;
    req.buf_ptrs[1]  = (uint64_t)(uintptr_t)b;
    req.buf_sizes[1] = (uint64_t)n * 4ULL;
    req.buf_flags[1] = ILX_GPU_BUF_READ;
    req.buf_ptrs[2]  = (uint64_t)(uintptr_t)out;
    req.buf_sizes[2] = (uint64_t)n * 4ULL;
    req.buf_flags[2] = ILX_GPU_BUF_WRITE;
    req.buf_ptrs[3]  = (uint64_t)(uintptr_t)&bias;
    req.buf_sizes[3] = 4;
    req.buf_flags[3] = ILX_GPU_BUF_READ;

    int rc = ilx_gpu_compute(&req);
    if (rc == 0 && gpu_ns_out) *gpu_ns_out = req.out_gpu_ns;
    return rc;
}

static const char g_msl_matmul[] =
    "#include <metal_stdlib>\n"
    "using namespace metal;\n"
    "constant uint TILE = 16;\n"
    "kernel void ilx_matmul_f32(device const float* A [[buffer(0)]],\n"
    "                           device const float* B [[buffer(1)]],\n"
    "                           device float* C [[buffer(2)]],\n"
    "                           constant uint& N [[buffer(3)]],\n"
    "                           uint2 gid [[thread_position_in_grid]],\n"
    "                           uint2 tid [[thread_position_in_threadgroup]]) {\n"
    "    threadgroup float As[TILE][TILE];\n"
    "    threadgroup float Bs[TILE][TILE];\n"
    "    float acc = 0.0f;\n"
    "    for (uint t = 0; t < N; t += TILE) {\n"
    "        As[tid.y][tid.x] = A[gid.y * N + (t + tid.x)];\n"
    "        Bs[tid.y][tid.x] = B[(t + tid.y) * N + gid.x];\n"
    "        threadgroup_barrier(mem_flags::mem_threadgroup);\n"
    "        for (uint k = 0; k < TILE; k++) acc += As[tid.y][k] * Bs[k][tid.x];\n"
    "        threadgroup_barrier(mem_flags::mem_threadgroup);\n"
    "    }\n"
    "    C[gid.y * N + gid.x] = acc;\n"
    "}\n";

int ilx_gpu_matmul_f32(const float *A, const float *B, float *C,
                       uint32_t N, uint64_t *gpu_ns_out)
{
    ilx_gpu_compute_req req;
    zero_bytes(&req, sizeof req);
    uint64_t sz = (uint64_t)N * (uint64_t)N * 4ULL;
    req.msl_source   = (uint64_t)(uintptr_t)g_msl_matmul;
    req.fn_name      = (uint64_t)(uintptr_t)"ilx_matmul_f32";
    req.nbufs        = 4;
    req.grid_x       = N;
    req.grid_y       = N;
    req.flags        = ILX_GPU_REQ_NOCOPY;
    req.buf_ptrs[0]  = (uint64_t)(uintptr_t)A;
    req.buf_sizes[0] = sz;
    req.buf_flags[0] = ILX_GPU_BUF_READ;
    req.buf_ptrs[1]  = (uint64_t)(uintptr_t)B;
    req.buf_sizes[1] = sz;
    req.buf_flags[1] = ILX_GPU_BUF_READ;
    req.buf_ptrs[2]  = (uint64_t)(uintptr_t)C;
    req.buf_sizes[2] = sz;
    req.buf_flags[2] = ILX_GPU_BUF_WRITE;
    req.buf_ptrs[3]  = (uint64_t)(uintptr_t)&N;
    req.buf_sizes[3] = 4;
    req.buf_flags[3] = ILX_GPU_BUF_READ;

    int rc = ilx_gpu_compute(&req);
    if (rc == 0 && gpu_ns_out) *gpu_ns_out = req.out_gpu_ns;
    return rc;
}
