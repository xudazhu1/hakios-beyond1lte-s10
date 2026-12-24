/* SPDX-License-Identifier: GPL-2.0-only
 *
 * native_mali_kmod facade backed by HakiOS's existing HakiosMali IOUserClient
 * (drivers/gpu/mali/hakios.mali.cpp).
 *
 * Bridges Mesa 26.3.1 PanVK (with MaliMetal's 18 DRM-free patches + patch 0025
 * is_fragment flag) directly onto HakiosMali without modifying the XNU kernel.
 */
#define MALIMETAL_KMOD_LINKAGE
#include "native_mali_kmod.h"

#include <errno.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <IOKit/IOKitLib.h>
#include <mach/mach.h>

/* HakiosMali IOUserClient selectors & wire structs (drivers/gpu/mali/hakios.mali.cpp) */
enum {
    HK_DRM_GEM_CLOSE         = 0x09,
    HK_PANFROST_SUBMIT       = 0x40,
    HK_PANFROST_WAIT_BO      = 0x41,
    HK_PANFROST_CREATE_BO    = 0x42,
    HK_PANFROST_MMAP_BO      = 0x43,
    HK_PANFROST_GET_PARAM    = 0x44,
    HK_PANFROST_GET_BO_OFF   = 0x45,
    HK_MALI_SYNC             = 0x7a,
    HK_MALI_USER_MEMORY      = 0x7b,
    HK_MALI_WAIT             = 0x7d,
};

#define HK_PANFROST_JD_REQ_FS   (1u << 0)
#define HK_PANFROST_BO_NOEXEC   (1u << 0)
#define HK_MAX_BO_SLOTS         4096

struct hk_drm_gem_close {
    uint32_t handle, pad;
};

struct hk_drm_panfrost_submit {
    uint64_t jc;
    uint64_t in_syncs;
    uint32_t in_sync_count;
    uint32_t out_sync;
    uint64_t bo_handles;
    uint32_t bo_handle_count;
    uint32_t requirements;
};

struct hk_drm_panfrost_create_bo {
    uint32_t size, flags, handle, pad;
    uint64_t offset;
};

struct hk_drm_panfrost_get_param {
    uint32_t param, pad;
    uint64_t value;
};

struct hk_drm_panfrost_get_bo_offset {
    uint32_t handle, pad;
    uint64_t offset;
};

struct hk_mali_user_memory {
    uint64_t address, size;
    uint32_t handle;
    uint32_t flags;
};

struct hk_mali_sync {
    uint32_t handle;
    uint32_t flags;
    uint64_t offset, size;
};

struct hk_mali_wait {
    uint64_t seq;
    int64_t timeout_ns;
};

struct hk_bo_meta {
    bool active;
    uint64_t gpu_va;
    uint64_t bytes;
    uint64_t subpage_offset; /* non-zero when 4 KiB host_ptr was aligned down to 16 KiB */
};

struct NativeMaliKmod {
    io_connect_t conn;
    pthread_mutex_t lock;
    NativeMaliDeviceProps props;
    struct hk_bo_meta bos[HK_MAX_BO_SLOTS + 1];
};

static NativeMaliResult
ior_to_result(kern_return_t kr)
{
    switch (kr) {
    case KERN_SUCCESS:
        return NATIVE_MALI_RESULT_OK;
    case kIOReturnBadArgument:
        return NATIVE_MALI_RESULT_INVALID_ARGUMENT;
    case kIOReturnNoMemory:
        return NATIVE_MALI_RESULT_OUT_OF_MEMORY;
    case kIOReturnBusy:
    case kIOReturnTimeout:
        return NATIVE_MALI_RESULT_BUSY;
    case kIOReturnNotReady:
        return NATIVE_MALI_RESULT_NOT_READY;
    case kIOReturnUnsupported:
        return NATIVE_MALI_RESULT_UNSUPPORTED;
    case kIOReturnAborted:
        return NATIVE_MALI_RESULT_ABORTED;
    default:
        return NATIVE_MALI_RESULT_IO_ERROR;
    }
}

