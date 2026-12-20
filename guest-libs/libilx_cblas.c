/*
 * libilx_cblas.c - Distro- & libc-independent Linux aarch64 CBLAS/BLAS bridge
 * to Apple Silicon AMX / SME (via ilinux Host-Call -> Accelerate.framework).
 *
 * Built with -nostdlib -ffreestanding -shared -fPIC (DT_NEEDED is EMPTY).
 * Works identically on Alpine (musl), Debian/Ubuntu (glibc), Arch, Fedora, etc.
 *
 * Usage inside any Linux distro under ilinux:
 *   LD_PRELOAD=/ilx/lib/libilx_cblas.so <program>
 *   or dlopen("/ilx/lib/libilx_cblas.so", RTLD_LAZY)
 */
#include <stdint.h>

#define LX_ilx_hostcall      900
#define ILX_HC_MOD_AMX       1
#define ILX_HC_AMX_INFO      0
#define ILX_HC_AMX_SGEMM     1
#define ILX_HC_AMX_DGEMM     2
#define ILX_HC_AMX_SGEMV     3
#define ILX_HC_AMX_VDSP_VADD 4
#define ILX_HC_AMX_VDSP_VMUL 5

typedef int64_t (*ilx_hc_fn)(uint64_t, uint64_t, uint64_t, uint64_t,
                             uint64_t, uint64_t, uint64_t, uint64_t);

typedef struct {
    int32_t  order, transA, transB;
    int32_t  M, N, K;
    float    alpha, beta;
    uint64_t A;
    int32_t  lda, ldb;
    uint64_t B, C;
    int32_t  ldc, _pad;
} ilx_cblas_sgemm_args;

typedef struct {
    int32_t  order, transA, transB;
    int32_t  M, N, K;
    double   alpha, beta;
    uint64_t A;
    int32_t  lda, ldb;
    uint64_t B, C;
    int32_t  ldc, _pad;
} ilx_cblas_dgemm_args;

typedef struct {
    int32_t  order, transA;
    int32_t  M, N;
    float    alpha, beta;
    uint64_t A;
    int32_t  lda, incX;
    uint64_t X, Y;
    int32_t  incY, _pad;
} ilx_cblas_sgemv_args;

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

static inline int fortran_trans(char c)
{
    if (c == 'T' || c == 't') return 112; /* CblasTrans */
    if (c == 'C' || c == 'c') return 113; /* CblasConjTrans */
    return 111;                           /* CblasNoTrans */
}

int ilx_cblas_available(void)
{
    ilx_hc_fn hc = ilx_get_hc();
    if (!hc) return 0;
    return hc(ILX_HC_MOD_AMX, ILX_HC_AMX_INFO, 0, 0, 0, 0, 0, 0) == 1 ? 1 : 0;
}

void cblas_sgemm(int order, int transA, int transB,
                 int M, int N, int K,
                 float alpha, const float *A, int lda,
                 const float *B, int ldb,
                 float beta, float *C, int ldc)
{
    ilx_hc_fn hc = ilx_get_hc();
    if (!hc) return;
    ilx_cblas_sgemm_args a;
    a.order = order; a.transA = transA; a.transB = transB;
    a.M = M; a.N = N; a.K = K;
    a.alpha = alpha; a.beta = beta;
    a.A = (uint64_t)(uintptr_t)A; a.lda = lda;
    a.B = (uint64_t)(uintptr_t)B; a.ldb = ldb;
    a.C = (uint64_t)(uintptr_t)C; a.ldc = ldc;
    a._pad = 0;
    hc(ILX_HC_MOD_AMX, ILX_HC_AMX_SGEMM, (uint64_t)(uintptr_t)&a, 0, 0, 0, 0, 0);
}

