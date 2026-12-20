/*
 * mod_amx.c - Apple AMX / SME hardware matrix acceleration module for ilinux.
 *
 * Dynamically loads Apple's Accelerate.framework (vecLib / libBLAS / libvDSP)
 * at runtime via dlopen() -- zero link-time bloat, portable across M1/M2/M3
 * (AMX), M4+ (SME), and iOS/iPadOS.
 *
 * Guest matrix pointers A, B, C are passed directly with ZERO memory copy.
 */
#ifdef ILX_MOD_AMX

#include "ilx.h"
#include "hostcall.h"

#include <dlfcn.h>
#include <stddef.h>
#include <stdint.h>

typedef void (*fn_cblas_sgemm)(int order, int transA, int transB,
                               int M, int N, int K,
                               float alpha, const float *A, int lda,
                               const float *B, int ldb,
                               float beta, float *C, int ldc);

typedef void (*fn_cblas_dgemm)(int order, int transA, int transB,
                               int M, int N, int K,
                               double alpha, const double *A, int lda,
                               const double *B, int ldb,
                               double beta, double *C, int ldc);

typedef void (*fn_cblas_sgemv)(int order, int transA,
                               int M, int N,
                               float alpha, const float *A, int lda,
                               const float *X, int incX,
                               float beta, float *Y, int incY);

typedef void (*fn_vdsp_vadd)(const float *A, long IA, const float *B, long IB,
                             float *C, long IC, unsigned long N);
typedef void (*fn_vdsp_vmul)(const float *A, long IA, const float *B, long IB,
                             float *C, long IC, unsigned long N);

static int            g_amx_loaded;
static fn_cblas_sgemm p_sgemm;
static fn_cblas_dgemm p_dgemm;
static fn_cblas_sgemv p_sgemv;
static fn_vdsp_vadd   p_vadd;
static fn_vdsp_vmul   p_vmul;

static int amx_ensure_loaded(void)
{
    if (g_amx_loaded) return g_amx_loaded > 0 ? 0 : -1;

    /* Prefer Accelerate umbrella framework (works on macOS and iOS). */
    void *h = dlopen("/System/Library/Frameworks/Accelerate.framework/Accelerate", RTLD_LAZY);
    void *hb = h ? h : dlopen("/System/Library/Frameworks/Accelerate.framework/Frameworks/vecLib.framework/libBLAS.dylib", RTLD_LAZY);
    if (!hb) {
        g_amx_loaded = -1;
        return -1;
    }

    /* macOS 13.3+ offers NEWLAPACK/ILP64 variants, while classic cblas_* symbols
       remain universally exported across macOS 11..26 and iOS. */
    p_sgemm = (fn_cblas_sgemm)dlsym(hb, "cblas_sgemm");
    p_dgemm = (fn_cblas_dgemm)dlsym(hb, "cblas_dgemm");
    p_sgemv = (fn_cblas_sgemv)dlsym(hb, "cblas_sgemv");
    if (h) {
        p_vadd = (fn_vdsp_vadd)dlsym(h, "vDSP_vadd");
        p_vmul = (fn_vdsp_vmul)dlsym(h, "vDSP_vmul");
    }
    if (!p_sgemm && !p_dgemm) {
        g_amx_loaded = -1;
        return -1;
    }
    g_amx_loaded = 1;
    return 0;
}

static int64_t mod_amx_dispatch(uint64_t op, uint64_t a0, uint64_t a1,
                                uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5)
{
    (void)a4; (void)a5;
    if (amx_ensure_loaded() != 0) return -ILX_ENOSYS;

    switch (op) {
    case ILX_HC_AMX_INFO:
        return 1;

    case ILX_HC_AMX_SGEMM: {
        const ilx_cblas_sgemm_args *p = (const ilx_cblas_sgemm_args *)(uintptr_t)a0;
        if (!p || !p_sgemm || !p->A || !p->B || !p->C) return -ILX_EINVAL;
        p_sgemm(p->order, p->transA, p->transB, p->M, p->N, p->K,
                p->alpha, (const float *)(uintptr_t)p->A, p->lda,
                (const float *)(uintptr_t)p->B, p->ldb,
                p->beta, (float *)(uintptr_t)p->C, p->ldc);
        return 0;
    }

    case ILX_HC_AMX_DGEMM: {
        const ilx_cblas_dgemm_args *p = (const ilx_cblas_dgemm_args *)(uintptr_t)a0;
        if (!p || !p_dgemm || !p->A || !p->B || !p->C) return -ILX_EINVAL;
        p_dgemm(p->order, p->transA, p->transB, p->M, p->N, p->K,
                p->alpha, (const double *)(uintptr_t)p->A, p->lda,
                (const double *)(uintptr_t)p->B, p->ldb,
                p->beta, (double *)(uintptr_t)p->C, p->ldc);
        return 0;
    }

    case ILX_HC_AMX_SGEMV: {
        const ilx_cblas_sgemv_args *p = (const ilx_cblas_sgemv_args *)(uintptr_t)a0;
        if (!p || !p_sgemv || !p->A || !p->X || !p->Y) return -ILX_EINVAL;
        p_sgemv(p->order, p->transA, p->M, p->N,
                p->alpha, (const float *)(uintptr_t)p->A, p->lda,
                (const float *)(uintptr_t)p->X, p->incX,
                p->beta, (float *)(uintptr_t)p->Y, p->incY);
        return 0;
    }

    case ILX_HC_AMX_VDSP_VADD:
        if (!p_vadd || !a0 || !a1 || !a2) return -ILX_EINVAL;
        p_vadd((const float *)(uintptr_t)a0, 1,
               (const float *)(uintptr_t)a1, 1,
               (float *)(uintptr_t)a2, 1, (unsigned long)a3);
        return 0;

    case ILX_HC_AMX_VDSP_VMUL:
        if (!p_vmul || !a0 || !a1 || !a2) return -ILX_EINVAL;
        p_vmul((const float *)(uintptr_t)a0, 1,
               (const float *)(uintptr_t)a1, 1,
               (float *)(uintptr_t)a2, 1, (unsigned long)a3);
        return 0;

    default:
        return -ILX_ENOSYS;
    }
}

void ilx_mod_amx_init(void)
{
    /* Register eagerly; Accelerate.framework is dlopen'd lazily on first call. */
    ilx_hostcall_register(ILX_HC_MOD_AMX, "amx-accelerate", mod_amx_dispatch);
}

#endif /* ILX_MOD_AMX */