static kern_return_t
hk_call(io_connect_t conn, uint32_t sel, void *buf, size_t sz)
{
    size_t out_sz = sz;
    return IOConnectCallStructMethod(conn, sel, buf, sz, buf, &out_sz);
}

static bool
hk_get_param(io_connect_t conn, uint32_t param, uint64_t *val)
{
    struct hk_drm_panfrost_get_param req;
    memset(&req, 0, sizeof(req));
    req.param = param;
    if (hk_call(conn, HK_PANFROST_GET_PARAM, &req, sizeof(req)) != KERN_SUCCESS)
        return false;
    *val = req.value;
    return true;
}

static bool
hk_query_props(io_connect_t conn, NativeMaliDeviceProps *p)
{
    uint64_t prod = 0, rev = 0, shader = 0, tiler = 0;
    uint64_t l2f = 0, coref = 0, tilerf = 0, memf = 0, mmuf = 0;
    uint64_t threadf = 0, max_thr = 0, max_wg = 0, max_bar = 0;
    uint64_t tls_alloc = 0, afbc = 0;
    uint64_t tex[4] = {0, 0, 0, 0};

    memset(p, 0, sizeof(*p));
    if (!hk_get_param(conn, 0, &prod) || !hk_get_param(conn, 1, &rev))
        return false;
    if (!hk_get_param(conn, 2, &shader) || !hk_get_param(conn, 3, &tiler))
        return false;
    if (!hk_get_param(conn, 8, &l2f) || !hk_get_param(conn, 9, &coref) ||
        !hk_get_param(conn, 10, &tilerf) || !hk_get_param(conn, 11, &memf) ||
        !hk_get_param(conn, 12, &mmuf))
        return false;

    (void)hk_get_param(conn, 13, &threadf);
    (void)hk_get_param(conn, 14, &max_thr);
    (void)hk_get_param(conn, 15, &max_wg);
    (void)hk_get_param(conn, 16, &max_bar);
    for (unsigned i = 0; i < 4; i++)
        (void)hk_get_param(conn, 18 + i, &tex[i]);
    (void)hk_get_param(conn, 39, &tls_alloc);
    (void)hk_get_param(conn, 40, &afbc);

    p->gpu_id = (uint32_t)((prod << 16) | (rev & 0xffffu));
    p->shader_present_lo = (uint32_t)(shader & 0xffffffffu);
    p->shader_present_hi = (uint32_t)(shader >> 32);
    p->tiler_present_lo = (uint32_t)(tiler & 0xffffffffu);
    p->tiler_present_hi = (uint32_t)(tiler >> 32);
    p->l2_features = (uint32_t)l2f;
    p->core_features = (uint32_t)coref;
    p->tiler_features = (uint32_t)tilerf;
    p->mem_features = (uint32_t)memf;
    p->mmu_features = (uint32_t)mmuf;
    p->afbc_features = (uint32_t)afbc;
    for (unsigned i = 0; i < 4; i++)
        p->texture_features[i] = (uint32_t)tex[i];

    p->thread_max_threads = (uint32_t)max_thr;
    p->max_workgroup_size = (uint32_t)max_wg;
    p->max_barrier_size = (uint32_t)max_bar;
    /* THREAD_FEATURES (0x0ac): [15:0] registers per core, [23:16] max tasks per core */
    p->registers_per_core = (uint32_t)(threadf & 0xffffu);
    p->max_tasks_per_core = (uint32_t)((threadf >> 16) & 0xffu);
    if (p->max_tasks_per_core == 0)
        p->max_tasks_per_core = 1;
    p->tls_instances_per_core = (uint32_t)(tls_alloc ? tls_alloc : max_thr);
    p->non_coherent = 1;
    p->pgsize_shift = 12;
    /* Matches hakios.mali_va.h (32 MiB .. 4 GiB) */
    p->va_start = 0x02000000ull;
    p->va_size = 0xfe000000ull;
    p->max_bo_bytes = 128ull << 20;
    p->vm_op_flags = 0;
    return p->mmu_features != 0 && p->shader_present_lo != 0;
}

