/*
 * dbt_arm64.c - Lightweight ARM64-to-ARM64 Low-4GB-Window Dynamic Binary
 *               Translator (DBT) for running non-PIE ET_EXEC Linux aarch64
 *               binaries on Apple Silicon macOS & jailbroken iOS.
 */
#ifdef __aarch64__

#include "ilx.h"
#include "ios_compat.h"
#include "dbt_arm64.h"

#include <errno.h>
#include <pthread.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

/* ------------------------------------------------------------------ state */

static int      g_dbt_active   = 0;
static uint64_t g_dbt_low_base = 0;

int      ilx_dbt_active(void)   { return g_dbt_active; }
uint64_t ilx_dbt_low_base(void) { return g_dbt_low_base; }

/* Per-thread DBT context. Host x26 ALWAYS points here during guest execution.
   Host x27 & x28 are scratch registers; guest x26..x28 live in ctx->gx[0..2]. */
#define DBT_CACHE_BITS 14u
#define DBT_CACHE_SIZE (1u << DBT_CACHE_BITS) /* 16384 entries (256 KB) */
#define DBT_CACHE_MASK (DBT_CACHE_SIZE - 1u)

typedef struct {
    uint64_t guest_pc;
    uint64_t host_code;
} dbt_cache_ent;

typedef struct dbt_ctx {
    uint64_t low_base;       /* +0 */
    uint64_t gx[3];          /* +8..+24: guest x26, x27, x28 */
    uint64_t spill[4];       /* +32..+56: temp spill slots */
    uint64_t tpidr;          /* +64: guest TPIDR_EL0 */
    uint64_t target_pc;      /* +72 */
    uint64_t host_sp;        /* +80: host C stack pointer */
    uint64_t lookup_stub;    /* +88 */
    uint64_t syscall_stub;   /* +96 */
    uint64_t indirect_stub;  /* +104 */
    uint64_t chain_stub;     /* +112 */
    uint64_t cache_ptr;      /* +120 */
    uint64_t save_x[32];     /* +128..+376: x0..x30, sp */
    uint64_t save_nzcv;      /* +384 */
    uint64_t pad0;           /* +392 (16-byte aligns save_v at +400!) */
    uint64_t save_v[64];     /* +400..+904: q0..q31 (32 * 16 bytes) */
    uint64_t epoch;          /* +912: invalidation epoch */
    uint8_t  cache_pad[0x1000u - 920u];
    dbt_cache_ent cache[DBT_CACHE_SIZE]; /* +0x1000: 1-insn ADD Xd, X26, #1, LSL #12! */
} dbt_ctx;

_Static_assert((offsetof(dbt_ctx, save_v) & 15u) == 0u, "dbt_ctx.save_v must be 16-byte aligned");
_Static_assert(offsetof(dbt_ctx, cache) == 0x1000u, "dbt_ctx.cache must sit at +0x1000");

#define CTX_LOW_BASE      ((uint32_t)offsetof(dbt_ctx, low_base))
#define CTX_GX(i)         ((uint32_t)(offsetof(dbt_ctx, gx) + (size_t)(i) * 8u))
#define CTX_SPILL(i)      ((uint32_t)(offsetof(dbt_ctx, spill) + (size_t)(i) * 8u))
#define CTX_TPIDR         ((uint32_t)offsetof(dbt_ctx, tpidr))
#define CTX_HOST_SP       ((uint32_t)offsetof(dbt_ctx, host_sp))
#define CTX_LOOKUP_STUB   ((uint32_t)offsetof(dbt_ctx, lookup_stub))
#define CTX_SYSCALL_STUB  ((uint32_t)offsetof(dbt_ctx, syscall_stub))
#define CTX_INDIRECT_STUB ((uint32_t)offsetof(dbt_ctx, indirect_stub))
#define CTX_CHAIN_STUB    ((uint32_t)offsetof(dbt_ctx, chain_stub))
#define CTX_CACHE_PTR     ((uint32_t)offsetof(dbt_ctx, cache_ptr))
#define CTX_SAVE_X(i)     ((uint32_t)(offsetof(dbt_ctx, save_x) + (size_t)(i) * 8u))
#define CTX_SAVE_NZCV     ((uint32_t)offsetof(dbt_ctx, save_nzcv))
#define CTX_SAVE_V(i)     ((uint32_t)(offsetof(dbt_ctx, save_v) + (size_t)(i) * 16u))

/* Global code cache (shared read-only RX slabs across threads, lock on emit). */
#define DBT_CODE_CAP    (64u << 20)   /* 64 MB code cache (demand-paged) */
#define DBT_GLOBAL_BITS 18u
#define DBT_GLOBAL_SIZE (1u << DBT_GLOBAL_BITS) /* 262144 blocks */
#define DBT_GLOBAL_MASK (DBT_GLOBAL_SIZE - 1u)

typedef struct {
    uint64_t guest_pc;
    uint64_t guest_end;
    uint64_t host_code;
} dbt_block_ent;

static pthread_mutex_t g_code_lock = PTHREAD_MUTEX_INITIALIZER;
static uint8_t        *g_code_base = NULL;   /* RX executable view */
static uint8_t        *g_code_rw   = NULL;   /* Optional dual-mapped RW alias (zero-race!) */
static size_t          g_code_used = 0;
static int             g_code_is_map_jit = 0;
static int             g_low_sp_seen = 0;    /* 1 once any guest stack < 4 GB (e.g. .bss sigaltstack) is seen */
static uint64_t        g_stat_blocks = 0;
static uint64_t        g_stat_chains = 0;
static uint64_t        g_lookup_stub   = 0;
static uint64_t        g_syscall_stub  = 0;
static uint64_t        g_indirect_stub = 0;
static uint64_t        g_chain_stub    = 0;
static uint64_t        g_enter_stub    = 0;
static volatile uint64_t g_dbt_epoch   = 1;
static dbt_block_ent  *g_blocks        = NULL;

#define DBT_PATCH_CAP  262144u
typedef struct {
    uint32_t slot_off;
    uint64_t target_pc;
} dbt_patch_ent;
static dbt_patch_ent  *g_patches       = NULL;
static uint32_t        g_patch_n       = 0;

/* ------------------------------------------------------ code buffer & W^X */

typedef struct {
    uint32_t *buf;
    size_t    cap;
    size_t    n;
} emit_buf;

static inline void emit(emit_buf *e, uint32_t insn)
{
    if (e->n < e->cap) e->buf[e->n++] = insn;
}

static void code_cache_init(void);

static void *code_commit(const uint32_t *insns, size_t n)
{
    size_t bytes = n * 4u;
    size_t align_bytes = (bytes + 15u) & ~15ULL;
    if (g_code_used + align_bytes > DBT_CODE_CAP) {
        /* Code cache full: reset slab (keep stubs in first page). */
        g_code_used = ILX_PAGE_SIZE;
        memset(g_blocks, 0, sizeof(dbt_block_ent) * DBT_GLOBAL_SIZE);
        g_patch_n = 0;
        g_dbt_epoch++;
    }
    uint8_t *dst = g_code_base + g_code_used;
    uintptr_t p0 = (uintptr_t)dst & ~(uintptr_t)ILX_PAGE_MASK;
    uintptr_t p1 = ((uintptr_t)dst + bytes + (uintptr_t)ILX_PAGE_MASK) & ~(uintptr_t)ILX_PAGE_MASK;

    if (g_code_rw) {
        /* Dual-mapped zero-race W^X: write through RW alias while RX view stays
           permanently PROT_READ | PROT_EXEC for all running worker threads! */
        memcpy(g_code_rw + g_code_used, insns, bytes);
    } else if (g_code_is_map_jit) {
        ilx_jit_write_protect(0);
        memcpy(dst, insns, bytes);
        ilx_jit_write_protect(1);
    } else {
        if (mprotect((void *)p0, p1 - p0, PROT_READ | PROT_WRITE) != 0)
            mach_vm_protect(mach_task_self(), p0, p1 - p0, FALSE, VM_PROT_READ | VM_PROT_WRITE);
        memcpy(dst, insns, bytes);
        if (mprotect((void *)p0, p1 - p0, PROT_READ | PROT_EXEC) != 0) {
            kern_return_t kr = mach_vm_protect(mach_task_self(), p0, p1 - p0, FALSE,
                                               VM_PROT_READ | VM_PROT_EXECUTE);
            if (kr != KERN_SUCCESS)
                fprintf(stderr, "[ilx-dbt] WARN: failed to mprotect RX %p+%zu (kr=%d errno=%d)\n",
                        (void *)p0, (size_t)(p1 - p0), (int)kr, errno);
        }
    }
    __builtin___clear_cache((char *)dst, (char *)(dst + bytes));
    g_code_used += align_bytes;
    return dst;
}

/* --------------------------------------------------- A64 instruction helpers */

