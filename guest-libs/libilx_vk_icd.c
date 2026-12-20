/*
 * libilx_vk_icd.c - Distro- & libc-independent Linux aarch64 Vulkan ICD bridge
 * to Apple Silicon Metal GPU (via ilinux Host-Call -> MoltenVK / KosmicKrisp).
 *
 * Built with -nostdlib -ffreestanding -shared -fPIC (DT_NEEDED is EMPTY).
 * Works with standard Linux libvulkan.so.1 on both Alpine (musl) and
 * Debian/Ubuntu (glibc), enabling:
 *   - Native Linux Vulkan 1.0 - 1.3/1.4 (vulkaninfo, vkpeak, llama.cpp Vulkan)
 *   - Hardware-accelerated OpenGL via Mesa Zink (MESA_LOADER_DRIVER_OVERRIDE=zink)
 *
 * Usage:
 *   VK_ICD_FILENAMES=/ilx/lib/ilx_vk_icd.json vulkaninfo --summary
 */
#include <stdint.h>

#define LX_ilx_hostcall         900
#define ILX_HC_MOD_GPU          2
#define ILX_HC_GPU_VK_NEGOTIATE 2
#define ILX_HC_GPU_VK_GIPA      3
#define ILX_HC_GPU_VK_GDPA      4
#define ILX_HC_GPU_VK_PDEV_GIPA 5

typedef int64_t (*ilx_hc_fn)(uint64_t, uint64_t, uint64_t, uint64_t,
                             uint64_t, uint64_t, uint64_t, uint64_t);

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

int32_t vk_icdNegotiateLoaderICDInterfaceVersion(uint32_t *pSupportedVersion)
{
    ilx_hc_fn hc = ilx_get_hc();
    if (!hc || !pSupportedVersion) return -9; /* VK_ERROR_INCOMPATIBLE_DRIVER */
    return (int32_t)hc(ILX_HC_MOD_GPU, ILX_HC_GPU_VK_NEGOTIATE,
                       (uint64_t)(uintptr_t)pSupportedVersion, 0, 0, 0, 0, 0);
}

void *vk_icdGetInstanceProcAddr(void *instance, const char *pName)
{
    ilx_hc_fn hc = ilx_get_hc();
    if (!hc || !pName) return (void *)0;
    int64_t fn = hc(ILX_HC_MOD_GPU, ILX_HC_GPU_VK_GIPA,
                    (uint64_t)(uintptr_t)instance,
                    (uint64_t)(uintptr_t)pName, 0, 0, 0, 0);
    return fn > 0 ? (void *)(uintptr_t)fn : (void *)0;
}

void *vk_icdGetPhysicalDeviceProcAddr(void *instance, const char *pName)
{
    ilx_hc_fn hc = ilx_get_hc();
    if (!hc || !pName) return (void *)0;
    int64_t fn = hc(ILX_HC_MOD_GPU, ILX_HC_GPU_VK_PDEV_GIPA,
                    (uint64_t)(uintptr_t)instance,
                    (uint64_t)(uintptr_t)pName, 0, 0, 0, 0);
    return fn > 0 ? (void *)(uintptr_t)fn : (void *)0;
}

void *vkGetInstanceProcAddr(void *instance, const char *pName)
{
    return vk_icdGetInstanceProcAddr(instance, pName);
}

void *vkGetDeviceProcAddr(void *device, const char *pName)
{
    ilx_hc_fn hc = ilx_get_hc();
    if (!hc || !pName) return (void *)0;
    int64_t fn = hc(ILX_HC_MOD_GPU, ILX_HC_GPU_VK_GDPA,
                    (uint64_t)(uintptr_t)device,
                    (uint64_t)(uintptr_t)pName, 0, 0, 0, 0);
    return fn > 0 ? (void *)(uintptr_t)fn : (void *)0;
}