NativeMaliKmod *
native_mali_kmod_create(const NativeMaliTransportCallbacks *transport,
                        NativeMaliResult *error)
{
    (void)transport;
    if (error)
        *error = NATIVE_MALI_RESULT_UNSUPPORTED;
    return NULL;
}

NativeMaliKmod *
native_mali_kmod_create_default(NativeMaliResult *error)
{
    io_service_t svc = IOServiceGetMatchingService(0, IOServiceMatching("HakiosMali"));
    if (svc == 0) {
        if (error)
            *error = NATIVE_MALI_RESULT_UNSUPPORTED;
        return NULL;
    }

    io_connect_t conn = 0;
    kern_return_t kr = IOServiceOpen(svc, mach_task_self(), 0, &conn);
    IOObjectRelease(svc);
    if (kr != KERN_SUCCESS || conn == 0) {
        if (error)
            *error = ior_to_result(kr);
        return NULL;
    }

    NativeMaliKmod *kmod = (NativeMaliKmod *)calloc(1, sizeof(*kmod));
    if (!kmod) {
        IOServiceClose(conn);
        if (error)
            *error = NATIVE_MALI_RESULT_OUT_OF_MEMORY;
        return NULL;
    }
    kmod->conn = conn;
    pthread_mutex_init(&kmod->lock, NULL);

    if (!hk_query_props(conn, &kmod->props)) {
        pthread_mutex_destroy(&kmod->lock);
        IOServiceClose(conn);
        free(kmod);
        if (error)
            *error = NATIVE_MALI_RESULT_IO_ERROR;
        return NULL;
    }

    if (error)
        *error = NATIVE_MALI_RESULT_OK;
    return kmod;
}

void
native_mali_kmod_destroy(NativeMaliKmod *kmod)
{
    if (!kmod)
        return;
    if (kmod->conn)
        IOServiceClose(kmod->conn);
    pthread_mutex_destroy(&kmod->lock);
    free(kmod);
}

const NativeMaliDeviceProps *
native_mali_kmod_props(const NativeMaliKmod *kmod)
{
    return kmod ? &kmod->props : NULL;
}

const char *
native_mali_kmod_error_name(NativeMaliResult result)
{
    switch (result) {
    case NATIVE_MALI_RESULT_OK:               return "OK";
    case NATIVE_MALI_RESULT_INVALID_ARGUMENT: return "INVALID_ARGUMENT";
    case NATIVE_MALI_RESULT_OUT_OF_MEMORY:    return "OUT_OF_MEMORY";
    case NATIVE_MALI_RESULT_BUSY:             return "BUSY";
    case NATIVE_MALI_RESULT_NOT_READY:        return "NOT_READY";
    case NATIVE_MALI_RESULT_UNSUPPORTED:      return "UNSUPPORTED";
    case NATIVE_MALI_RESULT_ABORTED:          return "ABORTED";
    case NATIVE_MALI_RESULT_DEVICE_LOST:      return "DEVICE_LOST";
    case NATIVE_MALI_RESULT_IO_ERROR:         return "IO_ERROR";
    default:                                  return "UNKNOWN";
    }
}