static inline uint32_t a64_nop(void) { return 0xd503201fu; }
static inline uint32_t a64_mov_x(unsigned rd, unsigned rm) {
    return 0xaa0003e0u | ((rm & 31u) << 16) | (rd & 31u);
}
static inline uint32_t a64_add_imm(unsigned rd, unsigned rn, uint32_t imm12) {
    return 0x91000000u | ((imm12 & 0xfffu) << 10) | ((rn & 31u) << 5) | (rd & 31u);
}
static inline uint32_t a64_add_imm_lsl12(unsigned rd, unsigned rn, uint32_t imm12) {
    return 0x91400000u | ((imm12 & 0xfffu) << 10) | ((rn & 31u) << 5) | (rd & 31u);
}
static inline uint32_t a64_sub_imm(unsigned rd, unsigned rn, uint32_t imm12) {
    return 0xd1000000u | ((imm12 & 0xfffu) << 10) | ((rn & 31u) << 5) | (rd & 31u);
}
static inline uint32_t a64_add_reg(unsigned rd, unsigned rn, unsigned rm) {
    return 0x8b000000u | ((rm & 31u) << 16) | ((rn & 31u) << 5) | (rd & 31u);
}
static inline uint32_t a64_add_lsl(unsigned rd, unsigned rn, unsigned rm, unsigned sh) {
    return 0x8b000000u | ((rm & 31u) << 16) | ((sh & 63u) << 10) | ((rn & 31u) << 5) | (rd & 31u);
}
static inline uint32_t a64_lsr_imm(unsigned rd, unsigned rn, unsigned sh) {
    return 0xd340fc00u | ((sh & 63u) << 16) | ((rn & 31u) << 5) | (rd & 31u);
}
static inline uint32_t a64_eor_lsr(unsigned rd, unsigned rn, unsigned rm, unsigned sh) {
    return 0xca400000u | ((rm & 31u) << 16) | ((sh & 63u) << 10) | ((rn & 31u) << 5) | (rd & 31u);
}
static inline uint32_t a64_and_3fff(unsigned rd, unsigned rn) {
    /* AND Xd, Xn, #0x3fff (14 bits set: N=1, immr=0, imms=13) */
    return 0x92403400u | ((rn & 31u) << 5) | (rd & 31u);
}
static inline uint32_t a64_ldr_x(unsigned rt, unsigned rn, uint32_t off) {
    return 0xf9400000u | (((off >> 3) & 0xfffu) << 10) | ((rn & 31u) << 5) | (rt & 31u);
}
static inline uint32_t a64_str_x(unsigned rt, unsigned rn, uint32_t off) {
    return 0xf9000000u | (((off >> 3) & 0xfffu) << 10) | ((rn & 31u) << 5) | (rt & 31u);
}
static inline uint32_t a64_ldp_x(unsigned rt1, unsigned rt2, unsigned rn, int32_t off) {
    return 0xa9400000u | ((((uint32_t)(off >> 3)) & 0x7fu) << 15) | ((rt2 & 31u) << 10) | ((rn & 31u) << 5) | (rt1 & 31u);
}
static inline uint32_t a64_stp_x(unsigned rt1, unsigned rt2, unsigned rn, int32_t off) {
    return 0xa9000000u | ((((uint32_t)(off >> 3)) & 0x7fu) << 15) | ((rt2 & 31u) << 10) | ((rn & 31u) << 5) | (rt1 & 31u);
}
static inline uint32_t a64_ldp_q(unsigned rt1, unsigned rt2, unsigned rn, int32_t off) {
    return 0xad400000u | ((((uint32_t)(off >> 4)) & 0x7fu) << 15) | ((rt2 & 31u) << 10) | ((rn & 31u) << 5) | (rt1 & 31u);
}
static inline uint32_t a64_stp_q(unsigned rt1, unsigned rt2, unsigned rn, int32_t off) {
    return 0xad000000u | ((((uint32_t)(off >> 4)) & 0x7fu) << 15) | ((rt2 & 31u) << 10) | ((rn & 31u) << 5) | (rt1 & 31u);
}
static inline uint32_t a64_ldr_q(unsigned rt, unsigned rn, uint32_t off) {
    return 0x3dc00000u | (((off >> 4) & 0xfffu) << 10) | ((rn & 31u) << 5) | (rt & 31u);
}
static inline uint32_t a64_str_q(unsigned rt, unsigned rn, uint32_t off) {
    return 0x3d800000u | (((off >> 4) & 0xfffu) << 10) | ((rn & 31u) << 5) | (rt & 31u);
}
static inline uint32_t a64_cbnz_x(unsigned rt, int32_t disp_insns) {
    return 0xb5000000u | (((uint32_t)disp_insns & 0x7ffffu) << 5) | (rt & 31u);
}
static inline uint32_t a64_b(int32_t disp_insns) {
    return 0x14000000u | ((uint32_t)disp_insns & 0x03ffffffu);
}
static inline uint32_t a64_br(unsigned rn)  { return 0xd61f0000u | ((rn & 31u) << 5); }
static inline uint32_t a64_blr(unsigned rn) { return 0xd63f0000u | ((rn & 31u) << 5); }
static inline uint32_t a64_mrs_nzcv(unsigned rt) { return 0xd53b4200u | (rt & 31u); }
static inline uint32_t a64_msr_nzcv(unsigned rt) { return 0xd51b4200u | (rt & 31u); }

static void emit_mov_imm64(emit_buf *e, unsigned rd, uint64_t val)
{
    int first = 1;
    for (unsigned hw = 0; hw < 4; hw++) {
        uint16_t chunk = (uint16_t)((val >> (hw * 16u)) & 0xffffu);
        if (chunk != 0 || (first && hw == 3)) {
            if (first) {
                emit(e, 0xd2800000u | (hw << 21) | ((uint32_t)chunk << 5) | (rd & 31u));
                first = 0;
            } else {
                emit(e, 0xf2800000u | (hw << 21) | ((uint32_t)chunk << 5) | (rd & 31u));
            }
        }
    }
}

/* Sign-extend n-bit value to int64_t. */
static inline int64_t sext(uint64_t v, unsigned bits)
{
    uint64_t m = 1ULL << (bits - 1u);
    return (int64_t)((v ^ m) - m);
}

/* Emit flag-preserving, ZERO-memory-load shadow-window translation on x27:
     lsr  x28, x27, #32
     cbnz x28, +2                    (skip 1 insn if >= 4 GB)
     orr  x27, x27, #LOW_BASE        (since x27[63:32]==0, OR == ADD with 0 L1 traffic!)
   Zero NZCV modification! Falls back to ldr+add if low_base is non-default. */
static void emit_translate_x27(emit_buf *e)
{
    if (g_dbt_low_base == 0xe00000000ULL) {
        emit(e, a64_lsr_imm(28, 27, 32));
        emit(e, a64_cbnz_x(28, 2));
        emit(e, 0xb25f0b7bu);                        /* orr x27, x27, #0xe00000000 */
    } else if (g_dbt_low_base == 0x400000000000ULL) {
        emit(e, a64_lsr_imm(28, 27, 32));
        emit(e, a64_cbnz_x(28, 2));
        emit(e, 0xb252037bu);                        /* orr x27, x27, #0x400000000000 */
    } else {
        emit(e, a64_lsr_imm(28, 27, 32));
        emit(e, a64_cbnz_x(28, 3));
        emit(e, a64_ldr_x(28, 26, CTX_LOW_BASE));
        emit(e, a64_add_reg(27, 27, 28));
    }
}

/* Load a guest GPR (0..30, or 31=SP if allow_sp else XZR) into dst_reg. */
static void emit_load_guest_gpr(emit_buf *e, unsigned dst_reg, unsigned greg, int allow_sp)
{
    if (greg == 31) {
        if (allow_sp) emit(e, a64_add_imm(dst_reg, 31, 0));
        else          emit(e, a64_mov_x(dst_reg, 31));
    } else if (greg >= 26 && greg <= 28) {
        emit(e, a64_ldr_x(dst_reg, 26, CTX_GX(greg - 26)));
    } else if (dst_reg != greg) {
        emit(e, a64_mov_x(dst_reg, greg));
    }
}

/* Store src_reg back to a guest GPR (0..30, or 31=SP if allow_sp else ignore). */
static void emit_store_guest_gpr(emit_buf *e, unsigned greg, unsigned src_reg, int allow_sp)
{
    if (greg == 31) {
        if (allow_sp) emit(e, a64_add_imm(31, src_reg, 0));
    } else if (greg >= 26 && greg <= 28) {
        emit(e, a64_str_x(src_reg, 26, CTX_GX(greg - 26)));
    } else if (greg != src_reg) {
        emit(e, a64_mov_x(greg, src_reg));
    }
}

/* Emit an instruction that may reference guest x26..x28 in specified bitfield positions.
   read_mask / write_mask bit positions:
     bit 0 (1): bits[4:0]   (Rd/Rt)
     bit 1 (2): bits[9:5]   (Rn)
     bit 2 (4): bits[14:10] (Ra/Rt2)
     bit 3 (8): bits[20:16] (Rm/Rs) */
static void emit_virt_insn(emit_buf *e, uint32_t w, unsigned read_mask, unsigned write_mask)
{
    static const unsigned shifts[4] = { 0, 5, 10, 16 };
    unsigned field_mask = read_mask | write_mask;
    unsigned regs[4] = { 31, 31, 31, 31 };
    int needs_virt = 0;
    uint32_t used_mask = 0;

    for (int i = 0; i < 4; i++) {
        if (!(field_mask & (1u << i))) continue;
        unsigned r = (w >> shifts[i]) & 31u;
        regs[i] = r;
        if (r < 31) used_mask |= (1u << r);
        if (r >= 26 && r <= 28) needs_virt = 1;
    }
    if (!needs_virt) {
        emit(e, w);
        return;
    }

    /* Map each referenced virtual register (26, 27, 28) to a distinct free host temp
       chosen from {x9..x15} that is not used by this instruction. */
    unsigned vmap[3] = { 0, 0, 0 };
    unsigned spilled[3] = { 0, 0, 0 };
    int nspill = 0;
    unsigned v_read[3] = { 0, 0, 0 };
    unsigned v_write[3] = { 0, 0, 0 };

    for (int i = 0; i < 4; i++) {
        if (!(field_mask & (1u << i))) continue;
        unsigned r = regs[i];
        if (r >= 26 && r <= 28) {
            unsigned vi = r - 26;
            if (!vmap[vi]) {
                unsigned pick = 0;
                for (unsigned cand = 9; cand <= 15; cand++) {
                    if (!(used_mask & (1u << cand))) {
                        pick = cand;
                        used_mask |= (1u << cand);
                        break;
                    }
                }
                vmap[vi] = pick;
                spilled[nspill++] = pick;
            }
            if (read_mask  & (1u << i)) v_read[vi]  = 1;
            if (write_mask & (1u << i)) v_write[vi] = 1;
        }
    }

    /* 1. Spill chosen temp host regs to ctx->spill[0..2] */
    for (int k = 0; k < nspill; k++)
        emit(e, a64_str_x(spilled[k], 26, CTX_SPILL(k)));

    /* 2. Load any virtualized input regs from ctx->gx[] */
    for (int vi = 0; vi < 3; vi++) {
        if (vmap[vi] && v_read[vi])
            emit(e, a64_ldr_x(vmap[vi], 26, CTX_GX(vi)));
    }

    /* 3. Emit rewritten instruction with remapped register fields */
    uint32_t nw = w;
    for (int i = 0; i < 4; i++) {
        if (!(field_mask & (1u << i))) continue;
        unsigned r = regs[i];
        if (r >= 26 && r <= 28) {
            nw = (nw & ~(31u << shifts[i])) | (vmap[r - 26] << shifts[i]);
        }
    }
    emit(e, nw);

    /* 4. Store back any written virtualized regs to ctx->gx[] */
    for (int vi = 0; vi < 3; vi++) {
        if (vmap[vi] && v_write[vi])
            emit(e, a64_str_x(vmap[vi], 26, CTX_GX(vi)));
    }

    /* 5. Restore spilled temp host regs */
    for (int k = 0; k < nspill; k++)
        emit(e, a64_ldr_x(spilled[k], 26, CTX_SPILL(k)));
}

/* ----------------------------------------------------- runtime C callbacks */

static uint64_t dbt_compile_block_locked(uint64_t guest_pc);

static uint64_t dbt_lookup_or_compile(dbt_ctx *ctx, uint64_t target_pc)
{
    if (ctx->epoch != g_dbt_epoch) {
        memset(ctx->cache, 0, sizeof(ctx->cache));
        ctx->epoch = g_dbt_epoch;
    }

    uint32_t gidx = (uint32_t)(((target_pc >> 2) ^ (target_pc >> 18)) & DBT_GLOBAL_MASK);
    uint64_t host_code = 0;

    pthread_mutex_lock(&g_code_lock);
    /* Linear probe up to 8 slots in global block table */
    for (uint32_t p = 0; p < 8; p++) {
        dbt_block_ent *b = &g_blocks[(gidx + p) & DBT_GLOBAL_MASK];
        if (b->guest_pc == target_pc && b->host_code) {
            host_code = b->host_code;
            break;
        }
        if (b->guest_pc == 0) break;
    }
    if (!host_code)
        host_code = dbt_compile_block_locked(target_pc);
    pthread_mutex_unlock(&g_code_lock);

    uint32_t cidx = (uint32_t)(((target_pc >> 2) ^ (target_pc >> 16)) & DBT_CACHE_MASK);
    ctx->cache[cidx].guest_pc  = target_pc;
    ctx->cache[cidx].host_code = host_code;
    return host_code;
}

