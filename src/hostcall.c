/*
 * hostcall.c - Core zero-copy Host-Call Bus & pluggable module registry.
 *
 * Modules (mod_amx, mod_gpu, mod_usb, ...) register themselves at startup.
 * Guest code queries the trampoline pointer once via syscall(LX_ilx_hostcall),
 * then invokes ilx_hostcall_trampoline() directly via BLR with ~50 ns TLS/stack
 * switching overhead and zero SIGTRAP involvement.
 */
#include "ilx.h"
#include "hostcall.h"

#include <string.h>
#include <stdio.h>
#include <pthread.h>

#if defined(__aarch64__) && (defined(ILX_MOD_GPU) || defined(ILX_MOD_GLES))
#define ILX_HC_THUNK_MAX 1536
void *ilx_vk_targets[ILX_HC_THUNK_MAX];
extern unsigned char ilx_vk_stub_base[];
static int g_hc_ntargets;
static pthread_mutex_t g_hc_thunk_lock = PTHREAD_MUTEX_INITIALIZER;

void *ilx_hc_wrap_fn(void *host_fn)
{
    if (!host_fn) return NULL;
    pthread_mutex_lock(&g_hc_thunk_lock);
    for (int i = 0; i < g_hc_ntargets; i++) {
        if (ilx_vk_targets[i] == host_fn) {
            pthread_mutex_unlock(&g_hc_thunk_lock);
            return &ilx_vk_stub_base[(size_t)i * 8];
        }
    }
    if (g_hc_ntargets >= ILX_HC_THUNK_MAX) {
        pthread_mutex_unlock(&g_hc_thunk_lock);
        return NULL;
    }
    int slot = g_hc_ntargets++;
    ilx_vk_targets[slot] = host_fn;
    pthread_mutex_unlock(&g_hc_thunk_lock);
    return &ilx_vk_stub_base[(size_t)slot * 8];
}
#elif defined(__aarch64__)
void *ilx_hc_wrap_fn(void *host_fn) { (void)host_fn; return NULL; }
#endif

typedef struct {
    int           active;
    const char   *name;
    ilx_hc_mod_fn fn;
} hc_mod_slot;

static hc_mod_slot g_mods[ILX_HC_MOD_MAX];
static uint64_t    g_host_main_sp;
static int         g_hc_inited;

void ilx_hostcall_set_main_sp(uint64_t host_sp)
{
    g_host_main_sp = host_sp;
}

int ilx_hostcall_register(uint64_t mod_id, const char *name, ilx_hc_mod_fn fn)
{
    if (mod_id >= ILX_HC_MOD_MAX || !fn) return -1;
    g_mods[mod_id].active = 1;
    g_mods[mod_id].name   = name ? name : "unknown";
    g_mods[mod_id].fn     = fn;
    return 0;
}

static int64_t hc_core_dispatch(uint64_t op, uint64_t a0, uint64_t a1,
                                uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5)
{
    (void)a3; (void)a4; (void)a5;
    switch (op) {
    case ILX_HC_CORE_ABI_VER:
        return 1;
    case ILX_HC_CORE_CAPS: {
        uint64_t caps = ILX_HC_CAP_CORE;
        for (uint64_t i = 1; i < ILX_HC_MOD_MAX; i++)
            if (g_mods[i].active) caps |= (1ULL << i);
        return (int64_t)caps;
    }
    case ILX_HC_CORE_MOD_NAME: {
        if (a0 >= ILX_HC_MOD_MAX || !g_mods[a0].active) return -ILX_ENOSYS;
        if (!a1 || !a2) return -ILX_EINVAL;
        size_t n = (size_t)a2;
        snprintf((char *)(uintptr_t)a1, n, "%s", g_mods[a0].name);
        return (int64_t)strlen((char *)(uintptr_t)a1);
    }
    default:
        return -ILX_ENOSYS;
    }
}

void ilx_hostcall_init(void)
{
    if (g_hc_inited) return;
    g_hc_inited = 1;
    ilx_hostcall_register(ILX_HC_MOD_CORE, "core", hc_core_dispatch);
#ifdef ILX_MOD_AMX
    ilx_mod_amx_init();
#endif
#ifdef ILX_MOD_GPU
    ilx_mod_gpu_init();
#endif
#ifdef ILX_MOD_USB
    ilx_mod_usb_init();
#endif
#ifdef ILX_MOD_GLES
    ilx_mod_gles_init();
#endif
#ifdef ILX_MOD_AUDIO
    ilx_mod_audio_init();
#endif
}

uint64_t ilx_hostcall_trampoline_addr(void)
{
    if (!g_hc_inited) ilx_hostcall_init();
#ifdef __aarch64__
    return (uint64_t)(uintptr_t)ilx_hostcall_trampoline;
#else
    return 0; /* x86_64 hostcall trampoline can be added similarly if needed */
#endif
}

/*
 * Called by _ilx_hostcall_trampoline in raw.S BEFORE switching tpidrro_el0.
 * Must NOT touch Darwin libc or Darwin TCB.
 * Returns host_tcb for the calling thread and stores the Darwin host stack
 * pointer in *out_sp (0 if unavailable).
 */
uint64_t ilx_hostcall_get_ctx(uint64_t guest_sp, uint64_t *out_sp)
{
    ilx_thread *self = ilx_thread_current(guest_sp);
    uint64_t hsp = self ? ilx_thread_get_host_sp(self) : 0;
    if (!hsp && (!self || self == ilx_thread_main())) hsp = g_host_main_sp;
    if (out_sp) *out_sp = hsp;
    return ilx_thread_get_host_tcb(self);
}

/*
 * Called by _ilx_hostcall_trampoline AFTER Darwin TCB and Darwin stack are
 * active (100% normal macOS thread context, NOT inside a signal handler).
 */
int64_t ilx_hostcall_dispatch(uint64_t mod_id, uint64_t op_id,
                              uint64_t a0, uint64_t a1,
                              uint64_t a2, uint64_t a3,
                              uint64_t a4, uint64_t a5)
{
    if (!g_hc_inited) ilx_hostcall_init();
    if (mod_id >= ILX_HC_MOD_MAX || !g_mods[mod_id].active)
        return -38; /* Linux -ENOSYS */
    ilx_runtime_enter();
    int64_t r = g_mods[mod_id].fn(op_id, a0, a1, a2, a3, a4, a5);
    ilx_runtime_leave();
    if (r < 0 && r > -4096) {
        int lx = ilx_errno_dw_to_lx((int)-r);
        if (lx != (int)-r) r = -(int64_t)lx;
    }
    return r;
}