NativeMaliResult
native_mali_kmod_alloc(NativeMaliKmod *kmod, uint64_t bytes, uint64_t *handle)
{
    if (!kmod || !handle || bytes == 0 || bytes > kmod->props.max_bo_bytes)
        return NATIVE_MALI_RESULT_INVALID_ARGUMENT;

    const uint64_t page = (uint64_t)getpagesize();
    uint64_t aligned = (bytes + page - 1) & ~(page - 1);
    if (aligned > kmod->props.max_bo_bytes)
        return NATIVE_MALI_RESULT_INVALID_ARGUMENT;

    struct hk_drm_panfrost_create_bo req;
    memset(&req, 0, sizeof(req));
    req.size = (uint32_t)aligned;
    /* Buffers <= 16 MiB stay executable-capable (won't cross 16 MiB boundary,
     * required for Bifrost shader/blend-shader heaps); larger BOs use NOEXEC. */
    if (aligned > (16ull << 20))
        req.flags = HK_PANFROST_BO_NOEXEC;

    kern_return_t kr = hk_call(kmod->conn, HK_PANFROST_CREATE_BO, &req, sizeof(req));
    if (kr != KERN_SUCCESS || req.handle == 0 || req.handle > HK_MAX_BO_SLOTS)
        return kr == KERN_SUCCESS ? NATIVE_MALI_RESULT_IO_ERROR : ior_to_result(kr);

    pthread_mutex_lock(&kmod->lock);
    kmod->bos[req.handle].active = true;
    kmod->bos[req.handle].gpu_va = req.offset;
    kmod->bos[req.handle].bytes = aligned;
    kmod->bos[req.handle].subpage_offset = 0;
    pthread_mutex_unlock(&kmod->lock);

    *handle = (uint64_t)req.handle;
    return NATIVE_MALI_RESULT_OK;
}

NativeMaliResult
native_mali_kmod_import_host(NativeMaliKmod *kmod, const void *host_ptr,
                             uint64_t bytes, uint64_t *handle)
{
    if (!kmod || !host_ptr || !handle || bytes == 0)
        return NATIVE_MALI_RESULT_INVALID_ARGUMENT;

    const uintptr_t addr = (uintptr_t)host_ptr;
    const uint64_t page = (uint64_t)getpagesize(); /* 16384 on iOS arm64 */
    const uintptr_t base = addr & ~(uintptr_t)(page - 1);
    const uint64_t sub_off = (uint64_t)(addr - base);
    const uint64_t aligned_sz = (sub_off + bytes + page - 1) & ~(page - 1);

    struct hk_mali_user_memory req;
    memset(&req, 0, sizeof(req));
    req.address = (uint64_t)base;
    req.size = aligned_sz;

    kern_return_t kr = hk_call(kmod->conn, HK_MALI_USER_MEMORY, &req, sizeof(req));
    if (kr != KERN_SUCCESS || req.handle == 0 || req.handle > HK_MAX_BO_SLOTS)
        return kr == KERN_SUCCESS ? NATIVE_MALI_RESULT_IO_ERROR : ior_to_result(kr);

    struct hk_drm_panfrost_get_bo_offset off_req;
    memset(&off_req, 0, sizeof(off_req));
    off_req.handle = req.handle;
    kr = hk_call(kmod->conn, HK_PANFROST_GET_BO_OFF, &off_req, sizeof(off_req));
    if (kr != KERN_SUCCESS || off_req.offset == 0) {
        struct hk_drm_gem_close cl = { req.handle, 0 };
        (void)hk_call(kmod->conn, HK_DRM_GEM_CLOSE, &cl, sizeof(cl));
        return NATIVE_MALI_RESULT_IO_ERROR;
    }

    pthread_mutex_lock(&kmod->lock);
    kmod->bos[req.handle].active = true;
    kmod->bos[req.handle].gpu_va = off_req.offset;
    kmod->bos[req.handle].bytes = aligned_sz;
    kmod->bos[req.handle].subpage_offset = sub_off;
    pthread_mutex_unlock(&kmod->lock);

    *handle = (uint64_t)req.handle;
    return NATIVE_MALI_RESULT_OK;
}

NativeMaliResult
native_mali_kmod_bo_sync(NativeMaliKmod *kmod, uint64_t handle, uint64_t offset,
                         uint64_t bytes, uint32_t op)
{
    (void)op; /* HakiosMali's kHakiosMaliSync always performs EL1 FlushPoC (clean+invalidate) */
    if (!kmod || handle == 0 || handle > HK_MAX_BO_SLOTS || bytes == 0)
        return NATIVE_MALI_RESULT_INVALID_ARGUMENT;

    uint64_t sub_off = 0;
    pthread_mutex_lock(&kmod->lock);
    if (kmod->bos[handle].active)
        sub_off = kmod->bos[handle].subpage_offset;
    pthread_mutex_unlock(&kmod->lock);

    struct hk_mali_sync req;
    memset(&req, 0, sizeof(req));
    req.handle = (uint32_t)handle;
    req.flags = 0;
    req.offset = sub_off + offset;
    req.size = bytes;

    kern_return_t kr = hk_call(kmod->conn, HK_MALI_SYNC, &req, sizeof(req));
    return ior_to_result(kr);
}