static void dbt_patch_write_locked(uint32_t slot_off, uint32_t insn)
{
    if (g_code_rw) {
        *(volatile uint32_t *)(g_code_rw + slot_off) = insn;
    } else if (g_code_is_map_jit) {
        ilx_jit_write_protect(0);
        *(volatile uint32_t *)(g_code_base + slot_off) = insn;
        ilx_jit_write_protect(1);
    } else {
        return;
    }
    __builtin___clear_cache((char *)(g_code_base + slot_off),
                            (char *)(g_code_base + slot_off + 4));
}

static uint64_t ilx_dbt_lookup_c(dbt_ctx *ctx, uint64_t target_pc)
{
    if (getenv("ILX_DBT_DBG"))
        fprintf(stderr, "[dbt] lookup pc=0x%llx\n", (unsigned long long)target_pc);
    return dbt_lookup_or_compile(ctx, target_pc);
}

static uint64_t ilx_dbt_chain_c(dbt_ctx *ctx, uint64_t target_pc, uint64_t patch_site)
{
    uint64_t target_host = dbt_lookup_or_compile(ctx, target_pc);
    if ((g_code_rw || g_code_is_map_jit) && g_code_base &&
        ilx_dbt_in_code_cache(patch_site) && ilx_dbt_in_code_cache(target_host)) {
        int64_t delta = (int64_t)target_host - (int64_t)patch_site;
        if (delta >= -(120LL << 20) && delta <= (120LL << 20) && (delta & 3) == 0) {
            uint32_t slot_off = (uint32_t)(patch_site - (uint64_t)(uintptr_t)g_code_base);
            pthread_mutex_lock(&g_code_lock);
            if (g_patches && g_patch_n < DBT_PATCH_CAP) {
                g_patches[g_patch_n].slot_off  = slot_off;
                g_patches[g_patch_n].target_pc = target_pc;
                g_patch_n++;
            }
            dbt_patch_write_locked(slot_off, a64_b((int32_t)(delta >> 2)));
            g_stat_chains++;
            pthread_mutex_unlock(&g_code_lock);
        }
    }
    return target_host;
}

static void dbt_print_stats(void);

static uint64_t ilx_dbt_syscall_c(dbt_ctx *ctx, uint64_t guest_pc)
{
    /* Sync virtualized x26..x28 into save_x[26..28] */
    ctx->save_x[26] = ctx->gx[0];
    ctx->save_x[27] = ctx->gx[1];
    ctx->save_x[28] = ctx->gx[2];

    uint64_t nr = ctx->save_x[8];
    uint64_t a[6] = {
        ctx->save_x[0], ctx->save_x[1], ctx->save_x[2],
        ctx->save_x[3], ctx->save_x[4], ctx->save_x[5]
    };
    uint64_t sp = ctx->save_x[31];
    uint64_t next_pc = guest_pc + 4;
    uint64_t tp = ctx->tpidr;
    int exited = 0, exit_code = 0;

    if (getenv("ILX_DBT_DBG"))
        fprintf(stderr, "[dbt] svc nr=%llu pc=0x%llx a0=0x%llx a1=0x%llx a2=0x%llx\n",
                (unsigned long long)nr, (unsigned long long)guest_pc,
                (unsigned long long)a[0], (unsigned long long)a[1], (unsigned long long)a[2]);

    long ret = ilx_trap_dispatch_dbt(nr, a, guest_pc, ctx->save_x, ctx->save_v,
                                     &ctx->save_nzcv, &sp, &next_pc, &tp,
                                     &exited, &exit_code);
    if (getenv("ILX_DBT_DBG"))
        fprintf(stderr, "[dbt] svc nr=%llu -> %ld (0x%llx) next_pc=0x%llx\n",
                (unsigned long long)nr, ret, (unsigned long long)ret, (unsigned long long)next_pc);
    if (exited) {
        dbt_print_stats();
        _exit(exit_code);
    }

    ctx->save_x[0]  = (uint64_t)ret;
    ctx->save_x[31] = sp;
    ctx->tpidr      = tp;
    ctx->gx[0]      = ctx->save_x[26];
    ctx->gx[1]      = ctx->save_x[27];
    ctx->gx[2]      = ctx->save_x[28];

    return dbt_lookup_or_compile(ctx, next_pc);
}

/* ----------------------------------------------------- runtime ASM stubs */

/* Emit save of all guest state (except x26, x27, x28) into ctx (in x26) using STP pairs.
   MUST NOT clobber x27 (callers hold guest_pc/target_pc in x27!). */
static void emit_save_all(emit_buf *e)
{
    for (unsigned i = 0; i < 26; i += 2)
        emit(e, a64_stp_x(i, i + 1, 26, (int32_t)CTX_SAVE_X(i)));
    emit(e, a64_stp_x(29, 30, 26, (int32_t)CTX_SAVE_X(29)));
    emit(e, a64_add_imm(28, 31, 0));                 /* x28 = guest sp */
    emit(e, a64_str_x(28, 26, CTX_SAVE_X(31)));
    emit(e, a64_mrs_nzcv(28));
    emit(e, a64_str_x(28, 26, CTX_SAVE_NZCV));
    for (unsigned q = 0; q < 32; q += 2)
        emit(e, a64_stp_q(q, q + 1, 26, (int32_t)CTX_SAVE_V(q)));
}

/* Emit restore of all guest state (except x26, x27, x28) from ctx (in x26) using LDP pairs.
   MUST NOT clobber x28 (callers hold target host_code in x28!). */
static void emit_restore_all(emit_buf *e)
{
    for (unsigned q = 0; q < 32; q += 2)
        emit(e, a64_ldp_q(q, q + 1, 26, (int32_t)CTX_SAVE_V(q)));
    emit(e, a64_ldr_x(27, 26, CTX_SAVE_NZCV));
    emit(e, a64_msr_nzcv(27));
    emit(e, a64_ldr_x(27, 26, CTX_SAVE_X(31)));
    emit(e, a64_add_imm(31, 27, 0));                 /* sp = guest sp */
    emit(e, a64_ldp_x(29, 30, 26, (int32_t)CTX_SAVE_X(29)));
    for (unsigned i = 0; i < 26; i += 2)
        emit(e, a64_ldp_x(i, i + 1, 26, (int32_t)CTX_SAVE_X(i)));
}

/* Lean save/restore for C lookup/chain helpers (AAPCS64 preserves x19..x25 and fp).
   emit_save_caller preserves x27 (arg1 = target_pc); emit_restore_caller preserves x28 (host_code)! */
static void emit_save_caller(emit_buf *e)
{
    for (unsigned i = 0; i < 20; i += 2)
        emit(e, a64_stp_x(i, i + 1, 26, (int32_t)CTX_SAVE_X(i)));
    emit(e, a64_str_x(30, 26, CTX_SAVE_X(30)));
    emit(e, a64_add_imm(28, 31, 0));
    emit(e, a64_str_x(28, 26, CTX_SAVE_X(31)));
    emit(e, a64_mrs_nzcv(28));
    emit(e, a64_str_x(28, 26, CTX_SAVE_NZCV));
    for (unsigned q = 0; q < 32; q += 2)
        emit(e, a64_stp_q(q, q + 1, 26, (int32_t)CTX_SAVE_V(q)));
}

static void emit_restore_caller(emit_buf *e)
{
    for (unsigned q = 0; q < 32; q += 2)
        emit(e, a64_ldp_q(q, q + 1, 26, (int32_t)CTX_SAVE_V(q)));
    emit(e, a64_ldr_x(27, 26, CTX_SAVE_NZCV));
    emit(e, a64_msr_nzcv(27));
    emit(e, a64_ldr_x(27, 26, CTX_SAVE_X(31)));
    emit(e, a64_add_imm(31, 27, 0));
    emit(e, a64_ldr_x(30, 26, CTX_SAVE_X(30)));
    for (unsigned i = 0; i < 20; i += 2)
        emit(e, a64_ldp_x(i, i + 1, 26, (int32_t)CTX_SAVE_X(i)));
}

/* Inline 16384-entry L1 cache lookup + dedicated hardware BTB `br x28`!
   Input: x27 = target guest PC, x26 = dbt_ctx*. Preserves ALL guest regs & NZCV. */
static void emit_indirect_dispatch(emit_buf *e)
{
    emit(e, a64_str_x(16, 26, CTX_SPILL(0)));
    emit(e, a64_lsr_imm(16, 27, 2));
    emit(e, a64_eor_lsr(16, 16, 27, 16));
    emit(e, a64_and_3fff(16, 16));
    emit(e, a64_add_imm_lsl12(28, 26, 1));           /* x28 = &ctx->cache[0] (+0x1000) */
    emit(e, a64_add_lsl(28, 28, 16, 4));             /* x28 = &ctx->cache[idx] */
    emit(e, a64_ldp_x(16, 28, 28, 0));               /* x16 = guest_pc, x28 = host_code */
    emit(e, a64_eor_lsr(16, 16, 27, 0));             /* 0 iff equal (zero NZCV clobber!) */
    emit(e, a64_cbnz_x(16, 3));                      /* miss -> +3 insns */
    emit(e, a64_ldr_x(16, 26, CTX_SPILL(0)));
    emit(e, a64_br(28));                             /* HIT! */
    /* miss: */
    emit(e, a64_ldr_x(16, 26, CTX_SPILL(0)));
    emit(e, a64_ldr_x(28, 26, CTX_LOOKUP_STUB));
    emit(e, a64_br(28));
}