void cblas_dgemm(int order, int transA, int transB,
                 int M, int N, int K,
                 double alpha, const double *A, int lda,
                 const double *B, int ldb,
                 double beta, double *C, int ldc)
{
    ilx_hc_fn hc = ilx_get_hc();
    if (!hc) return;
    ilx_cblas_dgemm_args a;
    a.order = order; a.transA = transA; a.transB = transB;
    a.M = M; a.N = N; a.K = K;
    a.alpha = alpha; a.beta = beta;
    a.A = (uint64_t)(uintptr_t)A; a.lda = lda;
    a.B = (uint64_t)(uintptr_t)B; a.ldb = ldb;
    a.C = (uint64_t)(uintptr_t)C; a.ldc = ldc;
    a._pad = 0;
    hc(ILX_HC_MOD_AMX, ILX_HC_AMX_DGEMM, (uint64_t)(uintptr_t)&a, 0, 0, 0, 0, 0);
}

void cblas_sgemv(int order, int transA,
                 int M, int N,
                 float alpha, const float *A, int lda,
                 const float *X, int incX,
                 float beta, float *Y, int incY)
{
    ilx_hc_fn hc = ilx_get_hc();
    if (!hc) return;
    ilx_cblas_sgemv_args a;
    a.order = order; a.transA = transA;
    a.M = M; a.N = N;
    a.alpha = alpha; a.beta = beta;
    a.A = (uint64_t)(uintptr_t)A; a.lda = lda;
    a.X = (uint64_t)(uintptr_t)X; a.incX = incX;
    a.Y = (uint64_t)(uintptr_t)Y; a.incY = incY;
    a._pad = 0;
    hc(ILX_HC_MOD_AMX, ILX_HC_AMX_SGEMV, (uint64_t)(uintptr_t)&a, 0, 0, 0, 0, 0);
}

/* Fortran BLAS symbols (used by NumPy, SciPy, R, Octave, OpenBLAS callers). */
void sgemm_(const char *transa, const char *transb,
            const int *m, const int *n, const int *k,
            const float *alpha, const float *A, const int *lda,
            const float *B, const int *ldb,
            const float *beta, float *C, const int *ldc)
{
    cblas_sgemm(102 /* ColMajor */,
                fortran_trans(transa ? *transa : 'N'),
                fortran_trans(transb ? *transb : 'N'),
                *m, *n, *k, *alpha, A, *lda, B, *ldb, *beta, C, *ldc);
}

void dgemm_(const char *transa, const char *transb,
            const int *m, const int *n, const int *k,
            const double *alpha, const double *A, const int *lda,
            const double *B, const int *ldb,
            const double *beta, double *C, const int *ldc)
{
    cblas_dgemm(102 /* ColMajor */,
                fortran_trans(transa ? *transa : 'N'),
                fortran_trans(transb ? *transb : 'N'),
                *m, *n, *k, *alpha, A, *lda, B, *ldb, *beta, C, *ldc);
}

void sgemv_(const char *transa, const int *m, const int *n,
            const float *alpha, const float *A, const int *lda,
            const float *X, const int *incx,
            const float *beta, float *Y, const int *incy)
{
    cblas_sgemv(102 /* ColMajor */,
                fortran_trans(transa ? *transa : 'N'),
                *m, *n, *alpha, A, *lda, X, *incx, *beta, Y, *incy);
}

/* Apple vDSP vector helpers */
int ilx_vadd_f32(const float *A, const float *B, float *C, uint64_t n)
{
    ilx_hc_fn hc = ilx_get_hc();
    if (!hc) return -38;
    return (int)hc(ILX_HC_MOD_AMX, ILX_HC_AMX_VDSP_VADD,
                   (uint64_t)(uintptr_t)A, (uint64_t)(uintptr_t)B,
                   (uint64_t)(uintptr_t)C, n, 0, 0);
}

int ilx_vmul_f32(const float *A, const float *B, float *C, uint64_t n)
{
    ilx_hc_fn hc = ilx_get_hc();
    if (!hc) return -38;
    return (int)hc(ILX_HC_MOD_AMX, ILX_HC_AMX_VDSP_VMUL,
                   (uint64_t)(uintptr_t)A, (uint64_t)(uintptr_t)B,
                   (uint64_t)(uintptr_t)C, n, 0, 0);
}