NativeMaliResult
native_mali_kmod_map(NativeMaliKmod *kmod, uint64_t handle, uint32_t permissions,
                     uint64_t *iova)
{
    (void)permissions;
    if (!kmod || !iova || handle == 0 || handle > HK_MAX_BO_SLOTS)
        return NATIVE_MALI_RESULT_INVALID_ARGUMENT;

    uint64_t va = 0;
    pthread_mutex_lock(&kmod->lock);
    if (kmod->bos[handle].active && kmod->bos[handle].gpu_va != 0)
        va = kmod->bos[handle].gpu_va + kmod->bos[handle].subpage_offset;
    pthread_mutex_unlock(&kmod->lock);

    if (va == 0) {
        struct hk_drm_panfrost_get_bo_offset req;
        memset(&req, 0, sizeof(req));
        req.handle = (uint32_t)handle;
        kern_return_t kr = hk_call(kmod->conn, HK_PANFROST_GET_BO_OFF, &req, sizeof(req));
        if (kr != KERN_SUCCESS || req.offset == 0)
            return kr == KERN_SUCCESS ? NATIVE_MALI_RESULT_IO_ERROR : ior_to_result(kr);
        va = req.offset;
    }

    *iova = va;
    return NATIVE_MALI_RESULT_OK;
}

NativeMaliResult
native_mali_kmod_free(NativeMaliKmod *kmod, uint64_t handle, uint64_t guard_fence)
{
    if (!kmod || handle == 0 || handle > HK_MAX_BO_SLOTS)
        return NATIVE_MALI_RESULT_INVALID_ARGUMENT;

    if (guard_fence != 0)
        (void)native_mali_kmod_wait(kmod, guard_fence, 2000000000ull);

    pthread_mutex_lock(&kmod->lock);
    memset(&kmod->bos[handle], 0, sizeof(kmod->bos[handle]));
    pthread_mutex_unlock(&kmod->lock);

    struct hk_drm_gem_close req = { (uint32_t)handle, 0 };
    kern_return_t kr = hk_call(kmod->conn, HK_DRM_GEM_CLOSE, &req, sizeof(req));
    return ior_to_result(kr);
}

NativeMaliResult
native_mali_kmod_cpu_map(NativeMaliKmod *kmod, uint64_t handle, uint32_t *token,
                         uint64_t *bytes)
{
    if (!kmod || !token || !bytes || handle == 0 || handle > HK_MAX_BO_SLOTS)
        return NATIVE_MALI_RESULT_INVALID_ARGUMENT;

    uint64_t sz = 0;
    pthread_mutex_lock(&kmod->lock);
    if (kmod->bos[handle].active)
        sz = kmod->bos[handle].bytes;
    pthread_mutex_unlock(&kmod->lock);
    if (sz == 0)
        return NATIVE_MALI_RESULT_INVALID_ARGUMENT;

    *token = (uint32_t)handle;
    *bytes = sz;
    return NATIVE_MALI_RESULT_OK;
}

NativeMaliResult
native_mali_kmod_cpu_map_address(NativeMaliKmod *kmod, uint64_t handle,
                                 uint32_t *token, void **address, uint64_t *bytes)
{
    if (!kmod || !token || !address || !bytes || handle == 0 || handle > HK_MAX_BO_SLOTS)
        return NATIVE_MALI_RESULT_INVALID_ARGUMENT;

    mach_vm_address_t addr = 0;
    mach_vm_size_t sz = 0;
    kern_return_t kr = IOConnectMapMemory64(kmod->conn, (uint32_t)handle,
                                            mach_task_self(), &addr, &sz,
                                            kIOMapAnywhere);
    if (kr != KERN_SUCCESS || addr == 0 || sz == 0)
        return kr == KERN_SUCCESS ? NATIVE_MALI_RESULT_IO_ERROR : ior_to_result(kr);

    *token = (uint32_t)handle;
    *address = (void *)(uintptr_t)addr;
    *bytes = (uint64_t)sz;
    return NATIVE_MALI_RESULT_OK;
}