static void code_cache_init(void)
{
    if (g_code_base) return;

    g_blocks = calloc(DBT_GLOBAL_SIZE, sizeof(dbt_block_ent));
    g_patches = calloc(DBT_PATCH_CAP, sizeof(dbt_patch_ent));
    if (!g_blocks || !g_patches) { perror("dbt calloc"); _exit(127); }

#if !defined(ILX_IOS) && defined(MAP_JIT)
    g_code_base = mmap(NULL, DBT_CODE_CAP, PROT_READ | PROT_WRITE | PROT_EXEC,
                       MAP_PRIVATE | MAP_ANON | MAP_JIT, -1, 0);
    if (g_code_base != MAP_FAILED) {
        g_code_is_map_jit = 1;
    } else
#endif
    {
#ifdef ILX_IOS
        mach_vm_address_t rw_a = 0;
        if (mach_vm_allocate(mach_task_self(), &rw_a, DBT_CODE_CAP, VM_FLAGS_ANYWHERE) == KERN_SUCCESS) {
            /* Request RWX max-prot so dual-mapped RX alias can take VM_PROT_EXECUTE. */
            (void)mach_vm_protect(mach_task_self(), rw_a, DBT_CODE_CAP, TRUE,
                                  VM_PROT_READ | VM_PROT_WRITE | VM_PROT_EXECUTE);
            /* Try dual-mapping (permanent RX alias + permanent RW backing) via
               mach_vm_remap so concurrent worker threads NEVER race on mprotect W^X! */
            mach_vm_address_t rx_a = 0;
            vm_prot_t cur_p = 0, max_p = 0;
            kern_return_t rkr = mach_vm_remap(mach_task_self(), &rx_a, DBT_CODE_CAP, 0,
                                              VM_FLAGS_ANYWHERE, mach_task_self(), rw_a,
                                              FALSE /* shared physical pages */,
                                              &cur_p, &max_p, VM_INHERIT_NONE);
            if (rkr == KERN_SUCCESS &&
                mach_vm_protect(mach_task_self(), rx_a, DBT_CODE_CAP, FALSE,
                                VM_PROT_READ | VM_PROT_EXECUTE) == KERN_SUCCESS) {
                /* Verify write-through alias works before trusting it. */
                *(volatile uint32_t *)(uintptr_t)rw_a = 0xd65f03c0u; /* RET */
                __builtin___clear_cache((char *)(uintptr_t)rx_a, (char *)(uintptr_t)(rx_a + 4));
                if (*(volatile uint32_t *)(uintptr_t)rx_a == 0xd65f03c0u) {
                    g_code_base = (uint8_t *)(uintptr_t)rx_a;
                    g_code_rw   = (uint8_t *)(uintptr_t)rw_a;
                } else {
                    mach_vm_deallocate(mach_task_self(), rx_a, DBT_CODE_CAP);
                    g_code_base = (uint8_t *)(uintptr_t)rw_a;
                    g_code_rw   = NULL;
                }
            } else {
                if (rkr == KERN_SUCCESS)
                    mach_vm_deallocate(mach_task_self(), rx_a, DBT_CODE_CAP);
                g_code_base = (uint8_t *)(uintptr_t)rw_a;
                g_code_rw   = NULL;
            }
        } else {
            g_code_base = MAP_FAILED;
        }
#else
        g_code_base = mmap(NULL, DBT_CODE_CAP, PROT_READ | PROT_WRITE,
                           MAP_PRIVATE | MAP_ANON, -1, 0);
#endif
        g_code_is_map_jit = 0;
    }
    if (g_code_base == MAP_FAILED) {
        perror("dbt mmap code cache");
        _exit(127);
    }

    uint32_t tmp[512];
    emit_buf eb;

    /* 1. lookup_stub: x26 = ctx, x27 = target_pc -> returns into host_code */
    eb.buf = tmp; eb.cap = 512; eb.n = 0;
    emit_save_caller(&eb);
    emit(&eb, a64_ldr_x(28, 26, CTX_HOST_SP));
    emit(&eb, a64_add_imm(31, 28, 0));               /* sp = host_sp */
    emit(&eb, a64_mov_x(0, 26));                     /* arg0 = ctx */
    emit(&eb, a64_mov_x(1, 27));                     /* arg1 = target_pc */
    emit_mov_imm64(&eb, 9, (uint64_t)(uintptr_t)&ilx_dbt_lookup_c);
    emit(&eb, a64_blr(9));
    emit(&eb, a64_mov_x(28, 0));                     /* x28 = host_code */
    emit_restore_caller(&eb);
    emit(&eb, a64_br(28));
    g_lookup_stub = (uint64_t)(uintptr_t)code_commit(eb.buf, eb.n);

    /* 2. syscall_stub: x26 = ctx, x27 = guest_pc of SVC */
    eb.n = 0;
    emit_save_all(&eb);
    emit(&eb, a64_ldr_x(28, 26, CTX_HOST_SP));
    emit(&eb, a64_add_imm(31, 28, 0));               /* sp = host_sp */
    emit(&eb, a64_mov_x(0, 26));                     /* arg0 = ctx */
    emit(&eb, a64_mov_x(1, 27));                     /* arg1 = guest_pc */
    emit_mov_imm64(&eb, 9, (uint64_t)(uintptr_t)&ilx_dbt_syscall_c);
    emit(&eb, a64_blr(9));
    emit(&eb, a64_mov_x(28, 0));                     /* x28 = next host_code */
    emit_restore_all(&eb);
    emit(&eb, a64_br(28));
    g_syscall_stub = (uint64_t)(uintptr_t)code_commit(eb.buf, eb.n);

    /* 3. indirect_stub: x26 = ctx, x27 = target_pc. Fast 16384-entry cache lookup! */
    eb.n = 0;
    emit_indirect_dispatch(&eb);
    g_indirect_stub = (uint64_t)(uintptr_t)code_commit(eb.buf, eb.n);

    /* 4. enter_stub(dbt_ctx *ctx, uint64_t first_host_code):
          Save host SP in ctx->host_sp, load initial guest regs, jump! */
    eb.n = 0;
    emit(&eb, a64_mov_x(26, 0));                     /* x26 = ctx */
    emit(&eb, a64_mov_x(28, 1));                     /* x28 = first_host_code */
    emit(&eb, a64_add_imm(27, 31, 0));               /* x27 = current host SP */
    emit(&eb, a64_sub_imm(27, 27, 256));             /* safety margin (16-aligned) */
    emit(&eb, a64_str_x(27, 26, CTX_HOST_SP));
    emit_restore_all(&eb);
    emit(&eb, a64_br(28));
    g_enter_stub = (uint64_t)(uintptr_t)code_commit(eb.buf, eb.n);

    /* 5. chain_stub: x26 = ctx, x27 = target_pc, ctx->spill[1] = patch_site */
    eb.n = 0;
    emit_save_caller(&eb);
    emit(&eb, a64_ldr_x(28, 26, CTX_HOST_SP));
    emit(&eb, a64_add_imm(31, 28, 0));               /* sp = host_sp */
    emit(&eb, a64_mov_x(0, 26));                     /* arg0 = ctx */
    emit(&eb, a64_mov_x(1, 27));                     /* arg1 = target_pc */
    emit(&eb, a64_ldr_x(2, 26, CTX_SPILL(1)));       /* arg2 = patch_site */
    emit_mov_imm64(&eb, 9, (uint64_t)(uintptr_t)&ilx_dbt_chain_c);
    emit(&eb, a64_blr(9));
    emit(&eb, a64_mov_x(28, 0));                     /* x28 = host_code */
    emit_restore_caller(&eb);
    emit(&eb, a64_br(28));
    g_chain_stub = (uint64_t)(uintptr_t)code_commit(eb.buf, eb.n);

    /* Advance g_code_used to next page so resets never overwrite stubs. */
    if (g_code_used < ILX_PAGE_SIZE) g_code_used = ILX_PAGE_SIZE;
}

/* ----------------------------------------------------- block exit helpers */

typedef struct {
    uint32_t insn_idx;
    uint64_t target_pc;
} dbt_pending_exit;

typedef struct {
    dbt_pending_exit exits[2];
    int              n;
} dbt_exit_list;

static void emit_exit_to_pc(emit_buf *e, uint64_t target_pc, uint64_t block_guest_pc,
                            dbt_exit_list *el)
{
    /* Direct 1-instruction back-edge for self-loops & direct self-recursion! */
    if (target_pc == block_guest_pc) {
        emit(e, a64_b(-(int32_t)e->n));
        return;
    }
    if (g_code_rw || g_code_is_map_jit) {
        /* CMODX-safe patchable direct-chain slot: [slot+0] is NOP and gets
           atomically patched to `b target_host` (NOP <-> B is architecturally
           guaranteed safe for concurrent fetch+execute on ARM64!). */
        if (el && el->n < 2) {
            el->exits[el->n].insn_idx  = (uint32_t)e->n;
            el->exits[el->n].target_pc = target_pc;
            el->n++;
        }
        emit(e, a64_nop());                          /* [slot+0]: patched NOP <-> B */
        emit(e, 0x10fffffcu);                        /* [slot+4]: adr x28, #-4 */
        emit(e, a64_str_x(28, 26, CTX_SPILL(1)));
        emit_mov_imm64(e, 27, target_pc);
        emit(e, a64_ldr_x(28, 26, CTX_CHAIN_STUB));
        emit(e, a64_br(28));
        return;
    }
    emit_mov_imm64(e, 27, target_pc);
    emit(e, a64_ldr_x(28, 26, CTX_INDIRECT_STUB));
    emit(e, a64_br(28));
}

static void emit_exit_indirect(emit_buf *e, unsigned target_greg)
{
    emit_load_guest_gpr(e, 27, target_greg, 0);
    emit(e, a64_ldr_x(28, 26, CTX_INDIRECT_STUB));
    emit(e, a64_br(28));
}

/* --------------------------------------------------- instruction translator */

