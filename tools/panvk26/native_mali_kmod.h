/* SPDX-License-Identifier: GPL-2.0-only
 *
 * Adapted from Dracen-W/MaliMetal src/backend/native_mali_kmod.h for HakiOS S10
 * (HakiosMali IOUserClient backend). Adds native_mali_kmod_submit_ex() to pass
 * JS0 (fragment) vs JS1 (vertex/tiler/compute) explicitly.
 */
#ifndef MALIMETAL_NATIVE_MALI_KMOD_H
#define MALIMETAL_NATIVE_MALI_KMOD_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#ifndef MALIMETAL_KMOD_LINKAGE
#if (defined(MALIMETAL_KMOD_WEAK) || defined(PACKAGE_VERSION)) && defined(__GNUC__)
#define MALIMETAL_KMOD_LINKAGE __attribute__((weak))
#else
#define MALIMETAL_KMOD_LINKAGE
#endif
#endif

typedef struct NativeMaliKmod NativeMaliKmod;

enum {
    NATIVE_MALI_PERMISSION_READ = 1u << 0,
    NATIVE_MALI_PERMISSION_WRITE = 1u << 1,
};

enum {
    NATIVE_MALI_SYNC_CLEAN = 1u,
    NATIVE_MALI_SYNC_INVALIDATE = 2u,
    NATIVE_MALI_SYNC_CLEAN_INVALIDATE = 3u,
};

typedef enum NativeMaliResult {
    NATIVE_MALI_RESULT_OK = 0,
    NATIVE_MALI_RESULT_INVALID_ARGUMENT,
    NATIVE_MALI_RESULT_OUT_OF_MEMORY,
    NATIVE_MALI_RESULT_BUSY,
    NATIVE_MALI_RESULT_NOT_READY,
    NATIVE_MALI_RESULT_UNSUPPORTED,
    NATIVE_MALI_RESULT_ABORTED,
    NATIVE_MALI_RESULT_DEVICE_LOST,
    NATIVE_MALI_RESULT_IO_ERROR,
    NATIVE_MALI_RESULT_UNKNOWN,
} NativeMaliResult;

typedef struct NativeMaliTransportCallbacks {
    int (*call)(void *context, uint32_t selector, const void *input, size_t input_bytes,
                void *output, size_t output_bytes);
    void *context;
} NativeMaliTransportCallbacks;

typedef struct NativeMaliDeviceProps {
    uint32_t gpu_id;
    uint32_t shader_present_lo;
    uint32_t shader_present_hi;
    uint32_t tiler_present_lo;
    uint32_t tiler_present_hi;
    uint32_t thread_max_threads;
    uint32_t max_workgroup_size;
    uint32_t max_barrier_size;
    uint32_t l2_features;
    uint32_t core_features;
    uint32_t tiler_features;
    uint32_t non_coherent;
    uint64_t va_start;
    uint64_t va_size;
    uint64_t max_bo_bytes;

    uint32_t mem_features;
    uint32_t mmu_features;
    uint32_t afbc_features;
    uint32_t texture_features[4];
    uint32_t max_tasks_per_core;
    uint32_t registers_per_core;
    uint32_t tls_instances_per_core;
    uint32_t pgsize_shift;
    uint32_t vm_op_flags;
} NativeMaliDeviceProps;

NativeMaliKmod *native_mali_kmod_create(const NativeMaliTransportCallbacks *transport,
                                        NativeMaliResult *error) MALIMETAL_KMOD_LINKAGE;
NativeMaliKmod *native_mali_kmod_create_default(NativeMaliResult *error) MALIMETAL_KMOD_LINKAGE;
void native_mali_kmod_destroy(NativeMaliKmod *kmod) MALIMETAL_KMOD_LINKAGE;

const NativeMaliDeviceProps *native_mali_kmod_props(const NativeMaliKmod *kmod) MALIMETAL_KMOD_LINKAGE;
const char *native_mali_kmod_error_name(NativeMaliResult result) MALIMETAL_KMOD_LINKAGE;

NativeMaliResult native_mali_kmod_alloc(NativeMaliKmod *kmod, uint64_t bytes, uint64_t *handle) MALIMETAL_KMOD_LINKAGE;
NativeMaliResult native_mali_kmod_import_host(NativeMaliKmod *kmod, const void *host_ptr,
                                              uint64_t bytes,
                                              uint64_t *handle) MALIMETAL_KMOD_LINKAGE;
NativeMaliResult native_mali_kmod_bo_sync(NativeMaliKmod *kmod, uint64_t handle, uint64_t offset,
                                          uint64_t bytes, uint32_t op) MALIMETAL_KMOD_LINKAGE;
NativeMaliResult native_mali_kmod_map(NativeMaliKmod *kmod, uint64_t handle, uint32_t permissions,
                                      uint64_t *iova) MALIMETAL_KMOD_LINKAGE;
NativeMaliResult native_mali_kmod_free(NativeMaliKmod *kmod, uint64_t handle,
                                       uint64_t guard_fence) MALIMETAL_KMOD_LINKAGE;
NativeMaliResult native_mali_kmod_cpu_map(NativeMaliKmod *kmod, uint64_t handle, uint32_t *token,
                                          uint64_t *bytes) MALIMETAL_KMOD_LINKAGE;
NativeMaliResult native_mali_kmod_cpu_map_address(NativeMaliKmod *kmod, uint64_t handle,
                                                  uint32_t *token, void **address,
                                                  uint64_t *bytes) MALIMETAL_KMOD_LINKAGE;
NativeMaliResult native_mali_kmod_cpu_unmap(NativeMaliKmod *kmod, uint64_t handle,
                                            uint32_t token) MALIMETAL_KMOD_LINKAGE;
NativeMaliResult native_mali_kmod_cpu_address_unmap(NativeMaliKmod *kmod, uint32_t token,
                                                    void *address) MALIMETAL_KMOD_LINKAGE;

NativeMaliResult native_mali_kmod_submit(NativeMaliKmod *kmod, uint64_t chain,
                                         uint64_t wait_fence, uint64_t wait_timeout_ns,
                                         uint64_t *fence) MALIMETAL_KMOD_LINKAGE;
NativeMaliResult native_mali_kmod_submit_ex(NativeMaliKmod *kmod, uint64_t chain,
                                            bool is_fragment,
                                            uint64_t wait_fence, uint64_t wait_timeout_ns,
                                            uint64_t *fence) MALIMETAL_KMOD_LINKAGE;
NativeMaliResult native_mali_kmod_wait(NativeMaliKmod *kmod, uint64_t fence,
                                       uint64_t timeout_ns) MALIMETAL_KMOD_LINKAGE;

NativeMaliResult native_mali_kmod_refresh_status(NativeMaliKmod *kmod) MALIMETAL_KMOD_LINKAGE;
NativeMaliResult native_mali_kmod_reset(NativeMaliKmod *kmod) MALIMETAL_KMOD_LINKAGE;

#ifdef __cplusplus
}
#endif

#endif /* MALIMETAL_NATIVE_MALI_KMOD_H */