NativeMaliResult
native_mali_kmod_cpu_unmap(NativeMaliKmod *kmod, uint64_t handle, uint32_t token)
{
    (void)kmod;
    (void)handle;
    (void)token;
    return NATIVE_MALI_RESULT_OK;
}

NativeMaliResult
native_mali_kmod_cpu_address_unmap(NativeMaliKmod *kmod, uint32_t token, void *address)
{
    if (!kmod || !address || token == 0)
        return NATIVE_MALI_RESULT_INVALID_ARGUMENT;
    kern_return_t kr = IOConnectUnmapMemory64(kmod->conn, token, mach_task_self(),
                                              (mach_vm_address_t)(uintptr_t)address);
    return ior_to_result(kr);
}

NativeMaliResult
native_mali_kmod_submit_ex(NativeMaliKmod *kmod, uint64_t chain, bool is_fragment,
                           uint64_t wait_fence, uint64_t wait_timeout_ns,
                           uint64_t *fence)
{
    if (!kmod || !fence || chain == 0)
        return NATIVE_MALI_RESULT_INVALID_ARGUMENT;

    /* HakiosMali runs all enqueued chains in strict FIFO order on its worker
     * thread, so waiting on wait_fence is only necessary if we want hard sync;
     * skip blocking CPU when wait_fence is in the same FIFO stream. */
    (void)wait_fence;
    (void)wait_timeout_ns;

    struct hk_drm_panfrost_submit req;
    memset(&req, 0, sizeof(req));
    req.jc = chain;
    req.requirements = is_fragment ? HK_PANFROST_JD_REQ_FS : 0;

    kern_return_t kr = hk_call(kmod->conn, HK_PANFROST_SUBMIT, &req, sizeof(req));
    if (kr != KERN_SUCCESS)
        return ior_to_result(kr);
    if (req.jc == 0)
        return NATIVE_MALI_RESULT_DEVICE_LOST;

    *fence = req.jc;
    return NATIVE_MALI_RESULT_OK;
}

NativeMaliResult
native_mali_kmod_submit(NativeMaliKmod *kmod, uint64_t chain,
                        uint64_t wait_fence, uint64_t wait_timeout_ns,
                        uint64_t *fence)
{
    return native_mali_kmod_submit_ex(kmod, chain, false, wait_fence,
                                      wait_timeout_ns, fence);
}

NativeMaliResult
native_mali_kmod_wait(NativeMaliKmod *kmod, uint64_t fence, uint64_t timeout_ns)
{
    if (!kmod || fence == 0)
        return NATIVE_MALI_RESULT_INVALID_ARGUMENT;

    struct hk_mali_wait req;
    memset(&req, 0, sizeof(req));
    req.seq = fence;
    req.timeout_ns = (timeout_ns > (uint64_t)INT64_MAX) ? INT64_MAX : (int64_t)timeout_ns;

    kern_return_t kr = hk_call(kmod->conn, HK_MALI_WAIT, &req, sizeof(req));
    return ior_to_result(kr);
}

NativeMaliResult
native_mali_kmod_refresh_status(NativeMaliKmod *kmod)
{
    return kmod ? NATIVE_MALI_RESULT_OK : NATIVE_MALI_RESULT_INVALID_ARGUMENT;
}

NativeMaliResult
native_mali_kmod_reset(NativeMaliKmod *kmod)
{
    return kmod ? NATIVE_MALI_RESULT_OK : NATIVE_MALI_RESULT_INVALID_ARGUMENT;
}