/* Translate one Load/Store instruction. Returns 1 if handled. */
static int translate_load_store(emit_buf *e, uint32_t w, uint64_t gpc,
                                uint32_t *adrp_valid, const uint64_t adrp_val[32])
{
    /* 1. Load Register (Literal): (w & 0x3b000000) == 0x18000000 */
    if ((w & 0x3b000000u) == 0x18000000u) {
        unsigned opc = (w >> 30) & 3u;
        unsigned V   = (w >> 26) & 1u;
        unsigned rt  = w & 31u;
        int64_t  off = sext((w >> 5) & 0x7ffffu, 19) * 4;
        uint64_t target = (uint64_t)((int64_t)gpc + off);
        if (!V && opc == 3) {
            /* PRFM literal -> NOP */
            emit(e, a64_nop());
            return 1;
        }
        if (!V && rt < 31) *adrp_valid &= ~(1u << rt);
        uint64_t host_ea = ilx_dbt_va_to_host(target);
        emit_mov_imm64(e, 27, host_ea);
        /* Build equivalent unsigned-offset-0 LDR Rt, [x27, #0] */
        uint32_t ldr0 = 0;
        if (!V) {
            if      (opc == 0) ldr0 = 0xb9400000u; /* LDR Wt */
            else if (opc == 1) ldr0 = 0xf9400000u; /* LDR Xt */
            else               ldr0 = 0xb9800000u; /* LDRSW Xt */
        } else {
            if      (opc == 0) ldr0 = 0xbd400000u; /* LDR St */
            else if (opc == 1) ldr0 = 0xfd400000u; /* LDR Dt */
            else               ldr0 = 0x3dc00000u; /* LDR Qt */
        }
        if (!V && rt >= 26 && rt <= 28) {
            emit(e, ldr0 | (27u << 5) | 28u);
            emit(e, a64_str_x(28, 26, CTX_GX(rt - 26)));
        } else {
            emit(e, ldr0 | (27u << 5) | rt);
        }
        return 1;
    }

    /* 2. Load/Store Register Pair (LDP/STP/LDNP/STNP/LDPSW): (w & 0x3a000000) == 0x28000000 */
    if ((w & 0x3a000000u) == 0x28000000u) {
        unsigned rn   = (w >> 5) & 31u;
        unsigned rt1  = w & 31u;
        unsigned rt2  = (w >> 10) & 31u;
        unsigned V    = (w >> 26) & 1u;
        unsigned L    = (w >> 22) & 1u;
        unsigned opc  = (w >> 30) & 3u;
        unsigned mode = (w >> 23) & 7u; /* 0=NP, 1=post, 2=signed, 3=pre */

        if (L && !V) {
            if (rt1 < 31) *adrp_valid &= ~(1u << rt1);
            if (rt2 < 31) *adrp_valid &= ~(1u << rt2);
        }
        if ((mode == 1u || mode == 3u) && rn < 31)
            *adrp_valid &= ~(1u << rn);

        /* Fast path: native [sp, #imm] stack pair access when no < 4 GB stack is active! */
        if (rn == 31u && !g_low_sp_seen) {
            if (!V && ((rt1 >= 26 && rt1 <= 28) || (rt2 >= 26 && rt2 <= 28)))
                emit_virt_insn(e, w, L ? 0u : (1u | 4u), L ? (1u | 4u) : 0u);
            else
                emit(e, w);
            return 1;
        }

        /* Non-writeback signed/NP offset: fold imm7 directly into final LDP/STP [x27, #imm]! */
        if (mode == 0u || mode == 2u) {
            emit_load_guest_gpr(e, 27, rn, 1);
            emit_translate_x27(e);
            uint32_t nw = (w & ~(31u << 5)) | (27u << 5);
            if (!V && ((rt1 >= 26 && rt1 <= 28) || (rt2 >= 26 && rt2 <= 28)))
                emit_virt_insn(e, nw, L ? 0u : (1u | 4u), L ? (1u | 4u) : 0u);
            else
                emit(e, nw);
            return 1;
        }

        unsigned scale = V ? (2u + opc) : ((opc == 2u) ? 3u : 2u);
        int64_t  off   = sext((w >> 15) & 0x7fu, 7) << scale;

        /* Compute guest EA into x27 */
        emit_load_guest_gpr(e, 27, rn, 1);
        if (mode != 1u && off != 0) {
            if (off > 0) emit(e, a64_add_imm(27, 27, (uint32_t)off));
            else         emit(e, a64_sub_imm(27, 27, (uint32_t)(-off)));
        }
        /* For pre-index, update Rn with guest EA before translating x27 */
        if (mode == 3u)
            emit_store_guest_gpr(e, rn, 27, 1);

        emit_translate_x27(e);

        /* Convert to signed-offset-0 [x27, #0] */
        uint32_t base_op = (w & 0xfc407c1fu) | 0x01000000u | (27u << 5);
        if (!V && ((rt1 >= 26 && rt1 <= 28) || (rt2 >= 26 && rt2 <= 28))) {
            emit_virt_insn(e, base_op, L ? 0u : (1u | 4u), L ? (1u | 4u) : 0u);
        } else {
            emit(e, base_op);
        }

        /* For post-index, update Rn = Rn + off */
        if (mode == 1u && off != 0) {
            emit_load_guest_gpr(e, 27, rn, 1);
            if (off > 0) emit(e, a64_add_imm(27, 27, (uint32_t)off));
            else         emit(e, a64_sub_imm(27, 27, (uint32_t)(-off)));
            emit_store_guest_gpr(e, rn, 27, 1);
        }
        return 1;
    }

    /* 3. Load/Store Register (unsigned imm, unscaled, pre, post, unpriv, reg-offset, atomics):
          (w & 0x3a000000) == 0x38000000 */
    if ((w & 0x3a000000u) == 0x38000000u) {
        unsigned size = (w >> 30) & 3u;
        unsigned V    = (w >> 26) & 1u;
        unsigned opc  = (w >> 22) & 3u;
        unsigned rn   = (w >> 5) & 31u;
        unsigned rt   = w & 31u;
        unsigned is_uimm = (w >> 24) & 1u;

        /* 3a. LSE Atomics: is_uimm==0, V==0, bit21==1, bits[11:10]==00 (LDADD/SWP/etc.) */
        if (!is_uimm && !V && ((w >> 21) & 1u) && (((w >> 10) & 3u) == 0u)) {
            if (rt < 31) *adrp_valid &= ~(1u << rt);
            emit_load_guest_gpr(e, 27, rn, 1);
            emit_translate_x27(e);
            uint32_t nw = (w & ~(31u << 5)) | (27u << 5);
            emit_virt_insn(e, nw, 8u, 1u);
            return 1;
        }

        /* PRFM (size==3, V==0, opc==2) -> NOP */
        if (!V && size == 3u && opc == 2u) {
            emit(e, a64_nop());
            return 1;
        }

        unsigned is_load = (opc != 0u) && !(V && opc == 2u); /* STR has opc=0, STR Q has V=1,opc=2 */
        if (V && size == 0u && opc == 2u) is_load = 0;       /* STR Q */
        if (V && size == 0u && opc == 3u) is_load = 1;       /* LDR Q */

        unsigned scale = (V && size == 0u && (opc & 2u)) ? 4u : size;
        int is_reg_off = (!is_uimm && ((w >> 21) & 1u) && (((w >> 10) & 3u) == 2u));

        /* Check ADRP constant BEFORE invalidating rt (handles `ldr x0, [x0, #off]`!) */
        int adrp_hit = (is_uimm && rn < 31 && ((*adrp_valid >> rn) & 1u));
        uint64_t adrp_page = adrp_hit ? adrp_val[rn] : 0;

        if (is_load && !V && rt < 31)
            *adrp_valid &= ~(1u << rt);
        if (!is_uimm && !is_reg_off && (((w >> 10) & 1u) != 0u) && rn < 31)
            *adrp_valid &= ~(1u << rn);

        /* Fast path A: native [sp, #imm] stack load/store when no < 4 GB stack is active! */
        if (rn == 31u && !g_low_sp_seen && !is_reg_off) {
            if (!V && rt >= 26 && rt <= 28)
                emit_virt_insn(e, w, is_load ? 0u : 1u, is_load ? 1u : 0u);
            else
                emit(e, w);
            return 1;
        }

        /* Fast path B: ADRP + LDR/STR [Rn, #uimm] compile-time host EA fusion (0 branches!) */
        if (adrp_hit) {
            uint32_t uoff = ((w >> 10) & 0xfffu) << scale;
            uint64_t host_ea = ilx_dbt_va_to_host(adrp_page + (uint64_t)uoff);
            emit_mov_imm64(e, 27, host_ea);
            uint32_t base_op = (w & 0xffc0001fu) | 0x01000000u | (27u << 5);
            if (!V && rt >= 26 && rt <= 28)
                emit_virt_insn(e, base_op, is_load ? 0u : 1u, is_load ? 1u : 0u);
            else
                emit(e, base_op);
            return 1;
        }

        /* Fast path C: Non-writeback unsigned-imm or unscaled offset -> fold imm into LDR/STR! */
        if (is_uimm || (!is_reg_off && (((w >> 10) & 3u) == 0u))) {
            emit_load_guest_gpr(e, 27, rn, 1);
            emit_translate_x27(e);
            uint32_t nw = (w & ~(31u << 5)) | (27u << 5);
            if (!V && rt >= 26 && rt <= 28)
                emit_virt_insn(e, nw, is_load ? 0u : 1u, is_load ? 1u : 0u);
            else
                emit(e, nw);
            return 1;
        }

        int mode_writeback = 0; /* 0=none, 1=post, 3=pre */
        int64_t wb_off = 0;

        if (is_reg_off) {
            /* Register offset: [Rn, Rm, option {#S ? scale : 0}] */
            unsigned rm  = (w >> 16) & 31u;
            unsigned opt = (w >> 13) & 7u;
            unsigned S   = (w >> 12) & 1u;
            unsigned sh  = S ? scale : 0u;
            emit_load_guest_gpr(e, 27, rn, 1);
            emit_load_guest_gpr(e, 28, rm, 0);
            /* ADD (extended register) X27, X27, X28, <opt> #<sh> */
            emit(e, 0x8b200000u | (28u << 16) | (opt << 13) | (sh << 10) | (27u << 5) | 27u);
        } else {
            /* Post-index (01), Unprivileged (10), Pre-index (11) */
            unsigned sub = (w >> 10) & 3u;
            int64_t  simm = sext((w >> 12) & 0x1ffu, 9);
            emit_load_guest_gpr(e, 27, rn, 1);
            if (sub == 1u) {
                mode_writeback = 1;
                wb_off = simm;
            } else {
                if (simm > 0) emit(e, a64_add_imm(27, 27, (uint32_t)simm));
                else if (simm < 0) emit(e, a64_sub_imm(27, 27, (uint32_t)(-simm)));
                if (sub == 3u) {
                    mode_writeback = 3;
                    emit_store_guest_gpr(e, rn, 27, 1);
                }
            }
        }

        emit_translate_x27(e);

        /* Zero-offset unsigned immediate [x27, #0] */
        uint32_t base_op = (w & 0xffc0001fu) | 0x01000000u | (27u << 5);
        if (!V && rt >= 26 && rt <= 28) {
            emit_virt_insn(e, base_op, is_load ? 0u : 1u, is_load ? 1u : 0u);
        } else {
            emit(e, base_op);
        }

        if (mode_writeback == 1 && wb_off != 0) {
            emit_load_guest_gpr(e, 27, rn, 1);
            if (wb_off > 0) emit(e, a64_add_imm(27, 27, (uint32_t)wb_off));
            else            emit(e, a64_sub_imm(27, 27, (uint32_t)(-wb_off)));
            emit_store_guest_gpr(e, rn, 27, 1);
        }
        return 1;
    }

    /* 4. Load/Store Exclusive, Load-Acquire/Store-Release, CAS/CASP:
          (w & 0x3f000000) == 0x08000000 */
    if ((w & 0x3f000000u) == 0x08000000u) {
        unsigned rn = (w >> 5) & 31u;
        unsigned rt = w & 31u;
        unsigned rs = (w >> 16) & 31u;
        if (rt < 31) *adrp_valid &= ~(1u << rt);
        if (rs < 31) *adrp_valid &= ~(1u << rs);
        if ((w >> 21) & 1u) {
            unsigned rt2 = (w >> 10) & 31u;
            if (rt2 < 31) *adrp_valid &= ~(1u << rt2);
        }
        /* Conservatively treat Rt, Rs (and Rt2 for pairs/CASP) as read+write
           so LDXR/STXR/LDAR/STLR/CAS/CASP all preserve & update x26..x28 safely. */
        unsigned rw = 1u | 8u;
        if ((w >> 21) & 1u) rw |= 4u;
        emit_load_guest_gpr(e, 27, rn, 1);
        emit_translate_x27(e);
        uint32_t nw = (w & ~(31u << 5)) | (27u << 5);
        emit_virt_insn(e, nw, rw, rw);
        return 1;
    }

    /* 4b. Load-Acquire RCpc / Store-Release Unscaled Immediate (LDAPUR / STLUR):
           (w & 0x3f200c00) == 0x19000000 */
    if ((w & 0x3f200c00u) == 0x19000000u) {
        unsigned rn   = (w >> 5) & 31u;
        unsigned rt   = w & 31u;
        unsigned opc  = (w >> 22) & 3u;
        int is_load   = (opc != 0u);
        if (is_load && rt < 31) *adrp_valid &= ~(1u << rt);
        int64_t  simm = sext((w >> 12) & 0x1ffu, 9);
        emit_load_guest_gpr(e, 27, rn, 1);
        if (simm > 0)      emit(e, a64_add_imm(27, 27, (uint32_t)simm));
        else if (simm < 0) emit(e, a64_sub_imm(27, 27, (uint32_t)(-simm)));
        emit_translate_x27(e);
        uint32_t base_op = (w & 0xffe00c1fu) | (27u << 5); /* imm9 = 0, Rn = x27 */
        if (rt >= 26 && rt <= 28)
            emit_virt_insn(e, base_op, is_load ? 0u : 1u, is_load ? 1u : 0u);
        else
            emit(e, base_op);
        return 1;
    }

    /* 5. Advanced SIMD Load/Store multiple & single structures (LD1..4 / ST1..4):
          (w & 0xbf000000) == 0x0c000000 or 0x0d000000 (bit30==0) */
    if ((w & 0xbe000000u) == 0x0c000000u) {
        unsigned rn = (w >> 5) & 31u;
        unsigned post = (w >> 23) & 1u;
        if (post && rn < 31) *adrp_valid &= ~(1u << rn);
        unsigned rm = (w >> 16) & 31u;
        emit_load_guest_gpr(e, 27, rn, 1);
        emit_translate_x27(e);
        if (!post) {
            emit(e, (w & ~(31u << 5)) | (27u << 5));
        } else {
            /* Compute byte increment for immediate post-index (rm == 31) or register Rm */
            uint32_t nw = (w & ~((31u << 5) | (1u << 23) | (31u << 16))) | (27u << 5);
            emit(e, nw);
            if (rm != 31) {
                emit_load_guest_gpr(e, 27, rn, 1);
                emit_load_guest_gpr(e, 28, rm, 0);
                emit(e, a64_add_reg(27, 27, 28));
                emit_store_guest_gpr(e, rn, 27, 1);
            } else {
                uint32_t inc = 0;
                if ((w & 0x01000000u) == 0u) {
                    /* Multiple structures: opcode [15:12], Q [30] */
                    unsigned Q = (w >> 30) & 1u;
                    unsigned opc = (w >> 12) & 0xfu;
                    unsigned nregs = 1;
                    switch (opc) {
                    case 0: case 2: nregs = 4; break;
                    case 4: case 6: nregs = 3; break;
                    case 8: case 10: nregs = 2; break;
                    default: nregs = 1; break;
                    }
                    inc = nregs * (Q ? 16u : 8u);
                } else {
                    /* Single structure: R[21], opcode[15:13], size[11:10] */
                    unsigned R = (w >> 21) & 1u;
                    unsigned opc = (w >> 13) & 7u;
                    unsigned sz = (w >> 10) & 3u;
                    unsigned esz = 1;
                    if (opc == 0 || opc == 1) esz = 1;
                    else if (opc == 2 || opc == 3) esz = 2;
                    else if (opc == 4 || opc == 5) esz = (sz & 1u) ? 8u : 4u;
                    else esz = 1u << sz;
                    unsigned nstruct = ((opc & 1u) << 1) | R;
                    inc = (nstruct + 1u) * esz;
                }
                emit_load_guest_gpr(e, 27, rn, 1);
                emit(e, a64_add_imm(27, 27, inc));
                emit_store_guest_gpr(e, rn, 27, 1);
            }
        }
        return 1;
    }

    return 0;
}

/* Translate a single basic block starting at guest_pc. Must hold g_code_lock. */
static uint64_t dbt_compile_block_locked(uint64_t guest_pc)
{
    uint32_t tmp[4096];
    emit_buf eb = { tmp, 4096, 0 };

    uint64_t gpc = guest_pc;
    const int MAX_INSNS = 128;
    int count = 0;
    int terminated = 0;
    uint32_t adrp_valid = 0;
    uint64_t adrp_val[32];
    dbt_exit_list exits = { .n = 0 };

    while (count < MAX_INSNS && eb.n < 3800) {
        uint64_t host_pc = ilx_dbt_va_to_host(gpc);
        uint32_t w;
        memcpy(&w, (const void *)(uintptr_t)host_pc, 4);
        count++;

        uint32_t op0 = (w >> 25) & 0xfu;

        /* ---- Group 1: Data Processing Immediate (op0 = 100x) ---- */
        if ((op0 & 0xeu) == 0x8u) {
            /* ADR / ADRP: (w & 0x1f000000) == 0x10000000 */
            if ((w & 0x1f000000u) == 0x10000000u) {
                unsigned rd = w & 31u;
                uint64_t immlo = (w >> 29) & 3u;
                uint64_t immhi = (w >> 5) & 0x7ffffu;
                int64_t  imm = sext((immhi << 2) | immlo, 21);
                uint64_t val = (w & 0x80000000u)
                    ? (uint64_t)((int64_t)(gpc & ~0xfffULL) + (imm << 12))
                    : (uint64_t)((int64_t)gpc + imm);
                if (rd != 31) {
                    if (rd >= 26 && rd <= 28) {
                        emit_mov_imm64(&eb, 27, val);
                        emit(&eb, a64_str_x(27, 26, CTX_GX(rd - 26)));
                    } else {
                        emit_mov_imm64(&eb, rd, val);
                    }
                    if (val >= 0x10000ULL && val < 0x100000000ULL) {
                        adrp_val[rd] = val;
                        adrp_valid |= (1u << rd);
                    } else {
                        adrp_valid &= ~(1u << rd);
                    }
                }
                gpc += 4;
                continue;
            }
            if ((w & 31u) < 31u) adrp_valid &= ~(1u << (w & 31u));
            /* Move wide (MOVN/MOVZ/MOVK): (w & 0x1f800000) == 0x12800000 */
            if ((w & 0x1f800000u) == 0x12800000u) {
                unsigned is_movk = ((w >> 29) & 3u) == 3u;
                emit_virt_insn(&eb, w, is_movk ? 1u : 0u, 1u);
                gpc += 4;
                continue;
            }
            /* Extract (EXTR): (w & 0x1f800000) == 0x13800000 */
            if ((w & 0x1f800000u) == 0x13800000u) {
                emit_virt_insn(&eb, w, 2u | 8u, 1u);
                gpc += 4;
                continue;
            }
            /* Bitfield (SBFM/BFM/UBFM): (w & 0x1f800000) == 0x13000000 */
            if ((w & 0x1f800000u) == 0x13000000u) {
                unsigned is_bfm = ((w >> 29) & 3u) == 1u;
                emit_virt_insn(&eb, w, 2u | (is_bfm ? 1u : 0u), 1u);
                gpc += 4;
                continue;
            }
            /* ADD/SUB/ADDS/SUBS/AND/ORR/EOR/ANDS immediate */
            emit_virt_insn(&eb, w, 2u, 1u);
            gpc += 4;
            continue;
        }

        /* ---- Group 2: Branches, Exceptions & System (op0 = 101x) ---- */
        if ((op0 & 0xeu) == 0xau) {
            /* B / BL imm26 */
            if ((w & 0x7c000000u) == 0x14000000u) {
                int64_t off = sext(w & 0x03ffffffu, 26) * 4;
                uint64_t target = (uint64_t)((int64_t)gpc + off);
                if (w & 0x80000000u) /* BL */
                    emit_mov_imm64(&eb, 30, gpc + 4);
                emit_exit_to_pc(&eb, target, guest_pc, &exits);
                gpc += 4;
                terminated = 1;
                break;
            }
            /* B.cond imm19 */
            if ((w & 0xff000010u) == 0x54000000u) {
                unsigned cond = w & 0xfu;
                int64_t off = sext((w >> 5) & 0x7ffffu, 19) * 4;
                uint64_t target = (uint64_t)((int64_t)gpc + off);
                if (target == guest_pc) {
                    /* 1-instruction native loop back-edge! */
                    int32_t disp = -(int32_t)eb.n;
                    emit(&eb, 0x54000000u | (((uint32_t)disp & 0x7ffffu) << 5) | cond);
                    emit_exit_to_pc(&eb, gpc + 4, guest_pc, &exits);
                } else {
                    /* Emit B.!cond to skip taken-exit */
                    size_t br_idx = eb.n;
                    emit(&eb, 0x54000000u | (cond ^ 1u));
                    emit_exit_to_pc(&eb, target, guest_pc, &exits);
                    size_t fall_idx = eb.n;
                    eb.buf[br_idx] |= (((uint32_t)(fall_idx - br_idx) & 0x7ffffu) << 5);
                    emit_exit_to_pc(&eb, gpc + 4, guest_pc, &exits);
                }
                gpc += 4;
                terminated = 1;
                break;
            }
            /* CBZ / CBNZ */
            if ((w & 0x7e000000u) == 0x34000000u) {
                unsigned rt = w & 31u;
                int64_t off = sext((w >> 5) & 0x7ffffu, 19) * 4;
                uint64_t target = (uint64_t)((int64_t)gpc + off);
                unsigned test_reg = rt;
                if (rt >= 26 && rt <= 28) {
                    emit(&eb, a64_ldr_x(27, 26, CTX_GX(rt - 26)));
                    test_reg = 27;
                }
                if (target == guest_pc) {
                    int32_t disp = -(int32_t)eb.n;
                    emit(&eb, (w & 0xff000000u) | (((uint32_t)disp & 0x7ffffu) << 5) | test_reg);
                    emit_exit_to_pc(&eb, gpc + 4, guest_pc, &exits);
                } else {
                    /* Invert bit24 (CBZ <-> CBNZ) to skip taken-exit */
                    uint32_t inv = (w ^ 0x01000000u) & 0xff000000u;
                    size_t br_idx = eb.n;
                    emit(&eb, inv | test_reg);
                    emit_exit_to_pc(&eb, target, guest_pc, &exits);
                    size_t fall_idx = eb.n;
                    eb.buf[br_idx] |= (((uint32_t)(fall_idx - br_idx) & 0x7ffffu) << 5);
                    emit_exit_to_pc(&eb, gpc + 4, guest_pc, &exits);
                }
                gpc += 4;
                terminated = 1;
                break;
            }
            /* TBZ / TBNZ */
            if ((w & 0x7e000000u) == 0x36000000u) {
                unsigned rt = w & 31u;
                int64_t off = sext((w >> 5) & 0x3fffu, 14) * 4;
                uint64_t target = (uint64_t)((int64_t)gpc + off);
                unsigned test_reg = rt;
                if (rt >= 26 && rt <= 28) {
                    emit(&eb, a64_ldr_x(27, 26, CTX_GX(rt - 26)));
                    test_reg = 27;
                }
                if (target == guest_pc && eb.n < 8000) {
                    int32_t disp = -(int32_t)eb.n;
                    emit(&eb, (w & 0xfff80000u) | (((uint32_t)disp & 0x3fffu) << 5) | test_reg);
                    emit_exit_to_pc(&eb, gpc + 4, guest_pc, &exits);
                } else {
                    /* Invert bit24 (TBZ <-> TBNZ) */
                    uint32_t inv = (w ^ 0x01000000u) & 0xfff80000u;
                    size_t br_idx = eb.n;
                    emit(&eb, inv | test_reg);
                    emit_exit_to_pc(&eb, target, guest_pc, &exits);
                    size_t fall_idx = eb.n;
                    eb.buf[br_idx] |= (((uint32_t)(fall_idx - br_idx) & 0x3fffu) << 5);
                    emit_exit_to_pc(&eb, gpc + 4, guest_pc, &exits);
                }
                gpc += 4;
                terminated = 1;
                break;
            }
            /* BR / BLR / RET: inline L1 hash lookup so every call/return site
               gets its own dedicated hardware BTB entry! */
            if ((w & 0xfffffc1fu) == 0xd61f0000u ||
                (w & 0xfffffc1fu) == 0xd63f0000u ||
                (w & 0xfffffc1fu) == 0xd65f0000u) {
                unsigned rn = (w >> 5) & 31u;
                unsigned is_blr = ((w >> 21) & 3u) == 1u;
                /* Load target FIRST (handles BLR x30 safely!) */
                emit_load_guest_gpr(&eb, 27, rn, 0);
                if (is_blr)
                    emit_mov_imm64(&eb, 30, gpc + 4);
                emit_indirect_dispatch(&eb);
                gpc += 4;
                terminated = 1;
                break;
            }
            /* SVC #0 (0xd4000001) or already-patched BRK #0x11 (0xd4200220) */
            if (w == 0xd4000001u || w == 0xd4200220u) {
                emit_mov_imm64(&eb, 27, gpc);
                emit(&eb, a64_ldr_x(28, 26, CTX_SYSCALL_STUB));
                emit(&eb, a64_br(28));
                gpc += 4;
                terminated = 1;
                break;
            }
            /* MRS Xt, TPIDR_EL0 (0xd53bd040) or already-patched TPIDRRO_EL0 (0xd53bd060) */
            if ((w & 0xffffffe0u) == 0xd53bd040u || (w & 0xffffffe0u) == 0xd53bd060u) {
                unsigned rt = w & 31u;
                if (rt != 31) {
                    adrp_valid &= ~(1u << rt);
                    if (rt >= 26 && rt <= 28) {
                        emit(&eb, a64_ldr_x(27, 26, CTX_TPIDR));
                        emit(&eb, a64_str_x(27, 26, CTX_GX(rt - 26)));
                    } else {
                        emit(&eb, a64_ldr_x(rt, 26, CTX_TPIDR));
                    }
                }
                gpc += 4;
                continue;
            }
            /* MSR TPIDR_EL0, Xt (0xd51bd040) or already-patched brk #(0x40+Rt) */
            if ((w & 0xffffffe0u) == 0xd51bd040u || (w & 0xfffffc1fu) == 0xd4200800u) {
                unsigned rt = ((w & 0xffffffe0u) == 0xd51bd040u) ? (w & 31u) : ((w >> 5) & 31u);
                emit_load_guest_gpr(&eb, 27, rt, 0);
                emit(&eb, a64_str_x(27, 26, CTX_TPIDR));
                gpc += 4;
                continue;
            }
            /* Cache maintenance by VA (DC ZVA / DC CVAU / DC CVAC / DC CIVAC / IC IVAU):
               translate pointer in Rt before executing on host! */
            if ((w & 0xfffff000u) == 0xd50b7000u && (w & 31u) != 31u) {
                unsigned rt = w & 31u;
                emit_load_guest_gpr(&eb, 27, rt, 0);
                emit_translate_x27(&eb);
                emit(&eb, (w & ~31u) | 27u);
                gpc += 4;
                continue;
            }
            /* Other MRS (reads into Rt) / MSR (writes from Rt) / Hints / Barriers */
            if ((w & 0xfff00000u) == 0xd5300000u) {
                if ((w & 31u) < 31u) adrp_valid &= ~(1u << (w & 31u));
                emit_virt_insn(&eb, w, 0u, 1u);
            } else if ((w & 0xfff00000u) == 0xd5100000u) {
                emit_virt_insn(&eb, w, 1u, 0u);
            } else {
                emit(&eb, w);
            }
            gpc += 4;
            continue;
        }

        /* ---- Group 3: Loads and Stores (op0 = x1x0) ---- */
        if ((op0 & 0x5u) == 0x4u) {
            if (translate_load_store(&eb, w, gpc, &adrp_valid, adrp_val)) {
                gpc += 4;
                continue;
            }
            /* Fallback: verbatim */
            adrp_valid = 0;
            emit(&eb, w);
            gpc += 4;
            continue;
        }

        /* ---- Group 4: Data Processing Register (op0 = x101) ---- */
        if ((op0 & 0x7u) == 0x5u) {
            if ((w & 31u) < 31u) adrp_valid &= ~(1u << (w & 31u));
            if ((w & 0x1f000000u) == 0x1b000000u) {
                /* DP 3-source (MADD/MSUB/SMADDL/UMADDL/SMULH/UMULH): Rd, Rn, Ra, Rm */
                emit_virt_insn(&eb, w, 2u | 4u | 8u, 1u);
            } else if ((w & 0x1fe00000u) == 0x1a400000u) {
                /* Conditional compare (CCMP/CCMN): bit11==0 reg (Rn, Rm), bit11==1 imm (Rn) */
                unsigned fm = ((w >> 11) & 1u) ? 2u : (2u | 8u);
                emit_virt_insn(&eb, w, fm, 0u);
            } else if ((w & 0x5fe00000u) == 0x5ac00000u) {
                /* DP 1-source (RBIT/REV/CLZ/CLS/PAC/AUT): Rd, Rn (PAC/AUT also read Rd) */
                unsigned rm = ((w & 0x001f0000u) != 0u) ? (1u | 2u) : 2u;
                emit_virt_insn(&eb, w, rm, 1u);
            } else if ((w & 0x7fe00000u) == 0x3a000000u && ((w >> 10) & 0x3fu) != 0u) {
                /* RMIF / SETF8 / SETF16 (bits[15:10] != 0; ADCS has bits[15:10] == 0!): Rn only */
                emit_virt_insn(&eb, w, 2u, 0u);
            } else {
                /* All other DP reg (ADD/SUB/AND/ORR/EOR/ADC/CSEL/UDIV/SDIV/LSLV/CRC32): Rd, Rn, Rm */
                emit_virt_insn(&eb, w, 2u | 8u, 1u);
            }
            gpc += 4;
            continue;
        }

        /* ---- Group 5: Scalar FP & Advanced SIMD (op0 = x111) ---- */
        if ((op0 & 0x7u) == 0x7u) {
            /* Conversion between FP and integer (SCVTF/UCVTF/FCVT/FMOV general/FJCVTZS)
               and fixed-point conversions (bit21==0, scale!=0): */
            if ((w & 0x5f20fc00u) == 0x1e200000u) {
                unsigned opcode = (w >> 16) & 7u;
                unsigned rmode  = (w >> 19) & 3u;
                /* Int -> FP: SCVTF(2), UCVTF(3), FMOV Vd,Xn(7); FP -> Int: 0,1,4,5,6 */
                if ((rmode == 0u && (opcode == 2u || opcode == 3u)) || opcode == 7u) {
                    emit_virt_insn(&eb, w, 2u, 0u);  /* Rn is GPR */
                } else {
                    if ((w & 31u) < 31u) adrp_valid &= ~(1u << (w & 31u));
                    emit_virt_insn(&eb, w, 0u, 1u);  /* Rd is GPR */
                }
            } else if ((w & 0x5f200000u) == 0x1e000000u && ((w >> 10) & 0x3fu) != 0u) {
                unsigned opcode = (w >> 16) & 7u;
                if (opcode == 2u || opcode == 3u)
                    emit_virt_insn(&eb, w, 2u, 0u);  /* SCVTF/UCVTF fixed: Rn is GPR */
                else {
                    if ((w & 31u) < 31u) adrp_valid &= ~(1u << (w & 31u));
                    emit_virt_insn(&eb, w, 0u, 1u);  /* FCVTZS/FCVTZU fixed: Rd is GPR */
                }
            } else if ((w & 0x9fe08400u) == 0x0e000400u) {
                /* AdvSIMD copy: DUP/INS from GPR (imm4=0001/0011 -> Rn), SMOV/UMOV to GPR (0101/0111 -> Rd) */
                unsigned op = (w >> 29) & 1u;
                unsigned imm4 = (w >> 11) & 0xfu;
                if (op == 0u && (imm4 == 1u || imm4 == 3u)) {
                    emit_virt_insn(&eb, w, 2u, 0u);
                } else if (op == 0u && (imm4 == 5u || imm4 == 7u)) {
                    if ((w & 31u) < 31u) adrp_valid &= ~(1u << (w & 31u));
                    emit_virt_insn(&eb, w, 0u, 1u);
                } else {
                    emit(&eb, w);
                }
            } else {
                /* Pure SIMD/FP/Crypto: zero GPRs -> 1:1 native verbatim! */
                emit(&eb, w);
            }
            gpc += 4;
            continue;
        }

        /* Unknown/unallocated: copy verbatim (will raise SIGILL natively if executed) */
        adrp_valid = 0;
        emit(&eb, w);
        gpc += 4;
    }

    if (!terminated)
        emit_exit_to_pc(&eb, gpc, guest_pc, &exits);

    /* Pre-chain any static exit whose target block is ALREADY in g_blocks!
       Saves a full runtime chain_stub trap + 32-NEON save/restore + icache flush. */
    size_t align_bytes = (eb.n * 4u + 15u) & ~15ULL;
    if (exits.n > 0 && (g_code_rw || g_code_is_map_jit) &&
        g_code_used + align_bytes <= DBT_CODE_CAP) {
        uint64_t dst_host = (uint64_t)(uintptr_t)(g_code_base + g_code_used);
        for (int k = 0; k < exits.n; k++) {
            uint64_t tpc = exits.exits[k].target_pc;
            uint32_t tidx = (uint32_t)(((tpc >> 2) ^ (tpc >> 18)) & DBT_GLOBAL_MASK);
            uint64_t thost = 0;
            for (uint32_t p = 0; p < 8; p++) {
                dbt_block_ent *tb = &g_blocks[(tidx + p) & DBT_GLOBAL_MASK];
                if (tb->guest_pc == tpc && tb->host_code) { thost = tb->host_code; break; }
                if (tb->guest_pc == 0) break;
            }
            if (thost) {
                uint32_t slot_off = (uint32_t)(g_code_used + (size_t)exits.exits[k].insn_idx * 4u);
                int64_t delta = (int64_t)thost - (int64_t)(dst_host + (uint64_t)exits.exits[k].insn_idx * 4u);
                if (delta >= -(120LL << 20) && delta <= (120LL << 20) && (delta & 3) == 0) {
                    eb.buf[exits.exits[k].insn_idx] = a64_b((int32_t)(delta >> 2));
                    if (g_patches && g_patch_n < DBT_PATCH_CAP) {
                        g_patches[g_patch_n].slot_off  = slot_off;
                        g_patches[g_patch_n].target_pc = tpc;
                        g_patch_n++;
                    }
                    g_stat_chains++;
                }
            }
        }
    }

    void *code = code_commit(eb.buf, eb.n);
    uint64_t host_code = (uint64_t)(uintptr_t)code;
    g_stat_blocks++;

    /* Insert into global block table */
    uint32_t gidx = (uint32_t)(((guest_pc >> 2) ^ (guest_pc >> 18)) & DBT_GLOBAL_MASK);
    uint32_t slot = gidx;
    for (uint32_t p = 0; p < 8; p++) {
        dbt_block_ent *b = &g_blocks[(gidx + p) & DBT_GLOBAL_MASK];
        if (b->guest_pc == 0 || b->guest_pc == guest_pc) {
            slot = (gidx + p) & DBT_GLOBAL_MASK;
            break;
        }
    }
    g_blocks[slot].guest_pc  = guest_pc;
    g_blocks[slot].guest_end = gpc;
    g_blocks[slot].host_code = host_code;
    return host_code;
}

/* ----------------------------------------------------------- public API */

static void dbt_print_stats(void)
{
    if (!g_dbt_active || !getenv("ILX_DBT_STATS")) return;
    const char *mode = g_code_rw ? "dual-rw-rx" : (g_code_is_map_jit ? "map-jit" : "mprotect");
    fprintf(stderr, "[ilx-dbt] mode=%s blocks=%llu chains=%llu code=%zuKB low_sp=%d\n",
            mode, (unsigned long long)g_stat_blocks, (unsigned long long)g_stat_chains,
            g_code_used >> 10, g_low_sp_seen);
}

uint64_t ilx_dbt_enable(void)
{
    if (g_dbt_active) return g_dbt_low_base;
    g_dbt_low_base = ILX_DBT_LOW_BASE_DEFAULT;
    g_dbt_active   = 1;

#ifdef ILX_IOS
    /* Release the pre-reserved non-DBT brk area (0x500000000..0x540000000) so
       [0x2c0000000..0xde0000000) (44.5 GiB) stays completely contiguous for
       32 GiB-aligned JS heaps (e.g. Bun AOT / Claude Code MarkedBlockCage). */
    (void)ilx_ios_munmap(ILX_BRK_BASE, ILX_BRK_RESERVE);
#endif

    /* Map a 64 KB PROT_NONE guard at [low_base, low_base + 0x10000) so NULL
       pointer dereferences still raise a real hardware SIGSEGV. */
    (void)mmap((void *)(uintptr_t)g_dbt_low_base, 0x10000u, PROT_NONE,
               MAP_PRIVATE | MAP_ANON | MAP_FIXED, -1, 0);

    code_cache_init();
    if (getenv("ILX_DBT_STATS")) atexit(dbt_print_stats);
    if (ilx_verbose || getenv("ILX_DBT_STATS"))
        fprintf(stderr, "[ilx-dbt] enabled non-PIE ARM64 DBT (shadow base=0x%llx mode=%s)\n",
                (unsigned long long)g_dbt_low_base,
                g_code_rw ? "dual-rw-rx" : (g_code_is_map_jit ? "map-jit" : "mprotect"));
    return g_dbt_low_base;
}

void ilx_dbt_note_low_sp(uint64_t sp)
{
    if (!g_dbt_active || g_low_sp_seen) return;
    if (sp < 0x10000ULL || sp >= 0x100000000ULL) return;
    pthread_mutex_lock(&g_code_lock);
    if (!g_low_sp_seen) {
        g_low_sp_seen = 1;
        if (g_blocks) memset(g_blocks, 0, sizeof(dbt_block_ent) * DBT_GLOBAL_SIZE);
        if (g_patches && (g_code_rw || g_code_is_map_jit)) {
            for (uint32_t i = 0; i < g_patch_n; i++)
                dbt_patch_write_locked(g_patches[i].slot_off, a64_nop());
            g_patch_n = 0;
        }
        g_dbt_epoch++;
    }
    pthread_mutex_unlock(&g_code_lock);
}

void ilx_dbt_fork_child(void)
{
    pthread_mutex_init(&g_code_lock, NULL);
}

int ilx_dbt_in_code_cache(uint64_t host_pc)
{
    if (!g_dbt_active || !g_code_base) return 0;
    uint64_t lo = (uint64_t)(uintptr_t)g_code_base;
    return (host_pc >= lo && host_pc < lo + DBT_CODE_CAP);
}

uint64_t ilx_dbt_indirect_stub(void)
{
    return g_indirect_stub;
}

uint64_t ilx_dbt_host_pc_to_guest(uint64_t host_pc)
{
    if (!g_dbt_active || !g_blocks) return host_pc;
    uint64_t best_host = 0;
    uint64_t best_guest = host_pc;
    for (uint32_t i = 0; i < DBT_GLOBAL_SIZE; i++) {
        uint64_t hc = g_blocks[i].host_code;
        if (hc && hc <= host_pc && hc > best_host) {
            best_host = hc;
            best_guest = g_blocks[i].guest_pc;
        }
    }
    return best_guest;
}

static int dbt_ctx_ptr_ok(uint64_t ctx_ptr)
{
    if (!ctx_ptr || (ctx_ptr & 63ULL) != 0 || ctx_ptr < 0x100000000ULL)
        return 0;
    uint64_t lb = 0;
    vm_size_t out_sz = 0;
    if (vm_read_overwrite(mach_task_self(), (vm_address_t)ctx_ptr,
                          sizeof(lb), (vm_address_t)(uintptr_t)&lb,
                          &out_sz) != KERN_SUCCESS || out_sz != sizeof(lb))
        return 0;
    return lb == g_dbt_low_base;
}

void ilx_dbt_ctx_read_gx(uint64_t ctx_ptr, uint64_t gx_out[3])
{
    if (!dbt_ctx_ptr_ok(ctx_ptr)) { gx_out[0] = gx_out[1] = gx_out[2] = 0; return; }
    const dbt_ctx *ctx = (const dbt_ctx *)(uintptr_t)ctx_ptr;
    gx_out[0] = ctx->gx[0];
    gx_out[1] = ctx->gx[1];
    gx_out[2] = ctx->gx[2];
}

void ilx_dbt_ctx_write_gx(uint64_t ctx_ptr, const uint64_t gx_in[3])
{
    if (!dbt_ctx_ptr_ok(ctx_ptr)) return;
    dbt_ctx *ctx = (dbt_ctx *)(uintptr_t)ctx_ptr;
    ctx->gx[0] = gx_in[0];
    ctx->gx[1] = gx_in[1];
    ctx->gx[2] = gx_in[2];
}

int ilx_dbt_wx_race_recover(uint64_t host_pc)
{
    if (!ilx_dbt_in_code_cache(host_pc)) return 0;
    /* Synchronize with any concurrent code_commit() flipping the same 16 KB
       code-cache page RW->RX, then ensure RX + icache coherent and retry. */
    pthread_mutex_lock(&g_code_lock);
    uintptr_t pg = (uintptr_t)host_pc & ~(uintptr_t)ILX_PAGE_MASK;
    if (!g_code_rw && !g_code_is_map_jit) {
        if (mprotect((void *)pg, ILX_PAGE_SIZE, PROT_READ | PROT_EXEC) != 0)
            mach_vm_protect(mach_task_self(), pg, ILX_PAGE_SIZE, FALSE,
                            VM_PROT_READ | VM_PROT_EXECUTE);
    }
    __builtin___clear_cache((char *)pg, (char *)(pg + ILX_PAGE_SIZE));
    pthread_mutex_unlock(&g_code_lock);
    return 1;
}

void ilx_dbt_invalidate(uint64_t lo, uint64_t hi)
{
    if (!g_dbt_active || !g_blocks || hi <= lo) return;
    pthread_mutex_lock(&g_code_lock);
    int any = 0;
    for (uint32_t i = 0; i < DBT_GLOBAL_SIZE; i++) {
        if (g_blocks[i].guest_pc &&
            g_blocks[i].guest_end > lo && g_blocks[i].guest_pc < hi) {
            g_blocks[i].guest_pc  = 0;
            g_blocks[i].guest_end = 0;
            g_blocks[i].host_code = 0;
            any = 1;
        }
    }
    if (any) {
        if (g_patches && (g_code_rw || g_code_is_map_jit)) {
            for (uint32_t i = 0; i < g_patch_n; i++) {
                if (g_patches[i].target_pc >= lo && g_patches[i].target_pc < hi)
                    dbt_patch_write_locked(g_patches[i].slot_off, a64_nop());
            }
        }
        g_dbt_epoch++;
    }
    pthread_mutex_unlock(&g_code_lock);
}

static dbt_ctx *dbt_ctx_new(uint64_t guest_sp, uint64_t guest_x0, uint64_t guest_tp)
{
    dbt_ctx *ctx = NULL;
    if (posix_memalign((void **)&ctx, 64, sizeof(dbt_ctx)) != 0 || !ctx) {
        perror("dbt_ctx alloc");
        _exit(127);
    }
    memset(ctx, 0, sizeof(dbt_ctx));
    ctx->low_base      = g_dbt_low_base;
    ctx->tpidr         = guest_tp;
    ctx->lookup_stub   = g_lookup_stub;
    ctx->syscall_stub  = g_syscall_stub;
    ctx->indirect_stub = g_indirect_stub;
    ctx->chain_stub    = g_chain_stub;
    ctx->cache_ptr     = (uint64_t)(uintptr_t)ctx->cache;
    ctx->epoch         = g_dbt_epoch;
    ctx->save_x[0]     = guest_x0;
    ctx->save_x[31]    = guest_sp;
    return ctx;
}

void ilx_dbt_run(uint64_t guest_entry, uint64_t guest_sp, uint64_t guest_x0, uint64_t guest_tp)
{
    code_cache_init();
    dbt_ctx *ctx = dbt_ctx_new(guest_sp, guest_x0, guest_tp);
    uint64_t first = dbt_lookup_or_compile(ctx, guest_entry);
    if (g_code_is_map_jit) ilx_jit_write_protect(1);
    typedef void (*enter_fn)(dbt_ctx *, uint64_t);
    ((enter_fn)(uintptr_t)g_enter_stub)(ctx, first);
    __builtin_unreachable();
}

void ilx_dbt_run_thread(const uint64_t *regs, uint64_t guest_pc, uint64_t guest_sp,
                        uint64_t guest_x0, uint64_t guest_tp)
{
    code_cache_init();
    if (guest_sp >= 0x10000ULL && guest_sp < 0x100000000ULL)
        ilx_dbt_note_low_sp(guest_sp);
    dbt_ctx *ctx = dbt_ctx_new(guest_sp, guest_x0, guest_tp);
    if (regs) {
        for (int i = 0; i < 31; i++) ctx->save_x[i] = regs[i];
        ctx->gx[0] = regs[26];
        ctx->gx[1] = regs[27];
        ctx->gx[2] = regs[28];
    }
    ctx->save_x[0]  = guest_x0;
    ctx->save_x[31] = guest_sp;
    uint64_t first = dbt_lookup_or_compile(ctx, guest_pc);
    if (g_code_is_map_jit) ilx_jit_write_protect(1);
    typedef void (*enter_fn)(dbt_ctx *, uint64_t);
    ((enter_fn)(uintptr_t)g_enter_stub)(ctx, first);
    __builtin_unreachable();
}

#endif /* __aarch64__ */
