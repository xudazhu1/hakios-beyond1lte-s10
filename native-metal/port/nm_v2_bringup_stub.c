/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* M1 bring-up only: fake FFI stubs for the NativeMetal ObjC frontend on HakiOS S10. Generator: native-metal/port/tools/gen_bringup_stub.py */
#define _GNU_SOURCE
#include <stdint.h>
#include <stddef.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <time.h>
#include <pthread.h>
#include <dlfcn.h>
#include "NativeMetalV2FFI.h"
#include "air_metal.h"

/* Values from schema/include/native_metal/{resource_contract,command_batch}.h; the FFI
 * header this stub includes does not pull them in. */
#define NM_RES_BUFFER            1u
#define NM_RES_TEXTURE_2D   2u
#define NM_RES_TEXTURE_VIEW 3u
#define NM_RES_EXTERNAL_IOSURFACE 5u
#define NM_LOAD_ACTION_DONT_CARE 0u
#define NM_LOAD_ACTION_LOAD      1u
#define NM_LOAD_ACTION_CLEAR     2u

/* ---- M3: real Mali backend over libhakiosair's rwa_* API (loaded lazily) ---- */
struct rwa_device;
struct rwa_buffer;
struct rwa_compute;
struct nm_rwa_compute_info {
    unsigned max_threads_per_group, thread_execution_width, static_shared_bytes;
    unsigned buffers, textures, samplers, argbuf_mask;
};
struct nm_rwa_bindings {
    struct rwa_buffer *const *buffers;
    unsigned buffer_count;
    void *const *textures;
    unsigned texture_count;
    void *const *samplers;
    unsigned sampler_count;
};
struct nm_rwa_buffer_bind { struct rwa_buffer *buffer; size_t offset; };
struct NmV2DeviceInternal { struct rwa_device *rwa; char last_error[256]; };

static struct {
    int tried, ok;
    void *h;
    struct rwa_device *(*device_open)(char *, size_t);
    void (*device_close)(struct rwa_device *);
    const char *(*device_name)(struct rwa_device *);
    struct rwa_buffer *(*buffer_create)(struct rwa_device *, size_t, char *, size_t);
    void *(*buffer_map)(struct rwa_buffer *);
    void (*buffer_destroy)(struct rwa_buffer *);
    struct rwa_compute *(*compute_create)(struct rwa_device *, const void *, size_t, const char *,
                                          struct nm_rwa_compute_info *, char *, size_t);
    void (*compute_destroy)(struct rwa_compute *);
    int (*dispatch_buffers)(struct rwa_compute *, const struct nm_rwa_bindings *,
                            const struct nm_rwa_buffer_bind *, unsigned,
                            const unsigned[3], const unsigned[3], char *, size_t);
    int (*finish)(struct rwa_device *, char *, size_t);
    struct rwa_texture *(*texture_create)(struct rwa_device *, const struct rwa_texture_shape *,
                                          char *, size_t);
    void (*texture_destroy)(struct rwa_texture *);
    int (*texture_write)(struct rwa_texture *, unsigned, unsigned, const unsigned[3],
                         const unsigned[3], const void *, size_t, char *, size_t);
    int (*texture_read)(struct rwa_texture *, unsigned, unsigned, const unsigned[3],
                        const unsigned[3], void *, size_t, char *, size_t);
    struct rwa_render *(*render_create)(struct rwa_device *, const void *, size_t, const char *,
                                        const void *, size_t, const char *,
                                        const struct rwa_render_shape *,
                                        struct rwa_render_info *, char *, size_t);
    struct rwa_render *(*render_create_fc)(struct rwa_device *, const void *, size_t, const char *,
                                           const void *, size_t, const char *,
                                           const struct rwa_render_shape *,
                                           const struct rwa_function_constant *, unsigned,
                                           const struct rwa_function_constant *, unsigned,
                                           struct rwa_render_info *, char *, size_t);
    void (*render_set_fold_ubos)(const struct rwa_fold_ubo *, unsigned);
    void (*render_destroy)(struct rwa_render *);
    int (*render_draw)(struct rwa_render *, const struct rwa_draw *, char *, size_t);
    struct rwa_depth_stencil *(*depth_stencil_create)(struct rwa_device *,
                                                       const struct rwa_depth_stencil_state *,
                                                       char *, size_t);
    void (*depth_stencil_destroy)(struct rwa_depth_stencil *);
    struct rwa_sampler *(*sampler_create)(struct rwa_device *, const struct rwa_sampler_state *,
                                          char *, size_t);
    void (*sampler_destroy)(struct rwa_sampler *);
    int (*texture_resolve)(struct rwa_texture *, struct rwa_texture *, char *, size_t);
} g_nm_rwa;
static pthread_mutex_t g_nm_rwa_lock = PTHREAD_MUTEX_INITIALIZER;
static struct rwa_device *g_nm_rwa_device;
static int g_nm_rwa_refs;
static char g_nm_mali_last_error[256];

static void nm_mali_error(struct NmV2DeviceInternal *di, const char *fmt, ...) {
    char buf[256];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    buf[255] = 0;
    if (di) snprintf(di->last_error, sizeof(di->last_error), "%s", buf);
    snprintf(g_nm_mali_last_error, sizeof(g_nm_mali_last_error), "%s", buf);
}

const char *nm_v2_mali_last_error(void) {
    return g_nm_mali_last_error;
}

static void nm_rwa_load(void) {
    pthread_mutex_lock(&g_nm_rwa_lock);
    if (!g_nm_rwa.tried) {
        g_nm_rwa.tried = 1;
        g_nm_rwa.h = dlopen("/redwood/lib/libhakiosair.dylib", RTLD_LAZY | RTLD_LOCAL);
        if (!g_nm_rwa.h) g_nm_rwa.h = dlopen("/lib/libhakiosair.dylib", RTLD_LAZY | RTLD_LOCAL);
        if (g_nm_rwa.h) {
            *(void **)(&g_nm_rwa.device_open) = dlsym(g_nm_rwa.h, "rwa_device_open");
            *(void **)(&g_nm_rwa.device_close) = dlsym(g_nm_rwa.h, "rwa_device_close");
            *(void **)(&g_nm_rwa.device_name) = dlsym(g_nm_rwa.h, "rwa_device_name");
            *(void **)(&g_nm_rwa.buffer_create) = dlsym(g_nm_rwa.h, "rwa_buffer_create");
            *(void **)(&g_nm_rwa.buffer_map) = dlsym(g_nm_rwa.h, "rwa_buffer_map");
            *(void **)(&g_nm_rwa.buffer_destroy) = dlsym(g_nm_rwa.h, "rwa_buffer_destroy");
            *(void **)(&g_nm_rwa.compute_create) = dlsym(g_nm_rwa.h, "rwa_compute_create");
            *(void **)(&g_nm_rwa.compute_destroy) = dlsym(g_nm_rwa.h, "rwa_compute_destroy");
            *(void **)(&g_nm_rwa.dispatch_buffers) = dlsym(g_nm_rwa.h, "rwa_dispatch_buffers");
            *(void **)(&g_nm_rwa.finish) = dlsym(g_nm_rwa.h, "rwa_finish");
            *(void **)(&g_nm_rwa.texture_create) = dlsym(g_nm_rwa.h, "rwa_texture_create");
            *(void **)(&g_nm_rwa.texture_destroy) = dlsym(g_nm_rwa.h, "rwa_texture_destroy");
            *(void **)(&g_nm_rwa.texture_write) = dlsym(g_nm_rwa.h, "rwa_texture_write");
            *(void **)(&g_nm_rwa.texture_read) = dlsym(g_nm_rwa.h, "rwa_texture_read");
            *(void **)(&g_nm_rwa.render_create) = dlsym(g_nm_rwa.h, "rwa_render_create");
            *(void **)(&g_nm_rwa.render_create_fc) = dlsym(g_nm_rwa.h, "rwa_render_create_fc");
            *(void **)(&g_nm_rwa.render_set_fold_ubos) = dlsym(g_nm_rwa.h, "rwa_render_set_fold_ubos");
            *(void **)(&g_nm_rwa.render_destroy) = dlsym(g_nm_rwa.h, "rwa_render_destroy");
            *(void **)(&g_nm_rwa.render_draw) = dlsym(g_nm_rwa.h, "rwa_render_draw");
            *(void **)(&g_nm_rwa.depth_stencil_create) = dlsym(g_nm_rwa.h, "rwa_depth_stencil_create");
            *(void **)(&g_nm_rwa.depth_stencil_destroy) = dlsym(g_nm_rwa.h, "rwa_depth_stencil_destroy");
            *(void **)(&g_nm_rwa.sampler_create) = dlsym(g_nm_rwa.h, "rwa_sampler_create");
            *(void **)(&g_nm_rwa.sampler_destroy) = dlsym(g_nm_rwa.h, "rwa_sampler_destroy");
            *(void **)(&g_nm_rwa.texture_resolve) = dlsym(g_nm_rwa.h, "rwa_texture_resolve");
            g_nm_rwa.ok = g_nm_rwa.device_open && g_nm_rwa.device_close && g_nm_rwa.buffer_create &&
                          g_nm_rwa.buffer_map && g_nm_rwa.buffer_destroy && g_nm_rwa.compute_create &&
                          g_nm_rwa.compute_destroy && g_nm_rwa.dispatch_buffers && g_nm_rwa.finish &&
                          g_nm_rwa.texture_create && g_nm_rwa.texture_destroy &&
                          g_nm_rwa.render_create && g_nm_rwa.render_destroy &&
                          g_nm_rwa.render_draw && g_nm_rwa.depth_stencil_create &&
                          g_nm_rwa.depth_stencil_destroy && g_nm_rwa.sampler_create &&
                          g_nm_rwa.sampler_destroy && g_nm_rwa.texture_resolve;
        }
    }
    pthread_mutex_unlock(&g_nm_rwa_lock);
}

static struct rwa_device *nm_rwa_acquire(char *why, size_t why_size) {
    nm_rwa_load();
    pthread_mutex_lock(&g_nm_rwa_lock);
    if (!g_nm_rwa_device && g_nm_rwa.ok) {
        char e[200] = {};
        g_nm_rwa_device = g_nm_rwa.device_open(e, sizeof(e));
        if (!g_nm_rwa_device && why && why_size)
            snprintf(why, why_size, "rwa_device_open: %s", e[0] ? e : "failed");
    }
    if (g_nm_rwa_device) g_nm_rwa_refs++;
    pthread_mutex_unlock(&g_nm_rwa_lock);
    return g_nm_rwa_device;
}

static void nm_rwa_release(void) {
    pthread_mutex_lock(&g_nm_rwa_lock);
    if (g_nm_rwa_refs > 0) g_nm_rwa_refs--;
    /* Keep the shared panfrost device open for the process lifetime: resources
     * may still be freed after the Metal device wrapper deallocs. */
    pthread_mutex_unlock(&g_nm_rwa_lock);
}

/* gl1054: IOSurface framework entry points resolved lazily (ObjC frontend already links them). */
typedef int (*nm_iosurf_lock_fn)(void *, uint32_t, uint32_t *);
typedef int (*nm_iosurf_unlock_fn)(void *, uint32_t, uint32_t *);
typedef void *(*nm_iosurf_base_fn)(void *);
typedef size_t (*nm_iosurf_alloc_fn)(void *);
typedef uint32_t (*nm_iosurf_seed_fn)(void *);
static struct {
    int tried, ok;
    nm_iosurf_lock_fn lock;
    nm_iosurf_unlock_fn unlock;
    nm_iosurf_base_fn base;
    nm_iosurf_alloc_fn alloc;
    nm_iosurf_seed_fn seed;
} g_nm_iosurf;
static pthread_mutex_t g_nm_iosurf_lock = PTHREAD_MUTEX_INITIALIZER;
#define NM_IOSURF_LOCK_READONLY 1u
#define NM_IOSURF_LOCK_WRITE    0u
static void nm_iosurf_load(void) {
    pthread_mutex_lock(&g_nm_iosurf_lock);
    if (!g_nm_iosurf.tried) {
        g_nm_iosurf.tried = 1;
        g_nm_iosurf.lock = (nm_iosurf_lock_fn)dlsym(RTLD_DEFAULT, "IOSurfaceLock");
        g_nm_iosurf.unlock = (nm_iosurf_unlock_fn)dlsym(RTLD_DEFAULT, "IOSurfaceUnlock");
        if (!g_nm_iosurf.lock || !g_nm_iosurf.unlock) {
            void *h = dlopen("/System/Library/Frameworks/IOSurface.framework/IOSurface",
                             RTLD_LAZY | RTLD_LOCAL);
            if (!h) h = dlopen("/System/Library/Frameworks/IOKit.framework/IOKit",
                               RTLD_LAZY | RTLD_LOCAL);
            if (h) {
                if (!g_nm_iosurf.lock)
                    g_nm_iosurf.lock = (nm_iosurf_lock_fn)dlsym(h, "IOSurfaceLock");
                if (!g_nm_iosurf.unlock)
                    g_nm_iosurf.unlock = (nm_iosurf_unlock_fn)dlsym(h, "IOSurfaceUnlock");
                g_nm_iosurf.base = (nm_iosurf_base_fn)dlsym(h, "IOSurfaceGetBaseAddress");
                g_nm_iosurf.alloc = (nm_iosurf_alloc_fn)dlsym(h, "IOSurfaceGetAllocSize");
                g_nm_iosurf.seed = (nm_iosurf_seed_fn)dlsym(h, "IOSurfaceGetSeed");
            }
        }
        if (!g_nm_iosurf.base)
            g_nm_iosurf.base = (nm_iosurf_base_fn)dlsym(RTLD_DEFAULT, "IOSurfaceGetBaseAddress");
        if (!g_nm_iosurf.alloc)
            g_nm_iosurf.alloc = (nm_iosurf_alloc_fn)dlsym(RTLD_DEFAULT, "IOSurfaceGetAllocSize");
        if (!g_nm_iosurf.seed)
            g_nm_iosurf.seed = (nm_iosurf_seed_fn)dlsym(RTLD_DEFAULT, "IOSurfaceGetSeed");
        g_nm_iosurf.ok = (g_nm_iosurf.lock != NULL && g_nm_iosurf.unlock != NULL);
    }
    pthread_mutex_unlock(&g_nm_iosurf_lock);
}

/* Real Mali resource table: CPU pointer is the mapped rwa_buffer for buffers and a CPU
 * shadow (getBytes/replaceRegion read and write it) for rwa_texture resources. */
struct NmM1ResEntry {
    uint64_t token;
    void *ptr;
    uint64_t size;
    struct rwa_buffer *rwa;
    struct rwa_texture *tex;
    uint16_t kind, pixel_format, layout;
    uint32_t width, height, stride, sample_count;
    uint32_t mip_levels;
    uint32_t mtl_type;      /* MTLTextureType from the frontend descriptor */
    uint32_t rwa_type;      /* rwa_texture_shape.type (RWA_TYPE_* numbering) */
    uint32_t depth;         /* MTLTextureType3D depth, otherwise 1 */
    uint32_t array_layers;  /* arrayLength for arrays/cube arrays, otherwise 1 */
    int owns_ptr;           /* 1 when ptr is our malloc (free it), 0 for rwa_buffer/IOSurface memory */
    uint64_t iosurf_ref;    /* gl1054: owning IOSurfaceRef (not retained), 0 for plain resources */
    uint32_t iosurf_id;     /* gl1054: IOSurfaceGetID snapshot for diagnostics */
    uint8_t *host_import;   /* gl1071: newBufferWithBytesNoCopy host pointer (root or view) */
    uint64_t host_import_bytes; /* gl1071: bytes mirrored to/from the rwa buffer at draw time */
    int host_import_ro;     /* gl1073: 1 when frontend declared the host range read-only (wantRo) */
    int tex_dirty;          /* gl1074: 1 when the CPU texture shadow must be uploaded before use */
    int host_import_dirty;  /* gl1074: 1 when CPU wrote the noCopy host range and the mirror is stale */
};
static pthread_mutex_t g_nm_m1_lock = PTHREAD_MUTEX_INITIALIZER;
static uint64_t g_nm_m1_token = 1;
static uint64_t g_nm_m1_fence = 1;
struct NmM1EventEntry { uint64_t token; uint64_t value; };
static struct NmM1EventEntry g_nm_m1_events[64];
static unsigned g_nm_m1_nevents;
static pthread_mutex_t g_nm_m1_event_lock = PTHREAD_MUTEX_INITIALIZER;

static int nm_m1_flush_gpu(void) {
    if (g_nm_rwa.ok && g_nm_rwa.finish && g_nm_rwa_device) {
        char why[160] = {};
        if (g_nm_rwa.finish(g_nm_rwa_device, why, sizeof(why)) != 0)
            return -1;
    }
    return 0;
}
/* gl1075: elapsed microseconds between two CLOCK_MONOTONIC samples, handling the
 * nanosecond borrow so short spans never print as huge wrapped values. */
static unsigned long long nm1075_us(const struct timespec *a, const struct timespec *b) {
    long long sec = (long long)b->tv_sec - (long long)a->tv_sec;
    long long nsec = (long long)b->tv_nsec - (long long)a->tv_nsec;
    if (nsec < 0) { nsec += 1000000000LL; sec -= 1; }
    if (sec < 0) return 0ull;
    return (unsigned long long)sec * 1000000ull + (unsigned long long)nsec / 1000ull;
}
static uint64_t g_nm_m1_va = 0x100000000ull;
#define NM_M1_MAX_RES 1024
static struct NmM1ResEntry g_nm_m1_res[NM_M1_MAX_RES];
static unsigned g_nm_m1_nres, g_nm_m1_allocs, g_nm_m1_batches;

#define NM_M1_MAX_OPS 256
typedef struct NmM1Op { int op; uint64_t src, dst, src_off, dst_off, size; uint32_t fill; } NmM1Op;
typedef struct NmM1Batch {
    uint64_t magic; unsigned nops; NmM1Op ops[NM_M1_MAX_OPS];
    NmV2Device *dev; uint64_t shader_token;
    /* M3b: Metal render encoder state recorded by the FFI entry points. */
    int rp_active, rp_drawn;
    NmV2RenderPassDesc rp;
    int has_pipe;
    uint64_t pipe_vs_token, pipe_fs_token;
    NmV2RenderPipelineMrtExt pipe_mrt;
    uint32_t depth_test_enable, depth_write_enable, depth_compare_func;
    uint32_t stencil_enable, stencil_front_word, stencil_back_word;
    uint8_t stencil_front_read_mask, stencil_back_read_mask;
    uint8_t stencil_front_write_mask, stencil_back_write_mask;
    uint8_t stencil_front_ref, stencil_back_ref;
    int has_viewport;
    float vp_x, vp_y, vp_w, vp_h, vp_zn, vp_zf;
    int has_scissor;
    uint32_t sc_x, sc_y, sc_w, sc_h;
    uint32_t vb_count;
    NmV2VertexBindingDesc vbs[16];
    NmV2RenderAttachmentDesc resolve_colors[8];
    uint32_t resolve_mask;
    /* gl1054: sticky encoder state from the direct FFI setters + deferred UBO patches. */
    uint32_t vb_attr_count;
    NmV2VertexAttrDesc vb_attrs[16];
    float blend_color[4];
    uint32_t has_blend_color;
    float depth_bias, depth_slope_scale, depth_bias_clamp;
    uint32_t depth_bias_flags, depth_clip_clamp;
    NmV2ShaderUboBinding sticky_ubos[16];
    uint32_t sticky_ubo_count;
    NmV2ShaderUboPatch patches[16];
    uint32_t patch_count;
    uint32_t graphics_consts_seen;
    uint32_t bindless_slot_mask;
    uint64_t present_token;
    uint32_t present_gen;
    uint16_t present_kind, present_flags;
    int has_present;
} NmM1Batch;
#define NM_M1_BATCH_MAGIC 0x4e4d4231ull
#define NM_M1_OP_COPY 1
#define NM_M1_OP_FILL 2

static void *nm_m1_alloc_aligned(uint64_t size) {
    void *p = NULL;
    size_t sz = size ? (size_t)size : 4096u;
    if (sz < 4096u) sz = 4096u;
    if (posix_memalign(&p, 4096u, sz) != 0) return NULL;
    memset(p, 0, sz);
    return p;
}

static uint32_t nm_m1_fmt_bpp(uint16_t fmt);

static uint64_t nm_m1_tex_min_bytes(uint32_t width, uint32_t height, uint32_t stride,
                                    uint16_t fmt) {
    const uint32_t bpp = nm_m1_fmt_bpp(fmt);
    if (bpp == 0u || width == 0u || height == 0u) return 0ull;
    const uint64_t row = (uint64_t)width * (uint64_t)bpp;
    uint64_t pitch = stride ? (uint64_t)stride : row;
    if (pitch < row) pitch = row;
    if (pitch > UINT64_MAX / (uint64_t)height) return 0ull;
    return pitch * (uint64_t)height;
}

static int32_t nm_m1_alloc_resource(NmV2Device *dev, uint16_t kind, uint64_t size_bytes,
                                    uint32_t width, uint32_t height, uint32_t stride_bytes,
                                    uint16_t pixel_format, uint16_t layout, uint16_t flags,
                                    uint64_t host_import_addr, NmV2ResourceInfo *out_res) {
    if (!out_res) return NM_V2_ERR_INVALID_ARG;
    struct NmV2DeviceInternal *di = (struct NmV2DeviceInternal *)dev;
    uint64_t real_size = size_bytes ? size_bytes : 4096u;
    const int is_external = (kind == NM_RES_EXTERNAL_IOSURFACE);
    void *p = NULL;
    int owns_ptr = 0;
    struct rwa_buffer *rb = NULL;
    struct rwa_texture *tex = NULL;
    int host_import = 0;
    uint8_t *host_import_ptr = NULL;
    uint64_t host_import_bytes = 0;
    if ((kind == NM_RES_TEXTURE_2D || kind == NM_RES_TEXTURE_VIEW || is_external) &&
        pixel_format != 0 && width != 0 && height != 0 &&
        di && di->rwa && g_nm_rwa.ok && g_nm_rwa.texture_create) {
        struct rwa_texture_shape ts;
        memset(&ts, 0, sizeof(ts));
        ts.pixel_format = (unsigned)pixel_format;
        ts.type = 2u; /* MTLTextureType2D */
        ts.width = (unsigned)width;
        ts.height = (unsigned)height;
        ts.depth = 1u;
        ts.array_length = 1u;
        ts.mip_levels = 1u;
        ts.sample_count = 1u;
        ts.usage = 1u | 4u; /* MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget */
        char e[200] = {};
        tex = g_nm_rwa.texture_create(di->rwa, &ts, e, sizeof(e));
        if (tex) {
            if (is_external && host_import_addr) {
                /* gl1043: IOSurface memory belongs to the caller; ent->ptr is the
                 * plane's CPU view, written back after renders and never freed here. */
                p = (void *)(uintptr_t)host_import_addr;
                owns_ptr = 0;
            } else {
                /* gl1046: the CPU shadow has to hold stride * height bytes even when the
                 * frontend's size_bytes is the packed size or a tiled estimate; the clear
                 * loop and upload/readback walk `height` rows at `stride`, so a short
                 * shadow corrupts the neighbouring heap objects (objc method caches,
                 * malloc checksums) and then faults on the page past it. */
                const uint64_t need = nm_m1_tex_min_bytes(width, height, stride_bytes, pixel_format);
                if (need > real_size) {
                    static unsigned grow_said;
                    if (grow_said++ < 24u)
                        fprintf(stderr, "nm-m1: texture shadow grown fmt=%u %ux%u stride=%u was=%llu need=%llu\n",
                                (unsigned)pixel_format, (unsigned)width, (unsigned)height,
                                (unsigned)stride_bytes, (unsigned long long)real_size,
                                (unsigned long long)need);
                    real_size = need;
                }
                p = nm_m1_alloc_aligned(real_size);
                if (!p) {
                    g_nm_rwa.texture_destroy(tex);
                    return NM_V2_ERR_BACKEND;
                }
                owns_ptr = 1;
            }
        } else if (e[0]) {
            snprintf(di->last_error, sizeof(di->last_error),
                     "rwa_texture_create(%ux%u fmt=%u): %s", (unsigned)width,
                     (unsigned)height, (unsigned)pixel_format, e);
            static unsigned nm1072_texfail;
            if (nm1072_texfail < 16u) {
                nm1072_texfail++;
                fprintf(stderr, "nm-g1072: texture_create FAIL kind=%u %ux%u fmt=%u stride=%u layout=%u: %s\n",
                        (unsigned)kind, (unsigned)width, (unsigned)height,
                        (unsigned)pixel_format, (unsigned)stride_bytes, (unsigned)layout, e);
            }
        }
    }
    if (!tex) {
        /* Non-texture resource, or a texture shape rwa refused: keep the M1 rwa_buffer
         * backing so buffers/compute and boot UI keep working unchanged. */
        if (is_external && host_import_addr) {
            /* IOSurface-backed MTLBuffer (NM_FMT_NONE): the CPU view is the surface
             * itself; no rwa_buffer is needed on the Mali stub. */
            p = (void *)(uintptr_t)host_import_addr;
            owns_ptr = 0;
        } else if (di && di->rwa && g_nm_rwa.ok && g_nm_rwa.buffer_create) {
            char e[200] = {};
            rb = g_nm_rwa.buffer_create(di->rwa, (size_t)real_size, e, sizeof(e));
            if (rb) {
                p = g_nm_rwa.buffer_map(rb);
                if (!p) { g_nm_rwa.buffer_destroy(rb); rb = NULL; }
            }
            if (!rb && e[0]) snprintf(di->last_error, sizeof(di->last_error),
                                      "rwa_buffer_create(%llu): %s", (unsigned long long)real_size, e);
        }
        if (!p) {
            p = nm_m1_alloc_aligned(size_bytes);
            if (!p) return NM_V2_ERR_BACKEND;
            owns_ptr = 1;
        }
        /* gl1071: newBufferWithBytesNoCopy host import. The frontend hands the page
         * aligned host address as host_import_addr and accepts cpu_ptr == NULL (it then
         * uses its own pageBase pointer). Keep an rwa_buffer mirror for the GPU, seed it
         * from the host bytes, and record the host range so commit_draw_bundle can
         * refresh the mirror before each draw and prepare_cpu_read can write it back. */
        if (!is_external && kind == NM_RES_BUFFER && host_import_addr != 0) {
            host_import = 1;
            host_import_ptr = (uint8_t *)(uintptr_t)host_import_addr;
            host_import_bytes = real_size;
            if (p && p != (void *)host_import_ptr)
                memcpy(p, host_import_ptr, (size_t)real_size);
        }
    }
    pthread_mutex_lock(&g_nm_m1_lock);
    uint64_t tok = g_nm_m1_token++;
    if (g_nm_m1_nres < NM_M1_MAX_RES) {
        struct NmM1ResEntry *ent = &g_nm_m1_res[g_nm_m1_nres++];
        memset(ent, 0, sizeof(*ent));
        ent->token = tok;
        ent->ptr = p;
        ent->size = real_size;
        ent->rwa = rb;
        ent->tex = tex;
        ent->kind = kind;
        ent->pixel_format = pixel_format;
        ent->layout = layout;
        ent->width = width;
        ent->height = height;
        ent->stride = stride_bytes;
        ent->sample_count = 1u;
        ent->mip_levels = 1u;
        ent->mtl_type = 2u; /* MTLTextureType2D */
        ent->rwa_type = 2u;
        ent->depth = 1u;
        ent->array_layers = 1u;
        ent->owns_ptr = owns_ptr;
        ent->host_import = host_import ? host_import_ptr : NULL;
        ent->host_import_bytes = host_import ? host_import_bytes : 0ull;
        /* gl1074: make_res already seeded the mirror above, so the host range starts clean;
         * a CPU write marks it dirty again. Textures must be uploaded once on first use. */
        ent->host_import_dirty = 0;
        ent->tex_dirty = tex ? 1 : 0;
    }
    uint64_t va = g_nm_m1_va;
    uint64_t sz = (real_size + 0xffffull) & ~0xffffull;
    if (sz == 0) sz = 0x10000ull;
    g_nm_m1_va += sz + 0x10000ull;
    (void)++g_nm_m1_allocs;
    pthread_mutex_unlock(&g_nm_m1_lock);
    memset(out_res, 0, sizeof(*out_res));
    out_res->token_id = tok;
    out_res->token_generation = 1u;
    out_res->token_kind = kind;
    out_res->token_flags = flags;
    out_res->gpu_va = va;
    out_res->size_bytes = real_size;
    out_res->cpu_ptr = host_import ? NULL : p;
    out_res->coherency_mode = 2u; /* HostImportExplicitMaint */
    out_res->stride_bytes = stride_bytes;
    return NM_V2_OK;
}

static int32_t nm_m1_make_res(NmV2Device *dev, uint16_t kind, uint64_t size_bytes, uint32_t align_bytes,
                              uint16_t pixel_format, uint16_t layout, uint32_t width, uint32_t height,
                              uint32_t stride_bytes, uint16_t flags, uint64_t host_import_addr,
                              NmV2ResourceInfo *out_res) {
    (void)align_bytes;
    return nm_m1_alloc_resource(dev, kind, size_bytes, width, height, stride_bytes,
                                pixel_format, layout, flags, host_import_addr, out_res);
}

int32_t nm_v2_device_create(uint32_t accelerator_port, NmV2Device **out_dev) {
    (void)accelerator_port;
    if (!out_dev) return NM_V2_ERR_INVALID_ARG;
    struct NmV2DeviceInternal *d = (struct NmV2DeviceInternal *)calloc(1, sizeof(*d));
    if (!d) return NM_V2_ERR_BACKEND;
    char why[200] = {};
    d->rwa = nm_rwa_acquire(why, sizeof(why));
    if (!d->rwa && why[0]) snprintf(d->last_error, sizeof(d->last_error), "%s", why);
    *out_dev = (NmV2Device *)d;
    return NM_V2_OK;
}
void nm_v2_device_destroy(NmV2Device *dev) {
    if (!dev) return;
    nm_rwa_release();
    free(dev);
}
uint32_t nm_v2_device_copy_last_error(NmV2Device *dev, char *buf, uint32_t buf_len) {
    struct NmV2DeviceInternal *d = (struct NmV2DeviceInternal *)dev;
    const char *msg = (d && d->last_error[0]) ? d->last_error
                    : (d && d->rwa) ? "Mali backend (libhakiosair panfrost)" : "Mali backend unavailable";
    if (buf && buf_len) {
        snprintf(buf, buf_len, "%s", msg);
        return (uint32_t)strlen(buf);
    }
    return (uint32_t)strlen(msg);
}
int32_t nm_v2_device_get_info(NmV2Device *dev, NmV2DeviceInfo *out_info) {
    (void)dev;
    if (!out_info) return NM_V2_ERR_INVALID_ARG;
    memset(out_info, 0, sizeof(*out_info));
    out_info->chip_id = 0x43050a01u;
    out_info->gmem_bytes = 3u * 1024u * 1024u;
    out_info->gpu_core_count = 12u;
    out_info->owned_coherent = 0u;
    out_info->va_start = 0x100000000ull;
    out_info->va_size = 0xffff00000000ull;
    out_info->max_bo_bytes = 0x40000000ull;
    out_info->address_space_generation = 1ull;
    return NM_V2_OK;
}
int32_t nm_v2_device_memory_stats(NmV2Device *dev, NmV2MemoryStats *out_stats) {
    (void)dev; if (out_stats) memset(out_stats, 0, sizeof(*out_stats)); return NM_V2_OK;
}
int32_t nm_v2_device_get_telemetry(NmV2Device *dev, NmV2TelemetrySnapshot *out_snap) {
    (void)dev; if (out_snap) memset(out_snap, 0, sizeof(*out_snap)); return NM_V2_OK;
}
int32_t nm_v2_device_reset_telemetry(NmV2Device *dev) { (void)dev; return NM_V2_OK; }
int32_t nm_v2_device_wait_idle(NmV2Device *dev, uint64_t timeout_ns) { (void)timeout_ns; struct NmV2DeviceInternal *di = (struct NmV2DeviceInternal *)dev; if (di && di->rwa) return nm_m1_flush_gpu() == 0 ? NM_V2_OK : NM_V2_ERR_BACKEND; return NM_V2_OK; }
int32_t nm_v2_device_set_priority(NmV2Device *dev, uint32_t foreground, uint32_t background) { (void)dev; (void)foreground; (void)background; return NM_V2_OK; }
int32_t nm_v2_device_purge_pools(NmV2Device *dev) { (void)dev; return NM_V2_OK; }
int32_t nm_v2_device_sweep_idle_pools(NmV2Device *dev, uint64_t max_idle_ms, uint64_t *out_next_retry_ms) { (void)dev; (void)max_idle_ms; if (out_next_retry_ms) *out_next_retry_ms = 0; return NM_V2_OK; }
int32_t nm_v2_device_fence_state(NmV2Device *dev, uint64_t *out_submitted, uint64_t *out_completed) { (void)dev; if (out_submitted) *out_submitted = g_nm_m1_fence; if (out_completed) *out_completed = g_nm_m1_fence; return NM_V2_OK; }
uint32_t nm_v2_device_status_flags(NmV2Device *dev) { (void)dev; return 0u; }
int32_t nm_v2_device_trim_on_pressure(NmV2Device *dev, uint32_t *out_under_pressure) { (void)dev; if (out_under_pressure) *out_under_pressure = 0; return NM_V2_OK; }
int32_t nm_v2_device_dpu_ubwc_scanout_mode(NmV2Device *dev) { (void)dev; return 0; }
int32_t nm_v2_resource_wait_idle(NmV2Device *dev, uint64_t timeout_ns, uint32_t token_gen, uint16_t token_kind, uint16_t token_flags, uint64_t token_id) { (void)dev; (void)timeout_ns; (void)token_gen; (void)token_kind; (void)token_flags; (void)token_id; return nm_m1_flush_gpu() == 0 ? NM_V2_OK : NM_V2_ERR_BACKEND; }

static int nm_m1_find_entry(uint64_t token, struct NmM1ResEntry *out);
static void nm_m1_attach_iosurf(uint64_t token, uint64_t ref, uint32_t id);

int32_t nm_v2_resource_alloc(NmV2Device *dev, uint16_t kind, uint64_t size_bytes, uint32_t align_bytes,
                             uint16_t pixel_format, uint32_t width, uint32_t height, uint32_t stride_bytes,
                             uint64_t host_import_addr, NmV2ResourceInfo *out_res) {
    return nm_m1_make_res(dev, kind, size_bytes, align_bytes, pixel_format, 0u, width, height, stride_bytes, 0u, host_import_addr, out_res);
}
int32_t nm_v2_resource_alloc_with_layout(NmV2Device *dev, uint16_t kind, uint64_t size_bytes, uint32_t align_bytes,
                                         uint16_t pixel_format, uint16_t layout, uint32_t width, uint32_t height,
                                         uint32_t stride_bytes, uint64_t host_import_addr, NmV2ResourceInfo *out_res) {
    return nm_m1_make_res(dev, kind, size_bytes, align_bytes, pixel_format, layout, width, height, stride_bytes, 0u, host_import_addr, out_res);
}
static void nm_m1_res_set_host_ro(uint64_t token, int ro) {
    pthread_mutex_lock(&g_nm_m1_lock);
    for (unsigned i = 0; i < g_nm_m1_nres; i++) {
        if (g_nm_m1_res[i].token == token) {
            g_nm_m1_res[i].host_import_ro = ro ? 1 : 0;
            break;
        }
    }
    pthread_mutex_unlock(&g_nm_m1_lock);
}

static void nm_m1_log_hostimport(uint64_t tok, const void *host, uint64_t bytes, int ro, int view) {
    static unsigned nm1073_himp_n;
    if (nm1073_himp_n < 64u) {
        nm1073_himp_n++;
        fprintf(stderr, "nm-g1073: hostimport#%u tok=%llu ptr=%p len=%llu ro=%d view=%d\n",
                nm1073_himp_n, (unsigned long long)tok, host,
                (unsigned long long)bytes, ro, view);
    }
}

int32_t nm_v2_resource_alloc_ex(NmV2Device *dev, uint16_t kind, uint64_t size_bytes, uint32_t align_bytes,
                                uint16_t pixel_format, uint16_t layout, uint32_t width, uint32_t height,
                                uint32_t stride_bytes, uint64_t host_import_addr, uint32_t gpu_access_mask,
                                uint32_t *out_gpu_access_mask, NmV2ResourceInfo *out_res) {
    if (out_gpu_access_mask) *out_gpu_access_mask = gpu_access_mask;
    int32_t rv = nm_m1_make_res(dev, kind, size_bytes, align_bytes, pixel_format, layout, width, height, stride_bytes, 0u, host_import_addr, out_res);
    if (rv == NM_V2_OK && host_import_addr && out_res) {
        int ro = ((gpu_access_mask & 2u) == 0u); /* bit1 = write access; absent means read-only import */
        nm_m1_res_set_host_ro(out_res->token_id, ro);
        nm_m1_log_hostimport(out_res->token_id, (const void *)(uintptr_t)host_import_addr,
                             out_res->size_bytes, ro, 0);
    }
    return rv;
}

/* gl1074: CPU/GPU sync flags on a resource entry. A texture's CPU shadow only needs an
 * upload after creation or a CPU write; the host-import mirror only after a CPU write.
 * Before this every draw re-uploaded every bound texture and re-copied every host buffer. */
static void nm_m1_res_set_dirty_flag(uint64_t token, int host_flag, int value) {
    pthread_mutex_lock(&g_nm_m1_lock);
    for (unsigned i = 0; i < g_nm_m1_nres; i++) {
        if (g_nm_m1_res[i].token == token) {
            if (host_flag) g_nm_m1_res[i].host_import_dirty = value ? 1 : 0;
            else g_nm_m1_res[i].tex_dirty = value ? 1 : 0;
            break;
        }
    }
    pthread_mutex_unlock(&g_nm_m1_lock);
}

static void nm_m1_mark_cpu_written_token(uint64_t token) {
    if (!token) return;
    int is_host = 0;
    pthread_mutex_lock(&g_nm_m1_lock);
    for (unsigned i = 0; i < g_nm_m1_nres; i++) {
        if (g_nm_m1_res[i].token != token) continue;
        if (g_nm_m1_res[i].tex) g_nm_m1_res[i].tex_dirty = 1;
        if (g_nm_m1_res[i].host_import) is_host = 1;
        break;
    }
    /* The frontend may write a noCopy root while the draw binds a view (or the other way
     * round); both mirrors read the same host range, so dirty every host-import entry and
     * let the next bound token refresh itself from its own host slice. */
    if (is_host) {
        for (unsigned i = 0; i < g_nm_m1_nres; i++)
            if (g_nm_m1_res[i].host_import) g_nm_m1_res[i].host_import_dirty = 1;
    }
    pthread_mutex_unlock(&g_nm_m1_lock);
}

static void nm_m1_res_set_host_import(uint64_t token, const uint8_t *host, uint64_t bytes) {
    pthread_mutex_lock(&g_nm_m1_lock);
    for (unsigned i = 0; i < g_nm_m1_nres; i++) {
        if (g_nm_m1_res[i].token == token) {
            g_nm_m1_res[i].host_import = (uint8_t *)host;
            g_nm_m1_res[i].host_import_bytes = bytes;
            break;
        }
    }
    pthread_mutex_unlock(&g_nm_m1_lock);
}

/* gl1071/gl1073/gl1074: copy a bound newBufferWithBytesNoCopy host range into its GPU
 * mirror, only when the CPU wrote the range since the last copy. */
static void nm_m1_sync_host_token(uint64_t token) {
    struct NmM1ResEntry e;
    if (!token || !g_nm_rwa.ok || !g_nm_rwa.buffer_map) return;
    if (!nm_m1_find_entry(token, &e) || !e.host_import || !e.rwa) return;
    if (!e.host_import_dirty) return;
    uint8_t *dst = (uint8_t *)g_nm_rwa.buffer_map(e.rwa);
    if (!dst) return;
    size_t n = (size_t)(e.host_import_bytes < e.size ? e.host_import_bytes : e.size);
    static unsigned nm1073_sync_n;
    nm1073_sync_n++;
    if (nm1073_sync_n <= 64u || (nm1073_sync_n % 256u) == 0u) {
        fprintf(stderr, "nm-g1073: sync#%u tok=%llu host=%p bytes=%zu ro=%d\n",
                nm1073_sync_n, (unsigned long long)token, (void *)e.host_import, n,
                e.host_import_ro);
    }
    if (n) memcpy(dst, e.host_import, n);
    nm_m1_res_set_dirty_flag(token, 1, 0);
}

int32_t nm_v2_resource_create_view(NmV2Device *dev, uint64_t parent_id, uint32_t parent_gen, uint16_t parent_kind,
                                   uint16_t parent_flags, uint16_t view_kind, uint64_t byte_offset,
                                   uint64_t view_size_bytes, uint16_t pixel_format, uint32_t width,
                                   uint32_t height, uint32_t stride_bytes, NmV2ResourceInfo *out_res) {
    (void)parent_gen; (void)parent_kind; (void)parent_flags;
    uint64_t host = 0, parent_surf = 0;
    uint32_t parent_sid = 0;
    if (view_kind == NM_RES_EXTERNAL_IOSURFACE) {
        struct NmM1ResEntry pe;
        if (!nm_m1_find_entry(parent_id, &pe) || !pe.ptr) return NM_V2_ERR_INVALID_ARG;
        host = (uint64_t)(uintptr_t)((uint8_t *)pe.ptr + byte_offset);
        parent_surf = pe.iosurf_ref;
        parent_sid = pe.iosurf_id;
    }
    {
        struct NmM1ResEntry pe;
        if (view_kind == NM_RES_BUFFER && nm_m1_find_entry(parent_id, &pe) &&
            pe.host_import && pe.rwa && view_size_bytes &&
            byte_offset + view_size_bytes <= pe.host_import_bytes) {
            int32_t rv = nm_m1_make_res(dev, view_kind, view_size_bytes, 4096u, pixel_format, 0u,
                                        width, height, stride_bytes, 0u, 0ull, out_res);
            if (rv != NM_V2_OK) return rv;
            struct NmM1ResEntry ve;
            if (nm_m1_find_entry(out_res->token_id, &ve) && ve.rwa) {
                uint8_t *vm = (uint8_t *)g_nm_rwa.buffer_map(ve.rwa);
                if (vm) memcpy(vm, pe.host_import + byte_offset, (size_t)view_size_bytes);
            }
            nm_m1_res_set_host_import(out_res->token_id, pe.host_import + byte_offset, view_size_bytes);
            nm_m1_res_set_host_ro(out_res->token_id, pe.host_import_ro);
            nm_m1_log_hostimport(out_res->token_id, pe.host_import + byte_offset, view_size_bytes, pe.host_import_ro, 1);
            out_res->cpu_ptr = NULL;
            return NM_V2_OK;
        }
    }
    int32_t rv = nm_m1_make_res(dev, view_kind, view_size_bytes, 4096u, pixel_format, 0u, width, height, stride_bytes, 0u, host, out_res);
    if (rv == NM_V2_OK && parent_surf && out_res && out_res->token_id)
        nm_m1_attach_iosurf(out_res->token_id, parent_surf, parent_sid);
    return rv;
}
int32_t nm_v2_resource_create_view_with_layout(NmV2Device *dev, uint64_t parent_id, uint32_t parent_gen,
                                               uint16_t parent_kind, uint16_t parent_flags, uint16_t view_kind,
                                               uint16_t view_layout, uint64_t byte_offset, uint64_t view_size_bytes,
                                               uint16_t pixel_format, uint32_t width, uint32_t height,
                                               uint32_t stride_bytes, NmV2ResourceInfo *out_res) {
    (void)parent_gen; (void)parent_kind; (void)parent_flags;
    uint64_t host = 0, parent_surf = 0;
    uint32_t parent_sid = 0;
    if (view_kind == NM_RES_EXTERNAL_IOSURFACE) {
        struct NmM1ResEntry pe;
        if (!nm_m1_find_entry(parent_id, &pe) || !pe.ptr) return NM_V2_ERR_INVALID_ARG;
        host = (uint64_t)(uintptr_t)((uint8_t *)pe.ptr + byte_offset);
        parent_surf = pe.iosurf_ref;
        parent_sid = pe.iosurf_id;
    }
    {
        struct NmM1ResEntry pe;
        if (view_kind == NM_RES_BUFFER && nm_m1_find_entry(parent_id, &pe) &&
            pe.host_import && pe.rwa && view_size_bytes &&
            byte_offset + view_size_bytes <= pe.host_import_bytes) {
            int32_t rv = nm_m1_make_res(dev, view_kind, view_size_bytes, 4096u, pixel_format, view_layout,
                                        width, height, stride_bytes, 0u, 0ull, out_res);
            if (rv != NM_V2_OK) return rv;
            struct NmM1ResEntry ve;
            if (nm_m1_find_entry(out_res->token_id, &ve) && ve.rwa) {
                uint8_t *vm = (uint8_t *)g_nm_rwa.buffer_map(ve.rwa);
                if (vm) memcpy(vm, pe.host_import + byte_offset, (size_t)view_size_bytes);
            }
            nm_m1_res_set_host_import(out_res->token_id, pe.host_import + byte_offset, view_size_bytes);
            nm_m1_res_set_host_ro(out_res->token_id, pe.host_import_ro);
            nm_m1_log_hostimport(out_res->token_id, pe.host_import + byte_offset, view_size_bytes, pe.host_import_ro, 1);
            out_res->cpu_ptr = NULL;
            return NM_V2_OK;
        }
    }
    int32_t rv = nm_m1_make_res(dev, view_kind, view_size_bytes, 4096u, pixel_format, view_layout, width, height, stride_bytes, 0u, host, out_res);
    if (rv == NM_V2_OK && parent_surf && out_res && out_res->token_id)
        nm_m1_attach_iosurf(out_res->token_id, parent_surf, parent_sid);
    return rv;
}
int32_t nm_v2_resource_alloc_in_heap(NmV2Device *dev, uint64_t heap_id, uint32_t heap_gen, uint16_t heap_kind,
                                     uint16_t heap_flags, uint16_t res_kind, uint64_t byte_offset,
                                     uint64_t size_bytes, uint32_t align_bytes, uint16_t pixel_format,
                                     uint16_t layout, uint32_t width, uint32_t height, uint32_t stride_bytes,
                                     NmV2ResourceInfo *out_res) {
    (void)heap_id; (void)heap_gen; (void)heap_kind; (void)heap_flags; (void)byte_offset;
    return nm_m1_make_res(dev, res_kind, size_bytes, align_bytes, pixel_format, layout, width, height, stride_bytes, 0u, 0ull, out_res);
}
static void nm_m1_free_res(uint64_t token) {
    struct rwa_buffer *rb = NULL;
    struct rwa_texture *tex = NULL;
    void *ptr = NULL;
    int owns_ptr = 0;
    pthread_mutex_lock(&g_nm_m1_lock);
    for (unsigned i = 0; i < g_nm_m1_nres; i++) {
        if (g_nm_m1_res[i].token == token) {
            ptr = g_nm_m1_res[i].ptr;
            rb = g_nm_m1_res[i].rwa;
            tex = g_nm_m1_res[i].tex;
            owns_ptr = g_nm_m1_res[i].owns_ptr;
            g_nm_m1_res[i] = g_nm_m1_res[--g_nm_m1_nres];
            break;
        }
    }
    pthread_mutex_unlock(&g_nm_m1_lock);
    if (tex) {
        if (g_nm_rwa.ok && g_nm_rwa.texture_destroy) g_nm_rwa.texture_destroy(tex);
        if (owns_ptr) free(ptr);
    } else if (rb && g_nm_rwa.ok && g_nm_rwa.buffer_destroy) {
        g_nm_rwa.buffer_destroy(rb);
    } else if (owns_ptr) {
        free(ptr);
    }
}
int32_t nm_v2_resource_destroy(NmV2Device *dev, uint64_t token_id, uint32_t token_generation,
                               uint16_t token_kind, uint16_t token_flags) {
    (void)dev; (void)token_generation; (void)token_kind; (void)token_flags; nm_m1_free_res(token_id); return NM_V2_OK;
}
int32_t nm_v2_resource_destroy_ex(NmV2Device *dev, uint64_t token_id, uint32_t token_generation,
                                  uint16_t token_kind, uint16_t token_flags, uint32_t *out_status) {
    (void)dev; (void)token_generation; (void)token_kind; (void)token_flags; nm_m1_free_res(token_id);
    if (out_status) *out_status = 0u; return NM_V2_OK;
}
int32_t nm_v2_resource_mark_cpu_written(NmV2Device *dev, uint64_t token_id, uint32_t token_generation,
                                        uint16_t token_kind, uint16_t token_flags) {
    (void)dev; (void)token_generation; (void)token_kind; (void)token_flags;
    /* gl1074: only record dirtiness here; the next texture bind / draw uploads or syncs it. */
    nm_m1_mark_cpu_written_token(token_id);
    return NM_V2_OK;
}
int32_t nm_v2_resource_mark_cpu_written_range(NmV2Device *dev, uint64_t token_id, uint32_t token_generation,
                                              uint16_t token_kind, uint16_t token_flags, uint64_t byte_offset,
                                              uint64_t byte_len) {
    (void)dev; (void)token_generation; (void)token_kind; (void)token_flags; (void)byte_offset; (void)byte_len;
    nm_m1_mark_cpu_written_token(token_id);
    return NM_V2_OK;
}
int32_t nm_v2_resources_mark_cpu_written_batch(NmV2Device *dev, const NmV2ResourceInfo *infos, size_t count) {
    (void)dev;
    for (size_t i = 0; infos && i < count; i++)
        nm_m1_mark_cpu_written_token(infos[i].token_id);
    return NM_V2_OK;
}
int32_t nm_v2_resource_prepare_cpu_read(NmV2Device *dev, uint64_t token_id, uint32_t token_generation,
                                        uint16_t token_kind, uint16_t token_flags) {
    (void)dev; (void)token_generation; (void)token_kind; (void)token_flags;
    struct NmM1ResEntry e;
    if (token_id && nm_m1_find_entry(token_id, &e) && e.host_import) {
        static unsigned nm1073_cpu_n;
        if (nm1073_cpu_n < 16u) {
            nm1073_cpu_n++;
            fprintf(stderr, "nm-g1073: cpu_read skip tok=%llu host=%p bytes=%llu ro=%d\n",
                    (unsigned long long)token_id, (void *)e.host_import,
                    (unsigned long long)e.host_import_bytes, e.host_import_ro);
        }
        /* gl1073: never write GPU data back into newBufferWithBytesNoCopy host memory.
         * gl1072 backboardd died SIGBUS at 0x116800000 right after render_update; a
         * readonly or torn-down host mapping written by this memcpy faults there. */
        return NM_V2_OK;
    }
    return NM_V2_OK;
}
int32_t nm_v2_resource_is_gpu_dirty(NmV2Device *dev, uint64_t token_id, uint32_t token_generation,
                                   uint16_t token_kind, uint16_t token_flags) {
    (void)dev; (void)token_id; (void)token_generation; (void)token_kind; (void)token_flags; return 0;
}
int32_t nm_v2_resource_is_self_gpu_dirty(NmV2Device *dev, uint64_t token_id, uint32_t token_generation,
                                         uint16_t token_kind, uint16_t token_flags) {
    (void)dev; (void)token_id; (void)token_generation; (void)token_kind; (void)token_flags; return 0;
}

static void *nm_m1_find_res(uint64_t token) {
    void *p = NULL;
    pthread_mutex_lock(&g_nm_m1_lock);
    for (unsigned i = 0; i < g_nm_m1_nres; i++) {
        if (g_nm_m1_res[i].token == token) { p = g_nm_m1_res[i].ptr; break; }
    }
    pthread_mutex_unlock(&g_nm_m1_lock);
    return p;
}
static pthread_mutex_t g_nm1051_zero_lock = PTHREAD_MUTEX_INITIALIZER;
static struct rwa_buffer *g_nm1051_zero;
static struct rwa_device *g_nm1051_zero_dev;
static size_t g_nm1051_zero_size;

/* gl1051: shared all-zero buffer used as the default binding for declared-but-unbound
 * shader buffer arguments. Metal leaves unused [[buffer(n)]] slots unbound and
 * CoreAnimation binds only the slots its shaders actually read; air_metal.c's
 * check_bindings() instead requires every declared buffer slot to be non-null. */
static struct rwa_buffer *nm_m1_zero_buffer(struct rwa_device *rwa) {
    if (!rwa || !g_nm_rwa.ok || !g_nm_rwa.buffer_create || !g_nm_rwa.buffer_map)
        return NULL;
    pthread_mutex_lock(&g_nm1051_zero_lock);
    if (g_nm1051_zero && g_nm1051_zero_dev == rwa && g_nm1051_zero_size >= (size_t)(1u << 20)) {
        struct rwa_buffer *b = g_nm1051_zero;
        pthread_mutex_unlock(&g_nm1051_zero_lock);
        return b;
    }
    if (g_nm1051_zero && g_nm1051_zero_dev == rwa && g_nm_rwa.buffer_destroy)
        g_nm_rwa.buffer_destroy(g_nm1051_zero);
    g_nm1051_zero = NULL;
    g_nm1051_zero_dev = NULL;
    g_nm1051_zero_size = 0;
    char why[128] = {};
    const size_t sz = (size_t)(1u << 20);
    struct rwa_buffer *nb = g_nm_rwa.buffer_create(rwa, sz, why, sizeof(why));
    if (!nb) {
        pthread_mutex_unlock(&g_nm1051_zero_lock);
        return NULL;
    }
    void *p = g_nm_rwa.buffer_map(nb);
    if (!p) {
        if (g_nm_rwa.buffer_destroy) g_nm_rwa.buffer_destroy(nb);
        pthread_mutex_unlock(&g_nm1051_zero_lock);
        return NULL;
    }
    memset(p, 0, sz);
    g_nm1051_zero = nb;
    g_nm1051_zero_dev = rwa;
    g_nm1051_zero_size = sz;
    pthread_mutex_unlock(&g_nm1051_zero_lock);
    return nb;
}
static void *nm_m1_find_res_info(uint64_t token, uint64_t *out_size, struct rwa_buffer **out_rwa) {
    void *p = NULL; uint64_t sz = 0; struct rwa_buffer *rb = NULL;
    pthread_mutex_lock(&g_nm_m1_lock);
    for (unsigned i = 0; i < g_nm_m1_nres; i++) {
        if (g_nm_m1_res[i].token == token) {
            p = g_nm_m1_res[i].ptr; sz = g_nm_m1_res[i].size; rb = g_nm_m1_res[i].rwa;
            break;
        }
    }
    pthread_mutex_unlock(&g_nm_m1_lock);
    if (out_size) *out_size = sz;
    if (out_rwa) *out_rwa = rb;
    return p;
}
static int nm_m1_find_entry(uint64_t token, struct NmM1ResEntry *out) {
    int found = 0;
    pthread_mutex_lock(&g_nm_m1_lock);
    for (unsigned i = 0; i < g_nm_m1_nres; i++) {
        if (g_nm_m1_res[i].token == token) {
            if (out) *out = g_nm_m1_res[i];
            found = 1;
            break;
        }
    }
    pthread_mutex_unlock(&g_nm_m1_lock);
    return found;
}
extern int nm_air_m2b_lookup_binary(const void *bin, size_t len,
                                    const unsigned char **bc, size_t *bc_len,
                                    const char **entry);
extern int nm_air_m2b_vertex_locations(const void *bin, size_t len,
                                       uint32_t *out_locs, uint32_t *inout_count);
extern int nm_air_m2b_buffer_slots(const void *bin, size_t len,
                                   uint32_t *out_slots, uint32_t *inout_count);
/* gl1052: declared texture slots of a compiled shader (see nm_air_m2_bridge.cpp). */
typedef struct NmAirM2bTextureSlot {
    uint32_t index;
    uint32_t tex_type;
    uint32_t is_depth;
    uint32_t elem_class;
} NmAirM2bTextureSlot;
extern int nm_air_m2b_texture_slots(const void *bin, size_t len,
                                    NmAirM2bTextureSlot *out_slots,
                                    uint32_t *inout_count);
extern int nm_air_m2b_sampler_slots(const void *bin, size_t len,
                                    uint32_t *out_slots, uint32_t *inout_count);
/* gl1057: function constants a compiled shader specialisation carries. */
extern int nm_air_m2b_function_constants(const void *bin, size_t len,
                                         uint32_t *out_idx, uint64_t *out_bits,
                                         uint32_t *inout_count);

/* NativeMetal's NmVertexFormat -> Metal's MTLVertexFormat (the two enums number
 * the same formats differently; rwa_vertex_attribute.format takes Metal's). */
static uint32_t nm_m1_vtxfmt_nm_to_mtl(uint32_t nm) {
    switch (nm) {
    case 1: return 28;  /* float  -> MTLVertexFormatFloat */
    case 2: return 29;  /* float2 */
    case 3: return 30;  /* float3 */
    case 4: return 31;  /* float4 */
    case 5: return 9;   /* uchar4 normalised -> UChar4Normalized */
    case 6: return 25;  /* half2 */
    case 7: return 27;  /* half4 */
    case 8: return 36;  /* uint */
    case 9: return 39;  /* uint4 */
    case 10: return 45; /* uchar */
    case 11: return 47; /* uchar normalised */
    case 12: return 1;  /* uchar2 */
    case 13: return 7;  /* uchar2 normalised */
    case 14: return 2;  /* uchar3 */
    case 15: return 8;  /* uchar3 normalised */
    case 16: return 3;  /* uchar4 */
    case 17: return 46; /* char */
    case 18: return 48; /* char normalised */
    case 19: return 4;  /* char2 */
    case 20: return 10; /* char2 normalised */
    case 21: return 5;  /* char3 */
    case 22: return 11; /* char3 normalised */
    case 23: return 6;  /* char4 */
    case 24: return 12; /* char4 normalised */
    case 25: return 49; /* ushort */
    case 26: return 51; /* ushort normalised */
    case 27: return 13; /* ushort2 */
    case 28: return 19; /* ushort2 normalised */
    case 29: return 14; /* ushort3 */
    case 30: return 20; /* ushort3 normalised */
    case 31: return 15; /* ushort4 */
    case 32: return 21; /* ushort4 normalised */
    case 33: return 50; /* short */
    case 34: return 52; /* short normalised */
    case 35: return 16; /* short2 */
    case 36: return 22; /* short2 normalised */
    case 37: return 17; /* short3 */
    case 38: return 23; /* short3 normalised */
    case 39: return 18; /* short4 */
    case 40: return 24; /* short4 normalised */
    case 41: return 53; /* half */
    case 42: return 26; /* half3 */
    case 43: return 32; /* int */
    case 44: return 33; /* int2 */
    case 45: return 34; /* int3 */
    case 46: return 35; /* int4 */
    case 47: return 37; /* uint2 */
    case 48: return 38; /* uint3 */
    case 49: return 42; /* uchar4 normalised BGRA */
    case 50: return 41; /* uint1010102 normalised */
    case 51: return 40; /* int1010102 normalised */
    default: return 0;  /* MTLVertexFormatInvalid */
    }
}
static int32_t nm_m1_add_batch_op(NmV2CommandBatch *batch, int op, uint64_t src, uint64_t dst,
                                  uint64_t src_off, uint64_t dst_off, uint64_t size, uint32_t fill) {
    NmM1Batch *b = (NmM1Batch *)batch;
    if (!b || b->magic != NM_M1_BATCH_MAGIC) return NM_V2_ERR_INVALID_ARG;
    if (b->nops >= NM_M1_MAX_OPS) return NM_V2_ERR_BACKEND;
    NmM1Op *o = &b->ops[b->nops++];
    o->op = op; o->src = src; o->dst = dst; o->src_off = src_off; o->dst_off = dst_off; o->size = size; o->fill = fill;
    return NM_V2_OK;
}
int32_t nm_v2_batch_blit_copy_buffer(NmV2CommandBatch *batch, uint64_t src_id, uint32_t src_gen,
                                     uint16_t src_kind, uint16_t src_flags, uint64_t src_offset,
                                     uint64_t dst_id, uint32_t dst_gen, uint16_t dst_kind,
                                     uint16_t dst_flags, uint64_t dst_offset, uint64_t size_bytes) {
    (void)src_gen; (void)src_kind; (void)src_flags; (void)dst_gen; (void)dst_kind; (void)dst_flags;
    return nm_m1_add_batch_op(batch, NM_M1_OP_COPY, src_id, dst_id, src_offset, dst_offset, size_bytes, 0u);
}
int32_t nm_v2_batch_blit_copy_buffer_before_active_pass(NmV2CommandBatch *batch, uint64_t src_id, uint32_t src_gen,
    uint16_t src_kind, uint16_t src_flags, uint64_t src_offset, uint64_t dst_id, uint32_t dst_gen, uint16_t dst_kind,
    uint16_t dst_flags, uint64_t dst_offset, uint64_t size_bytes) {
    return nm_v2_batch_blit_copy_buffer(batch, src_id, src_gen, src_kind, src_flags, src_offset, dst_id, dst_gen, dst_kind, dst_flags, dst_offset, size_bytes);
}
int32_t nm_v2_batch_prepend_copy_buffer(NmV2CommandBatch *batch, uint64_t src_id, uint32_t src_gen, uint16_t src_kind, uint16_t src_flags,
    uint64_t src_offset, uint64_t dst_id, uint32_t dst_gen, uint16_t dst_kind, uint16_t dst_flags, uint64_t dst_offset, uint64_t size_bytes) {
    return nm_v2_batch_blit_copy_buffer(batch, src_id, src_gen, src_kind, src_flags, src_offset, dst_id, dst_gen, dst_kind, dst_flags, dst_offset, size_bytes);
}
int32_t nm_v2_batch_blit_fill_buffer(NmV2CommandBatch *batch, uint64_t dst_id, uint32_t dst_gen,
                                     uint16_t dst_kind, uint16_t dst_flags, uint64_t dst_offset,
                                     uint64_t size_bytes, uint32_t fill_dword) {
    (void)dst_gen; (void)dst_kind; (void)dst_flags;
    return nm_m1_add_batch_op(batch, NM_M1_OP_FILL, 0, dst_id, 0, dst_offset, size_bytes, fill_dword);
}
int32_t nm_v2_batch_create(NmV2Device *dev, NmV2CommandBatch **out_batch) {
    if (!out_batch) return NM_V2_ERR_INVALID_ARG;
    NmM1Batch *b = (NmM1Batch *)calloc(1, sizeof(*b));
    if (!b) return NM_V2_ERR_BACKEND;
    b->magic = NM_M1_BATCH_MAGIC;
    b->dev = dev;
    *out_batch = (NmV2CommandBatch *)b;
    (void)++g_nm_m1_batches;
    return NM_V2_OK;
}
void nm_v2_batch_destroy(NmV2CommandBatch *batch) { free(batch); }
uint32_t nm_v2_batch_op_count(const NmV2CommandBatch *batch) {
    const NmM1Batch *b = (const NmM1Batch *)batch;
    return (b && b->magic == NM_M1_BATCH_MAGIC) ? b->nops : 0u;
}
int32_t nm_v2_batch_commit(NmV2Device *dev, NmV2CommandBatch *batch, uint64_t *out_fence_value) {
    (void)dev;
    struct timespec nm1075_c0, nm1075_cf;
    clock_gettime(CLOCK_MONOTONIC, &nm1075_c0);
    NmM1Batch *b = (NmM1Batch *)batch;
    unsigned done = 0;
    if (b && b->magic == NM_M1_BATCH_MAGIC) {
        for (unsigned i = 0; i < b->nops; i++) {
            NmM1Op *o = &b->ops[i];
            if (o->op == NM_M1_OP_COPY) {
                uint8_t *s = (uint8_t *)nm_m1_find_res(o->src), *d = (uint8_t *)nm_m1_find_res(o->dst);
                if (s && d) { memmove(d + o->dst_off, s + o->src_off, (size_t)o->size); done++; }
            } else if (o->op == NM_M1_OP_FILL) {
                uint8_t *d = (uint8_t *)nm_m1_find_res(o->dst);
                if (d) {
                    for (uint64_t k = 0; k + 4 <= o->size; k += 4) memcpy(d + o->dst_off + k, &o->fill, 4);
                    done++;
                }
            }
        }
        b->nops = 0;
    }
    uint64_t f = g_nm_m1_fence++;
    if (out_fence_value) *out_fence_value = f;
    (void)done;
    clock_gettime(CLOCK_MONOTONIC, &nm1075_cf);
    int32_t flush_rc = 0;
    if (b && b->magic == NM_M1_BATCH_MAGIC) {
        if (nm_m1_flush_gpu() != 0) flush_rc = NM_V2_ERR_BACKEND;
    }
    {
        static unsigned nm1075_commit_n;
        nm1075_commit_n++;
        if (nm1075_commit_n <= 32u || (nm1075_commit_n % 32u) == 0u) {
            struct timespec nm1075_ce;
            clock_gettime(CLOCK_MONOTONIC, &nm1075_ce);
            fprintf(stderr, "nm-g1075: commit#%u rc=%d total=%llu us flush=%llu us\n",
                    nm1075_commit_n, flush_rc, nm1075_us(&nm1075_c0, &nm1075_ce),
                    nm1075_us(&nm1075_cf, &nm1075_ce));
        }
    }
    if (flush_rc != 0)
        return flush_rc;
    return NM_V2_OK;
}
int32_t nm_v2_batch_commit_with_seeds(NmV2Device *dev, NmV2CommandBatch *batch, const NmV2ImportSeed *import_seeds,
                                      uint32_t import_seed_count, uint64_t *out_fence_value) {
    (void)import_seeds; (void)import_seed_count;
    return nm_v2_batch_commit(dev, batch, out_fence_value);
}
int32_t nm_v2_wait_fence(NmV2Device *dev, uint64_t fence_value, uint64_t timeout_ns) {
    (void)dev; (void)fence_value; (void)timeout_ns;
    struct timespec nm1075_w0, nm1075_w1;
    clock_gettime(CLOCK_MONOTONIC, &nm1075_w0);
    int32_t wrc = nm_m1_flush_gpu() == 0 ? NM_V2_OK : NM_V2_ERR_BACKEND;
    clock_gettime(CLOCK_MONOTONIC, &nm1075_w1);
    static unsigned nm1075_wait_n;
    nm1075_wait_n++;
    if (nm1075_wait_n <= 64u || (nm1075_wait_n % 64u) == 0u) {
        fprintf(stderr, "nm-g1075: waitfence#%u rc=%d flush=%llu us\n",
                nm1075_wait_n, wrc, nm1075_us(&nm1075_w0, &nm1075_w1));
    }
    return wrc;
}
static uint32_t nm_m1_fmt_bpp(uint16_t fmt) {
    switch (fmt) {
    case 1u: case 10u: case 11u: case 12u: case 13u: case 14u: case 253u:
    /* gl1075: NM_FMT_YCBCR_420V/420F (500/501) are the 1-byte Y plane of a
     * bi-planar surface (the frontend computes size/stride at 1 bpp for plane 0). */
    case 500u: case 501u:
        return 1u; /* A8 / R8 / Stencil8 / YCbCr420 plane 0 */
    case 20u: case 22u: case 23u: case 24u: case 25u:         /* R16* */
    case 30u: case 31u: case 32u: case 33u: case 34u:         /* RG8* */
    case 40u: case 41u: case 42u: case 43u:                   /* packed 16-bit */
    case 60u: case 62u: case 63u: case 64u: case 65u:         /* RG16* */
    case 250u:                                                /* Depth16Unorm */
    case 502u:                                                /* YCbCr P010 plane 0 (16-bit) */
        return 2u;
    case 53u: case 54u: case 55u:                             /* R32* */
    case 70u: case 71u: case 72u: case 73u: case 74u:         /* RGBA8* */
    case 80u: case 81u:                                       /* BGRA8* */
    case 103u: case 104u: case 105u:                          /* RG32* */
    case 252u:                                                /* Depth32Float */
    case 550u: case 551u: case 552u: case 553u: case 554u: case 555u:
        return 4u;
    case 110u: case 112u: case 113u: case 114u: case 115u:    /* RGBA16* */
    case 123u: case 124u: case 125u:                          /* RGBA32* */
    case 260u:                                                /* Depth32Float_Stencil8 */
        return 8u;
    default:
        return 4u;
    }
}
uint32_t nm_v2_required_linear_bytes_per_row(uint16_t pixel_format, uint32_t width) {
    const uint64_t row = (uint64_t)width * (uint64_t)nm_m1_fmt_bpp(pixel_format);
    uint64_t aligned = (row + 255ull) & ~255ull;
    if (aligned > 0xFFFFFFFFull) aligned = 0xFFFFFFFFull;
    return (uint32_t)aligned;
}
uint32_t nm_v2_required_linear_bytes_per_row_msaa(uint16_t pixel_format, uint32_t width, uint32_t sample_count) {
    (void)sample_count;
    return nm_v2_required_linear_bytes_per_row(pixel_format, width);
}
uint32_t nm_v2_bytes_per_pixel(uint16_t pixel_format) { return nm_m1_fmt_bpp(pixel_format); }
uint32_t nm_v2_format_block_info(uint16_t pixel_format, uint32_t *out_block_w, uint32_t *out_block_h, uint32_t *out_bytes_per_block) {
    if (out_block_w) *out_block_w = 1u;
    if (out_block_h) *out_block_h = 1u;
    if (out_bytes_per_block) *out_bytes_per_block = nm_m1_fmt_bpp(pixel_format);
    return 1u;
}
uint32_t nm_v2_is_bc_format(uint16_t pixel_format) { (void)pixel_format; return 0u; }
uint32_t nm_v2_block_size_bytes(uint16_t pixel_format) { return nm_m1_fmt_bpp(pixel_format); }
uint32_t nm_v2_block_width(uint16_t pixel_format) { (void)pixel_format; return 1u; }
uint32_t nm_v2_block_height(uint16_t pixel_format) { (void)pixel_format; return 1u; }
uint16_t nm_v2_map_mtl_pixel_format(uint64_t mtl_fmt) { return (uint16_t)mtl_fmt; }

static int32_t nm_m1_compute_linear_mip_layout(uint32_t width0, uint32_t height0,
                                               uint16_t pixel_format, uint32_t mip_levels,
                                               uint32_t array_layers,
                                               NmV2LinearMipLayout *out) {
    if (!out || width0 == 0 || height0 == 0 || mip_levels == 0 || array_layers == 0 ||
        mip_levels > 15u)
        return NM_V2_ERR_INVALID_ARG;
    memset(out, 0, sizeof(*out));
    out->width0 = width0;
    out->height0 = height0;
    out->mip_levels = mip_levels;
    out->array_layers = array_layers;
    out->cpp = nm_m1_fmt_bpp(pixel_format);
    out->pitchalign_shift = 0u;
    uint64_t off = 0;
    for (uint32_t l = 0; l < mip_levels; l++) {
        uint32_t w = (l < 31u) ? (width0 >> l) : 0u;
        uint32_t h = (l < 31u) ? (height0 >> l) : 0u;
        if (!w) w = 1u;
        if (!h) h = 1u;
        const uint32_t pitch = nm_v2_required_linear_bytes_per_row(pixel_format, w);
        const uint64_t sz = (uint64_t)pitch * (uint64_t)h;
        if (sz > 0xFFFFFFFFull) return NM_V2_ERR_UNSUPPORTED;
        off = (off + 255ull) & ~255ull;
        if (off > 0xFFFFFFFFull) return NM_V2_ERR_UNSUPPORTED;
        out->level_offset[l] = (uint32_t)off;
        out->level_pitch[l] = pitch;
        out->level_size[l] = (uint32_t)sz;
        off += sz;
    }
    off = (off + 255ull) & ~255ull;
    if (off > 0xFFFFFFFFull) return NM_V2_ERR_UNSUPPORTED;
    out->layer_size_bytes = (uint32_t)off;
    if ((uint64_t)off > UINT64_MAX / (uint64_t)array_layers) return NM_V2_ERR_UNSUPPORTED;
    out->total_bo_bytes = off * (uint64_t)array_layers;
    return NM_V2_OK;
}

static uint32_t nm_m1_mtl_to_rwa_type(uint32_t mtl_type) {
    /* The SDK's MTLTextureType values are the same numbering rwa_texture_create uses:
     * 1D=0, 1DArray=1, 2D=2, 2DArray=3, 2DMultisample=4, Cube=5, CubeArray=6, 3D=7,
     * 2DMultisampleArray=8, TextureBuffer=9. */
    return mtl_type;
}
static pthread_mutex_t g_nm1052_tex_lock = PTHREAD_MUTEX_INITIALIZER;
static struct rwa_device *g_nm1052_tex_dev;
static struct {
    uint32_t key;
    struct rwa_texture *tex;
} g_nm1052_tex[16];

/* gl1052: shared 1x1 default texture matching a declared-but-unbound [[texture(n)]]
 * slot (same kind of placeholder as nm_m1_zero_buffer: Metal leaves unused texture
 * arguments unbound, while air_metal.c's check_bindings() requires every declared slot
 * non-null and texture_fits() checked its declared type/element/depth). */
static struct rwa_texture *nm_m1_default_texture(struct rwa_device *rwa,
                                                 uint32_t tex_type, uint32_t is_depth,
                                                 uint32_t elem_class) {
    if (!rwa || !g_nm_rwa.ok || !g_nm_rwa.texture_create) return NULL;
    const uint32_t key = (tex_type & 0xFFu) | ((is_depth & 1u) << 8) |
                         ((elem_class & 3u) << 9);
    pthread_mutex_lock(&g_nm1052_tex_lock);
    if (g_nm1052_tex_dev != rwa) {
        g_nm1052_tex_dev = rwa;
        memset(g_nm1052_tex, 0, sizeof(g_nm1052_tex));
    }
    for (unsigned i = 0; i < 16u; i++) {
        if (g_nm1052_tex[i].tex && g_nm1052_tex[i].key == key) {
            struct rwa_texture *t = g_nm1052_tex[i].tex;
            pthread_mutex_unlock(&g_nm1052_tex_lock);
            return t;
        }
    }
    struct rwa_texture_shape ts;
    memset(&ts, 0, sizeof(ts));
    uint32_t fmt = 80u;                    /* BGRA8Unorm */
    if (is_depth) fmt = 252u;              /* Depth32Float */
    else if (elem_class == 1u) fmt = 53u;  /* R32Uint */
    else if (elem_class == 2u) fmt = 54u;  /* R32Sint */
    ts.pixel_format = fmt;
    ts.type = nm_m1_mtl_to_rwa_type(tex_type);
    ts.width = 1u;
    ts.height = 1u;
    ts.depth = 1u;
    ts.array_length = 1u;
    ts.mip_levels = 1u;
    ts.sample_count = 1u;
    ts.usage = 1u | 4u;                    /* ShaderRead | RenderTarget */
    char why[160] = {};
    struct rwa_texture *nt = g_nm_rwa.texture_create(rwa, &ts, why, sizeof(why));
    if (!nt) {
        pthread_mutex_unlock(&g_nm1052_tex_lock);
        return NULL;
    }
    for (unsigned i = 0; i < 16u; i++) {
        if (!g_nm1052_tex[i].tex) {
            g_nm1052_tex[i].key = key;
            g_nm1052_tex[i].tex = nt;
            break;
        }
    }
    pthread_mutex_unlock(&g_nm1052_tex_lock);
    return nt;
}
static uint32_t nm_m1_eff_layers(const struct NmM1ResEntry *e) {
    switch (e->mtl_type) {
    case 3u: /* 2DArray */
    case 8u: /* 2DMultisampleArray */
        return e->array_layers ? e->array_layers : 1u;
    case 5u: /* Cube: six faces, array_length stays 1 */
        return 6u;
    case 6u: /* CubeArray */
        return 6u * (e->array_layers ? e->array_layers : 1u);
    case 7u: /* 3D */
        return e->depth ? e->depth : 1u;
    default:
        return 1u;
    }
}
static int nm_m1_fmt_is_depth_stencil(uint16_t fmt) {
    switch (fmt) {
    case 250u: case 252u: case 253u: case 260u: case 261u: case 262u: return 1;
    default: return 0;
    }
}
static int nm_m1_fmt_has_stencil(uint16_t fmt) {
    return fmt == 253u || fmt == 260u || fmt == 261u || fmt == 262u;
}
static void nm_m1_decode_stencil_word(uint32_t word, uint8_t read_mask, uint8_t write_mask,
                                      struct rwa_stencil_face *f) {
    memset(f, 0, sizeof(*f));
    if (!word) { /* front/backFaceStencil == nil: compare Always, every op Keep */
        f->compare_function = 7u;
        f->read_mask = 0xFFu;
        f->write_mask = 0u;
        return;
    }
    f->compare_function = word & 0x7u;
    f->stencil_fail_operation = (word >> 4) & 0x7u;
    f->depth_stencil_pass_operation = (word >> 8) & 0x7u;
    f->depth_fail_operation = (word >> 12) & 0x7u;
    f->read_mask = read_mask;
    f->write_mask = write_mask;
}
static struct NmM1ResEntry *nm_m1_find_entry_locked(uint64_t token_id) {
    for (unsigned i = 0; i < g_nm_m1_nres; i++) {
        if (g_nm_m1_res[i].token == token_id) return &g_nm_m1_res[i];
    }
    return NULL;
}
static int32_t nm_m1_rebuild_texture_locked(struct NmV2DeviceInternal *di, struct NmM1ResEntry *ent) {
    if (!ent || !ent->tex) return NM_V2_ERR_UNSUPPORTED;
    struct rwa_texture_shape ts;
    memset(&ts, 0, sizeof(ts));
    ts.pixel_format = ent->pixel_format;
    uint32_t rwa_type = ent->rwa_type ? ent->rwa_type : nm_m1_mtl_to_rwa_type(ent->mtl_type);
    ts.sample_count = ent->sample_count ? ent->sample_count : 1u;
    if (ts.sample_count > 1u && (rwa_type == 2u || rwa_type == 3u)) {
        rwa_type = (rwa_type == 2u) ? 4u : 8u;
    }
    ts.type = rwa_type;
    ts.width = ent->width ? ent->width : 1u;
    ts.height = ent->height ? ent->height : 1u;
    ts.mip_levels = ent->mip_levels ? ent->mip_levels : 1u;
    switch (ent->mtl_type) {
    case 7u: /* 3D */
        ts.depth = ent->depth ? ent->depth : 1u;
        ts.array_length = 1u;
        break;
    case 3u: case 6u: case 8u: /* 2DArray, CubeArray, 2DMultisampleArray */
        ts.depth = 1u;
        ts.array_length = ent->array_layers ? ent->array_layers : 1u;
        break;
    default: /* 2D, 2DMultisample, and Cube (rwa derives the six faces from type) */
        ts.depth = 1u;
        ts.array_length = 1u;
        break;
    }
    ts.usage = 1u | 4u; /* MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget */
    char why[200] = {};
    struct rwa_texture *nt = g_nm_rwa.texture_create(di->rwa, &ts, why, sizeof(why));
    if (!nt) {
        nm_mali_error(di, "rwa_texture_create(type %u depth %u layers %u mip %u sample %u): %s",
                      ts.type, ts.depth, ts.array_length, ts.mip_levels, ts.sample_count,
                      why[0] ? why : "failed");
        return NM_V2_ERR_BACKEND;
    }
    g_nm_rwa.texture_destroy(ent->tex);
    ent->tex = nt;
    return NM_V2_OK;
}

int32_t nm_v2_resource_set_mip_levels(NmV2Device *dev, uint64_t token_id, uint32_t mip_levels) {
    struct NmV2DeviceInternal *di = (struct NmV2DeviceInternal *)dev;
    if (!di || !di->rwa || !g_nm_rwa.ok || !g_nm_rwa.texture_create ||
        !g_nm_rwa.texture_destroy || mip_levels == 0u)
        return NM_V2_ERR_INVALID_ARG;
    int32_t rc = NM_V2_OK;
    pthread_mutex_lock(&g_nm_m1_lock);
    struct NmM1ResEntry *ent = nm_m1_find_entry_locked(token_id);
    if (!ent) {
        rc = NM_V2_ERR_INVALID_ARG;
    } else if (!ent->tex) {
        rc = NM_V2_ERR_UNSUPPORTED;
    } else {
        NmV2LinearMipLayout lay;
        const uint32_t w = ent->width ? ent->width : 1u;
        const uint32_t h = ent->height ? ent->height : 1u;
        const uint32_t layers = nm_m1_eff_layers(ent);
        if (nm_m1_compute_linear_mip_layout(w, h, ent->pixel_format, mip_levels, layers, &lay) != NM_V2_OK ||
            lay.total_bo_bytes > ent->size) {
            rc = NM_V2_ERR_INVALID_ARG;
        } else {
            const uint32_t old_mips = ent->mip_levels;
            ent->mip_levels = mip_levels;
            rc = nm_m1_rebuild_texture_locked(di, ent);
            if (rc != NM_V2_OK) ent->mip_levels = old_mips;
        }
    }
    pthread_mutex_unlock(&g_nm_m1_lock);
    return rc;
}

uint32_t nm_v2_batch_import_roots(NmV2Device *, const NmV2CommandBatch *, uint64_t *, uint32_t) { return 0; }

int32_t nm_v2_resource_set_texture_type(NmV2Device *dev, uint64_t token_id, uint32_t texture_type,
                                        uint32_t depth, uint32_t array_layers) {
    struct NmV2DeviceInternal *di = (struct NmV2DeviceInternal *)dev;
    if (!di || !di->rwa || !g_nm_rwa.ok || !g_nm_rwa.texture_create ||
        !g_nm_rwa.texture_destroy)
        return NM_V2_ERR_INVALID_ARG;
    int32_t rc = NM_V2_OK;
    pthread_mutex_lock(&g_nm_m1_lock);
    struct NmM1ResEntry *ent = nm_m1_find_entry_locked(token_id);
    if (!ent) {
        rc = NM_V2_ERR_INVALID_ARG;
    } else if (!ent->tex) {
        rc = NM_V2_ERR_UNSUPPORTED;
    } else {
        const uint32_t dep = depth ? depth : 1u;
        const uint32_t layers = array_layers ? array_layers : 1u;
        const uint32_t w = ent->width ? ent->width : 1u;
        const uint32_t h = ent->height ? ent->height : 1u;
        struct NmM1ResEntry tmp = *ent;
        tmp.mtl_type = texture_type;
        tmp.rwa_type = nm_m1_mtl_to_rwa_type(texture_type);
        tmp.depth = dep;
        tmp.array_layers = layers;
        if (texture_type == 7u) { /* 3D */
            if ((uint64_t)w * (uint64_t)h * (uint64_t)dep * (uint64_t)nm_m1_fmt_bpp(ent->pixel_format) >
                ent->size) {
                rc = NM_V2_ERR_INVALID_ARG;
            }
        } else {
            NmV2LinearMipLayout lay;
            const uint32_t mips = ent->mip_levels ? ent->mip_levels : 1u;
            if (nm_m1_compute_linear_mip_layout(w, h, ent->pixel_format, mips,
                                                nm_m1_eff_layers(&tmp), &lay) != NM_V2_OK ||
                lay.total_bo_bytes > ent->size) {
                rc = NM_V2_ERR_INVALID_ARG;
            }
        }
        if (rc == NM_V2_OK) {
            const uint32_t old_type = ent->mtl_type, old_rwa = ent->rwa_type;
            const uint32_t old_depth = ent->depth, old_layers = ent->array_layers;
            ent->mtl_type = texture_type;
            ent->rwa_type = tmp.rwa_type;
            ent->depth = dep;
            ent->array_layers = layers;
            rc = nm_m1_rebuild_texture_locked(di, ent);
            if (rc != NM_V2_OK) {
                ent->mtl_type = old_type; ent->rwa_type = old_rwa;
                ent->depth = old_depth; ent->array_layers = old_layers;
            }
        }
    }
    pthread_mutex_unlock(&g_nm_m1_lock);
    return rc;
}

int32_t nm_v2_resource_set_sample_count(NmV2Device *dev, uint64_t token_id, uint32_t sample_count) {
    struct NmV2DeviceInternal *di = (struct NmV2DeviceInternal *)dev;
    if (!di || !di->rwa || !g_nm_rwa.ok || !g_nm_rwa.texture_create ||
        !g_nm_rwa.texture_destroy || sample_count == 0u)
        return NM_V2_ERR_INVALID_ARG;
    int32_t rc = NM_V2_OK;
    pthread_mutex_lock(&g_nm_m1_lock);
    struct NmM1ResEntry *ent = nm_m1_find_entry_locked(token_id);
    if (!ent) {
        rc = NM_V2_ERR_INVALID_ARG;
    } else if (!ent->tex) {
        rc = NM_V2_ERR_UNSUPPORTED;
    } else {
        const uint32_t old_samples = ent->sample_count;
        ent->sample_count = sample_count;
        rc = nm_m1_rebuild_texture_locked(di, ent);
        if (rc != NM_V2_OK) ent->sample_count = old_samples;
    }
    pthread_mutex_unlock(&g_nm_m1_lock);
    return rc;
}
static void nm_m1_attach_iosurf(uint64_t token, uint64_t ref, uint32_t id) {
    pthread_mutex_lock(&g_nm_m1_lock);
    struct NmM1ResEntry *ent = nm_m1_find_entry_locked(token);
    if (ent) { ent->iosurf_ref = ref; ent->iosurf_id = id; }
    pthread_mutex_unlock(&g_nm_m1_lock);
}
int32_t nm_v2_resource_set_iosurface_ref(NmV2Device *dev, uint64_t token_id, uint32_t token_generation,
                                         uint16_t token_kind, uint16_t token_flags, uint64_t iosurface_ref) {
    (void)dev; (void)token_generation; (void)token_kind; (void)token_flags;
    uint32_t sid = 0;
    void *surf_base = NULL;
    if (iosurface_ref) {
        nm_iosurf_load();
        /* IOSurfaceGetID is only available from the loaded framework; use dlsym lazily. */
        typedef uint32_t (*nm_iosurf_id_fn)(void *);
        static nm_iosurf_id_fn getid;
        if (!getid) getid = (nm_iosurf_id_fn)dlsym(RTLD_DEFAULT, "IOSurfaceGetID");
        if (getid) sid = getid((void *)(uintptr_t)iosurface_ref);
        if (g_nm_iosurf.base) surf_base = g_nm_iosurf.base((void *)(uintptr_t)iosurface_ref);
    }
    pthread_mutex_lock(&g_nm_m1_lock);
    struct NmM1ResEntry *ent = nm_m1_find_entry_locked(token_id);
    int ok = ent != NULL;
    if (ent) {
        /* The frontend passes the page-aligned pageAlignedBase as host_import_addr; the real
         * IOSurface base can sit at a non-zero offset within that page. Point the CPU shadow at
         * the true base so write-back lands in the surface the display reads. */
        if (iosurface_ref && surf_base && ent->ptr && ent->ptr != surf_base) {
            static unsigned told;
            if (told++ < 8u)
                fprintf(stderr, "nm-g1054: iosurf tok=%llu ptr=%p -> base=%p id=%u\n",
                        (unsigned long long)token_id, ent->ptr, surf_base, sid);
            ent->ptr = surf_base;
        }
        ent->iosurf_ref = iosurface_ref;
        ent->iosurf_id = sid;
    }
    pthread_mutex_unlock(&g_nm_m1_lock);
    return ok ? NM_V2_OK : NM_V2_ERR_INVALID_ARG;
}
int32_t nm_v2_resource_set_ubwc_explicit(NmV2Device *dev, uint64_t token_id, uint64_t pixel_va, uint64_t flag_va, uint32_t flag_pitch, uint32_t flag_layer_size) { return 0; }
int32_t nm_v2_resource_make_aliasable(NmV2Device *dev, uint64_t token_id, uint32_t token_generation, uint16_t token_kind, uint16_t token_flags) { return 0; }
int32_t nm_v2_resource_is_aliasable(NmV2Device *dev, uint64_t token_id, uint32_t token_generation, uint16_t token_kind, uint16_t token_flags, uint32_t *out_aliasable) { (void)dev; (void)token_id; (void)token_generation; (void)token_kind; (void)token_flags; if (out_aliasable) *out_aliasable = 0u; return NM_V2_OK; }
int32_t nm_v2_link_scanout_address(NmV2Device *dev, uint64_t address, uint64_t comp_id, uint32_t comp_gen, uint16_t comp_kind, uint16_t comp_flags, uint32_t pixel_offset, uint32_t pixel_pitch, uint32_t flag_pitch, uint32_t total_bytes) {
    (void)dev; (void)address; (void)comp_id; (void)comp_gen; (void)comp_kind; (void)comp_flags;
    (void)pixel_offset; (void)pixel_pitch; (void)flag_pitch; (void)total_bytes;
    /* HakiOS S10 scans out through MiniIOMobileFramebuffer (linear CPU copy), not an Adreno DPU
     * scanout link. Accept the contract call; present is completed in nm_v2_batch_present_drawable. */
    return NM_V2_OK;
}
int32_t nm_v2_resource_pair_ubwc_companion(NmV2Device *dev, uint64_t ios_id, uint32_t ios_gen, uint16_t ios_kind, uint16_t ios_flags, uint64_t comp_id, uint32_t comp_gen, uint16_t comp_kind, uint16_t comp_flags, uint32_t pixel_offset, uint32_t pixel_pitch, uint32_t flag_pitch, uint32_t total_bytes) {
    (void)dev; (void)ios_id; (void)ios_gen; (void)ios_kind; (void)ios_flags; (void)comp_id; (void)comp_gen;
    (void)comp_kind; (void)comp_flags; (void)pixel_offset; (void)pixel_pitch; (void)flag_pitch; (void)total_bytes;
    return NM_V2_OK;
}
int32_t nm_v2_batch_has_write_to(NmV2Device *dev, NmV2CommandBatch *batch, uint64_t token_id) { return 0; }
int32_t nm_v2_batch_has_write_to_any_exact(NmV2Device *dev, NmV2CommandBatch *batch, const uint64_t *token_ids, uint32_t count) { return 0; }
int32_t nm_v2_token_never_gpu_written(NmV2Device *dev, uint64_t token_id) { return 0; }
int32_t nm_v2_tokens_never_gpu_written_exact(NmV2Device *dev, const uint64_t *token_ids, uint32_t count) { return 0; }
int32_t nm_v2_batch_snapshot_write_root_bloom(NmV2Device *dev, NmV2CommandBatch *batch, uint64_t *out_bloom8) { (void)dev; (void)batch; if (out_bloom8) memset(out_bloom8, 0, 8u * sizeof(uint64_t)); return NM_V2_OK; }
int32_t nm_v2_batch_merge_from(NmV2CommandBatch *dst, NmV2CommandBatch *src) { return 0; }
static void nm_m1_upload_attachment(struct NmM1ResEntry *e);

int32_t nm_v2_batch_blit_copy_texture(NmV2CommandBatch *batch, uint64_t src_id, uint32_t src_gen,
                                      uint16_t src_kind, uint16_t src_flags, uint64_t dst_id,
                                      uint32_t dst_gen, uint16_t dst_kind, uint16_t dst_flags,
                                      uint32_t width, uint32_t height) {
    (void)src_gen; (void)src_kind; (void)src_flags; (void)dst_gen; (void)dst_kind; (void)dst_flags;
    NmM1Batch *b = (NmM1Batch *)batch;
    struct NmV2DeviceInternal *di = b ? (struct NmV2DeviceInternal *)b->dev : NULL;
    struct NmM1ResEntry se, de;
    if (!b || b->magic != NM_M1_BATCH_MAGIC) return NM_V2_ERR_INVALID_ARG;
    if (!nm_m1_find_entry(src_id, &se) || !se.ptr || !se.tex) {
        nm_mali_error(di, "blit texture: source (token %llu) is not a Mali texture", (unsigned long long)src_id);
        return NM_V2_ERR_INVALID_ARG;
    }
    if (!nm_m1_find_entry(dst_id, &de) || !de.ptr || !de.tex) {
        nm_mali_error(di, "blit texture: destination (token %llu) is not a Mali texture", (unsigned long long)dst_id);
        return NM_V2_ERR_INVALID_ARG;
    }
    const uint32_t w = width ? width : (se.width < de.width ? se.width : de.width);
    const uint32_t h = height ? height : (se.height < de.height ? se.height : de.height);
    if (!w || !h || w > se.width || h > se.height || w > de.width || h > de.height) {
        nm_mali_error(di, "blit texture: %ux%u out of bounds (src %ux%u dst %ux%u)", w, h,
                      se.width, se.height, de.width, de.height);
        return NM_V2_ERR_INVALID_ARG;
    }
    const uint32_t sbpp = nm_m1_fmt_bpp(se.pixel_format);
    const uint32_t dbpp = nm_m1_fmt_bpp(de.pixel_format);
    if (sbpp != dbpp) {
        nm_mali_error(di, "blit texture: differing bpp %u -> %u", sbpp, dbpp);
        return NM_V2_ERR_UNSUPPORTED;
    }
    const size_t spitch = se.stride ? (size_t)se.stride : (size_t)se.width * sbpp;
    const size_t dpitch = de.stride ? (size_t)de.stride : (size_t)de.width * dbpp;
    for (uint32_t y = 0; y < h; y++) {
        const uint8_t *sp = (const uint8_t *)se.ptr + (size_t)y * spitch;
        uint8_t *dp = (uint8_t *)de.ptr + (size_t)y * dpitch;
        memcpy(dp, sp, (size_t)w * sbpp);
    }
    nm_m1_upload_attachment(&de);
    return NM_V2_OK;
}
int32_t nm_v2_batch_blit_copy_texture_rotated(NmV2CommandBatch *batch, uint64_t src_id, uint32_t src_gen, uint16_t src_kind, uint16_t src_flags, uint64_t dst_id, uint32_t dst_gen, uint16_t dst_kind, uint16_t dst_flags, uint32_t width, uint32_t height, uint32_t rot_mode) {
    (void)batch; (void)src_id; (void)src_gen; (void)src_kind; (void)src_flags;
    (void)dst_id; (void)dst_gen; (void)dst_kind; (void)dst_flags;
    (void)width; (void)height; (void)rot_mode;
    return NM_V2_ERR_UNSUPPORTED;
}
static int32_t nm_m1_record_shader(NmV2CommandBatch *batch, uint64_t shader_id) {
    NmM1Batch *b = (NmM1Batch *)batch;
    if (!b || b->magic != NM_M1_BATCH_MAGIC) return NM_V2_ERR_INVALID_ARG;
    b->shader_token = shader_id;
    return NM_V2_OK;
}
int32_t nm_v2_batch_bind_compute_pipeline(NmV2CommandBatch *batch, uint64_t shader_id, uint32_t shader_gen, uint16_t shader_kind, uint16_t shader_flags, uint64_t shader_offset, uint32_t constlen_vec4s, uint32_t full_regs, uint32_t half_regs, uint32_t branchstack) { (void)shader_gen; (void)shader_kind; (void)shader_flags; (void)shader_offset; (void)constlen_vec4s; (void)full_regs; (void)half_regs; (void)branchstack; return nm_m1_record_shader(batch, shader_id); }
int32_t nm_v2_batch_bind_compute_pipeline_ex(NmV2CommandBatch *batch, uint64_t shader_id, uint32_t shader_gen, uint16_t shader_kind, uint16_t shader_flags, uint64_t shader_offset, uint32_t constlen_vec4s, uint32_t full_regs, uint32_t half_regs, uint32_t branchstack, uint32_t instrlen, uint32_t shared_size_bytes, uint32_t threadsize_mode, uint32_t reflect_flags, uint32_t local_id_regid, uint32_t wgid_constid, uint32_t wgsize_constid, uint32_t wgoffset_constid) { (void)shader_gen; (void)shader_kind; (void)shader_flags; (void)shader_offset; (void)constlen_vec4s; (void)full_regs; (void)half_regs; (void)branchstack; (void)instrlen; (void)shared_size_bytes; (void)threadsize_mode; (void)reflect_flags; (void)local_id_regid; (void)wgid_constid; (void)wgsize_constid; (void)wgoffset_constid; return nm_m1_record_shader(batch, shader_id); }
int32_t nm_v2_batch_bind_compute_pipeline_ex2(NmV2CommandBatch *batch, uint64_t shader_id, uint32_t shader_gen, uint16_t shader_kind, uint16_t shader_flags, uint64_t shader_offset, uint32_t constlen_vec4s, uint32_t full_regs, uint32_t half_regs, uint32_t branchstack, uint32_t instrlen, uint32_t shared_size_bytes, uint32_t threadsize_mode, uint32_t reflect_flags, uint32_t local_id_regid, uint32_t wgid_constid, uint32_t wgsize_constid, uint32_t wgoffset_constid, uint64_t pvt_id, uint32_t pvt_gen, uint16_t pvt_kind, uint16_t pvt_flags, uint32_t pvtmem_size_per_item, uint32_t pvtmem_total_size, uint32_t pvtmem_stack_offset, uint32_t pvtmem_per_wave) { (void)shader_gen; (void)shader_kind; (void)shader_flags; (void)shader_offset; (void)constlen_vec4s; (void)full_regs; (void)half_regs; (void)branchstack; (void)instrlen; (void)shared_size_bytes; (void)threadsize_mode; (void)reflect_flags; (void)local_id_regid; (void)wgid_constid; (void)wgsize_constid; (void)wgoffset_constid; (void)pvt_id; (void)pvt_gen; (void)pvt_kind; (void)pvt_flags; (void)pvtmem_size_per_item; (void)pvtmem_total_size; (void)pvtmem_stack_offset; (void)pvtmem_per_wave; return nm_m1_record_shader(batch, shader_id); }
int32_t nm_v2_batch_set_compute_bindless(NmV2CommandBatch *batch, uint32_t slot, uint64_t pool_id, uint32_t pool_gen, uint16_t pool_kind, uint16_t pool_flags) { return 0; }
int32_t nm_v2_batch_set_compute_bindless_ex(NmV2CommandBatch *batch, uint32_t slot, uint64_t pool_id, uint32_t pool_gen, uint16_t pool_kind, uint16_t pool_flags, const uint64_t *ref_ids, const uint32_t *ref_gens, const uint16_t *ref_kinds, const uint16_t *ref_flags, const uint8_t *ref_is_write, uint32_t ref_count) { return 0; }
int32_t nm_v2_batch_set_compute_bindless_at(NmV2CommandBatch *batch, uint32_t slot, uint64_t pool_id, uint32_t pool_gen, uint16_t pool_kind, uint16_t pool_flags, uint64_t pool_offset, uint64_t pool_slice_bytes, const uint64_t *ref_ids, const uint32_t *ref_gens, const uint16_t *ref_kinds, const uint16_t *ref_flags, const uint8_t *ref_is_write, uint32_t ref_count) { return 0; }
int32_t nm_v2_batch_dispatch_compute(NmV2CommandBatch *batch, uint32_t gx, uint32_t gy, uint32_t gz, uint32_t lx, uint32_t ly, uint32_t lz, const uint64_t *bound_token_ids, const uint32_t *bound_token_gens, const uint16_t *bound_token_kinds, const uint64_t *bound_offsets, const uint32_t *bound_slots, uint32_t bound_count, const uint8_t *push_consts, uint32_t push_const_bytes) { return 0; }
int32_t nm_v2_batch_dispatch_compute_ex(NmV2CommandBatch *batch, uint32_t gx, uint32_t gy, uint32_t gz, uint32_t lx, uint32_t ly, uint32_t lz, const uint64_t *bound_token_ids, const uint32_t *bound_token_gens, const uint16_t *bound_token_kinds, const uint64_t *bound_offsets, const uint32_t *bound_slots, const uint8_t *bound_is_write, uint32_t bound_count, const uint8_t *push_consts, uint32_t push_const_bytes) { return 0; }
int32_t nm_v2_batch_dispatch_compute_unaligned_ex(NmV2CommandBatch *batch, uint32_t gx, uint32_t gy, uint32_t gz, uint32_t lx, uint32_t ly, uint32_t lz, uint32_t last_lx, uint32_t last_ly, uint32_t last_lz, const uint64_t *bound_token_ids, const uint32_t *bound_token_gens, const uint16_t *bound_token_kinds, const uint64_t *bound_offsets, const uint32_t *bound_slots, const uint8_t *bound_is_write, uint32_t bound_count, const uint8_t *push_consts, uint32_t push_const_bytes) { return 0; }
/* ---- M3b: Metal render encoder -> rwa_render (Mali / Panfrost) ---- */
static void nm_m1_upload_attachment_raw(struct NmM1ResEntry *e) {
    if (!e || !e->tex || !e->ptr || !g_nm_rwa.ok || !g_nm_rwa.texture_write) return;
    /* Depth/stencil textures are filled by the render pass; rwa_texture_write refuses
     * them by name and a CPU shadow upload would only print a failure on every sample. */
    if (nm_m1_fmt_is_depth_stencil(e->pixel_format)) return;
    {
        static unsigned up_said;
        if (up_said < 24u) {
            up_said++;
            fprintf(stderr, "nm-m1-up #%u tok=%llu kind=%u fmt=%u type=%u %ux%u stride=%u size=%llu ptr=%p\n",
                    up_said, (unsigned long long)e->token, (unsigned)e->kind,
                    (unsigned)e->pixel_format, (unsigned)e->mtl_type,
                    (unsigned)e->width, (unsigned)e->height, (unsigned)e->stride,
                    (unsigned long long)e->size, e->ptr);
        }
    }
    char why[160] = {};
    const uint32_t w0 = e->width ? e->width : 1u;
    const uint32_t h0 = e->height ? e->height : 1u;
    if (e->mtl_type == 7u) { /* 3D: one rwa_texture_write per z slice, layer stays 0 */
        const uint32_t depth = e->depth ? e->depth : 1u;
        const size_t pitch = e->stride ? (size_t)e->stride
                                        : (size_t)w0 * nm_m1_fmt_bpp(e->pixel_format);
        const size_t slice = (size_t)(e->size / depth);
        for (uint32_t z = 0; z < depth; z++) {
            const unsigned origin[3] = {0u, 0u, z};
            const unsigned extent[3] = {w0, h0, 1u};
            const uint8_t *src = (const uint8_t *)e->ptr + (size_t)z * slice;
            if (g_nm_rwa.texture_write(e->tex, 0u, 0u, origin, extent, src, pitch,
                                       why, sizeof(why)) != 0) {
                fprintf(stderr, "nm-m1: rwa_texture_write(3d slice %u): %s\n", z, why);
                break;
            }
        }
        return;
    }
    const uint32_t layers = (e->mtl_type == 3u || e->mtl_type == 5u || e->mtl_type == 6u ||
                             e->mtl_type == 8u) ? nm_m1_eff_layers(e) : 1u;
    const uint32_t mips = e->mip_levels ? e->mip_levels : 1u;
    if (mips > 1u || layers > 1u) {
        NmV2LinearMipLayout lay;
        if (nm_m1_compute_linear_mip_layout(w0, h0, e->pixel_format, mips, layers, &lay) != NM_V2_OK)
            return;
        for (uint32_t l = 0; l < lay.mip_levels; l++) {
            const uint32_t w = (l < 31u && (w0 >> l)) ? (w0 >> l) : 1u;
            const uint32_t h = (l < 31u && (h0 >> l)) ? (h0 >> l) : 1u;
            for (uint32_t layer = 0; layer < layers; layer++) {
                const unsigned origin[3] = {0u, 0u, 0u};
                const unsigned extent[3] = {w, h, 1u};
                const uint8_t *src = (const uint8_t *)e->ptr + lay.level_offset[l] +
                                     (size_t)layer * lay.layer_size_bytes;
                if (g_nm_rwa.texture_write(e->tex, l, layer, origin, extent, src,
                                           (size_t)lay.level_pitch[l], why, sizeof(why)) != 0) {
                    fprintf(stderr, "nm-m1: rwa_texture_write(mip %u layer %u): %s\n",
                            l, layer, why);
                    return;
                }
            }
        }
        return;
    }
    const unsigned w = w0;
    const unsigned origin[3] = {0u, 0u, 0u};
    const uint32_t bpp = nm_m1_fmt_bpp(e->pixel_format);
    const size_t row_bytes = (size_t)w * (size_t)(bpp ? bpp : 4u);
    size_t pitch = e->stride ? (size_t)e->stride : row_bytes;
    if (pitch < row_bytes) pitch = row_bytes;
    uint32_t hh = h0;
    if (e->size && row_bytes > 0u) {
        const uint64_t max_h = ((uint64_t)e->size >= (uint64_t)row_bytes)
            ? 1ull + ((uint64_t)e->size - (uint64_t)row_bytes) / (uint64_t)pitch : 0ull;
        if (max_h < hh) {
            static unsigned small_said;
            if (small_said++ < 24u)
                fprintf(stderr, "nm-m1-up: shadow too small tok=%llu fmt=%u %ux%u stride=%zu size=%llu -> h=%llu\n",
                        (unsigned long long)e->token, (unsigned)e->pixel_format,
                        (unsigned)w, (unsigned)h0, pitch, (unsigned long long)e->size,
                        (unsigned long long)max_h);
            hh = (uint32_t)max_h;
            if (hh == 0u) return;
        }
    }
    const unsigned extent[3] = {w, hh, 1u};
    if (g_nm_rwa.texture_write(e->tex, 0u, 0u, origin, extent, e->ptr,
                               pitch, why, sizeof(why)) != 0)
        fprintf(stderr, "nm-m1: rwa_texture_write: %s\n", why);
}

static void nm_m1_upload_attachment(struct NmM1ResEntry *e) {
    if (!e || !e->tex || !e->ptr) return;
    /* gl1074: ordinary 2D textures are uploaded only when created or CPU-written. IOSurface
     * and view textures keep the old upload-every-bind path so external updates and parent/
     * view sharing cannot be missed. */
    const int dirty_tracked = (e->kind == NM_RES_TEXTURE_2D && e->iosurf_ref == 0);
    if (dirty_tracked && e->tex_dirty == 0) return;
    void *surf = (void *)(uintptr_t)e->iosurf_ref;
    int locked = 0;
    if (surf) {
        nm_iosurf_load();
        if (g_nm_iosurf.ok && g_nm_iosurf.lock(surf, NM_IOSURF_LOCK_READONLY, NULL) == 0) locked = 1;
    }
    nm_m1_upload_attachment_raw(e);
    if (locked) g_nm_iosurf.unlock(surf, NM_IOSURF_LOCK_READONLY, NULL);
    if (dirty_tracked) nm_m1_res_set_dirty_flag(e->token, 0, 0);
}

static void nm_m1_readback_attachment_raw(struct NmM1ResEntry *e) {
    if (!e || !e->tex || !e->ptr || !g_nm_rwa.ok || !g_nm_rwa.texture_read) return;
    if (nm_m1_fmt_is_depth_stencil(e->pixel_format)) return;
    {
        static unsigned rb_said;
        if (rb_said < 24u) {
            rb_said++;
            fprintf(stderr, "nm-m1-rb #%u tok=%llu kind=%u fmt=%u type=%u %ux%u stride=%u size=%llu ptr=%p\n",
                    rb_said, (unsigned long long)e->token, (unsigned)e->kind,
                    (unsigned)e->pixel_format, (unsigned)e->mtl_type,
                    (unsigned)e->width, (unsigned)e->height, (unsigned)e->stride,
                    (unsigned long long)e->size, e->ptr);
        }
    }
    char why[160] = {};
    const uint32_t w0 = e->width ? e->width : 1u;
    const uint32_t h0 = e->height ? e->height : 1u;
    if (e->mtl_type == 7u) { /* 3D */
        const uint32_t depth = e->depth ? e->depth : 1u;
        const size_t pitch = e->stride ? (size_t)e->stride
                                        : (size_t)w0 * nm_m1_fmt_bpp(e->pixel_format);
        const size_t slice = (size_t)(e->size / depth);
        for (uint32_t z = 0; z < depth; z++) {
            for (uint32_t y = 0; y < h0; y++) {
                const unsigned origin[3] = {0u, y, z};
                const unsigned extent[3] = {w0, 1u, 1u};
                uint8_t *dst = (uint8_t *)e->ptr + (size_t)z * slice + (size_t)y * pitch;
                if (g_nm_rwa.texture_read(e->tex, 0u, 0u, origin, extent, dst, 0u,
                                          why, sizeof(why)) != 0) {
                    fprintf(stderr, "nm-m1: rwa_texture_read(3d slice %u): %s\n", z, why);
                    return;
                }
            }
        }
        return;
    }
    const uint32_t layers = (e->mtl_type == 3u || e->mtl_type == 5u || e->mtl_type == 6u ||
                             e->mtl_type == 8u) ? nm_m1_eff_layers(e) : 1u;
    const uint32_t mips = e->mip_levels ? e->mip_levels : 1u;
    if (mips > 1u || layers > 1u) {
        NmV2LinearMipLayout lay;
        if (nm_m1_compute_linear_mip_layout(w0, h0, e->pixel_format, mips, layers, &lay) != NM_V2_OK)
            return;
        for (uint32_t l = 0; l < lay.mip_levels; l++) {
            const uint32_t w = (l < 31u && (w0 >> l)) ? (w0 >> l) : 1u;
            const uint32_t h = (l < 31u && (h0 >> l)) ? (h0 >> l) : 1u;
            const size_t pitch = (size_t)lay.level_pitch[l];
            for (uint32_t layer = 0; layer < layers; layer++) {
                for (uint32_t y = 0; y < h; y++) {
                    const unsigned origin[3] = {0u, y, 0u};
                    const unsigned extent[3] = {w, 1u, 1u};
                    uint8_t *dst = (uint8_t *)e->ptr + lay.level_offset[l] +
                                   (size_t)layer * lay.layer_size_bytes + (size_t)y * pitch;
                    if (g_nm_rwa.texture_read(e->tex, l, layer, origin, extent, dst, 0u,
                                              why, sizeof(why)) != 0) {
                        fprintf(stderr, "nm-m1: rwa_texture_read(mip %u layer %u): %s\n",
                                l, layer, why);
                        return;
                    }
                }
            }
        }
        return;
    }
    const uint32_t bpp = nm_m1_fmt_bpp(e->pixel_format);
    const size_t tight = (size_t)w0 * (size_t)(bpp ? bpp : 4u);
    size_t pitch = e->stride ? (size_t)e->stride : tight;
    if (pitch < tight) pitch = tight;
    uint32_t hh = h0;
    if (e->size && tight > 0u) {
        const uint64_t max_h = ((uint64_t)e->size >= (uint64_t)tight)
            ? 1ull + ((uint64_t)e->size - (uint64_t)tight) / (uint64_t)pitch : 0ull;
        if (max_h < hh) {
            static unsigned small_rb_said;
            if (small_rb_said++ < 24u)
                fprintf(stderr, "nm-m1-rb: shadow too small tok=%llu fmt=%u %ux%u stride=%zu size=%llu -> h=%llu\n",
                        (unsigned long long)e->token, (unsigned)e->pixel_format,
                        (unsigned)w0, (unsigned)h0, pitch, (unsigned long long)e->size,
                        (unsigned long long)max_h);
            hh = (uint32_t)max_h;
            if (hh == 0u) return;
        }
    }
    /* gl1056: read the whole rectangle in ONE rwa_texture_read call (single blit) instead
     * of one call per row. The row loop issued 2436 finish + 1125x1 GPU blits per frame,
     * both extremely slow and unlike the successful probe readback path. */
    {
        const unsigned origin[3] = {0u, 0u, 0u};
        const unsigned extent[3] = {w0, hh, 1u};
        if (g_nm_rwa.texture_read(e->tex, 0u, 0u, origin, extent, e->ptr, pitch,
                                  why, sizeof(why)) != 0) {
            fprintf(stderr, "nm-m1: rwa_texture_read: %s\n", why);
        }
    }
}

/* gl1054: diagnostics for the external IOSurface write-back. Samples the CPU pixels the
 * display path will read, so a black screen can be attributed to the render result vs.
 * the scan-out side immediately. */
static void nm_m1_report_surface(const struct NmM1ResEntry *e, const void *surf_base, size_t alloc,
                                 uint32_t seed_before, uint32_t seed_after, int lock_rc, int locked) {
    static unsigned told;
    if (told >= 12u) return;
    if (!e || !e->ptr || e->width < 512u || e->height < 512u) return;
    const uint32_t bpp = nm_m1_fmt_bpp(e->pixel_format);
    if (bpp != 4u) return;
    told++;
    const uint32_t w = e->width, h = e->height;
    const size_t tight = (size_t)w * 4u;
    size_t pitch = e->stride ? (size_t)e->stride : tight;
    if (pitch < tight) pitch = tight;
    uint32_t safe_h = h;
    if (e->size && (uint64_t)pitch * (uint64_t)(h - 1u) + (uint64_t)tight > e->size) {
        if ((uint64_t)tight > e->size) return;
        safe_h = (uint32_t)(((uint64_t)e->size - (uint64_t)tight) / (uint64_t)pitch + 1u);
        if (safe_h == 0u) return;
    }
    const uint8_t *p = (const uint8_t *)e->ptr;
    unsigned long long sum[4] = {0, 0, 0, 0};
    unsigned long long n = 0, maxa = 0, nz_a = 0, nz_rgb = 0;
    const unsigned step = (w >= 1024u) ? 8u : 4u;
    for (uint32_t y = 0; y < safe_h; y += step) {
        const uint8_t *row = p + (size_t)y * pitch;
        for (uint32_t x = 0; x < w; x += step) {
            const uint8_t *q = row + (size_t)x * 4u;
            sum[0] += q[0]; sum[1] += q[1]; sum[2] += q[2]; sum[3] += q[3];
            if (q[3] > maxa) maxa = q[3];
            if (q[3] != 0u) nz_a++;
            if (q[0] | q[1] | q[2]) nz_rgb++;
            n++;
        }
    }
    const uint32_t cy = safe_h / 2u, cx = w / 2u;
    const uint32_t y1 = safe_h > 13u ? safe_h - 7u : cy;
    const uint32_t x1 = w > 13u ? w - 7u : cx;
    const uint8_t *c = p + (size_t)cy * pitch + (size_t)cx * 4u;
    const uint32_t x0 = w > 6u ? 6u : 0u;
    const uint32_t y0 = safe_h > 6u ? 6u : 0u;
    const uint8_t *c00 = p + (size_t)y0 * pitch + (size_t)x0 * 4u;
    const uint8_t *c10 = p + (size_t)y0 * pitch + (size_t)x1 * 4u;
    const uint8_t *c01 = p + (size_t)y1 * pitch + (size_t)x0 * 4u;
    const uint8_t *c11 = p + (size_t)y1 * pitch + (size_t)x1 * 4u;
    fprintf(stderr, "nm-g1054-rb tok=%llu kind=%u fmt=%u %ux%u stride=%zu size=%llu ptr=%p surf=%p(%zu) eq=%d "
            "lock=%d seed=%u->%u samples=%llu mean_byte=%llu,%llu,%llu,%llu maxA=%llu nzA=%llu nzRGB=%llu "
            "centre=%u,%u,%u,%u corners=%u,%u,%u,%u|%u,%u,%u,%u|%u,%u,%u,%u|%u,%u,%u,%u\n",
            (unsigned long long)e->token, (unsigned)e->kind, (unsigned)e->pixel_format, w, h, pitch,
            (unsigned long long)e->size, e->ptr, surf_base, alloc,
            (surf_base && surf_base == e->ptr) ? 1 : 0, lock_rc >= 0 ? locked : -1,
            seed_before, seed_after, n,
            n ? sum[0] / n : 0ull, n ? sum[1] / n : 0ull, n ? sum[2] / n : 0ull, n ? sum[3] / n : 0ull,
            maxa, nz_a, nz_rgb,
            c[0], c[1], c[2], c[3],
            c00[0], c00[1], c00[2], c00[3], c10[0], c10[1], c10[2], c10[3],
            c01[0], c01[1], c01[2], c01[3], c11[0], c11[1], c11[2], c11[3]);
}

static void nm_m1_readback_attachment(struct NmM1ResEntry *e) {
    if (!e || !e->tex || !e->ptr) return;
    void *surf = (void *)(uintptr_t)e->iosurf_ref;
    uint32_t seed_before = 0u, seed_after = 0u;
    int lock_rc = -1, locked = 0;
    const void *surf_base = NULL;
    size_t surf_alloc = 0;
    if (surf) {
        nm_iosurf_load();
        if (g_nm_iosurf.ok) {
            if (g_nm_iosurf.seed) seed_before = g_nm_iosurf.seed(surf);
            lock_rc = g_nm_iosurf.lock(surf, NM_IOSURF_LOCK_WRITE, &seed_before);
            locked = (lock_rc == 0);
            if (g_nm_iosurf.base) surf_base = g_nm_iosurf.base(surf);
            if (g_nm_iosurf.alloc) surf_alloc = g_nm_iosurf.alloc(surf);
        }
    }
    nm_m1_readback_attachment_raw(e);
    /* gl1074: the shadow now mirrors the GPU result, so no upload is pending. */
    nm_m1_res_set_dirty_flag(e->token, 0, 0);
    if (locked) {
        if (g_nm_iosurf.unlock(surf, NM_IOSURF_LOCK_WRITE, &seed_after) != 0)
            seed_after = 0u;
    }
    if (e->iosurf_ref || e->width >= 512u)
        nm_m1_report_surface(e, surf_base, surf_alloc, seed_before, seed_after, lock_rc, locked);
}

static void nm_m1_destroy_samplers(struct rwa_sampler **arr, uint32_t count) {
    if (!g_nm_rwa.ok || !g_nm_rwa.sampler_destroy) return;
    for (uint32_t i = 0; i < count; i++)
        if (arr[i]) g_nm_rwa.sampler_destroy(arr[i]);
}

static int32_t nm_m1_make_samplers(struct NmV2DeviceInternal *di,
                                   const NmV2SamplerStateDesc *sd, uint32_t count,
                                   const char *stage, struct rwa_sampler **out,
                                   uint32_t *out_count, char *why, size_t why_size) {
    memset(out, 0, sizeof(struct rwa_sampler *) * 16u);
    *out_count = 0u;
    for (uint32_t si = 0; sd && si < count; si++) {
        const uint32_t slot = sd[si].index;
        if (slot >= 16u) {
            nm_mali_error(di, "%s sampler at slot %u is past 16", stage, slot);
            nm_m1_destroy_samplers(out, *out_count);
            return NM_V2_ERR_INVALID_ARG;
        }
        struct rwa_sampler_state ss;
        memset(&ss, 0, sizeof(ss));
        ss.address[0] = sd[si].address[0];
        ss.address[1] = sd[si].address[1];
        ss.address[2] = sd[si].address[2];
        ss.min_filter = sd[si].min_filter;
        ss.mag_filter = sd[si].mag_filter;
        ss.mip_filter = sd[si].mip_filter;
        ss.compare_function = sd[si].compare_function;
        ss.max_anisotropy = sd[si].max_anisotropy ? sd[si].max_anisotropy : 1u;
        ss.normalized_coordinates = sd[si].normalized_coordinates;
        ss.lod_min = sd[si].lod_min;
        ss.lod_max = sd[si].lod_max;
        struct rwa_sampler *sp = g_nm_rwa.sampler_create(di->rwa, &ss, why, why_size);
        if (!sp) {
            nm_mali_error(di, "rwa_sampler_create(%s slot %u): %s", stage, slot,
                          why[0] ? why : "failed");
            nm_m1_destroy_samplers(out, *out_count);
            return NM_V2_ERR_BACKEND;
        }
        out[slot] = sp;
        if (slot + 1u > *out_count) *out_count = slot + 1u;
    }
    return NM_V2_OK;
}

/* gl1053: fill any declared-but-unbound API sampler slot with a per-draw default
 * sampler (ClampToEdge, Nearest, no mip, no compare). Each default is a real
 * rwa_sampler owned by the encoder arrays above and destroyed with them. */
static void nm_m1_add_default_samplers(struct NmV2DeviceInternal *di,
                                       const uint32_t *slots, uint32_t nslots,
                                       struct rwa_sampler **out, uint32_t *out_count,
                                       char *why, size_t why_size) {
    if (!di || !di->rwa || !g_nm_rwa.ok || !g_nm_rwa.sampler_create) return;
    for (uint32_t i = 0; i < nslots && i < 16u; i++) {
        const uint32_t slot = slots[i];
        if (slot >= 16u || out[slot]) continue;
        struct rwa_sampler_state ss;
        memset(&ss, 0, sizeof(ss));
        ss.address[0] = 0u;  /* MTL ClampToEdge */
        ss.address[1] = 0u;
        ss.address[2] = 0u;
        ss.min_filter = 0u;  /* Nearest */
        ss.mag_filter = 0u;
        ss.mip_filter = 0u;  /* NotMipmapped */
        ss.compare_function = 0u;
        ss.max_anisotropy = 1u;
        ss.normalized_coordinates = 1u;
        ss.lod_min = 0.0f;
        ss.lod_max = 0.0f;
        struct rwa_sampler *sp = g_nm_rwa.sampler_create(di->rwa, &ss, why, why_size);
        if (!sp) continue;
        out[slot] = sp;
        if (slot + 1u > *out_count) *out_count = slot + 1u;
    }
}

static int32_t nm_m1_begin_render_pass_ex(NmV2CommandBatch *batch, const NmV2RenderPassDesc *desc,
                                          const NmV2RenderAttachmentDesc *resolves_8,
                                          uint32_t resolve_mask) {
    NmM1Batch *b = (NmM1Batch *)batch;
    if (!b || b->magic != NM_M1_BATCH_MAGIC || !desc) return NM_V2_ERR_INVALID_ARG;
    struct NmV2DeviceInternal *di = (struct NmV2DeviceInternal *)b->dev;
    g_nm_mali_last_error[0] = 0;
    if (di) di->last_error[0] = 0;
    b->rp = *desc;
    memset(b->resolve_colors, 0, sizeof(b->resolve_colors));
    b->resolve_mask = 0u;
    if (resolves_8 && resolve_mask) {
        b->resolve_mask = resolve_mask & 0xFFu;
        for (uint32_t i = 0; i < 8u; i++) {
            if (b->resolve_mask & (1u << i))
                b->resolve_colors[i] = resolves_8[i];
        }
    }
    b->rp_active = 1;
    b->rp_drawn = 0;
    b->has_pipe = 0;
    b->vb_count = 0;
    b->vb_attr_count = 0;
    b->sticky_ubo_count = 0;
    b->has_blend_color = 0;
    b->graphics_consts_seen = 0;
    b->bindless_slot_mask = 0;
    b->depth_test_enable = 0u;
    b->depth_write_enable = 0u;
    b->depth_compare_func = 7u; /* MTLCompareFunctionAlways */
    b->stencil_enable = 0u;
    b->stencil_front_word = 0u;
    b->stencil_back_word = 0u;
    b->stencil_front_read_mask = 0xFFu;
    b->stencil_back_read_mask = 0xFFu;
    b->stencil_front_write_mask = 0u;
    b->stencil_back_write_mask = 0u;
    b->stencil_front_ref = 0u;
    b->stencil_back_ref = 0u;
    for (uint32_t i = 0; i < desc->color_count && i < 8u; i++) {
        if (desc->colors[i].load_action == NM_LOAD_ACTION_LOAD) {
            struct NmM1ResEntry e;
            if (nm_m1_find_entry(desc->colors[i].token_id, &e) && e.tex)
                nm_m1_upload_attachment(&e);
        }
    }
    return NM_V2_OK;
}
static int32_t nm_m1_begin_render_pass(NmV2CommandBatch *batch, const NmV2RenderPassDesc *desc) {
    return nm_m1_begin_render_pass_ex(batch, desc, NULL, 0u);
}

static int32_t nm_m1_end_render_pass(NmV2CommandBatch *batch) {
    NmM1Batch *b = (NmM1Batch *)batch;
    if (!b || b->magic != NM_M1_BATCH_MAGIC) return NM_V2_ERR_INVALID_ARG;
    if (b->rp_active) {
        struct NmV2DeviceInternal *di = (struct NmV2DeviceInternal *)b->dev;
        /* A render pass with loadAction=Clear but no draw still clears its attachments on Metal.
         * commit_draw_bundle is what normally clears when the first draw creates the rwa render,
         * so do the equivalent here for an empty pass (colour formats with known byte order). */
        if (!b->rp_drawn) {
            for (uint32_t i = 0; i < b->rp.color_count && i < 8u; i++) {
                if (b->rp.colors[i].load_action != NM_LOAD_ACTION_CLEAR) continue;
                if (b->rp.colors[i].store_action == 0u) continue;
                struct NmM1ResEntry ce;
                if (!nm_m1_find_entry(b->rp.colors[i].token_id, &ce) || !ce.tex || !ce.ptr) continue;
                if (ce.sample_count > 1u) continue;
                const uint32_t bpp = nm_m1_fmt_bpp(ce.pixel_format);
                float cv[4];
                for (unsigned k = 0; k < 4u; k++)
                    memcpy(&cv[k], &b->rp.colors[i].clear_value[k], sizeof(float));
                for (unsigned k = 0; k < 4u; k++) {
                    if (cv[k] < 0.0f) cv[k] = 0.0f;
                    if (cv[k] > 1.0f) cv[k] = 1.0f;
                }
                const uint8_t r8 = (uint8_t)(cv[0] * 255.0f + 0.5f);
                const uint8_t g8 = (uint8_t)(cv[1] * 255.0f + 0.5f);
                const uint8_t b8 = (uint8_t)(cv[2] * 255.0f + 0.5f);
                const uint8_t a8 = (uint8_t)(cv[3] * 255.0f + 0.5f);
                uint8_t px[16];
                memset(px, 0, sizeof(px));
                if (ce.pixel_format == 70u || ce.pixel_format == 71u) {
                    px[0] = r8; px[1] = g8; px[2] = b8; px[3] = a8;
                } else if (ce.pixel_format == 80u || ce.pixel_format == 81u) {
                    px[0] = b8; px[1] = g8; px[2] = r8; px[3] = a8;
                }
                if (bpp == 4u) {
                    const uint32_t w = ce.width ? ce.width : 1u;
                    uint32_t h = ce.height ? ce.height : 1u;
                    const size_t row_bytes = (size_t)w * 4u;
                    size_t pitch = ce.stride ? (size_t)ce.stride : row_bytes;
                    if (pitch < row_bytes) pitch = row_bytes;
                    if (ce.size && row_bytes > 0u) {
                        const uint64_t max_h = ((uint64_t)ce.size >= (uint64_t)row_bytes)
                            ? 1ull + ((uint64_t)ce.size - (uint64_t)row_bytes) / (uint64_t)pitch : 0ull;
                        if (max_h < h) {
                            static unsigned small_clr_said;
                            if (small_clr_said++ < 24u)
                                fprintf(stderr, "nm-m1-clr: shadow too small tok=%llu fmt=%u %ux%u stride=%zu size=%llu -> h=%llu\n",
                                        (unsigned long long)ce.token, (unsigned)ce.pixel_format,
                                        (unsigned)w, (unsigned)h, pitch,
                                        (unsigned long long)ce.size, (unsigned long long)max_h);
                            h = (uint32_t)max_h;
                        }
                    }
                    for (uint32_t y = 0; y < h; y++) {
                        uint8_t *row = (uint8_t *)ce.ptr + (size_t)y * pitch;
                        for (uint32_t x = 0; x < w; x++) memcpy(row + (size_t)x * 4u, px, 4u);
                    }
                    nm_m1_upload_attachment(&ce);
                }
            }
        }
        for (uint32_t i = 0; i < b->rp.color_count && i < 8u; i++) {
            struct NmM1ResEntry ce;
            const int has_ce = nm_m1_find_entry(b->rp.colors[i].token_id, &ce) && ce.tex;
            const uint32_t store = b->rp.colors[i].store_action;
            if (b->resolve_mask & (1u << i)) {
                struct NmM1ResEntry re;
                if (!has_ce || !nm_m1_find_entry(b->resolve_colors[i].token_id, &re) || !re.tex) {
                    nm_mali_error(di, "resolve attachment %u is missing", i);
                    b->rp_active = 0; b->resolve_mask = 0;
                    return NM_V2_ERR_INVALID_ARG;
                }
                if (!g_nm_rwa.ok || !g_nm_rwa.texture_resolve) {
                    nm_mali_error(di, "rwa_texture_resolve is unavailable");
                    b->rp_active = 0; b->resolve_mask = 0;
                    return NM_V2_ERR_UNSUPPORTED;
                }
                char why[200] = {};
                if (g_nm_rwa.texture_resolve(re.tex, ce.tex, why, sizeof(why)) != 0) {
                    nm_mali_error(di, "rwa_texture_resolve(attachment %u): %s", i,
                                  why[0] ? why : "failed");
                    b->rp_active = 0; b->resolve_mask = 0;
                    return NM_V2_ERR_BACKEND;
                }
                nm_m1_readback_attachment(&re);
                continue;
            }
            if (store == 0u /* NM_STORE_ACTION_DONT_CARE */) continue;
            if (has_ce && ce.sample_count <= 1u)
                nm_m1_readback_attachment(&ce);
        }
    }
    b->rp_active = 0;
    b->rp_drawn = 0;
    b->has_pipe = 0;
    b->resolve_mask = 0u;
    memset(b->resolve_colors, 0, sizeof(b->resolve_colors));
    return NM_V2_OK;
}

int32_t nm_v2_batch_begin_render_pass(NmV2CommandBatch *batch, const NmV2RenderPassDesc *desc) {
    return nm_m1_begin_render_pass(batch, desc);
}
int32_t nm_v2_batch_begin_render_pass_ex(NmV2CommandBatch *batch, const NmV2RenderPassDesc *desc, const NmV2RenderAttachmentDesc *resolve_color0) {
    const uint32_t mask = (resolve_color0 && resolve_color0->token_id) ? 1u : 0u;
    return nm_m1_begin_render_pass_ex(batch, desc, resolve_color0, mask);
}
int32_t nm_v2_batch_set_color_store_action(NmV2CommandBatch *batch, uint32_t color_index, uint32_t store_action, const NmV2RenderAttachmentDesc *resolve_desc) {
    NmM1Batch *b = (NmM1Batch *)batch;
    if (!b || b->magic != NM_M1_BATCH_MAGIC || color_index >= 8u) return NM_V2_ERR_INVALID_ARG;
    b->rp.colors[color_index].store_action = store_action;
    if (resolve_desc && resolve_desc->token_id) {
        b->resolve_colors[color_index] = *resolve_desc;
        b->resolve_mask |= (1u << color_index);
    } else if (resolve_desc) {
        memset(&b->resolve_colors[color_index], 0, sizeof(b->resolve_colors[color_index]));
        b->resolve_mask &= ~(1u << color_index);
    }
    return NM_V2_OK;
}
int32_t nm_v2_batch_set_depth_store_action(NmV2CommandBatch *batch, uint32_t store_action) {
    NmM1Batch *b = (NmM1Batch *)batch;
    if (!b || b->magic != NM_M1_BATCH_MAGIC) return NM_V2_ERR_INVALID_ARG;
    b->rp.depth_stencil.store_action = store_action;
    return NM_V2_OK;
}
int32_t nm_v2_batch_set_stencil_store_action(NmV2CommandBatch *batch, uint32_t store_action) {
    NmM1Batch *b = (NmM1Batch *)batch;
    if (!b || b->magic != NM_M1_BATCH_MAGIC) return NM_V2_ERR_INVALID_ARG;
    (void)store_action;
    return NM_V2_OK;
}
int32_t nm_v2_batch_end_render_pass(NmV2CommandBatch *batch) { return nm_m1_end_render_pass(batch); }
static int32_t nm_m1_bind_render_pipeline(NmV2CommandBatch *batch, const NmV2RenderPipelineDesc *desc,
                                          const NmV2RenderPipelineMrtExt *mrt_ext) {
    NmM1Batch *b = (NmM1Batch *)batch;
    if (!b || b->magic != NM_M1_BATCH_MAGIC || !desc) return NM_V2_ERR_INVALID_ARG;
    b->pipe_vs_token = desc->vs_token_id;
    b->pipe_fs_token = desc->fs_token_id;
    if (mrt_ext) b->pipe_mrt = *mrt_ext;
    else memset(&b->pipe_mrt, 0, sizeof(b->pipe_mrt));
    b->has_pipe = 1;
    return NM_V2_OK;
}
int32_t nm_v2_batch_bind_render_pipeline(NmV2CommandBatch *batch, const NmV2RenderPipelineDesc *desc) {
    return nm_m1_bind_render_pipeline(batch, desc, NULL);
}
int32_t nm_v2_batch_set_viewport_scissor(NmV2CommandBatch *batch, float origin_x, float origin_y, float width, float height, float znear, float zfar, uint32_t scissor_x, uint32_t scissor_y, uint32_t scissor_w, uint32_t scissor_h, uint32_t viewport_index) {
    NmM1Batch *b = (NmM1Batch *)batch;
    if (!b || b->magic != NM_M1_BATCH_MAGIC) return NM_V2_ERR_INVALID_ARG;
    (void)viewport_index;
    if (!b->has_viewport) {
        b->has_viewport = 1;
        b->vp_x = origin_x; b->vp_y = origin_y; b->vp_w = width; b->vp_h = height;
        b->vp_zn = znear; b->vp_zf = zfar;
    }
    b->has_scissor = 1;
    b->sc_x = scissor_x; b->sc_y = scissor_y; b->sc_w = scissor_w; b->sc_h = scissor_h;
    return NM_V2_OK;
}
int32_t nm_v2_batch_set_viewports_scissors(NmV2CommandBatch *batch, const NmV2ViewportScissorEntry *entries, uint32_t count) {
    NmM1Batch *b = (NmM1Batch *)batch;
    if (!b || b->magic != NM_M1_BATCH_MAGIC) return NM_V2_ERR_INVALID_ARG;
    if (entries && count) {
        b->has_viewport = 1;
        b->vp_x = entries[0].origin_x; b->vp_y = entries[0].origin_y;
        b->vp_w = entries[0].width; b->vp_h = entries[0].height;
        b->vp_zn = entries[0].znear; b->vp_zf = entries[0].zfar;
        b->has_scissor = 1;
        b->sc_x = entries[0].scissor_x; b->sc_y = entries[0].scissor_y;
        b->sc_w = entries[0].scissor_w; b->sc_h = entries[0].scissor_h;
    }
    return NM_V2_OK;
}
int32_t nm_v2_batch_present_drawable(NmV2CommandBatch *batch, uint64_t target_id, uint32_t target_gen, uint16_t target_kind, uint16_t target_flags) {
    NmM1Batch *b = (NmM1Batch *)batch;
    if (!b || b->magic != NM_M1_BATCH_MAGIC) return NM_V2_ERR_INVALID_ARG;
    b->present_token = target_id;
    b->present_gen = target_gen;
    b->present_kind = target_kind;
    b->present_flags = target_flags;
    b->has_present = 1;
    /* gl1054: all external IOSurface write-back happens synchronously in end_render_pass; finish
     * the shared Mali device so the scan-out consumer observes the completed frame. */
    int rc = nm_m1_flush_gpu();
    /* gl1071: sample the presented target once per present so the log says what the
     * submitted frame actually contains (without per-draw readbacks). */
    if (rc == 0 && target_id && g_nm_rwa.ok && g_nm_rwa.texture_read) {
        static unsigned nm1071_pres_n;
        if (nm1071_pres_n < 24u) {
            nm1071_pres_n++;
            struct NmM1ResEntry pe;
            if (nm_m1_find_entry(target_id, &pe) && pe.tex && pe.width >= 64u && pe.height >= 64u &&
                nm_m1_fmt_bpp(pe.pixel_format) == 4u) {
                const uint32_t w = pe.width, h = pe.height;
                const size_t pitch = (size_t)w * 4u;
                uint8_t *tmp = (uint8_t *)malloc(pitch * (size_t)h);
                if (tmp) {
                    char rwhy[160] = {};
                    unsigned org[3] = {0u, 0u, 0u}, ext[3] = {w, h, 1u};
                    if (g_nm_rwa.texture_read(pe.tex, 0u, 0u, org, ext, tmp, pitch, rwhy, sizeof(rwhy)) == 0) {
                        unsigned long long sum[4] = {0, 0, 0, 0}, nn = 0, maxa = 0, nz = 0, nzrgb = 0;
                        for (uint32_t y = 0; y < h; y += 8u) {
                            const uint8_t *row = tmp + (size_t)y * pitch;
                            for (uint32_t x = 0; x < w; x += 8u) {
                                const uint8_t *q = row + (size_t)x * 4u;
                                sum[0] += q[0]; sum[1] += q[1]; sum[2] += q[2]; sum[3] += q[3];
                                if (q[3] > maxa) maxa = q[3];
                                if (q[0] | q[1] | q[2] | q[3]) nz++;
                                if (q[0] | q[1] | q[2]) nzrgb++;
                                nn++;
                            }
                        }
                        const uint8_t *c = tmp + (size_t)(h / 2u) * pitch + (size_t)(w / 2u) * 4u;
                        fprintf(stderr, "nm-g1071: present#%u tok=%llu %ux%u mean=%llu,%llu,%llu,%llu maxA=%llu nz=%llu nzRGB=%llu centre=%u,%u,%u,%u\n",
                                nm1071_pres_n, (unsigned long long)target_id, (unsigned)w, (unsigned)h,
                                nn ? sum[0] / nn : 0ull, nn ? sum[1] / nn : 0ull,
                                nn ? sum[2] / nn : 0ull, nn ? sum[3] / nn : 0ull,
                                maxa, nz, nzrgb, c[0], c[1], c[2], c[3]);
                    } else {
                        fprintf(stderr, "nm-g1071: present#%u tok=%llu read failed: %s\n",
                                nm1071_pres_n, (unsigned long long)target_id, rwhy[0] ? rwhy : "?");
                    }
                    free(tmp);
                }
            }
        }
    }
    return rc == 0 ? NM_V2_OK : NM_V2_ERR_BACKEND;
}
static int32_t nm_m1_set_vertex_buffers(NmV2CommandBatch *batch, const NmV2VertexBindingDesc *bindings, uint32_t binding_count) {
    NmM1Batch *b = (NmM1Batch *)batch;
    if (!b || b->magic != NM_M1_BATCH_MAGIC) return NM_V2_ERR_INVALID_ARG;
    b->vb_count = 0;
    if (bindings && binding_count) {
        if (binding_count > 16u) binding_count = 16u;
        memcpy(b->vbs, bindings, (size_t)binding_count * sizeof(bindings[0]));
        b->vb_count = binding_count;
    }
    return NM_V2_OK;
}
int32_t nm_v2_batch_set_vertex_buffers(NmV2CommandBatch *batch, const NmV2VertexBindingDesc *bindings, uint32_t binding_count, const NmV2VertexAttrDesc *attrs, uint32_t attr_count) {
    int32_t rc = nm_m1_set_vertex_buffers(batch, bindings, binding_count);
    NmM1Batch *b = (NmM1Batch *)batch;
    if (b && b->magic == NM_M1_BATCH_MAGIC) {
        b->vb_attr_count = 0;
        if (attrs && attr_count) {
            if (attr_count > 16u) attr_count = 16u;
            memcpy(b->vb_attrs, attrs, (size_t)attr_count * sizeof(attrs[0]));
            b->vb_attr_count = attr_count;
        }
    }
    return rc;
}
int32_t nm_v2_batch_set_vertex_buffers_ex(NmV2CommandBatch *batch, const NmV2VertexBindingDesc *bindings, const uint64_t *binding_sizes, uint32_t binding_count, const NmV2VertexAttrDesc *attrs, uint32_t attr_count) {
    (void)binding_sizes; return nm_v2_batch_set_vertex_buffers(batch, bindings, binding_count, attrs, attr_count);
}
int32_t nm_v2_batch_set_depth_stencil(NmV2CommandBatch *batch, uint32_t depth_test_enable, uint32_t depth_write_enable, uint32_t depth_compare_func, uint32_t stencil_enable, uint8_t stencil_read_mask, uint8_t stencil_write_mask, uint8_t stencil_ref) {
    NmM1Batch *b = (NmM1Batch *)batch;
    if (!b || b->magic != NM_M1_BATCH_MAGIC) return NM_V2_ERR_INVALID_ARG;
    b->depth_test_enable = depth_test_enable;
    b->depth_write_enable = depth_write_enable;
    b->depth_compare_func = depth_compare_func;
    b->stencil_enable = stencil_enable;
    b->stencil_front_read_mask = stencil_read_mask;
    b->stencil_back_read_mask = stencil_read_mask;
    b->stencil_front_write_mask = stencil_write_mask;
    b->stencil_back_write_mask = stencil_write_mask;
    b->stencil_front_ref = stencil_ref;
    b->stencil_back_ref = stencil_ref;
    return NM_V2_OK;
}
int32_t nm_v2_batch_set_depth_stencil_ex(NmV2CommandBatch *batch, uint32_t depth_test_enable, uint32_t depth_write_enable, uint32_t depth_compare_func, uint32_t stencil_enable, uint32_t stencil_front_word, uint32_t stencil_back_word, uint8_t front_read_mask, uint8_t back_read_mask, uint8_t front_write_mask, uint8_t back_write_mask, uint8_t front_ref, uint8_t back_ref) {
    NmM1Batch *b = (NmM1Batch *)batch;
    if (!b || b->magic != NM_M1_BATCH_MAGIC) return NM_V2_ERR_INVALID_ARG;
    b->depth_test_enable = depth_test_enable;
    b->depth_write_enable = depth_write_enable;
    b->depth_compare_func = depth_compare_func;
    b->stencil_enable = stencil_enable;
    b->stencil_front_word = stencil_front_word;
    b->stencil_back_word = stencil_back_word;
    b->stencil_front_read_mask = front_read_mask;
    b->stencil_back_read_mask = back_read_mask;
    b->stencil_front_write_mask = front_write_mask;
    b->stencil_back_write_mask = back_write_mask;
    b->stencil_front_ref = front_ref;
    b->stencil_back_ref = back_ref;
    return NM_V2_OK;
}
int32_t nm_v2_batch_set_blend_color(NmV2CommandBatch *batch, float r, float g, float b, float a) {
    NmM1Batch *bb = (NmM1Batch *)batch;
    if (!bb || bb->magic != NM_M1_BATCH_MAGIC) return NM_V2_ERR_INVALID_ARG;
    bb->blend_color[0] = r; bb->blend_color[1] = g; bb->blend_color[2] = b; bb->blend_color[3] = a;
    bb->has_blend_color = 1;
    return NM_V2_OK;
}
int32_t nm_v2_batch_set_graphics_constants(NmV2CommandBatch *batch, uint32_t stage, uint32_t dst_off_vec4s, const uint8_t *data, uint32_t byte_len) {
    (void)dst_off_vec4s; (void)data; (void)byte_len;
    NmM1Batch *b = (NmM1Batch *)batch;
    if (!b || b->magic != NM_M1_BATCH_MAGIC) return NM_V2_ERR_INVALID_ARG;
    /* rwa_draw has no constant RAM; record the stage so a missing upload is visible without spam. */
    b->graphics_consts_seen |= (stage < 16u) ? (1u << stage) : 0x80000000u;
    return NM_V2_OK;
}
int32_t nm_v2_batch_set_graphics_constants_indirect(NmV2CommandBatch *batch, uint32_t stage, uint32_t dst_off_vec4s, uint64_t buf_id, uint32_t buf_gen, uint16_t buf_kind, uint16_t buf_flags, uint64_t offset, uint32_t num_vec4s) {
    (void)dst_off_vec4s; (void)buf_id; (void)buf_gen; (void)buf_kind; (void)buf_flags; (void)offset; (void)num_vec4s;
    return nm_v2_batch_set_graphics_constants(batch, stage, 0u, NULL, 0u);
}
int32_t nm_v2_batch_set_graphics_bindless(NmV2CommandBatch *batch, uint32_t slot, uint64_t pool_id, uint32_t pool_gen, uint16_t pool_kind, uint16_t pool_flags) {
    (void)pool_id; (void)pool_gen; (void)pool_kind; (void)pool_flags;
    NmM1Batch *b = (NmM1Batch *)batch;
    if (!b || b->magic != NM_M1_BATCH_MAGIC) return NM_V2_ERR_INVALID_ARG;
    if (slot < 32u) b->bindless_slot_mask |= (1u << slot);
    return NM_V2_OK;
}
int32_t nm_v2_batch_set_graphics_bindless_ex(NmV2CommandBatch *batch, uint32_t slot, uint64_t pool_id, uint32_t pool_gen, uint16_t pool_kind, uint16_t pool_flags, const uint64_t *ref_ids, const uint32_t *ref_gens, const uint16_t *ref_kinds, const uint16_t *ref_flags, const uint8_t *ref_is_write, uint32_t ref_count) {
    (void)ref_ids; (void)ref_gens; (void)ref_kinds; (void)ref_flags; (void)ref_is_write; (void)ref_count;
    return nm_v2_batch_set_graphics_bindless(batch, slot, pool_id, pool_gen, pool_kind, pool_flags);
}
int32_t nm_v2_batch_set_graphics_bindless_at(NmV2CommandBatch *batch, uint32_t slot, uint64_t pool_id, uint32_t pool_gen, uint16_t pool_kind, uint16_t pool_flags, uint64_t pool_offset, uint64_t pool_slice_bytes, const uint64_t *ref_ids, const uint32_t *ref_gens, const uint16_t *ref_kinds, const uint16_t *ref_flags, const uint8_t *ref_is_write, uint32_t ref_count) {
    (void)pool_offset; (void)pool_slice_bytes;
    return nm_v2_batch_set_graphics_bindless_ex(batch, slot, pool_id, pool_gen, pool_kind, pool_flags, ref_ids, ref_gens, ref_kinds, ref_flags, ref_is_write, ref_count);
}
int32_t nm_v2_batch_set_shader_ubo(NmV2CommandBatch *batch, uint32_t stage, uint32_t ubo_idx, uint64_t buf_id, uint32_t buf_gen, uint16_t buf_kind, uint16_t buf_flags, uint64_t offset, uint64_t size_bytes) {
    NmM1Batch *b = (NmM1Batch *)batch;
    if (!b || b->magic != NM_M1_BATCH_MAGIC) return NM_V2_ERR_INVALID_ARG;
    NmV2ShaderUboBinding *dst = NULL;
    for (uint32_t i = 0; i < b->sticky_ubo_count; i++) {
        if (b->sticky_ubos[i].stage == stage && b->sticky_ubos[i].ubo_idx == ubo_idx) {
            dst = &b->sticky_ubos[i];
            break;
        }
    }
    if (!dst) {
        if (b->sticky_ubo_count >= 16u) return NM_V2_ERR_BACKEND;
        dst = &b->sticky_ubos[b->sticky_ubo_count++];
        memset(dst, 0, sizeof(*dst));
        dst->stage = stage;
        dst->ubo_idx = ubo_idx;
    }
    dst->buf_id = buf_id;
    dst->buf_gen = buf_gen;
    dst->buf_kind = buf_kind;
    dst->buf_flags = buf_flags;
    dst->offset = offset;
    dst->size_bytes = size_bytes;
    return NM_V2_OK;
}
int32_t nm_v2_batch_set_fs_prefetch(NmV2CommandBatch *batch, const NmV2FsPrefetchDesc *desc) { (void)batch; (void)desc; return NM_V2_OK; }
/* gl1026: self-contained SHA-256 for the pipeline cache key. The stub used to answer these
 * two calls with a bare `return 0` and leave out_digest zeroed, which collapsed every
 * pipeline to the key "gr:00000000000000000000000000000000": the first PSO cached won
 * every later newRenderPipelineStateWithDescriptor:/newComputePipelineStateWithDescriptor:.
 * A real 16-byte digest of every key input keeps each pipeline its own cache entry. */
typedef struct {
    uint32_t h[8];
    uint64_t bits;
    uint8_t buf[64];
    size_t used;
} nm_sha256_ctx;

static const uint32_t nm_sha256_k[64] = {
    0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u, 0x3956c25bu, 0x59f111f1u, 0x923f82a4u, 0xab1c5ed5u,
    0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u, 0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u,
    0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu, 0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau,
    0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u, 0xc6e00bf3u, 0xd5a79147u, 0x06ca6351u, 0x14292967u,
    0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u, 0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u,
    0xa2bfe8a1u, 0xa81a664bu, 0xc24b8b70u, 0xc76c51a3u, 0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u,
    0x19a4c116u, 0x1e376c08u, 0x2748774cu, 0x34b0bcb5u, 0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu, 0x682e6ff3u,
    0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u, 0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u
};
#define NM_SHA_ROR(x, n) (((x) >> (n)) | ((x) << (32 - (n))))
static void nm_sha256_block(nm_sha256_ctx *c, const uint8_t p[64]) {
    uint32_t w[64];
    for (int i = 0; i < 16; i++)
        w[i] = ((uint32_t)p[i * 4] << 24) | ((uint32_t)p[i * 4 + 1] << 16) |
               ((uint32_t)p[i * 4 + 2] << 8) | (uint32_t)p[i * 4 + 3];
    for (int i = 16; i < 64; i++) {
        uint32_t s0 = NM_SHA_ROR(w[i - 15], 7) ^ NM_SHA_ROR(w[i - 15], 18) ^ (w[i - 15] >> 3);
        uint32_t s1 = NM_SHA_ROR(w[i - 2], 17) ^ NM_SHA_ROR(w[i - 2], 19) ^ (w[i - 2] >> 10);
        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }
    uint32_t a = c->h[0], b = c->h[1], cc = c->h[2], d = c->h[3];
    uint32_t e = c->h[4], f = c->h[5], g = c->h[6], h = c->h[7];
    for (int i = 0; i < 64; i++) {
        uint32_t S1 = NM_SHA_ROR(e, 6) ^ NM_SHA_ROR(e, 11) ^ NM_SHA_ROR(e, 25);
        uint32_t ch = (e & f) ^ (~e & g);
        uint32_t t1 = h + S1 + ch + nm_sha256_k[i] + w[i];
        uint32_t S0 = NM_SHA_ROR(a, 2) ^ NM_SHA_ROR(a, 13) ^ NM_SHA_ROR(a, 22);
        uint32_t maj = (a & b) ^ (a & cc) ^ (b & cc);
        uint32_t t2 = S0 + maj;
        h = g; g = f; f = e; e = d + t1;
        d = cc; cc = b; b = a; a = t1 + t2;
    }
    c->h[0] += a; c->h[1] += b; c->h[2] += cc; c->h[3] += d;
    c->h[4] += e; c->h[5] += f; c->h[6] += g; c->h[7] += h;
}
static void nm_sha256_init(nm_sha256_ctx *c) {
    c->h[0] = 0x6a09e667u; c->h[1] = 0xbb67ae85u; c->h[2] = 0x3c6ef372u; c->h[3] = 0xa54ff53au;
    c->h[4] = 0x510e527fu; c->h[5] = 0x9b05688cu; c->h[6] = 0x1f83d9abu; c->h[7] = 0x5be0cd19u;
    c->bits = 0; c->used = 0;
}
static void nm_sha256_update(nm_sha256_ctx *c, const void *data, size_t n) {
    const uint8_t *p = (const uint8_t *)data;
    if (!p || !n) return;
    c->bits += (uint64_t)n * 8u;
    while (n) {
        size_t take = 64u - c->used;
        if (take > n) take = n;
        memcpy(c->buf + c->used, p, take);
        c->used += take; p += take; n -= take;
        if (c->used == 64u) { nm_sha256_block(c, c->buf); c->used = 0; }
    }
}
static void nm_sha256_final(nm_sha256_ctx *c, uint8_t out[32]) {
    uint64_t bits = c->bits;
    c->buf[c->used++] = 0x80u;
    if (c->used > 56u) {
        while (c->used < 64u) c->buf[c->used++] = 0;
        nm_sha256_block(c, c->buf); c->used = 0;
    }
    while (c->used < 56u) c->buf[c->used++] = 0;
    for (int i = 0; i < 8; i++) c->buf[56 + i] = (uint8_t)(bits >> (56 - i * 8));
    nm_sha256_block(c, c->buf);
    for (int i = 0; i < 8; i++) {
        out[i * 4] = (uint8_t)(c->h[i] >> 24);
        out[i * 4 + 1] = (uint8_t)(c->h[i] >> 16);
        out[i * 4 + 2] = (uint8_t)(c->h[i] >> 8);
        out[i * 4 + 3] = (uint8_t)(c->h[i]);
    }
}
static void nm_sha_add_u16(nm_sha256_ctx *c, uint16_t v) {
    uint8_t b[2] = { (uint8_t)(v & 0xffu), (uint8_t)(v >> 8) };
    nm_sha256_update(c, b, 2);
}
static void nm_sha_add_u32(nm_sha256_ctx *c, uint32_t v) {
    uint8_t b[4] = { (uint8_t)(v & 0xffu), (uint8_t)((v >> 8) & 0xffu),
                     (uint8_t)((v >> 16) & 0xffu), (uint8_t)((v >> 24) & 0xffu) };
    nm_sha256_update(c, b, 4);
}
static void nm_sha_add_u64(nm_sha256_ctx *c, uint64_t v) {
    uint8_t b[8];
    for (int i = 0; i < 8; i++) b[i] = (uint8_t)((v >> (i * 8)) & 0xffu);
    nm_sha256_update(c, b, 8);
}
static void nm_sha_add_hash(nm_sha256_ctx *c, const uint8_t *h) {
    static const uint8_t zero[32] = {0};
    nm_sha256_update(c, h ? h : zero, 32u);
}
int32_t nm_v2_pipeline_cache_key_digest_ex(const char *compiler_rev, uint32_t shader_abi, const uint8_t shader_hash[32], const uint8_t fc_hash[32], const uint16_t *attachment_formats, uint32_t attachment_format_count, uint32_t sample_count, const uint8_t *linked_hashes_32, uint32_t linked_hash_count, const uint8_t resource_layout_hash[32], const uint8_t specialization_hash[32], uint64_t driver_feature_bits, uint32_t missing_linked_function_count, uint8_t out_digest[16]) {
    if (!out_digest) return NM_V2_ERR_INVALID_ARG;
    nm_sha256_ctx c;
    nm_sha256_init(&c);
    const char *rev = compiler_rev ? compiler_rev : "";
    const uint32_t rev_len = (uint32_t)strlen(rev);
    nm_sha_add_u32(&c, rev_len);
    nm_sha256_update(&c, rev, rev_len);
    nm_sha_add_u32(&c, shader_abi);
    nm_sha_add_hash(&c, shader_hash);
    nm_sha_add_hash(&c, fc_hash);
    nm_sha_add_u32(&c, sample_count);
    nm_sha_add_u32(&c, attachment_format_count);
    for (uint32_t i = 0; i < attachment_format_count; i++)
        nm_sha_add_u16(&c, attachment_formats ? attachment_formats[i] : 0u);
    nm_sha_add_u32(&c, linked_hash_count);
    if (linked_hashes_32 && linked_hash_count)
        nm_sha256_update(&c, linked_hashes_32, (size_t)linked_hash_count * 32u);
    nm_sha_add_hash(&c, resource_layout_hash);
    nm_sha_add_hash(&c, specialization_hash);
    nm_sha_add_u64(&c, driver_feature_bits);
    nm_sha_add_u32(&c, missing_linked_function_count);
    uint8_t digest[32];
    nm_sha256_final(&c, digest);
    memcpy(out_digest, digest, 16u);
    return NM_V2_OK;
}
int32_t nm_v2_pipeline_cache_key_digest(const char *compiler_rev, uint32_t shader_abi, const uint8_t shader_hash[32], const uint8_t fc_hash[32], const uint16_t *attachment_formats, uint32_t attachment_format_count, uint32_t sample_count, const uint8_t resource_layout_hash[32], const uint8_t specialization_hash[32], uint64_t driver_feature_bits, uint32_t missing_linked_function_count, uint8_t out_digest[16]) {
    return nm_v2_pipeline_cache_key_digest_ex(compiler_rev, shader_abi, shader_hash, fc_hash,
                                              attachment_formats, attachment_format_count, sample_count,
                                              NULL, 0u, resource_layout_hash, specialization_hash,
                                              driver_feature_bits, missing_linked_function_count,
                                              out_digest);
}
int32_t nm_v2_batch_draw_primitives(NmV2CommandBatch *batch, uint32_t prim_type, uint32_t vertex_start, uint32_t vertex_count, uint32_t instance_count, uint32_t base_instance) { return 0; }
int32_t nm_v2_batch_draw_indexed_primitives(NmV2CommandBatch *batch, uint32_t prim_type, uint64_t idx_id, uint32_t idx_gen, uint16_t idx_kind, uint16_t idx_flags, uint64_t idx_offset, uint32_t index_type, uint32_t index_count, uint32_t instance_count, int32_t vertex_offset, uint32_t base_instance) { return 0; }
int32_t nm_v2_batch_draw_indexed_primitives_ex(NmV2CommandBatch *batch, uint32_t prim_type, uint64_t idx_id, uint32_t idx_gen, uint16_t idx_kind, uint16_t idx_flags, uint64_t idx_offset, uint32_t index_type, uint32_t index_count, uint32_t instance_count, int32_t vertex_offset, uint32_t base_instance, uint32_t prim_restart_flags, uint32_t prim_restart_index) { return 0; }
int32_t nm_v2_compute_linear_mip_layout(uint32_t width0, uint32_t height0, uint16_t pixel_format, uint32_t mip_levels, uint32_t array_layers, NmV2LinearMipLayout *out_layout) {
    return nm_m1_compute_linear_mip_layout(width0, height0, pixel_format, mip_levels,
                                           array_layers, out_layout);
}
int32_t nm_v2_compute_tiled63_mip_layout(uint32_t width0, uint32_t height0, uint16_t pixel_format, uint32_t mip_levels, uint32_t array_layers, NmV2LinearMipLayout *out_layout) {
    (void)width0; (void)height0; (void)pixel_format; (void)mip_levels; (void)array_layers;
    (void)out_layout;
    return NM_V2_ERR_UNSUPPORTED;
}
int32_t nm_v2_batch_use_resource(NmV2CommandBatch *batch, uint64_t res_id, uint32_t res_gen, uint16_t res_kind, uint16_t res_flags, uint32_t is_write) {
    (void)res_id; (void)res_gen; (void)res_kind; (void)res_flags; (void)is_write;
    NmM1Batch *b = (NmM1Batch *)batch;
    return (b && b->magic == NM_M1_BATCH_MAGIC) ? NM_V2_OK : NM_V2_ERR_INVALID_ARG;
}
int32_t nm_v2_batch_set_compute_concurrent(NmV2CommandBatch *batch, uint32_t concurrent) { (void)concurrent; NmM1Batch *b = (NmM1Batch *)batch; return (b && b->magic == NM_M1_BATCH_MAGIC) ? NM_V2_OK : NM_V2_ERR_INVALID_ARG; }
int32_t nm_v2_batch_dispatch_compute_indirect(NmV2CommandBatch *batch, uint64_t ind_id, uint32_t ind_gen, uint16_t ind_kind, uint16_t ind_flags, uint64_t ind_offset, uint32_t lx, uint32_t ly, uint32_t lz, uint32_t num_wg_constid, const uint64_t *bound_token_ids, const uint32_t *bound_token_gens, const uint16_t *bound_token_kinds, const uint64_t *bound_offsets, const uint32_t *bound_slots, uint32_t bound_count, const uint8_t *push_consts, uint32_t push_const_bytes) { return 0; }
int32_t nm_v2_batch_draw_primitives_indirect(NmV2CommandBatch *batch, uint32_t prim_type, uint64_t ind_id, uint32_t ind_gen, uint16_t ind_kind, uint16_t ind_flags, uint64_t ind_offset, uint32_t draw_count, uint32_t stride) { return 0; }
int32_t nm_v2_batch_draw_indexed_primitives_indirect(NmV2CommandBatch *batch, uint32_t prim_type, uint64_t idx_id, uint32_t idx_gen, uint16_t idx_kind, uint16_t idx_flags, uint64_t idx_offset, uint32_t index_type, uint64_t ind_id, uint32_t ind_gen, uint16_t ind_kind, uint16_t ind_flags, uint64_t ind_offset, uint32_t draw_count, uint32_t stride) { return 0; }
int32_t nm_v2_batch_draw_indexed_primitives_indirect_ex(NmV2CommandBatch *batch, uint32_t prim_type, uint64_t idx_id, uint32_t idx_gen, uint16_t idx_kind, uint16_t idx_flags, uint64_t idx_offset, uint32_t index_type, uint64_t ind_id, uint32_t ind_gen, uint16_t ind_kind, uint16_t ind_flags, uint64_t ind_offset, uint32_t draw_count, uint32_t stride, uint32_t prim_restart_flags, uint32_t prim_restart_index) { return 0; }
int32_t nm_v2_batch_blit_generate_mipmaps(NmV2CommandBatch *batch, uint64_t tex_id, uint32_t tex_gen, uint16_t tex_kind, uint16_t tex_flags, uint32_t mip_levels, uint32_t array_layers) {
    (void)tex_gen; (void)tex_kind; (void)tex_flags; (void)mip_levels; (void)array_layers;
    NmM1Batch *b = (NmM1Batch *)batch;
    struct NmV2DeviceInternal *di = b ? (struct NmV2DeviceInternal *)b->dev : NULL;
    if (!b || b->magic != NM_M1_BATCH_MAGIC) return NM_V2_ERR_INVALID_ARG;
    struct NmM1ResEntry e;
    if (!nm_m1_find_entry(tex_id, &e) || !e.tex || !e.ptr) {
        nm_mali_error(di, "generate_mipmaps: texture token %llu is not a Mali texture",
                      (unsigned long long)tex_id);
        return NM_V2_ERR_INVALID_ARG;
    }
    if (e.mip_levels <= 1u) return NM_V2_OK;
    const uint32_t w0 = e.width ? e.width : 1u;
    const uint32_t h0 = e.height ? e.height : 1u;
    NmV2LinearMipLayout lay;
    if (nm_m1_compute_linear_mip_layout(w0, h0, e.pixel_format, e.mip_levels, 1u,
                                        &lay) != NM_V2_OK)
        return NM_V2_ERR_UNSUPPORTED;
    const uint32_t bpp = nm_m1_fmt_bpp(e.pixel_format);
    if (bpp != 1u && bpp != 2u && bpp != 4u) {
        nm_mali_error(di, "generate_mipmaps: pixel format %u (%u bytes) is not a byte-unorm format",
                      e.pixel_format, bpp);
        return NM_V2_ERR_UNSUPPORTED;
    }
    uint8_t *base = (uint8_t *)e.ptr;
    for (uint32_t l = 1u; l < lay.mip_levels; l++) {
        const uint32_t sw = (l - 1u < 31u && (w0 >> (l - 1u))) ? (w0 >> (l - 1u)) : 1u;
        const uint32_t sh = (l - 1u < 31u && (h0 >> (l - 1u))) ? (h0 >> (l - 1u)) : 1u;
        const uint32_t dw = (l < 31u && (w0 >> l)) ? (w0 >> l) : 1u;
        const uint32_t dh = (l < 31u && (h0 >> l)) ? (h0 >> l) : 1u;
        const uint8_t *src = base + lay.level_offset[l - 1u];
        uint8_t *dst = base + lay.level_offset[l];
        const uint32_t spitch = lay.level_pitch[l - 1u];
        const uint32_t dpitch = lay.level_pitch[l];
        for (uint32_t y = 0; y < dh; y++) {
            for (uint32_t x = 0; x < dw; x++) {
                uint32_t acc[8] = {0};
                for (uint32_t dy = 0; dy < 2u; dy++) {
                    uint32_t sy = y * 2u + dy;
                    if (sy >= sh) sy = sh - 1u;
                    for (uint32_t dx = 0; dx < 2u; dx++) {
                        uint32_t sx = x * 2u + dx;
                        if (sx >= sw) sx = sw - 1u;
                        const uint8_t *ip = src + (size_t)sy * spitch + (size_t)sx * bpp;
                        for (uint32_t c = 0; c < bpp; c++) acc[c] += ip[c];
                    }
                }
                uint8_t *op = dst + (size_t)y * dpitch + (size_t)x * bpp;
                for (uint32_t c = 0; c < bpp; c++) op[c] = (uint8_t)((acc[c] + 2u) >> 2);
            }
        }
    }
    nm_m1_upload_attachment(&e);
    return NM_V2_OK;
}
int32_t nm_v2_batch_signal_event(NmV2CommandBatch *batch, uint64_t ev_id, uint32_t ev_gen, uint16_t ev_kind, uint16_t ev_flags, uint64_t ev_offset, uint64_t value) {
    (void)ev_gen; (void)ev_kind; (void)ev_flags; (void)ev_offset;
    NmM1Batch *b = (NmM1Batch *)batch;
    if (!b || b->magic != NM_M1_BATCH_MAGIC) return NM_V2_ERR_INVALID_ARG;
    pthread_mutex_lock(&g_nm_m1_event_lock);
    struct NmM1EventEntry *slot = NULL;
    for (unsigned i = 0; i < g_nm_m1_nevents; i++) {
        if (g_nm_m1_events[i].token == ev_id) {
            slot = &g_nm_m1_events[i];
            break;
        }
    }
    if (!slot && g_nm_m1_nevents < 64u)
        slot = &g_nm_m1_events[g_nm_m1_nevents++];
    if (slot) {
        slot->token = ev_id;
        slot->value = value;
    }
    pthread_mutex_unlock(&g_nm_m1_event_lock);
    return NM_V2_OK;
}
int32_t nm_v2_batch_write_timestamp(NmV2CommandBatch *batch, uint64_t dst_id, uint32_t dst_gen, uint16_t dst_kind, uint16_t dst_flags, uint64_t dst_offset) {
    (void)dst_gen; (void)dst_kind; (void)dst_flags;
    NmM1Batch *b = (NmM1Batch *)batch;
    if (!b || b->magic != NM_M1_BATCH_MAGIC) return NM_V2_ERR_INVALID_ARG;
    struct NmM1ResEntry e;
    if (nm_m1_find_entry(dst_id, &e) && e.ptr && dst_offset + 8u <= e.size) {
        const uint64_t ts = g_nm_m1_fence;
        memcpy((uint8_t *)e.ptr + dst_offset, &ts, 8u);
        return NM_V2_OK;
    }
    return NM_V2_OK;
}
int32_t nm_v2_batch_wait_event(NmV2CommandBatch *batch, uint64_t ev_id, uint32_t ev_gen, uint16_t ev_kind, uint16_t ev_flags, uint64_t ev_offset, uint64_t value, uint32_t gpu_poll) {
    (void)ev_id; (void)ev_gen; (void)ev_kind; (void)ev_flags; (void)ev_offset; (void)value; (void)gpu_poll;
    NmM1Batch *b = (NmM1Batch *)batch;
    if (!b || b->magic != NM_M1_BATCH_MAGIC) return NM_V2_ERR_INVALID_ARG;
    return nm_m1_flush_gpu() == 0 ? NM_V2_OK : NM_V2_ERR_BACKEND;
}
int32_t nm_v2_batch_fence_sync(NmV2CommandBatch *batch, uint32_t is_signal) {
    (void)is_signal;
    NmM1Batch *b = (NmM1Batch *)batch;
    if (!b || b->magic != NM_M1_BATCH_MAGIC) return NM_V2_ERR_INVALID_ARG;
    return nm_m1_flush_gpu() == 0 ? NM_V2_OK : NM_V2_ERR_BACKEND;
}
int32_t nm_v2_batch_fence_sync_scoped(NmV2CommandBatch *batch, uint32_t is_signal, uint32_t src_stages, uint32_t dst_stages, uint32_t res_hints) {
    (void)is_signal; (void)src_stages; (void)dst_stages; (void)res_hints;
    NmM1Batch *b = (NmM1Batch *)batch;
    if (!b || b->magic != NM_M1_BATCH_MAGIC) return NM_V2_ERR_INVALID_ARG;
    return nm_m1_flush_gpu() == 0 ? NM_V2_OK : NM_V2_ERR_BACKEND;
}
int32_t nm_v2_batch_begin_render_pass_mrt(NmV2CommandBatch *batch, const NmV2RenderPassDesc *desc, const NmV2RenderAttachmentDesc *resolves_8, uint32_t resolve_mask) {
    return nm_m1_begin_render_pass_ex(batch, desc, resolves_8, resolve_mask);
}
int32_t nm_v2_batch_bind_render_pipeline_mrt(NmV2CommandBatch *batch, const NmV2RenderPipelineDesc *desc, const NmV2RenderPipelineMrtExt *mrt_ext) {
    return nm_m1_bind_render_pipeline(batch, desc, mrt_ext);
}
int32_t nm_v2_batch_bind_render_pipeline_full(NmV2CommandBatch *batch, const NmV2RenderPipelineDesc *desc, const NmV2RenderPipelineMrtExt *mrt_ext, const NmV2RenderPipelineLinkageExt *linkage_ext) {
    (void)linkage_ext; return nm_m1_bind_render_pipeline(batch, desc, mrt_ext);
}
int32_t nm_v2_batch_begin_render_pass_mrt_ex(NmV2CommandBatch *batch, const NmV2RenderPassDesc *desc, const NmV2RenderAttachmentDesc *resolves_8, uint32_t resolve_mask, uint32_t render_array_length) {
    (void)render_array_length; return nm_m1_begin_render_pass_ex(batch, desc, resolves_8, resolve_mask);
}
int32_t nm_v2_batch_begin_render_pass_mrt_with_visibility(NmV2CommandBatch *batch, const NmV2RenderPassDesc *desc, const NmV2RenderAttachmentDesc *resolves_8, uint32_t resolve_mask, uint32_t render_array_length, const NmV2VisibilityPassDesc *visibility) {
    (void)render_array_length; (void)visibility;
    return nm_m1_begin_render_pass_ex(batch, desc, resolves_8, resolve_mask);
}
int32_t nm_v2_batch_begin_render_pass_mrt_full(NmV2CommandBatch *batch, const NmV2RenderPassDesc *desc, const NmV2RenderAttachmentDesc *resolves_8, uint32_t resolve_mask, const NmV2RenderAttachmentDesc *separate_stencil, uint32_t render_array_length, const NmV2VisibilityPassDesc *visibility) {
    (void)separate_stencil; (void)render_array_length; (void)visibility;
    return nm_m1_begin_render_pass_ex(batch, desc, resolves_8, resolve_mask);
}
int32_t nm_v2_batch_set_visibility_result(NmV2CommandBatch *batch, uint32_t mode, uint64_t offset) {
    (void)mode; (void)offset;
    NmM1Batch *b = (NmM1Batch *)batch;
    return (b && b->magic == NM_M1_BATCH_MAGIC) ? NM_V2_OK : NM_V2_ERR_INVALID_ARG;
}
int32_t nm_v2_batch_bind_render_pipeline_full_ext2(NmV2CommandBatch *batch, const NmV2RenderPipelineDesc *desc, const NmV2RenderPipelineMrtExt *mrt_ext, const NmV2RenderPipelineLinkageExt *linkage_ext, const NmV2RenderPipelineExt2 *ext2, uint64_t vs_pvt_id, uint32_t vs_pvt_gen, uint16_t vs_pvt_kind, uint16_t vs_pvt_flags, uint64_t fs_pvt_id, uint32_t fs_pvt_gen, uint16_t fs_pvt_kind, uint16_t fs_pvt_flags, uint32_t fill_mode) {
    (void)linkage_ext; (void)ext2; (void)vs_pvt_id; (void)vs_pvt_gen; (void)vs_pvt_kind; (void)vs_pvt_flags;
    (void)fs_pvt_id; (void)fs_pvt_gen; (void)fs_pvt_kind; (void)fs_pvt_flags; (void)fill_mode;
    return nm_m1_bind_render_pipeline(batch, desc, mrt_ext);
}
int32_t nm_v2_batch_bind_render_pipeline_full_ext2_sds(NmV2CommandBatch *batch, const NmV2RenderPipelineDesc *desc, const NmV2RenderPipelineMrtExt *mrt_ext, const NmV2RenderPipelineLinkageExt *linkage_ext, const NmV2RenderPipelineExt2 *ext2, uint64_t vs_pvt_id, uint32_t vs_pvt_gen, uint16_t vs_pvt_kind, uint16_t vs_pvt_flags, uint64_t fs_pvt_id, uint32_t fs_pvt_gen, uint16_t fs_pvt_kind, uint16_t fs_pvt_flags, uint32_t fill_mode, uint64_t sds_va, uint32_t sds_dwords, uint64_t sds_bo_id, uint32_t sds_bo_gen, uint16_t sds_bo_kind, uint16_t sds_bo_flags) {
    (void)linkage_ext; (void)ext2; (void)vs_pvt_id; (void)vs_pvt_gen; (void)vs_pvt_kind; (void)vs_pvt_flags;
    (void)fs_pvt_id; (void)fs_pvt_gen; (void)fs_pvt_kind; (void)fs_pvt_flags; (void)fill_mode;
    (void)sds_va; (void)sds_dwords; (void)sds_bo_id; (void)sds_bo_gen; (void)sds_bo_kind; (void)sds_bo_flags;
    return nm_m1_bind_render_pipeline(batch, desc, mrt_ext);
}
int32_t nm_v2_resource_reset_ubwc_flags(NmV2Device *dev, uint64_t token_id, uint32_t token_gen, uint16_t token_kind, uint16_t token_flags, uint32_t width, uint32_t height, uint16_t pixel_format, uint32_t sample_count, uint32_t stride_bytes) { return 0; }
struct NmV2CachedRenderPipeline {
    NmV2RenderPipelineDesc desc;
    NmV2RenderPipelineMrtExt mrt;
    int has_mrt;
    uint32_t fill_mode;
    uint32_t cull_mode;
    uint32_t front_facing_cw;
};
NmV2CachedRenderPipeline *nm_v2_cached_render_pipeline_create(const NmV2DrawBundle *template_bnd) {
    if (!template_bnd || !template_bnd->pipe_desc) return NULL;
    NmV2CachedRenderPipeline *p = (NmV2CachedRenderPipeline *)calloc(1, sizeof(*p));
    if (!p) return NULL;
    p->desc = *template_bnd->pipe_desc;
    if (template_bnd->mrt_ext) {
        p->mrt = *template_bnd->mrt_ext;
        p->has_mrt = 1;
    }
    p->fill_mode = template_bnd->fill_mode;
    p->cull_mode = template_bnd->pipe_desc->cull_mode;
    p->front_facing_cw = template_bnd->pipe_desc->front_facing_cw;
    return p;
}
void nm_v2_cached_render_pipeline_destroy(NmV2CachedRenderPipeline *pso) { free(pso); }
int32_t nm_v2_batch_patch_shader_ubos(NmV2CommandBatch *batch, const NmV2ShaderUboPatch *patches, uint32_t patch_count) {
    NmM1Batch *b = (NmM1Batch *)batch;
    if (!b || b->magic != NM_M1_BATCH_MAGIC || (!patches && patch_count)) return NM_V2_ERR_INVALID_ARG;
    for (uint32_t i = 0; i < patch_count && i < 16u; i++) {
        uint32_t slot = b->patch_count;
        for (uint32_t j = 0; j < b->patch_count; j++) {
            if (b->patches[j].patch_id == patches[i].patch_id) { slot = j; break; }
        }
        if (slot >= 16u) break;
        b->patches[slot] = patches[i];
        if (slot == b->patch_count) b->patch_count++;
    }
    return NM_V2_OK;
}
int32_t nm_v2_resource_try_retire_for_reuse(NmV2Device *dev, uint64_t token_id, uint32_t token_gen, uint16_t token_kind, uint16_t token_flags, uint32_t *out_reusable) {
    (void)dev; (void)token_id; (void)token_gen; (void)token_kind; (void)token_flags;
    if (out_reusable) *out_reusable = 0u;
    return NM_V2_OK;
}
int32_t nm_v2_resource_redescribe_for_reuse(NmV2Device *dev, uint64_t token_id, uint32_t token_gen, uint16_t token_kind, uint16_t token_flags, uint64_t min_size_bytes, uint16_t layout, uint16_t pixel_format, uint32_t width, uint32_t height, uint32_t stride_bytes, uint32_t sample_count) {
    (void)dev; (void)token_id; (void)token_gen; (void)token_kind; (void)token_flags;
    (void)min_size_bytes; (void)layout; (void)pixel_format; (void)width; (void)height; (void)stride_bytes; (void)sample_count;
    return NM_V2_ERR_UNSUPPORTED;
}
int32_t nm_v2_resources_try_retire_for_reuse_batch(NmV2Device *dev, const uint64_t *token_ids, const uint32_t *token_gens, const uint16_t *token_kinds, const uint16_t *token_flags, uint32_t count, uint32_t *out_reusable) {
    (void)dev; (void)token_ids; (void)token_gens; (void)token_kinds; (void)token_flags;
    if (out_reusable && count) memset(out_reusable, 0, (size_t)count * sizeof(uint32_t));
    return NM_V2_OK;
}
int32_t nm_v2_compile_pso_draw_state(NmV2Device *dev, const NmV2RenderPipelineDesc *desc, const NmV2RenderPipelineMrtExt *mrt_ext, const NmV2RenderPipelineLinkageExt *linkage_ext, const NmV2RenderPipelineExt2 *ext2, uint32_t *out_dwords, uint32_t max_dwords, uint32_t *out_written_dwords) {
    (void)dev; (void)desc; (void)mrt_ext; (void)linkage_ext; (void)ext2; (void)out_dwords; (void)max_dwords;
    if (out_written_dwords) *out_written_dwords = 0u;
    return NM_V2_ERR_UNSUPPORTED;
}
int32_t nm_v2_compile_pso_draw_state_binning(NmV2Device *dev, const NmV2RenderPipelineDesc *desc, const NmV2RenderPipelineMrtExt *mrt_ext, const NmV2RenderPipelineLinkageExt *linkage_ext, const NmV2RenderPipelineExt2 *ext2, uint32_t *out_dwords, uint32_t max_dwords, uint32_t *out_written_dwords) {
    (void)dev; (void)desc; (void)mrt_ext; (void)linkage_ext; (void)ext2; (void)out_dwords; (void)max_dwords;
    if (out_written_dwords) *out_written_dwords = 0u;
    return NM_V2_ERR_UNSUPPORTED;
}
int32_t nm_v2_batch_commit_compute_bundle(NmV2CommandBatch *batch, const NmV2ComputeBundle *bundle) {
    NmM1Batch *b = (NmM1Batch *)batch;
    if (!b || b->magic != NM_M1_BATCH_MAGIC || !bundle) return NM_V2_ERR_INVALID_ARG;
    struct NmV2DeviceInternal *di = (struct NmV2DeviceInternal *)b->dev;
    g_nm_mali_last_error[0] = 0;
    if (di) di->last_error[0] = 0;
    if (!di || !di->rwa || !g_nm_rwa.ok) {
        nm_mali_error(di, "Mali device unavailable");
        return NM_V2_ERR_BACKEND;
    }
    uint64_t shader_tok = b->shader_token;
    if (!shader_tok && bundle->ubo_id && (bundle->flags & NM_V2_COMPUTE_BUNDLE_CONSTS_UBO))
        shader_tok = bundle->ubo_id;
    uint64_t shader_size = 0;
    void *shader_ptr = nm_m1_find_res_info(shader_tok, &shader_size, NULL);
    const unsigned char *bc = NULL;
    size_t bc_len = 0;
    const char *entry = NULL;
    if (!shader_ptr || !nm_air_m2b_lookup_binary(shader_ptr, (size_t)shader_size, &bc, &bc_len, &entry)) {
        nm_mali_error(di, "no AIR bitcode registered for shader token=%llu ptr=%p size=%llu",
                      (unsigned long long)shader_tok, shader_ptr, (unsigned long long)shader_size);
        return NM_V2_ERR_UNSUPPORTED;
    }
    struct nm_rwa_compute_info cinfo;
    memset(&cinfo, 0, sizeof(cinfo));
    char why[256] = {};
    struct rwa_compute *comp = g_nm_rwa.compute_create(di->rwa, bc, bc_len, entry && entry[0] ? entry : NULL,
                                                       &cinfo, why, sizeof(why));
    if (!comp) {
        nm_mali_error(di, "rwa_compute_create: %s", why[0] ? why : "failed");
        return NM_V2_ERR_BACKEND;
    }
    uint32_t max_slot = cinfo.buffers;
    if (max_slot > NM_M1_MAX_OPS) max_slot = NM_M1_MAX_OPS;
    if (bundle->bound_count && bundle->bound_slots) {
        for (uint32_t i = 0; i < bundle->bound_count; i++) {
            uint32_t s = bundle->bound_slots[i] + 1u;
            if (s > max_slot) max_slot = s;
        }
    }
    if (max_slot == 0) max_slot = 1;
    struct rwa_buffer **bufs = (struct rwa_buffer **)calloc(max_slot, sizeof(*bufs));
    struct nm_rwa_buffer_bind *table = (struct nm_rwa_buffer_bind *)calloc(max_slot, sizeof(*table));
    if (!bufs || !table) {
        free(bufs); free(table);
        g_nm_rwa.compute_destroy(comp);
        nm_mali_error(di, "out of memory binding compute buffers");
        return NM_V2_ERR_BACKEND;
    }
    for (uint32_t i = 0; i < bundle->bound_count && bundle->bound_ids; i++) {
        uint32_t slot = bundle->bound_slots ? bundle->bound_slots[i] : i;
        if (slot >= max_slot) continue;
        uint64_t rsize = 0;
        struct rwa_buffer *rb = NULL;
        void *ptr = nm_m1_find_res_info(bundle->bound_ids[i], &rsize, &rb);
        (void)ptr;
        if (!rb) continue;
        bufs[slot] = rb;
        table[slot].buffer = rb;
        table[slot].offset = bundle->bound_offsets ? (size_t)bundle->bound_offsets[i] : 0;
    }
    /* First dispatch / bindless path: the frontend packs direct buffer refs into
     * bundle.bl_ref_ids instead of bound_ids (dispBoundCount becomes 0 while
     * needCsBindless).  Buffer refs are pushed in active-slot order, so assign
     * the referenced rwa_buffers to slots 0.. in order; textures/samplers have
     * no rwa_buffer and are skipped. */
    if (bundle->bound_count == 0 && (bundle->flags & NM_V2_COMPUTE_BUNDLE_BINDLESS) &&
        bundle->bl_ref_ids && bundle->bl_ref_count) {
        uint32_t next = 0;
        for (uint32_t i = 0; i < bundle->bl_ref_count && next < max_slot; i++) {
            uint64_t rsize = 0;
            struct rwa_buffer *rb = NULL;
            (void)nm_m1_find_res_info(bundle->bl_ref_ids[i], &rsize, &rb);
            if (!rb) continue;
            bufs[next] = rb;
            table[next].buffer = rb;
            table[next].offset = 0;
            next++;
        }
    }
    struct nm_rwa_bindings bindings;
    memset(&bindings, 0, sizeof(bindings));
    bindings.buffers = bufs;
    bindings.buffer_count = max_slot;
    unsigned groups[3] = { bundle->gx ? bundle->gx : 1u, bundle->gy ? bundle->gy : 1u, bundle->gz ? bundle->gz : 1u };
    unsigned gsize[3] = { bundle->lx, bundle->ly, bundle->lz };
    if (!gsize[0] || !gsize[1] || !gsize[2]) {
        gsize[0] = 1; gsize[1] = 1; gsize[2] = 1;
    }
    struct rwa_buffer *bound0 = (max_slot && bufs) ? bufs[0] : NULL;
    int rc = g_nm_rwa.dispatch_buffers(comp, &bindings, table, max_slot, groups, gsize, why, sizeof(why));
    if (rc == 0) rc = g_nm_rwa.finish(di->rwa, why, sizeof(why));
    g_nm_rwa.compute_destroy(comp);
    free(bufs);
    free(table);
    if (rc != 0) {
        nm_mali_error(di, "Mali compute dispatch (groups=%u,%u,%u local=%u,%u,%u bind0=%p): %s",
                      groups[0], groups[1], groups[2], gsize[0], gsize[1], gsize[2],
                      (void *)bound0, why[0] ? why : "failed");
        return NM_V2_ERR_BACKEND;
    }
    b->shader_token = 0;
    (void)++g_nm_m1_fence;
    return NM_V2_OK;
}
int32_t nm_v2_batch_draw_indexed_multi(NmV2CommandBatch *batch, const NmV2DrawIndexedItem *items, uint32_t count) { return 0; }
int32_t nm_v2_batch_draw_indexed_multi_ubo(NmV2CommandBatch *batch, const NmV2DrawIndexedItem *items, uint32_t count, const NmV2ShaderUboBinding *vertex_buffer, const uint64_t *offsets) { return 0; }
/* gl1056 debug: compact content stats for a texture's CPU shadow (texture summary) */
static void nm_dbg_tex_text(uint64_t tok, char *out, size_t n) {
    if (!out || !n) return;
    if (!tok) { snprintf(out, n, "tok0"); return; }
    struct NmM1ResEntry e;
    if (!nm_m1_find_entry(tok, &e)) { snprintf(out, n, "tok%llu(miss)", (unsigned long long)tok); return; }
    if (!e.tex || !e.ptr || e.width == 0u || e.height == 0u) {
        snprintf(out, n, "tok%llu(k%u f%u %ux%u b%llu)", (unsigned long long)tok, (unsigned)e.kind,
                 (unsigned)e.pixel_format, (unsigned)e.width, (unsigned)e.height,
                 (unsigned long long)e.size);
        return;
    }
    const uint32_t bpp = nm_m1_fmt_bpp(e.pixel_format);
    if (bpp == 1u || bpp == 2u) {
        /* gl1058: 1/2-byte textures (R8 LUTs, RG8 masks) in the shadow: mean/max/nonzero + first bytes. */
        const size_t tight = (size_t)e.width * (size_t)bpp;
        size_t pitch = e.stride ? (size_t)e.stride : tight;
        if (pitch < tight) pitch = tight;
        uint32_t safe_h = e.height;
        if (e.size && tight && (uint64_t)pitch * (uint64_t)(e.height - 1u) + (uint64_t)tight > e.size) {
            if ((uint64_t)tight > e.size) { snprintf(out, n, "tok%llu(small)", (unsigned long long)tok); return; }
            safe_h = (uint32_t)(((uint64_t)e.size - (uint64_t)tight) / (uint64_t)pitch + 1u);
            if (safe_h == 0u) safe_h = 1u;
        }
        unsigned long long sum = 0, mx = 0, nz = 0, nn = 0;
        for (uint32_t y = 0; y < safe_h; y++) {
            const uint8_t *row = (const uint8_t *)e.ptr + (size_t)y * pitch;
            for (uint32_t x = 0; x < e.width; x++) {
                unsigned v = (bpp == 1u) ? row[x]
                                         : ((unsigned)row[x * 2u] | ((unsigned)row[x * 2u + 1u] << 8));
                sum += v; if (v > mx) mx = v; if (v) nz++; nn++;
            }
        }
        const uint8_t *p8 = (const uint8_t *)e.ptr;
        const size_t avail = (size_t)e.size;
        snprintf(out, n, "tok%llu %ux%u f%u bpp%u mean=%llu max=%llu nz=%llu/%llu b=%02x,%02x,%02x,%02x",
                 (unsigned long long)tok, (unsigned)e.width, (unsigned)e.height,
                 (unsigned)e.pixel_format, (unsigned)bpp,
                 nn ? sum / nn : 0ull, mx, nz, nn,
                 avail > 0u ? p8[0] : 0u, avail > 1u ? p8[1] : 0u,
                 avail > 2u ? p8[2] : 0u, avail > 3u ? p8[3] : 0u);
        return;
    }
    if (bpp != 4u) {
        snprintf(out, n, "tok%llu %ux%u f%u bpp%u", (unsigned long long)tok, (unsigned)e.width,
                 (unsigned)e.height, (unsigned)e.pixel_format, (unsigned)bpp);
        return;
    }
    const uint32_t w = e.width, h = e.height;
    const size_t tight = (size_t)w * 4u;
    size_t pitch = e.stride ? (size_t)e.stride : tight;
    if (pitch < tight) pitch = tight;
    uint32_t safe_h = h;
    if (e.size && (uint64_t)pitch * (uint64_t)(h - 1u) + (uint64_t)tight > e.size) {
        if ((uint64_t)tight > e.size) { snprintf(out, n, "tok%llu(small)", (unsigned long long)tok); return; }
        safe_h = (uint32_t)(((uint64_t)e.size - (uint64_t)tight) / (uint64_t)pitch + 1u);
        if (safe_h == 0u) safe_h = 1u;
    }
    const unsigned step = (w * safe_h > 20000u) ? (unsigned)(w * safe_h / 20000u + 1u) : 1u;
    unsigned long long s[4] = {0, 0, 0, 0}, nn = 0, ma = 0, nz = 0;
    for (uint32_t y = 0; y < safe_h; y += step) {
        const uint8_t *row = (const uint8_t *)e.ptr + (size_t)y * pitch;
        for (uint32_t x = 0; x < w; x += step) {
            const uint8_t *q = row + (size_t)x * 4u;
            s[0] += q[0]; s[1] += q[1]; s[2] += q[2]; s[3] += q[3]; nn++;
            if (q[3] > ma) ma = q[3];
            if (q[0] | q[1] | q[2] | q[3]) nz++;
        }
    }
    snprintf(out, n, "tok%llu %ux%u f%u m=%llu,%llu,%llu,%llu maxA=%llu nz=%llu/%llu%s",
             (unsigned long long)tok, (unsigned)w, (unsigned)h, (unsigned)e.pixel_format,
             nn ? s[0] / nn : 0ull, nn ? s[1] / nn : 0ull, nn ? s[2] / nn : 0ull, nn ? s[3] / nn : 0ull,
             ma, nz, nn, nz ? "" : " ALLZERO");
}

/* gl1056 debug: token + first floats of a bound buffer slot (Z for zero placeholder) */
static void nm_dbg_buf_text(uint64_t tok, size_t off, int is_zero, char *out, size_t n) {
    if (!out || !n) return;
    if (is_zero || !tok) { snprintf(out, n, "Z"); return; }
    struct NmM1ResEntry e;
    if (!nm_m1_find_entry(tok, &e)) { snprintf(out, n, "tok%llu?", (unsigned long long)tok); return; }
    if (!e.ptr || off > e.size) {
        snprintf(out, n, "tok%llu(oob)", (unsigned long long)tok);
        return;
    }
    const uint8_t *p = (const uint8_t *)e.ptr + off;
    const size_t avail = (size_t)(e.size - off);
    if (avail >= 16u) {
        float f[4];
        memcpy(f, p, 16u);
        snprintf(out, n, "tok%llu[%g,%g,%g,%g]", (unsigned long long)tok, f[0], f[1], f[2], f[3]);
    } else {
        snprintf(out, n, "tok%llu(sz%llu)", (unsigned long long)tok, (unsigned long long)e.size);
    }
}

/* gl1059 diagnostic: the first 48 dwords (192 bytes) of a bound UBO block from its base
 * offset, covering fixed_frag_lph_cph's NIR loads through +0xa0 as well as +0x40..+0x78. */
static void nm_dbg_buf_dwords(uint64_t tok, size_t off, char *out, size_t n) {
    if (!out || !n) { return; }
    out[0] = 0;
    struct NmM1ResEntry e;
    if (!tok || !nm_m1_find_entry(tok, &e) || !e.ptr || off >= e.size) {
        snprintf(out, n, "-");
        return;
    }
    const size_t avail = (size_t)(e.size - off);
    size_t ndw = avail / 4u;
    if (ndw > 48u) ndw = 48u;
    size_t pos = 0;
    for (size_t i = 0; i < ndw && pos + 12u < n; i++) {
        uint32_t v;
        memcpy(&v, (const uint8_t *)e.ptr + off + i * 4u, 4u);
        pos += (size_t)snprintf(out + pos, n - pos, "%s%08x", i ? " " : "", v);
    }
    if (pos == 0) snprintf(out, n, "-");
}

/* gl1060 diagnostic: list non-zero dword runs in the first 2 MiB of a token's CPU map,
 * to see where (if anywhere) a bound UBO's data actually landed. */
static void nm1060_scan_nonzero(uint64_t tok, char *out, size_t n) {
    if (!out || !n) return;
    out[0] = 0;
    struct NmM1ResEntry e;
    if (!tok || !nm_m1_find_entry(tok, &e) || !e.ptr) { snprintf(out, n, "-"); return; }
    const size_t lim = e.size < (size_t)(2u << 20) ? (size_t)e.size : (size_t)(2u << 20);
    const uint32_t *d = (const uint32_t *)e.ptr;
    const size_t ndw = lim / 4u;
    size_t pos = 0;
    unsigned runs = 0;
    for (size_t i = 0; i < ndw; ) {
        if (d[i] == 0) { i++; continue; }
        size_t j = i;
        while (j < ndw && d[j] != 0 && (j - i) < 64u) j++;
        if (runs < 16u) {
            char seg[112];
            snprintf(seg, sizeof(seg), "%soff=0x%zx n=%zu v=%08x,%08x,%08x,%08x",
                     runs ? " | " : "", i * 4u, j - i, d[i],
                     (i + 1u < j) ? d[i + 1u] : 0u, (i + 2u < j) ? d[i + 2u] : 0u,
                     (i + 3u < j) ? d[i + 3u] : 0u);
            const size_t sl = strlen(seg);
            if (pos + sl + 40u < n) { memcpy(out + pos, seg, sl); pos += sl; out[pos] = 0; }
        }
        runs++;
        i = j;
    }
    if (runs == 0) snprintf(out, n, "allzero(%zu)", lim);
    else if (pos + 32u < n) snprintf(out + pos, n - pos, " | runs=%u", runs);
}

/* gl1070: compiled render pipeline cache.
 *
 * air_metal's runtime fold is now scratch-only (function constants), so vs/fs folded
 * NIR depends only on the shader tokens, FC values and render shape -- never on the
 * per-draw UBO bytes. That lets the same rwa_render (compiled Panfrost VS/FS CSOs and
 * all derived state) serve every draw of that pipeline state; before this cache the
 * stub called rwa_render_create_fc + render_destroy on every single draw, re-running
 * air_to_nir on the 36,958-instruction fixed_frag uber-shader and recompiling it. */
#define NM_G1070_PSO_MAX 64
struct NmG1070PsoEntry {
    int used;
    uint64_t vs_tok, fs_tok;
    uint32_t nvfcs, nffcs;
    struct rwa_function_constant vfcs[64], ffcs[64];
    struct rwa_render_shape shape;
    struct rwa_render *render;
    unsigned long long stamp;
};
static struct NmG1070PsoEntry g_nm1070_pso[NM_G1070_PSO_MAX];
static pthread_mutex_t g_nm1070_pso_lock = PTHREAD_MUTEX_INITIALIZER;
static unsigned long long g_nm1070_pso_clock;
static unsigned g_nm1070_pso_hits, g_nm1070_pso_misses, g_nm1070_pso_evicted;

static int nm_g1070_pso_key_eq(const struct NmG1070PsoEntry *e, uint64_t vs_tok, uint64_t fs_tok,
                               const struct rwa_function_constant *vfcs, uint32_t nvfcs,
                               const struct rwa_function_constant *ffcs, uint32_t nffcs,
                               const struct rwa_render_shape *shape) {
    if (!e->used) return 0;
    if (e->vs_tok != vs_tok || e->fs_tok != fs_tok || e->nvfcs != nvfcs || e->nffcs != nffcs) return 0;
    if (nvfcs && memcmp(e->vfcs, vfcs, (size_t)nvfcs * sizeof(*vfcs)) != 0) return 0;
    if (nffcs && memcmp(e->ffcs, ffcs, (size_t)nffcs * sizeof(*ffcs)) != 0) return 0;
    return memcmp(&e->shape, shape, sizeof(*shape)) == 0;
}

static struct rwa_render *nm_g1070_pso_get_or_create(
        struct rwa_device *rwa, uint64_t vs_tok, uint64_t fs_tok,
        const void *vs_bc, size_t vs_len, const char *vs_entry,
        const void *fs_bc, size_t fs_len, const char *fs_entry,
        const struct rwa_render_shape *shape,
        const struct rwa_function_constant *vfcs, uint32_t nvfcs,
        const struct rwa_function_constant *ffcs, uint32_t nffcs,
        char *why, size_t why_size) {
    struct rwa_render *victim = NULL;
    pthread_mutex_lock(&g_nm1070_pso_lock);
    for (unsigned i = 0; i < NM_G1070_PSO_MAX; i++) {
        struct NmG1070PsoEntry *e = &g_nm1070_pso[i];
        if (nm_g1070_pso_key_eq(e, vs_tok, fs_tok, vfcs, nvfcs, ffcs, nffcs, shape)) {
            e->stamp = ++g_nm1070_pso_clock;
            g_nm1070_pso_hits++;
            struct rwa_render *r = e->render;
            pthread_mutex_unlock(&g_nm1070_pso_lock);
            return r;
        }
    }
    unsigned slot = 0;
    unsigned long long oldest = ~0ull;
    for (unsigned i = 0; i < NM_G1070_PSO_MAX; i++) {
        struct NmG1070PsoEntry *e = &g_nm1070_pso[i];
        if (!e->used) { slot = i; oldest = 0; break; }
        if (e->stamp < oldest) { oldest = e->stamp; slot = i; }
    }
    {
        struct NmG1070PsoEntry *e = &g_nm1070_pso[slot];
        if (e->used) {
            victim = e->render;
            e->used = 0;
            e->render = NULL;
            g_nm1070_pso_evicted++;
        }
    }
    struct rwa_render_info rinfo;
    memset(&rinfo, 0, sizeof(rinfo));
    struct timespec nm1074_ps0, nm1074_ps1;
    clock_gettime(CLOCK_MONOTONIC, &nm1074_ps0);
    struct rwa_render *render = g_nm_rwa.render_create_fc
        ? g_nm_rwa.render_create_fc(rwa, vs_bc, vs_len, vs_entry, fs_bc, fs_len, fs_entry,
                                    shape, vfcs, nvfcs, ffcs, nffcs, &rinfo, why, why_size)
        : (g_nm_rwa.render_create
              ? g_nm_rwa.render_create(rwa, vs_bc, vs_len, vs_entry, fs_bc, fs_len, fs_entry,
                                       shape, &rinfo, why, why_size)
              : NULL);
    clock_gettime(CLOCK_MONOTONIC, &nm1074_ps1);
    const unsigned long long nm1074_create_us = nm1075_us(&nm1074_ps0, &nm1074_ps1);
    g_nm1070_pso_misses++;
    if (render) {
        struct NmG1070PsoEntry *e = &g_nm1070_pso[slot];
        e->used = 1;
        e->vs_tok = vs_tok; e->fs_tok = fs_tok;
        e->nvfcs = nvfcs > 64u ? 64u : nvfcs;
        e->nffcs = nffcs > 64u ? 64u : nffcs;
        if (e->nvfcs) memcpy(e->vfcs, vfcs, (size_t)e->nvfcs * sizeof(*vfcs));
        if (e->nffcs) memcpy(e->ffcs, ffcs, (size_t)e->nffcs * sizeof(*ffcs));
        e->shape = *shape;
        e->render = render;
        e->stamp = ++g_nm1070_pso_clock;
    }
    if (g_nm1070_pso_misses <= 48u || (g_nm1070_pso_misses % 32u) == 0u) {
        fprintf(stderr, "nm-g1070: pso miss#%u %s vs=%s fs=%s hits=%u misses=%u evicted=%u create_us=%llu\n",
                g_nm1070_pso_misses, render ? "created" : "FAILED",
                vs_entry ? vs_entry : "?", fs_entry ? fs_entry : "?",
                g_nm1070_pso_hits, g_nm1070_pso_misses, g_nm1070_pso_evicted,
                nm1074_create_us);
    }
    pthread_mutex_unlock(&g_nm1070_pso_lock);
    if (victim && g_nm_rwa.render_destroy)
        g_nm_rwa.render_destroy(victim);
    return render;
}

int32_t nm_v2_batch_commit_draw_bundle(NmV2CommandBatch *batch, const NmV2DrawBundle *bundle) {
    NmM1Batch *b = (NmM1Batch *)batch;
    struct timespec nm1074_t0, nm1074_tex0, nm1074_tex1, nm1074_pso0, nm1074_pso1;
    struct timespec nm1074_sync0, nm1074_sync1, nm1074_render0, nm1074_render1;
    clock_gettime(CLOCK_MONOTONIC, &nm1074_t0);
    nm1074_tex0 = nm1074_tex1 = nm1074_pso0 = nm1074_pso1 = nm1074_sync0 = nm1074_sync1 =
        nm1074_render0 = nm1074_render1 = nm1074_t0;
    if (!b || b->magic != NM_M1_BATCH_MAGIC || !bundle) return NM_V2_ERR_INVALID_ARG;
    static unsigned nm1058_seq;
    nm1058_seq++;
    const unsigned nm1058_this = nm1058_seq;
    struct NmV2DeviceInternal *di = (struct NmV2DeviceInternal *)b->dev;
    g_nm_mali_last_error[0] = 0;
    if (di) di->last_error[0] = 0;
    if (!di || !di->rwa || !g_nm_rwa.ok || !g_nm_rwa.render_create || !g_nm_rwa.render_draw) {
        nm_mali_error(di, "Mali render backend unavailable");
        return NM_V2_ERR_BACKEND;
    }
    if (!b->rp_active || b->rp.color_count == 0 || b->rp.color_count > 8u) {
        nm_mali_error(di, "draw without an active colour render pass");
        return NM_V2_ERR_INVALID_ARG;
    }
    /* M3b gl1040: the frontend carries -setViewport:/setScissorRect: in the draw bundle
     * (NM_V2_DRAW_BUNDLE_VIEWPORTS), not through the batch-level setter, so the scissor
     * only takes effect if the bundle's viewports[0] is read here. Keep it sticky like
     * encoder state: a later bundle without the flag keeps the last viewport/scissor. */
    if ((bundle->flags & NM_V2_DRAW_BUNDLE_VIEWPORTS) && bundle->viewports &&
        bundle->viewport_count) {
        const NmV2ViewportScissorEntry *vp = &bundle->viewports[0];
        b->has_viewport = 1;
        b->vp_x = vp->origin_x; b->vp_y = vp->origin_y;
        b->vp_w = vp->width; b->vp_h = vp->height;
        b->vp_zn = vp->znear; b->vp_zf = vp->zfar;
        b->has_scissor = 1;
        b->sc_x = vp->scissor_x; b->sc_y = vp->scissor_y;
        b->sc_w = vp->scissor_w; b->sc_h = vp->scissor_h;
    }
    const int is_indexed = (bundle->flags & NM_V2_DRAW_BUNDLE_DRAW_INDEXED) != 0u;
    if ((!(bundle->flags & NM_V2_DRAW_BUNDLE_DRAW_DIRECT) && !is_indexed) || !bundle->draw_count) {
        nm_mali_error(di, "only direct and indexed draws are implemented on the Mali render backend (flags=0x%x count=%u)",
                      bundle->flags, bundle->draw_count);
        return NM_V2_ERR_UNSUPPORTED;
    }
    struct rwa_buffer *index_rb = NULL;
    if (is_indexed) {
        if (!bundle->draw_idx_id) {
            nm_mali_error(di, "indexed draw without an index buffer");
            return NM_V2_ERR_INVALID_ARG;
        }
        (void)nm_m1_find_res_info(bundle->draw_idx_id, NULL, &index_rb);
        if (!index_rb) {
            nm_mali_error(di, "index buffer (token %llu) is not a Mali buffer",
                          (unsigned long long)bundle->draw_idx_id);
            return NM_V2_ERR_INVALID_ARG;
        }
        if (bundle->draw_prim_restart_flags) {
            nm_mali_error(di, "primitive restart is not supported on the Mali render backend");
            return NM_V2_ERR_UNSUPPORTED;
        }
    }
    /* gl1055/gl1069: the frontend's cached-PSO path (v448) only initialises the few
     * header fields (flags, extra_ubo_count, cached_pso) and cached_*; it leaves
     * pipe_desc and mrt_ext as stack garbage because the adrene Rust backend does not
     * read them when cached_pso is set.  gl1068 showed the same garbage is read on
     * sticky-pipeline draws: the frontend only sets NM_V2_DRAW_BUNDLE_BIND_PIPELINE
     * when _pipelineStateDirty, so a following draw with flags bit0 clear has
     * pipe_desc/mrt_ext uninitialised, while cached_pso is explicitly nullptr.  Only
     * touch the descriptors when the bundle asks to bind a pipeline; otherwise keep
     * the tokens/MRT already saved in b (that is what the previous draw bound). */
    const int bind_pipe = (bundle->flags & NM_V2_DRAW_BUNDLE_BIND_PIPELINE) != 0u;
    const NmV2CachedRenderPipeline *cps = bind_pipe ? bundle->cached_pso : NULL;
    if (bind_pipe) {
        const NmV2RenderPipelineDesc *pd = cps ? &cps->desc : bundle->pipe_desc;
        if (!pd) {
            nm_mali_error(di, "bind pipeline draw bundle without descriptor (flags=0x%x)",
                          bundle->flags);
            return NM_V2_ERR_INVALID_ARG;
        }
        b->pipe_vs_token = pd->vs_token_id;
        b->pipe_fs_token = pd->fs_token_id;
        b->has_pipe = 1;
        if (cps) {
            if (cps->has_mrt) b->pipe_mrt = cps->mrt;
        } else if (bundle->mrt_ext) {
            b->pipe_mrt = *bundle->mrt_ext;
        }
    }
    if (!b->has_pipe) {
        nm_mali_error(di, "draw bundle without a bound pipeline (flags=0x%x)", bundle->flags);
        return NM_V2_ERR_INVALID_ARG;
    }
    if (bundle->flags & NM_V2_DRAW_BUNDLE_BLEND_COLOR) {
        for (unsigned k = 0; k < 4u; k++) b->blend_color[k] = bundle->blend_color[k];
        b->has_blend_color = 1;
    }
    if (bundle->flags & NM_V2_DRAW_BUNDLE_DEPTH_BIAS) {
        b->depth_bias = bundle->depth_bias;
        b->depth_slope_scale = bundle->depth_slope_scale;
        b->depth_bias_clamp = bundle->depth_bias_clamp;
        b->depth_bias_flags = bundle->depth_bias_flags;
        b->depth_clip_clamp = bundle->depth_clip_clamp;
    }
    if (bundle->flags & NM_V2_DRAW_BUNDLE_DEPTH_STENCIL) {
        b->depth_test_enable = bundle->depth_test_enable;
        b->depth_write_enable = bundle->depth_write_enable;
        b->depth_compare_func = bundle->depth_compare_func;
        b->stencil_enable = bundle->stencil_enable;
        b->stencil_front_word = bundle->stencil_front_word;
        b->stencil_back_word = bundle->stencil_back_word;
        b->stencil_front_read_mask = bundle->stencil_front_read_mask;
        b->stencil_back_read_mask = bundle->stencil_back_read_mask;
        b->stencil_front_write_mask = bundle->stencil_front_write_mask;
        b->stencil_back_write_mask = bundle->stencil_back_write_mask;
        b->stencil_front_ref = bundle->stencil_front_ref;
        b->stencil_back_ref = bundle->stencil_back_ref;
    }
    const uint64_t vs_tok = b->pipe_vs_token;
    const uint64_t fs_tok = b->pipe_fs_token;
    struct NmM1ResEntry vse, fse;
    if (!vs_tok || !fs_tok || !nm_m1_find_entry(vs_tok, &vse) || !vse.ptr ||
        !nm_m1_find_entry(fs_tok, &fse) || !fse.ptr) {
        nm_mali_error(di, "render shader resource missing (vs=%llu fs=%llu)",
                      (unsigned long long)vs_tok, (unsigned long long)fs_tok);
        return NM_V2_ERR_UNSUPPORTED;
    }
    const unsigned char *vs_bc = NULL, *fs_bc = NULL;
    size_t vs_len = 0, fs_len = 0;
    const char *vs_entry = NULL, *fs_entry = NULL;
    if (!nm_air_m2b_lookup_binary(vse.ptr, (size_t)vse.size, &vs_bc, &vs_len, &vs_entry) ||
        !nm_air_m2b_lookup_binary(fse.ptr, (size_t)fse.size, &fs_bc, &fs_len, &fs_entry)) {
        nm_mali_error(di, "no AIR bitcode registered for render shader (vs=%llu ptr=%p size=%llu, fs=%llu ptr=%p size=%llu)",
                      (unsigned long long)vs_tok, vse.ptr, (unsigned long long)vse.size,
                      (unsigned long long)fs_tok, fse.ptr, (unsigned long long)fse.size);
        return NM_V2_ERR_UNSUPPORTED;
    }
    struct rwa_render_shape shape;
    memset(&shape, 0, sizeof(shape));
    struct rwa_texture *ctex[8] = {0};
    struct rwa_texture *fstex[16], *vstex[16];
    memset(fstex, 0, sizeof(fstex));
    memset(vstex, 0, sizeof(vstex));
    /* gl1056 diagnostics: remember which slots came from the encoder (real) and their tokens */
    uint64_t fstex_tok[16] = {0}, vstex_tok[16] = {0};
    uint8_t fstex_real[16] = {0}, vstex_real[16] = {0};
    uint32_t nfstex = 0u, nvstex = 0u;
    const int has_fs_tex = (bundle->flags & NM_V2_DRAW_BUNDLE_FS_TEXTURES) != 0;
    const int has_vs_tex = (bundle->flags & NM_V2_DRAW_BUNDLE_VS_TEXTURES) != 0;
    clock_gettime(CLOCK_MONOTONIC, &nm1074_tex0);
    for (int stage = 0; stage < 2; stage++) {
        if (stage == 0 && !has_fs_tex) continue;
        if (stage == 1 && !has_vs_tex) continue;
        const NmV2TextureBindingDesc *td = stage == 0 ? bundle->fs_textures : bundle->vs_textures;
        const uint32_t ntd = stage == 0 ? bundle->fs_texture_count : bundle->vs_texture_count;
        struct rwa_texture **dst = stage == 0 ? fstex : vstex;
        uint32_t *ndst = stage == 0 ? &nfstex : &nvstex;
        for (uint32_t ti = 0; td && ti < ntd; ti++) {
            const uint32_t slot = td[ti].index;
            if (slot >= 16u) {
                nm_mali_error(di, "%s texture at slot %u is past 16",
                              stage == 0 ? "fragment" : "vertex", slot);
                return NM_V2_ERR_INVALID_ARG;
            }
            struct NmM1ResEntry te;
            if (!nm_m1_find_entry(td[ti].token_id, &te) || !te.tex) {
                nm_mali_error(di, "%s texture at slot %u (token %llu) is not a Mali texture resource",
                              stage == 0 ? "fragment" : "vertex", slot,
                              (unsigned long long)td[ti].token_id);
                return NM_V2_ERR_UNSUPPORTED;
            }
            nm_m1_upload_attachment(&te);
            dst[slot] = te.tex;
            if (stage == 0) { fstex_tok[slot] = te.token; fstex_real[slot] = 1; }
            else { vstex_tok[slot] = te.token; vstex_real[slot] = 1; }
            if (slot + 1u > *ndst) *ndst = slot + 1u;
        }
    }
    clock_gettime(CLOCK_MONOTONIC, &nm1074_tex1);
    if (!has_fs_tex && !has_vs_tex &&
        (bundle->flags & (NM_V2_DRAW_BUNDLE_BINDLESS_0 | NM_V2_DRAW_BUNDLE_BINDLESS_1))) {
        /* Legacy fallback when the frontend only carries bindless ref lists. gl1056: the
         * frontend's ref_ids push buffers first and then textures in ascending Metal slot
         * order; use the new tex_slot_mask to restore each texture to its real Metal slot
         * (sequential packing mismatched CA's use of slot 15 and left it on the 1x1 zero
         * default). */
        for (uint32_t bi = 0; bi < 2u; bi++) {
            if (bi == 0u && !(bundle->flags & NM_V2_DRAW_BUNDLE_BINDLESS_0)) continue;
            if (bi == 1u && !(bundle->flags & NM_V2_DRAW_BUNDLE_BINDLESS_1)) continue;
            const NmV2BindlessBundleSlot *bs = &bundle->bindless[bi];
            if (!bs->ref_ids || !bs->ref_count) continue;
            uint64_t tmask = bs->tex_slot_mask_lo;
            uint32_t next_slot = 0u;
            const int have_mask = (tmask != 0ULL || bs->tex_slot_mask_hi != 0ULL);
            for (uint32_t ri = 0; ri < bs->ref_count; ri++) {
                struct NmM1ResEntry te;
                if (!nm_m1_find_entry(bs->ref_ids[ri], &te) || !te.tex) continue;
                uint32_t slot;
                if (have_mask) {
                    while (next_slot < 16u && !(tmask & (1ULL << next_slot))) next_slot++;
                    if (next_slot >= 16u) break;
                    slot = next_slot++;
                    tmask &= ~(1ULL << slot);
                } else {
                    if (nfstex >= 16u) break;
                    slot = nfstex++;
                }
                nm_m1_upload_attachment(&te);
                fstex[slot] = te.tex;
                fstex_tok[slot] = te.token;
                fstex_real[slot] = 1;
                if (slot + 1u > nfstex) nfstex = slot + 1u;
            }
        }
    }
    struct rwa_vertex_stream vstreams[16];
    memset(vstreams, 0, sizeof(vstreams));
    uint32_t nvstreams = 0u;
    struct rwa_buffer *vubufs[32], *fubufs[32];
    struct rwa_buffer_bind vutab[32], futab[32];
    memset(vubufs, 0, sizeof(vubufs));
    memset(fubufs, 0, sizeof(fubufs));
    memset(vutab, 0, sizeof(vutab));
    memset(futab, 0, sizeof(futab));
    /* gl1056 diagnostics: token per bound buffer slot and whether it is the zero placeholder */
    uint64_t vubuf_tok[32] = {0}, fubuf_tok[32] = {0};
    uint8_t vubuf_zero[32] = {0}, fubuf_zero[32] = {0};
    /* gl1059: where each buffer slot's binding came from (fs_buffers/vs_buffers/extra/
     * sticky/bundle/zero), so a slot's offset can be attributed to one binding path. */
    const char *vubuf_src[32] = {0}, *fubuf_src[32] = {0};
    uint32_t vu_count = 0u, fu_count = 0u;
    const uint32_t ncol = b->rp.color_count;
    shape.color_count = ncol;
    shape.sample_count = b->rp.sample_count ? b->rp.sample_count : 1u;
    for (uint32_t i = 0; i < ncol; i++) {
        struct NmM1ResEntry ce;
        if (!nm_m1_find_entry(b->rp.colors[i].token_id, &ce) || !ce.tex) {
            nm_mali_error(di, "colour attachment %u (token %llu) is not a Mali texture resource",
                          i, (unsigned long long)b->rp.colors[i].token_id);
            return NM_V2_ERR_INVALID_ARG;
        }
        ctex[i] = ce.tex;
        shape.color_format[i] = ce.pixel_format ? ce.pixel_format : 70u;
    }
    {
        const NmV2RenderPipelineMrtExt *me = NULL;
        if (bind_pipe) {
            me = cps ? (cps->has_mrt ? &cps->mrt : NULL) : bundle->mrt_ext;
            if (!me && b->has_pipe) me = &b->pipe_mrt;
        } else if (b->has_pipe) {
            me = &b->pipe_mrt;
        }
        if (me) {
            for (uint32_t i = 0; i < ncol; i++) {
                struct rwa_color_blend *cb = &shape.color_blend[i];
                if (i < me->mrt_count) {
                    const NmV2RenderPipelineMrtState *ms = &me->mrts[i];
                    const uint32_t m = ms->color_write_mask;
                    cb->blending_enabled = ms->blend_enable ? 1u : 0u;
                    cb->rgb_blend_operation = ms->rgb_blend_op;
                    cb->alpha_blend_operation = ms->alpha_blend_op;
                    cb->source_rgb_blend_factor = ms->src_rgb_factor;
                    cb->destination_rgb_blend_factor = ms->dst_rgb_factor;
                    cb->source_alpha_blend_factor = ms->src_alpha_factor;
                    cb->destination_alpha_blend_factor = ms->dst_alpha_factor;
                    /* The frontend stores R=bit0,G=bit1,B=bit2,A=bit3; Metal's write mask
                     * (which rwa_color_blend takes) is A=bit0,B=bit1,G=bit2,R=bit3. */
                    cb->write_mask = ((m & 1u) ? 8u : 0u) | ((m & 2u) ? 4u : 0u) |
                                     ((m & 4u) ? 2u : 0u) | ((m & 8u) ? 1u : 0u);
                } else {
                    cb->write_mask = 0xFu;
                }
            }
            shape.color_blend_count = ncol;
        }
    }
    struct rwa_texture *depth_tex = NULL;
    uint16_t depth_fmt = 0u;
    if (b->rp.has_depth_stencil && b->rp.depth_stencil.token_id) {
        struct NmM1ResEntry de;
        if (!nm_m1_find_entry(b->rp.depth_stencil.token_id, &de) || !de.tex) {
            nm_mali_error(di, "depth attachment (token %llu) is not a Mali texture resource",
                          (unsigned long long)b->rp.depth_stencil.token_id);
            return NM_V2_ERR_INVALID_ARG;
        }
        depth_tex = de.tex;
        depth_fmt = de.pixel_format;
        if (de.pixel_format == 253u) { /* Stencil8: stencil aspect only */
            shape.depth_format = 0u;
            shape.stencil_format = de.pixel_format;
        } else {
            shape.depth_format = de.pixel_format ? de.pixel_format : 252u;
            shape.stencil_format = nm_m1_fmt_has_stencil(de.pixel_format) ? shape.depth_format : 0u;
        }
    }
    {
        const NmV2VertexBindingDesc *vb_src = NULL;
        const NmV2VertexAttrDesc *va_src = NULL;
        uint32_t vb_n = 0u, va_n = 0u;
        /* gl1055: v448 leaves every bundle field that is not gated by flags uninitialised;
         * only read the vertex descriptor fields when VERTEX_BUFFERS is set (in the cached
         * PSO path only the header fields and cached_pso are written). */
        const int has_vbuf = (bundle->flags & NM_V2_DRAW_BUNDLE_VERTEX_BUFFERS) != 0;
        if (has_vbuf && bundle->vertex_binding_count && bundle->vertex_bindings) {
            vb_src = bundle->vertex_bindings;
            vb_n = bundle->vertex_binding_count;
        } else if (b->vb_count && b->vbs[0].token_id) {
            vb_src = b->vbs;
            vb_n = b->vb_count;
        }
        if (has_vbuf && bundle->vertex_attr_count && bundle->vertex_attrs) {
            va_src = bundle->vertex_attrs;
            va_n = bundle->vertex_attr_count;
        } else if (b->vb_attr_count) {
            va_src = b->vb_attrs;
            va_n = b->vb_attr_count;
        }
        if (vb_src && va_src) {
        uint32_t nb = vb_n > 16u ? 16u : vb_n;
        for (uint32_t i = 0; i < nb; i++) {
            const NmV2VertexBindingDesc *vb = &vb_src[i];
            uint64_t rsz = 0;
            struct rwa_buffer *rb = NULL;
            (void)nm_m1_find_res_info(vb->token_id, &rsz, &rb);
            if (!rb) {
                nm_mali_error(di, "vertex buffer %u (token %llu) is not a Mali buffer",
                              i, (unsigned long long)vb->token_id);
                return NM_V2_ERR_INVALID_ARG;
            }
            vstreams[i].buffer = rb;
            vstreams[i].offset = (size_t)vb->offset;
            shape.vertex_layout[i].stride = vb->stride;
            shape.vertex_layout[i].step_function = vb->per_instance ? 2u : 1u;
            shape.vertex_layout[i].step_rate = vb->per_instance ? 1u : 0u;
        }
        uint32_t locs[16];
        uint32_t nloc = 16u;
        int have_locs = nm_air_m2b_vertex_locations(vse.ptr, (size_t)vse.size, locs, &nloc);
        uint32_t na = va_n > 16u ? 16u : va_n;
        for (uint32_t i = 0; i < na; i++) {
            const NmV2VertexAttrDesc *at = &va_src[i];
            /* gl1048: AIR lists vertex inputs in declaration order (fixed_vert_lph_spc:
             * 0, 4, 1, 2, 3), not Metal index order; the frontend carries the Metal
             * [[attribute(n)]] index so each attribute lands at its own slot. */
            uint32_t loc = (at->metal_index < 16u) ? at->metal_index
                         : (have_locs && i < nloc) ? locs[i] : i;
            if (loc >= 16u) continue;
            uint32_t fmt = nm_m1_vtxfmt_nm_to_mtl(at->vertex_format);
            if (!fmt) continue;
            shape.vertex_attribute[loc].format = fmt;
            shape.vertex_attribute[loc].offset = at->offset;
            shape.vertex_attribute[loc].buffer_index =
                at->buffer_index < 16u ? at->buffer_index : 0u;
        }
        nvstreams = nb;
        {
            /* gl1059 diagnostics: the vertex descriptor rows the frontend handed over,
             * the shape.vertex_attribute[] slots build_vertex_state() will read by
             * Metal attribute index, and the vertex layouts/streams. */
            static unsigned nm1059_vattr_dbg;
            if (nm1059_vattr_dbg < 4u) {
                nm1059_vattr_dbg++;
                fprintf(stderr, "nm-g1059: vbind draw#%u has_vb=%d vb_n=%u va_n=%u nvstreams=%u:",
                        nm1058_this, has_vbuf, vb_n, va_n, nvstreams);
                for (uint32_t i = 0; va_src && i < va_n && i < 8u; i++)
                    fprintf(stderr, " at%u(m=%u,b=%u,o=%u,f=%u)", i, va_src[i].metal_index,
                            va_src[i].buffer_index, va_src[i].offset, va_src[i].vertex_format);
                fprintf(stderr, "\n");
                fprintf(stderr, "nm-g1059: vshape draw#%u:", nm1058_this);
                for (uint32_t k = 0; k < 8u; k++) {
                    const struct rwa_vertex_attribute *sa = &shape.vertex_attribute[k];
                    fprintf(stderr, " [%u]fmt=%u buf=%u off=%u", k, sa->format,
                            sa->buffer_index, sa->offset);
                }
                fprintf(stderr, " layout:");
                for (uint32_t k = 0; k < nvstreams && k < 8u; k++)
                    fprintf(stderr, " [%u]stride=%u step=%u rate=%u", k,
                            shape.vertex_layout[k].stride, shape.vertex_layout[k].step_function,
                            shape.vertex_layout[k].step_rate);
                for (uint32_t i = 0; vb_src && i < vb_n && i < 8u; i++)
                    fprintf(stderr, " vb%u(tok=%llu,off=%llu,str=%u,pi=%u)", i,
                            (unsigned long long)vb_src[i].token_id,
                            (unsigned long long)vb_src[i].offset, vb_src[i].stride,
                            vb_src[i].per_instance);
                fprintf(stderr, "\n");
                if (nm1058_this <= 3u && nvstreams > 0u && vstreams[0].buffer &&
                    g_nm_rwa.buffer_map && vb_src && vb_src[0].token_id) {
                    struct NmM1ResEntry ve;
                    const size_t vstride = shape.vertex_layout[0].stride;
                    if (vstride >= 40u && nm_m1_find_entry(vb_src[0].token_id, &ve) &&
                        ve.ptr && vstreams[0].offset + 4u * vstride <= ve.size) {
                        const uint8_t *vb =
                            (const uint8_t *)g_nm_rwa.buffer_map(vstreams[0].buffer) +
                            vstreams[0].offset;
                        for (uint32_t v = 0; v < 4u; v++) {
                            const uint8_t *pv = vb + (size_t)v * vstride;
                            float pos[4], uv0[2], uv1[2];
                            uint16_t hc[4];
                            memcpy(pos, pv, 16u);
                            memcpy(uv0, pv + 16u, 8u);
                            memcpy(uv1, pv + 24u, 8u);
                            memcpy(hc, pv + 32u, 8u);
                            fprintf(stderr,
                                    "nm-g1060: vtx draw#%u v%u pos=(%g,%g,%g,%g) uv0=(%g,%g) uv1=(%g,%g) h4=%04x,%04x,%04x,%04x\n",
                                    nm1058_this, v, pos[0], pos[1], pos[2], pos[3],
                                    uv0[0], uv0[1], uv1[0], uv1[1],
                                    hc[0], hc[1], hc[2], hc[3]);
                        }
                    }
                }
            }
        }
        }
    }
    /* M3b (gl1049): bind every Metal [[buffer(n)]] the encoder has bound (constant
     * UBO, device/SSBO and argument-buffer roots) into rwa_draw's buffers[] and buffer
     * table, indexed by Metal's buffer index. The Adreno direct-UBO list below only
     * carries constant buffers, so it cannot serve a fragment shader that reads a
     * device buffer at slot 0 (fixed_frag_lph_cph's "reads buffer 0"). */
    if ((bundle->flags & NM_V2_DRAW_BUNDLE_FS_BUFFERS) && bundle->fs_buffers) {
        const uint32_t nb = bundle->fs_buffer_count > 32u ? 32u : bundle->fs_buffer_count;
        for (uint32_t i = 0; i < nb; i++) {
            const NmV2BufferBindingDesc *bd = &bundle->fs_buffers[i];
            if (bd->index >= 32u || !bd->token_id) continue;
            struct rwa_buffer *rb = NULL;
            (void)nm_m1_find_res_info(bd->token_id, NULL, &rb);
            if (!rb) continue;
            fubufs[bd->index] = rb;
            futab[bd->index].buffer = rb;
            futab[bd->index].offset = (size_t)bd->offset;
            fubuf_tok[bd->index] = bd->token_id;
            fubuf_zero[bd->index] = 0;
            fubuf_src[bd->index] = "fsbuf";
            if (bd->index + 1u > fu_count) fu_count = bd->index + 1u;
        }
    }
    if ((bundle->flags & NM_V2_DRAW_BUNDLE_VS_BUFFERS) && bundle->vs_buffers) {
        const uint32_t nb = bundle->vs_buffer_count > 32u ? 32u : bundle->vs_buffer_count;
        for (uint32_t i = 0; i < nb; i++) {
            const NmV2BufferBindingDesc *bd = &bundle->vs_buffers[i];
            if (bd->index >= 32u || !bd->token_id) continue;
            struct rwa_buffer *rb = NULL;
            (void)nm_m1_find_res_info(bd->token_id, NULL, &rb);
            if (!rb) continue;
            vubufs[bd->index] = rb;
            vutab[bd->index].buffer = rb;
            vutab[bd->index].offset = (size_t)bd->offset;
            vubuf_tok[bd->index] = bd->token_id;
            vubuf_zero[bd->index] = 0;
            vubuf_src[bd->index] = "vsbuf";
            if (bd->index + 1u > vu_count) vu_count = bd->index + 1u;
        }
    }
    /* gl1054: legacy bindless ref lists may mix buffers and textures.  Textures were
     * filled into fstex above; map non-texture (buffer) refs into free FS/VS buffer
     * slots per descriptor-set slot (slot 0 -> fragment, slot 1 -> vertex). */
    if (!has_fs_tex && !has_vs_tex &&
        (bundle->flags & (NM_V2_DRAW_BUNDLE_BINDLESS_0 | NM_V2_DRAW_BUNDLE_BINDLESS_1))) {
        for (uint32_t bi = 0; bi < 2u; bi++) {
            if (bi == 0u && !(bundle->flags & NM_V2_DRAW_BUNDLE_BINDLESS_0)) continue;
            if (bi == 1u && !(bundle->flags & NM_V2_DRAW_BUNDLE_BINDLESS_1)) continue;
            const NmV2BindlessBundleSlot *bs = &bundle->bindless[bi];
            if (!bs->ref_ids || !bs->ref_count) continue;
            struct rwa_buffer **dstb = (bi == 0u) ? fubufs : vubufs;
            struct rwa_buffer_bind *dstt = (bi == 0u) ? futab : vutab;
            uint32_t *cnt = (bi == 0u) ? &fu_count : &vu_count;
            for (uint32_t ri = 0; ri < bs->ref_count; ri++) {
                struct NmM1ResEntry te;
                if (!nm_m1_find_entry(bs->ref_ids[ri], &te)) continue;
                if (te.tex) continue; /* gl1056: textures mapped by slot mask in the earlier block */
                if (!te.rwa) continue;
                uint32_t free_slot = 32u;
                for (uint32_t q = 0; q < 32u; q++) if (!dstb[q]) { free_slot = q; break; }
                if (free_slot >= 32u) break;
                dstb[free_slot] = te.rwa;
                dstt[free_slot].buffer = te.rwa;
                dstt[free_slot].offset = 0;
                if (bi == 0u) { fubuf_tok[free_slot] = te.token; fubuf_zero[free_slot] = 0; fubuf_src[free_slot] = "bindless"; }
                else { vubuf_tok[free_slot] = te.token; vubuf_zero[free_slot] = 0; vubuf_src[free_slot] = "bindless"; }
                if (free_slot + 1u > *cnt) *cnt = free_slot + 1u;
            }
        }
    }
    if (bundle->extra_ubo_count && bundle->extra_ubos) {
        for (uint32_t i = 0; i < bundle->extra_ubo_count; i++) {
            const NmV2ShaderUboBinding *ub = &bundle->extra_ubos[i];
            uint64_t ub_buf_id = ub->buf_id;
            uint64_t ub_offset = ub->offset;
            if (ub->patch_id) {
                for (uint32_t pi = 0; pi < b->patch_count && pi < 16u; pi++) {
                    if (b->patches[pi].patch_id == ub->patch_id) {
                        ub_buf_id = b->patches[pi].buf_id;
                        ub_offset = b->patches[pi].offset;
                        break;
                    }
                }
            }
            const uint32_t idx = ub->ubo_idx;
            if (idx >= 16u) {
                nm_mali_error(di, "UBO at buffer index %u is past 16", idx);
                return NM_V2_ERR_INVALID_ARG;
            }
            if (!ub_buf_id) continue;
            struct rwa_buffer *rb = NULL;
            (void)nm_m1_find_res_info(ub_buf_id, NULL, &rb);
            if (!rb) {
                nm_mali_error(di, "UBO buffer %u (token %llu) is not a Mali buffer",
                              idx, (unsigned long long)ub_buf_id);
                return NM_V2_ERR_INVALID_ARG;
            }
            if (ub->stage == 0u) {
                if (!vubufs[idx]) {
                    vubufs[idx] = rb;
                    vutab[idx].buffer = rb;
                    vutab[idx].offset = (size_t)ub_offset;
                    vubuf_tok[idx] = ub_buf_id;
                    vubuf_zero[idx] = 0;
                    vubuf_src[idx] = "extra";
                }
                if (idx + 1u > vu_count) vu_count = idx + 1u;
            } else if (ub->stage == 4u) {
                if (!fubufs[idx]) {
                    fubufs[idx] = rb;
                    futab[idx].buffer = rb;
                    futab[idx].offset = (size_t)ub_offset;
                    fubuf_tok[idx] = ub_buf_id;
                    fubuf_zero[idx] = 0;
                    fubuf_src[idx] = "extra";
                }
                if (idx + 1u > fu_count) fu_count = idx + 1u;
            } else {
                nm_mali_error(di, "UBO stage %u is neither vertex (0) nor fragment (4)",
                              ub->stage);
                return NM_V2_ERR_INVALID_ARG;
            }
        }
    }
    /* gl1054: apply direct encoder UBO state set via nm_v2_batch_set_shader_ubo() only to
     * slots the draw bundle left empty (explicit bundle bindings win). */
    for (uint32_t i = 0; i < b->sticky_ubo_count && i < 16u; i++) {
        const NmV2ShaderUboBinding *ub = &b->sticky_ubos[i];
        const uint32_t idx = ub->ubo_idx;
        if (idx >= 16u || !ub->buf_id) continue;
        struct rwa_buffer *rb = NULL;
        (void)nm_m1_find_res_info(ub->buf_id, NULL, &rb);
        if (!rb) continue;
        if (ub->stage == 0u) {
            if (!vubufs[idx]) {
                vubufs[idx] = rb;
                vutab[idx].buffer = rb;
                vutab[idx].offset = (size_t)ub->offset;
                vubuf_tok[idx] = ub->buf_id;
                vubuf_zero[idx] = 0;
                vubuf_src[idx] = "sticky";
            }
            if (idx + 1u > vu_count) vu_count = idx + 1u;
        } else if (ub->stage == 4u) {
            if (!fubufs[idx]) {
                fubufs[idx] = rb;
                futab[idx].buffer = rb;
                futab[idx].offset = (size_t)ub->offset;
                fubuf_tok[idx] = ub->buf_id;
                fubuf_zero[idx] = 0;
                fubuf_src[idx] = "sticky";
            }
            if (idx + 1u > fu_count) fu_count = idx + 1u;
        }
    }
    if (bundle->flags & NM_V2_DRAW_BUNDLE_VS_UBO) {
        const uint32_t idx = bundle->vs_ubo_idx;
        if (idx < 16u && bundle->vs_ubo_id) {
            uint64_t rsz = 0;
            struct rwa_buffer *rb = NULL;
            (void)nm_m1_find_res_info(bundle->vs_ubo_id, &rsz, &rb);
            if (rb && !vubufs[idx]) {
                vubufs[idx] = rb;
                vutab[idx].buffer = rb;
                vutab[idx].offset = (size_t)bundle->vs_ubo_offset;
                vubuf_tok[idx] = bundle->vs_ubo_id;
                vubuf_zero[idx] = 0;
                vubuf_src[idx] = "bundle";
            }
            if (rb && idx + 1u > vu_count) vu_count = idx + 1u;
        }
    }
    if (bundle->flags & NM_V2_DRAW_BUNDLE_FS_UBO) {
        const uint32_t idx = bundle->fs_ubo_idx;
        if (idx < 16u && bundle->fs_ubo_id) {
            uint64_t rsz = 0;
            struct rwa_buffer *rb = NULL;
            (void)nm_m1_find_res_info(bundle->fs_ubo_id, &rsz, &rb);
            if (rb && !fubufs[idx]) {
                fubufs[idx] = rb;
                futab[idx].buffer = rb;
                futab[idx].offset = (size_t)bundle->fs_ubo_offset;
                fubuf_tok[idx] = bundle->fs_ubo_id;
                fubuf_zero[idx] = 0;
                fubuf_src[idx] = "bundle";
            }
            if (rb && idx + 1u > fu_count) fu_count = idx + 1u;
        }
    }
    /* gl1051: bind a shared zero buffer to every declared shader buffer slot the
     * encoder left unbound (CoreAnimation binds only the slots its shaders actually
     * read; check_bindings() in libhakiosair otherwise rejects the whole draw with
     * "fixed_frag_lph_cph reads buffer 0 and 2 buffers were bound"). Real bindings
     * gathered above stay untouched; unbound declared slots read zero instead. */
    {
        uint32_t slots[32];
        uint32_t ns;
        struct rwa_buffer *zb = NULL;
        ns = 32u;
        if (nm_air_m2b_buffer_slots(vse.ptr, (size_t)vse.size, slots, &ns)) {
            for (uint32_t zi = 0; zi < ns && zi < 32u; zi++) {
                const uint32_t slot = slots[zi];
                if (slot >= 32u || vubufs[slot]) continue;
                if (!zb) zb = nm_m1_zero_buffer(di->rwa);
                if (!zb) break;
                vubufs[slot] = zb;
                vutab[slot].buffer = zb;
                vutab[slot].offset = 0;
                vubuf_tok[slot] = 0; vubuf_zero[slot] = 1; vubuf_src[slot] = "zero";
                if (slot + 1u > vu_count) vu_count = slot + 1u;
            }
        }
        ns = 32u;
        if (nm_air_m2b_buffer_slots(fse.ptr, (size_t)fse.size, slots, &ns)) {
            for (uint32_t zi = 0; zi < ns && zi < 32u; zi++) {
                const uint32_t slot = slots[zi];
                if (slot >= 32u || fubufs[slot]) continue;
                if (!zb) zb = nm_m1_zero_buffer(di->rwa);
                if (!zb) break;
                fubufs[slot] = zb;
                futab[slot].buffer = zb;
                futab[slot].offset = 0;
                fubuf_tok[slot] = 0; fubuf_zero[slot] = 1; fubuf_src[slot] = "zero";
                if (slot + 1u > fu_count) fu_count = slot + 1u;
            }
        }
    }
    /* gl1052: same placeholder rule for declared-but-unbound texture slots. The encoder
     * may bind only the textures its shader reads (e.g. CA's fragment texture 3), while
     * check_bindings() requires every declared [[texture(n)]] slot non-null. */
    {
        NmAirM2bTextureSlot tslots[16];
        uint32_t nts = 16u;
        if (nm_air_m2b_texture_slots(vse.ptr, (size_t)vse.size, tslots, &nts)) {
            for (uint32_t ti = 0; ti < nts && ti < 16u; ti++) {
                const uint32_t slot = tslots[ti].index;
                if (slot >= 16u || vstex[slot]) continue;
                struct rwa_texture *dt = nm_m1_default_texture(di->rwa, tslots[ti].tex_type,
                                                               tslots[ti].is_depth,
                                                               tslots[ti].elem_class);
                if (!dt) continue;
                vstex[slot] = dt;
                if (slot + 1u > nvstex) nvstex = slot + 1u;
            }
        }
        nts = 16u;
        if (nm_air_m2b_texture_slots(fse.ptr, (size_t)fse.size, tslots, &nts)) {
            for (uint32_t ti = 0; ti < nts && ti < 16u; ti++) {
                const uint32_t slot = tslots[ti].index;
                if (slot >= 16u || fstex[slot]) continue;
                struct rwa_texture *dt = nm_m1_default_texture(di->rwa, tslots[ti].tex_type,
                                                               tslots[ti].is_depth,
                                                               tslots[ti].elem_class);
                if (!dt) continue;
                fstex[slot] = dt;
                if (slot + 1u > nfstex) nfstex = slot + 1u;
            }
        }
    }
    /* gl1057: the function constants each stage was specialised with. Zero for every
     * constant folded fixed_frag_lph_cph onto its null texture (texture 15) even though
     * CA bound the real image at texture 3, so the draw sampled an empty 1x1 and left
     * black. Pass the same values into air_to_nir through rwa_render_create_fc. */
    /* gl1070: FC values only; the runtime fold no longer depends on UBO bytes, so the
     * vfcs/ffcs arrays are zero-initialised to make the cache key byte-stable. */
    struct rwa_function_constant vfcs[64] = {0}, ffcs[64] = {0};
    uint32_t idx_fc[64];
    uint64_t bits_fc[64];
    uint32_t nvfcs = 0u, nffcs = 0u;
    {
        uint32_t cnt = 64u;
        if (nm_air_m2b_function_constants(vse.ptr, (size_t)vse.size, idx_fc, bits_fc, &cnt)) {
            if (cnt > 64u) cnt = 64u;
            for (uint32_t fi = 0; fi < cnt; fi++) {
                vfcs[fi].index = idx_fc[fi];
                vfcs[fi].bits = bits_fc[fi];
            }
            nvfcs = cnt;
        }
        cnt = 64u;
        if (nm_air_m2b_function_constants(fse.ptr, (size_t)fse.size, idx_fc, bits_fc, &cnt)) {
            if (cnt > 64u) cnt = 64u;
            for (uint32_t fi = 0; fi < cnt; fi++) {
                ffcs[fi].index = idx_fc[fi];
                ffcs[fi].bits = bits_fc[fi];
            }
            nffcs = cnt;
        }
        static unsigned nm1057_fc_dbg;
        if (nm1057_fc_dbg < 4u) {
            nm1057_fc_dbg++;
            fprintf(stderr, "nm-g1057: fc vs=%u fs=%u fs0=%u:0x%llx\n",
                    nvfcs, nffcs, nffcs ? ffcs[0].index : 0u,
                    (unsigned long long)(nffcs ? ffcs[0].bits : 0ull));
        }
    }
    char why[256] = {};
    /* gl1070: no per-draw UBO snapshot is passed to air_metal any more; the fold is
     * function-constant-only and the compiled pipeline is cached by (tokens, FC, shape). */
    clock_gettime(CLOCK_MONOTONIC, &nm1074_pso0);
    struct rwa_render *render = nm_g1070_pso_get_or_create(
        di->rwa, vs_tok, fs_tok,
        vs_bc, vs_len, vs_entry && vs_entry[0] ? vs_entry : NULL,
        fs_bc, fs_len, fs_entry && fs_entry[0] ? fs_entry : NULL,
        &shape, vfcs, nvfcs, ffcs, nffcs, why, sizeof(why));
    clock_gettime(CLOCK_MONOTONIC, &nm1074_pso1);
    if (!render) {
        nm_mali_error(di, "rwa_render_create(vs=%s fs=%s, %u colours): %s",
                      vs_entry ? vs_entry : "?", fs_entry ? fs_entry : "?", ncol,
                      why[0] ? why : "failed");
        return NM_V2_ERR_BACKEND;
    }
    struct rwa_depth_stencil *dsobj = NULL;
    if (depth_tex && (b->depth_test_enable || b->depth_write_enable || b->stencil_enable)) {
        struct rwa_depth_stencil_state ds;
        memset(&ds, 0, sizeof(ds));
        ds.depth_compare_function = b->depth_compare_func;
        ds.depth_write_enabled = b->depth_write_enable ? 1u : 0u;
        nm_m1_decode_stencil_word(b->stencil_front_word, b->stencil_front_read_mask,
                                  b->stencil_front_write_mask, &ds.front);
        nm_m1_decode_stencil_word(b->stencil_back_word, b->stencil_back_read_mask,
                                  b->stencil_back_write_mask, &ds.back);
        dsobj = g_nm_rwa.depth_stencil_create(di->rwa, &ds, why, sizeof(why));
        if (!dsobj) {
            nm_mali_error(di, "rwa_depth_stencil_create: %s", why[0] ? why : "failed");
            return NM_V2_ERR_BACKEND;
        }
    }
    struct rwa_sampler *ssamp[16], *vsamp[16];
    memset(ssamp, 0, sizeof(ssamp));
    memset(vsamp, 0, sizeof(vsamp));
    uint32_t nsamp = 0u, nvsamp = 0u;
    int32_t samp_rc = NM_V2_OK;
    if (bundle->flags & NM_V2_DRAW_BUNDLE_FS_SAMPLERS)
        samp_rc = nm_m1_make_samplers(di, bundle->fs_samplers, bundle->fs_sampler_count,
                                      "fragment", ssamp, &nsamp, why, sizeof(why));
    if (samp_rc == NM_V2_OK && (bundle->flags & NM_V2_DRAW_BUNDLE_VS_SAMPLERS))
        samp_rc = nm_m1_make_samplers(di, bundle->vs_samplers, bundle->vs_sampler_count,
                                      "vertex", vsamp, &nvsamp, why, sizeof(why));
    if (samp_rc != NM_V2_OK) {
        if (dsobj) g_nm_rwa.depth_stencil_destroy(dsobj);
        nm_m1_destroy_samplers(ssamp, nsamp);
        nm_m1_destroy_samplers(vsamp, nvsamp);
        return samp_rc;
    }
    struct rwa_sampler *ssamp_pre[16], *vsamp_pre[16];
    memcpy(ssamp_pre, ssamp, sizeof(ssamp));
    memcpy(vsamp_pre, vsamp, sizeof(vsamp));
    /* gl1053: CA binds only the samplers its shaders read, while air_metal.c's
     * check_bindings() requires every declared API sampler slot non-null. Fill the
     * unbound declared slots with a default sampler; real bindings stay untouched. */
    {
        uint32_t sslots[16];
        uint32_t nss = 16u;
        if (nm_air_m2b_sampler_slots(fse.ptr, (size_t)fse.size, sslots, &nss))
            nm_m1_add_default_samplers(di, sslots, nss, ssamp, &nsamp, why, sizeof(why));
        nss = 16u;
        if (nm_air_m2b_sampler_slots(vse.ptr, (size_t)vse.size, sslots, &nss))
            nm_m1_add_default_samplers(di, sslots, nss, vsamp, &nvsamp, why, sizeof(why));
    }
    {
        static unsigned dbg6_n;
        if (dbg6_n < 2u) {
            dbg6_n++;
            char line[1800];
            size_t pos = 0;
            pos += (size_t)snprintf(line + pos, sizeof(line) - pos,
                "nm-g1056: draw#%u vs=%s fs=%s flags=0x%x vp_set=%d vp=(%g,%g,%gx%g) sc_set=%d sc=(%u,%u,%ux%u)",
                dbg6_n, vs_entry ? vs_entry : "?", fs_entry ? fs_entry : "?", bundle->flags,
                b->has_viewport, b->vp_x, b->vp_y, b->vp_w, b->vp_h,
                b->has_scissor, b->sc_x, b->sc_y, b->sc_w, b->sc_h);
            if (pos > sizeof(line) - 1u) pos = sizeof(line) - 1u;
            uint32_t fdef = 0u, vdef = 0u;
            for (uint32_t i = 0; i < 16u; i++) { if (fstex[i] && !fstex_real[i]) fdef++; if (vstex[i] && !vstex_real[i]) vdef++; }
            pos += (size_t)snprintf(line + pos, sizeof(line) - pos, " fsReal=[");
            if (pos > sizeof(line) - 1u) pos = sizeof(line) - 1u;
            for (uint32_t i = 0; i < 16u && pos + 230u < sizeof(line); i++) {
                if (!fstex_real[i]) continue;
                char tmp[180];
                nm_dbg_tex_text(fstex_tok[i], tmp, sizeof(tmp));
                pos += (size_t)snprintf(line + pos, sizeof(line) - pos, "%s%u:%s", (pos && line[pos-1] != '[') ? " " : "", i, tmp);
            }
            pos += (size_t)snprintf(line + pos, sizeof(line) - pos, "] fsDef=%u vsReal=[", fdef);
            if (pos > sizeof(line) - 1u) pos = sizeof(line) - 1u;
            for (uint32_t i = 0; i < 16u && pos + 230u < sizeof(line); i++) {
                if (!vstex_real[i]) continue;
                char tmp[180];
                nm_dbg_tex_text(vstex_tok[i], tmp, sizeof(tmp));
                pos += (size_t)snprintf(line + pos, sizeof(line) - pos, "%s%u:%s", (line[pos-1] != '[') ? " " : "", i, tmp);
            }
            if (pos > sizeof(line) - 1u) pos = sizeof(line) - 1u;
            uint16_t ssreal = 0u, vsreal = 0u, ssdefm = 0u, vsdefm = 0u;
            for (uint32_t i = 0; i < 16u; i++) {
                if (ssamp[i]) { if (ssamp[i] != ssamp_pre[i]) ssdefm |= (uint16_t)(1u << i); else ssreal |= (uint16_t)(1u << i); }
                if (vsamp[i]) { if (vsamp[i] != vsamp_pre[i]) vsdefm |= (uint16_t)(1u << i); else vsreal |= (uint16_t)(1u << i); }
            }
            pos += (size_t)snprintf(line + pos, sizeof(line) - pos,
                "] vsDef=%u fsSampReal=0x%x fsSampDef=0x%x vsSampReal=0x%x fb=[", vdef,
                (unsigned)ssreal, (unsigned)ssdefm, (unsigned)vsreal);
            if (pos > sizeof(line) - 1u) pos = sizeof(line) - 1u;
            for (uint32_t i = 0; i < fu_count && i < 12u && pos + 160u < sizeof(line); i++) {
                if (!fubufs[i]) continue;
                char tmp[100];
                nm_dbg_buf_text(fubuf_tok[i], futab[i].offset, fubuf_zero[i], tmp, sizeof(tmp));
                pos += (size_t)snprintf(line + pos, sizeof(line) - pos, "%s%u:%s", (line[pos-1] != '[') ? " " : "", i, tmp);
            }
            pos += (size_t)snprintf(line + pos, sizeof(line) - pos, "] vb=[");
            if (pos > sizeof(line) - 1u) pos = sizeof(line) - 1u;
            for (uint32_t i = 0; i < vu_count && i < 12u && pos + 160u < sizeof(line); i++) {
                if (!vubufs[i]) continue;
                char tmp[100];
                nm_dbg_buf_text(vubuf_tok[i], vutab[i].offset, vubuf_zero[i], tmp, sizeof(tmp));
                pos += (size_t)snprintf(line + pos, sizeof(line) - pos, "%s%u:%s", (line[pos-1] != '[') ? " " : "", i, tmp);
            }
            pos += (size_t)snprintf(line + pos, sizeof(line) - pos, "]");
            if (pos > sizeof(line) - 1u) pos = sizeof(line) - 1u;
            if (bundle->flags & (NM_V2_DRAW_BUNDLE_BINDLESS_0 | NM_V2_DRAW_BUNDLE_BINDLESS_1)) {
                for (uint32_t bi = 0; bi < 2u; bi++) {
                    if (bi == 0u && !(bundle->flags & NM_V2_DRAW_BUNDLE_BINDLESS_0)) continue;
                    if (bi == 1u && !(bundle->flags & NM_V2_DRAW_BUNDLE_BINDLESS_1)) continue;
                    const NmV2BindlessBundleSlot *bs = &bundle->bindless[bi];
                    pos += (size_t)snprintf(line + pos, sizeof(line) - pos, " bl%u(slot=%u refs=%u mask=%llx/%llx:", bi,
                                            (unsigned)bs->slot, (unsigned)bs->ref_count,
                                            (unsigned long long)bs->tex_slot_mask_lo,
                                            (unsigned long long)bs->tex_slot_mask_hi);
                    if (pos > sizeof(line) - 1u) pos = sizeof(line) - 1u;
                    for (uint32_t ri = 0; bs->ref_ids && ri < bs->ref_count && ri < 6u && pos + 140u < sizeof(line); ri++) {
                        struct NmM1ResEntry te;
                        if (!nm_m1_find_entry(bs->ref_ids[ri], &te)) {
                            pos += (size_t)snprintf(line + pos, sizeof(line) - pos, " r%u:tok%llu?", ri, (unsigned long long)bs->ref_ids[ri]);
                        } else if (te.tex) {
                            pos += (size_t)snprintf(line + pos, sizeof(line) - pos, " r%u:tok%llu T%ux%u", ri,
                                                    (unsigned long long)te.token, (unsigned)te.width, (unsigned)te.height);
                        } else {
                            pos += (size_t)snprintf(line + pos, sizeof(line) - pos, " r%u:tok%llu B%llu", ri,
                                                    (unsigned long long)te.token, (unsigned long long)te.size);
                        }
                    }
                    pos += (size_t)snprintf(line + pos, sizeof(line) - pos, ")");
                    if (pos > sizeof(line) - 1u) pos = sizeof(line) - 1u;
                }
            }
            /* geometry summary: first indices and position min/max */
            uint32_t fidx[8] = {0};
            uint32_t nidx = 0u, idx_type = bundle->draw_index_type;
            if (is_indexed) {
                struct NmM1ResEntry ie;
                if (nm_m1_find_entry(bundle->draw_idx_id, &ie) && ie.ptr && bundle->draw_idx_offset <= ie.size) {
                    const uint8_t *ib = (const uint8_t *)ie.ptr + (size_t)bundle->draw_idx_offset;
                    const size_t avail = (size_t)(ie.size - bundle->draw_idx_offset);
                    const size_t isz = (idx_type == 1u) ? 4u : 2u;
                    const uint32_t maxn = bundle->draw_count > 8u ? 8u : bundle->draw_count;
                    for (uint32_t k = 0; k < maxn && (size_t)(k + 1u) * isz <= avail; k++) {
                        fidx[k] = (isz == 4u) ? ((const uint32_t *)ib)[k] : ((const uint16_t *)ib)[k];
                        nidx++;
                    }
                }
            }
            pos += (size_t)snprintf(line + pos, sizeof(line) - pos, " geom(idx=%d type=%u off=%llu start=%u cnt=%u inst=%u basev=%d fidx=",
                                    is_indexed, (unsigned)idx_type, (unsigned long long)bundle->draw_idx_offset,
                                    (unsigned)bundle->draw_vertex_start, (unsigned)bundle->draw_count,
                                    (unsigned)bundle->draw_instance_count, (int)bundle->draw_vertex_offset);
            if (pos > sizeof(line) - 1u) pos = sizeof(line) - 1u;
            for (uint32_t k = 0; k < nidx; k++)
                pos += (size_t)snprintf(line + pos, sizeof(line) - pos, "%s%u", k ? "," : "", (unsigned)fidx[k]);
            pos += (size_t)snprintf(line + pos, sizeof(line) - pos, ")");
            if (pos > sizeof(line) - 1u) pos = sizeof(line) - 1u;
            {
                const uint8_t *vb_base = NULL;
                const size_t vstride = shape.vertex_layout[0].stride;
                const size_t poff = shape.vertex_attribute[0].offset;
                if (vstreams[0].buffer && g_nm_rwa.buffer_map)
                    vb_base = (const uint8_t *)g_nm_rwa.buffer_map(vstreams[0].buffer) + vstreams[0].offset;
                if (vb_base && vstride >= 8u) {
                    float mnx = 1e9f, mxx = -1e9f, mny = 1e9f, mxy = -1e9f;
                    const uint32_t nv = is_indexed ? nidx : (bundle->draw_count > 8u ? 8u : bundle->draw_count);
                    for (uint32_t k = 0; k < nv; k++) {
                        const uint32_t idx = is_indexed ? fidx[k] : (bundle->draw_vertex_start + k);
                        const float *pf = (const float *)(vb_base + (size_t)idx * vstride + poff);
                        if (k < 3u && pos + 100u < sizeof(line))
                            pos += (size_t)snprintf(line + pos, sizeof(line) - pos, " v%u=(%g,%g,%g,%g)",
                                                    (unsigned)idx, pf[0], pf[1], pf[2], pf[3]);
                        if (pf[0] < mnx) mnx = pf[0]; if (pf[0] > mxx) mxx = pf[0];
                        if (pf[1] < mny) mny = pf[1]; if (pf[1] > mxy) mxy = pf[1];
                    }
                    pos += (size_t)snprintf(line + pos, sizeof(line) - pos, " posx=%g..%g posy=%g..%g pstride=%zu poff=%zu voff=%zu",
                                            mnx, mxx, mny, mxy, vstride, poff, vstreams[0].offset);
                } else {
                    pos += (size_t)snprintf(line + pos, sizeof(line) - pos, " nomap/stride=%zu", vstride);
                }
            }
            if (pos >= sizeof(line)) pos = sizeof(line) - 1u;
            line[pos] = 0;
            fprintf(stderr, "%s\n", line);
        }
    }
    /* gl1058/gl1059: raw dwords (first 192 bytes) and binding source of the UBO slots the
     * fixed_frag_lph_cph/luma_boost shaders read, plus the raw binding descriptor lists. */
    {
        static unsigned nm1058_ubo_dbg;
        if (nm1058_ubo_dbg < 1u) {
            nm1058_ubo_dbg++;
            fprintf(stderr, "nm-g1059: raw draw#%u flags=0x%x fsBufs=%u vsBufs=%u extraUbos=%u vbufs=%u vattrs=%u\n",
                    nm1058_this, bundle->flags, bundle->fs_buffer_count,
                    bundle->vs_buffer_count, bundle->extra_ubo_count,
                    bundle->vertex_binding_count, bundle->vertex_attr_count);
            if ((bundle->flags & NM_V2_DRAW_BUNDLE_FS_BUFFERS) && bundle->fs_buffers) {
                const uint32_t nb = bundle->fs_buffer_count > 8u ? 8u : bundle->fs_buffer_count;
                for (uint32_t i = 0; i < nb; i++) {
                    const NmV2BufferBindingDesc *bd = &bundle->fs_buffers[i];
                    fprintf(stderr, "nm-g1059: fsbuf[%u] idx=%u tok=%llu off=%llu size=%llu\n",
                            i, bd->index, (unsigned long long)bd->token_id,
                            (unsigned long long)bd->offset, (unsigned long long)bd->size_bytes);
                }
            }
            if ((bundle->flags & NM_V2_DRAW_BUNDLE_VS_BUFFERS) && bundle->vs_buffers) {
                const uint32_t nb = bundle->vs_buffer_count > 8u ? 8u : bundle->vs_buffer_count;
                for (uint32_t i = 0; i < nb; i++) {
                    const NmV2BufferBindingDesc *bd = &bundle->vs_buffers[i];
                    fprintf(stderr, "nm-g1059: vsbuf[%u] idx=%u tok=%llu off=%llu size=%llu\n",
                            i, bd->index, (unsigned long long)bd->token_id,
                            (unsigned long long)bd->offset, (unsigned long long)bd->size_bytes);
                }
            }
            if (bundle->extra_ubos) {
                const uint32_t nb = bundle->extra_ubo_count > 8u ? 8u : bundle->extra_ubo_count;
                for (uint32_t i = 0; i < nb; i++) {
                    const NmV2ShaderUboBinding *ub = &bundle->extra_ubos[i];
                    fprintf(stderr, "nm-g1059: xubo[%u] stage=%u idx=%u tok=%llu off=%llu size=%llu patch=%u\n",
                            i, ub->stage, ub->ubo_idx, (unsigned long long)ub->buf_id,
                            (unsigned long long)ub->offset, (unsigned long long)ub->size_bytes,
                            ub->patch_id);
                }
            }
            for (uint32_t us = 0u; us < 4u && us < 16u; us++) {
                char words[560];
                if (!fubufs[us]) {
                    fprintf(stderr, "nm-g1058: ubo draw#%u slot%u Z\n", nm1058_this, us);
                    continue;
                }
                nm_dbg_buf_dwords(fubuf_tok[us], futab[us].offset, words, sizeof(words));
                struct NmM1ResEntry ue;
                const size_t bsz = nm_m1_find_entry(fubuf_tok[us], &ue) ? (size_t)ue.size : 0u;
                struct rwa_buffer *urb = NULL;
                (void)nm_m1_find_res_info(fubuf_tok[us], NULL, &urb);
                void *rmap = (urb && g_nm_rwa.buffer_map) ? g_nm_rwa.buffer_map(urb) : NULL;
                fprintf(stderr, "nm-g1058: ubo draw#%u slot%u src=%s tok=%llu off=%zu size=%zu same=%d words=%s\n",
                        nm1058_this, us, fubuf_src[us] ? fubuf_src[us] : "-",
                        (unsigned long long)fubuf_tok[us], futab[us].offset, bsz,
                        (rmap && ue.ptr && rmap == ue.ptr) ? 1 : 0, words);
            }
            for (uint32_t us = 0u; us < 4u && us < 16u; us++) {
                if (!vubufs[us]) continue;
                char words[560];
                nm_dbg_buf_dwords(vubuf_tok[us], vutab[us].offset, words, sizeof(words));
                fprintf(stderr, "nm-g1059: vubo draw#%u slot%u src=%s tok=%llu off=%zu words=%s\n",
                        nm1058_this, us, vubuf_src[us] ? vubuf_src[us] : "-",
                        (unsigned long long)vubuf_tok[us], vutab[us].offset, words);
            }
            if (nm1058_ubo_dbg <= 2u) {
                for (uint32_t us = 0u; us < 4u; us++) {
                    if (!fubufs[us]) continue;
                    struct NmM1ResEntry e0;
                    if (!nm_m1_find_entry(fubuf_tok[us], &e0) || !e0.ptr ||
                        futab[us].offset >= e0.size) continue;
                    const uint8_t *p0 = (const uint8_t *)e0.ptr + futab[us].offset;
                    size_t lim = (size_t)(e0.size - futab[us].offset);
                    if (lim > 192u) lim = 192u;
                    int any = 0;
                    for (size_t q = 0; q + 4u <= lim; q += 4u) {
                        uint32_t v; memcpy(&v, p0 + q, 4u);
                        if (v) { any = 1; break; }
                    }
                    if (!any) {
                        char s[768];
                        nm1060_scan_nonzero(fubuf_tok[us], s, sizeof(s));
                        fprintf(stderr, "nm-g1060: scan draw#%u fslot%u off=%zu zero192: %s\n",
                                nm1058_this, us, futab[us].offset, s);
                    }
                }
                for (uint32_t us = 0u; us < 4u; us++) {
                    if (!vubufs[us]) continue;
                    struct NmM1ResEntry e0;
                    if (!nm_m1_find_entry(vubuf_tok[us], &e0) || !e0.ptr ||
                        vutab[us].offset >= e0.size) continue;
                    const uint8_t *p0 = (const uint8_t *)e0.ptr + vutab[us].offset;
                    size_t lim = (size_t)(e0.size - vutab[us].offset);
                    if (lim > 192u) lim = 192u;
                    int any = 0;
                    for (size_t q = 0; q + 4u <= lim; q += 4u) {
                        uint32_t v; memcpy(&v, p0 + q, 4u);
                        if (v) { any = 1; break; }
                    }
                    if (!any) {
                        char s[768];
                        nm1060_scan_nonzero(vubuf_tok[us], s, sizeof(s));
                        fprintf(stderr, "nm-g1060: scan draw#%u vslot%u off=%zu zero192: %s\n",
                                nm1058_this, us, vutab[us].offset, s);
                    }
                }
            }
        }
    }
    struct rwa_draw d;
    memset(&d, 0, sizeof(d));
    {
        static unsigned dbg_n;
        if (dbg_n < 6u) {
            dbg_n++;
            float cv[4] = {0, 0, 0, 0};
            if (!b->rp_drawn && b->rp.colors[0].load_action == NM_LOAD_ACTION_CLEAR)
                for (unsigned k = 0; k < 4u; k++)
                    memcpy(&cv[k], &b->rp.colors[0].clear_value[k], sizeof(float));
            const struct rwa_color_blend *cb0 = shape.color_blend_count > 0
                ? &shape.color_blend[0] : NULL;
            fprintf(stderr, "nm-g1054: draw#%u fs=%s vs=%s flags=0x%x rp=%ux%u mrt=%u load=%u store=%u "
                    "clear=%g,%g,%g,%g blend=%d src=%u dst=%u op=%u mask=0x%x draw=%u prim=%u idx=%d "
                    "vp=%g,%g,%gx%g sc=%d,%d,%dx%d tex=%u/%u samp=%u/%u fu=%u vu=%u ds=%d cached=%d "
                    "patch=%u sticky_ubo=%u\n",
                    dbg_n, fs_entry ? fs_entry : "?", vs_entry ? vs_entry : "?", bundle->flags,
                    b->rp.render_width, b->rp.render_height, ncol, b->rp.colors[0].load_action,
                    b->rp.colors[0].store_action,
                    cv[0], cv[1], cv[2], cv[3],
                    cb0 ? (int)cb0->blending_enabled : -1, cb0 ? cb0->source_rgb_blend_factor : 0u,
                    cb0 ? cb0->destination_rgb_blend_factor : 0u, cb0 ? cb0->rgb_blend_operation : 0u,
                    cb0 ? cb0->write_mask : 0u,
                    bundle->draw_count, bundle->draw_prim_type, is_indexed,
                    b->vp_x, b->vp_y, b->vp_w, b->vp_h,
                    b->has_scissor ? (int)b->sc_x : -1, b->has_scissor ? (int)b->sc_y : -1,
                    b->has_scissor ? (int)b->sc_w : -1, b->has_scissor ? (int)b->sc_h : -1,
                    nfstex, nvstex, nsamp, nvsamp, fu_count, vu_count,
                    b->depth_test_enable, cps ? 1 : 0, b->patch_count, b->sticky_ubo_count);
        }
    }
    d.depth_stencil = dsobj;
    d.color = (struct rwa_texture *const *)ctex;
    d.color_count = ncol;
    float clear_color[4];
    if (!b->rp_drawn && b->rp.colors[0].load_action == NM_LOAD_ACTION_CLEAR) {
        for (unsigned k = 0; k < 4u; k++)
            memcpy(&clear_color[k], &b->rp.colors[0].clear_value[k], sizeof(float));
        d.clear_color = clear_color;
    }
    d.primitive = bundle->draw_prim_type;
    d.vertex_start = is_indexed ? 0u : bundle->draw_vertex_start;
    d.vertex_count = bundle->draw_count;
    d.instance_count = bundle->draw_instance_count;
    d.base_instance = bundle->draw_base_instance;
    if (is_indexed) {
        d.index_buffer = index_rb;
        d.index_type = bundle->draw_index_type;
        d.index_buffer_offset = (size_t)bundle->draw_idx_offset;
        d.base_vertex = bundle->draw_vertex_offset;
    }
    float clear_depth = 0.0f;
    unsigned clear_stencil = b->rp.stencil_clear_value & 0xFFu;
    if (depth_tex) {
        d.depth = depth_tex;
        if (!b->rp_drawn && b->rp.depth_stencil.load_action == NM_LOAD_ACTION_CLEAR) {
            memcpy(&clear_depth, &b->rp.depth_stencil.clear_value[0], sizeof(clear_depth));
            d.clear_depth = &clear_depth;
        }
        if (!b->rp_drawn && nm_m1_fmt_has_stencil(depth_fmt)) {
            const uint32_t sf = b->rp.stencil_flags;
            const uint32_t sload = (sf & NM_V2_STENCIL_FLAG_HAS_ACTIONS)
                ? ((sf >> NM_V2_STENCIL_LOAD_SHIFT) & NM_V2_STENCIL_LOAD_MASK)
                : NM_LOAD_ACTION_DONT_CARE;
            if (sload == NM_LOAD_ACTION_CLEAR) d.clear_stencil = &clear_stencil;
        }
    }
    d.stencil_reference[0] = b->stencil_front_ref;
    d.stencil_reference[1] = b->stencil_back_ref;
    int32_t scissor[4];
    if (b->has_scissor) {
        scissor[0] = (int32_t)b->sc_x; scissor[1] = (int32_t)b->sc_y;
        scissor[2] = (int32_t)b->sc_w; scissor[3] = (int32_t)b->sc_h;
        d.scissor = scissor;
    }
    float viewport_rect[4];
    float viewport_depth_range[2];
    if (b->has_viewport) {
        viewport_rect[0] = b->vp_x;
        viewport_rect[1] = b->vp_y;
        viewport_rect[2] = b->vp_w;
        viewport_rect[3] = b->vp_h;
        d.viewport = viewport_rect;
        viewport_depth_range[0] = b->vp_zn;
        viewport_depth_range[1] = b->vp_zf;
        d.depth_range = viewport_depth_range;
    }
    if (nvstreams) {
        d.vertex_streams = vstreams;
        d.vertex_stream_count = nvstreams;
    }
    if (vu_count) {
        d.vertex.buffers = (struct rwa_buffer *const *)vubufs;
        d.vertex.buffer_count = vu_count;
        d.vertex_buffer_table = vutab;
        d.vertex_buffer_table_count = vu_count;
    }
    if (fu_count) {
        d.fragment.buffers = (struct rwa_buffer *const *)fubufs;
        d.fragment.buffer_count = fu_count;
        d.fragment_buffer_table = futab;
        d.fragment_buffer_table_count = fu_count;
    }
    if (nfstex) {
        d.fragment.textures = (void *const *)fstex;
        d.fragment.texture_count = nfstex;
    }
    if (nvstex) {
        d.vertex.textures = (struct rwa_texture *const *)vstex;
        d.vertex.texture_count = nvstex;
    }
    if (nsamp) {
        d.fragment.samplers = (struct rwa_sampler *const *)ssamp;
        d.fragment.sampler_count = nsamp;
    }
    if (nvsamp) {
        d.vertex.samplers = (struct rwa_sampler *const *)vsamp;
        d.vertex.sampler_count = nvsamp;
    }
    /* gl1071: refresh host-import (newBufferWithBytesNoCopy) mirrors of every buffer
     * token this draw binds, so the GPU sees the CPU's latest writes.
     * gl1074: nm_m1_sync_host_token only copies entries marked dirty by mark_cpu_written. */
    clock_gettime(CLOCK_MONOTONIC, &nm1074_sync0);
    if (g_nm_rwa.ok && g_nm_rwa.buffer_map) {
        for (uint32_t k = 0; k < 32u; k++) {
            if (fubuf_tok[k]) nm_m1_sync_host_token(fubuf_tok[k]);
            if (vubuf_tok[k]) nm_m1_sync_host_token(vubuf_tok[k]);
        }
        if (bundle->draw_idx_id) nm_m1_sync_host_token(bundle->draw_idx_id);
        {
            const NmV2VertexBindingDesc *vsync = NULL;
            uint32_t vsync_n = 0u;
            if ((bundle->flags & NM_V2_DRAW_BUNDLE_VERTEX_BUFFERS) != 0 &&
                bundle->vertex_binding_count && bundle->vertex_bindings) {
                vsync = bundle->vertex_bindings;
                vsync_n = bundle->vertex_binding_count;
            } else if (b->vb_count && b->vbs) {
                vsync = b->vbs;
                vsync_n = b->vb_count;
            }
            for (uint32_t k = 0; vsync && k < vsync_n && k < 16u; k++)
                if (vsync[k].token_id) nm_m1_sync_host_token(vsync[k].token_id);
        }
    }
    clock_gettime(CLOCK_MONOTONIC, &nm1074_sync1);
    clock_gettime(CLOCK_MONOTONIC, &nm1074_render0);
    const int rc = g_nm_rwa.render_draw(render, &d, why, sizeof(why));
    clock_gettime(CLOCK_MONOTONIC, &nm1074_render1);
    {
        static unsigned nm1074_draw_n;
        nm1074_draw_n++;
        if (nm1074_draw_n <= 64u || (nm1074_draw_n % 32u) == 0u) {
            fprintf(stderr, "nm-g1075: draw#%u rc=%d total=%llu head=%llu tex=%llu pre=%llu pso=%llu mid=%llu sync=%llu prep=%llu render=%llu fstex=%u vstex=%u\n",
                    nm1074_draw_n, rc, nm1075_us(&nm1074_t0, &nm1074_render1),
                    nm1075_us(&nm1074_t0, &nm1074_tex0),
                    nm1075_us(&nm1074_tex0, &nm1074_tex1),
                    nm1075_us(&nm1074_tex1, &nm1074_pso0),
                    nm1075_us(&nm1074_pso0, &nm1074_pso1),
                    nm1075_us(&nm1074_pso1, &nm1074_sync0),
                    nm1075_us(&nm1074_sync0, &nm1074_sync1),
                    nm1075_us(&nm1074_sync1, &nm1074_render0),
                    nm1075_us(&nm1074_render0, &nm1074_render1), nfstex, nvstex);
        }
    }
    /* gl1070: render belongs to the PSO cache; do not destroy it here. */
    if (dsobj) g_nm_rwa.depth_stencil_destroy(dsobj);
    nm_m1_destroy_samplers(ssamp, nsamp);
    nm_m1_destroy_samplers(vsamp, nvsamp);
    if (rc != 0) {
        static unsigned nm1050_diag_n;
        if (nm1050_diag_n < 4u) {
            nm1050_diag_n++;
            fprintf(stderr, "nm-g1050: render_draw failed vs=%s fs=%s fs_bufs=%u(flag=%u) extra_ubos=%u fu=%u vu=%u\n",
                    vs_entry ? vs_entry : "?", fs_entry ? fs_entry : "?",
                    (bundle->flags & NM_V2_DRAW_BUNDLE_FS_BUFFERS) ? bundle->fs_buffer_count : 0u,
                    (bundle->flags & NM_V2_DRAW_BUNDLE_FS_BUFFERS) ? 1u : 0u,
                    bundle->extra_ubo_count, fu_count, vu_count);
            if ((bundle->flags & NM_V2_DRAW_BUNDLE_FS_BUFFERS) && bundle->fs_buffers) {
                for (uint32_t di = 0; di < bundle->fs_buffer_count && di < 32u; di++) {
                    const NmV2BufferBindingDesc *bd = &bundle->fs_buffers[di];
                    fprintf(stderr, "nm-g1050: fs_buf[%u] idx=%u tok=%llu off=%llu size=%llu\n", di,
                            bd->index, (unsigned long long)bd->token_id,
                            (unsigned long long)bd->offset, (unsigned long long)bd->size_bytes);
                }
            }
            for (uint32_t di = 0; bundle->extra_ubos && di < bundle->extra_ubo_count && di < 16u; di++) {
                const NmV2ShaderUboBinding *ub = &bundle->extra_ubos[di];
                fprintf(stderr, "nm-g1050: extra_ubo[%u] stage=%u ubo_idx=%u buf_id=%llu off=%llu size=%llu\n", di,
                        ub->stage, ub->ubo_idx, (unsigned long long)ub->buf_id,
                        (unsigned long long)ub->offset, (unsigned long long)ub->size_bytes);
            }
            fprintf(stderr, "nm-g1050: fubufs:");
            for (uint32_t di = 0; di < 16u; di++) if (fubufs[di]) fprintf(stderr, " %u(off=%zu)", di, futab[di].offset);
            fprintf(stderr, " | vubufs:");
            for (uint32_t di = 0; di < 16u; di++) if (vubufs[di]) fprintf(stderr, " %u(off=%zu)", di, vutab[di].offset);
            fprintf(stderr, "\n");
        }
        nm_mali_error(di, "rwa_render_draw(%u verts prim=%u): %s", bundle->draw_count,
                      bundle->draw_prim_type, why[0] ? why : "failed");
        return NM_V2_ERR_BACKEND;
    }
    /* gl1058 diagnostic: read the colour attachment after the textured fixed_frag draw
     * (per pass draw#2: sequence 2/5/8) BEFORE the full-screen luma_boost_lph draw, so a
     * zero final readback can be attributed to the earlier draws vs. the boost/fetch pass. */
    if ((nm1058_this <= 12u) &&
        ncol > 0 && ctex[0] && g_nm_rwa.texture_read) {
        struct NmM1ResEntry ce;
        if (nm_m1_find_entry(b->rp.colors[0].token_id, &ce) && ce.tex && ce.width >= 512u &&
            ce.height >= 512u && nm_m1_fmt_bpp(ce.pixel_format) == 4u) {
            const uint32_t w = ce.width, h = ce.height;
            const size_t pitch = (size_t)w * 4u;
            uint8_t *tmp = (uint8_t *)malloc(pitch * (size_t)h);
            if (tmp) {
                char rwhy[160] = {};
                unsigned org[3] = {0u, 0u, 0u}, ext[3] = {w, h, 1u};
                if (g_nm_rwa.texture_read(ctex[0], 0u, 0u, org, ext, tmp, pitch, rwhy, sizeof(rwhy)) == 0) {
                    unsigned long long sum[4] = {0, 0, 0, 0}, nn = 0, maxa = 0, nz = 0;
                    for (uint32_t y = 0; y < h; y += 8u) {
                        const uint8_t *row = tmp + (size_t)y * pitch;
                        for (uint32_t x = 0; x < w; x += 8u) {
                            const uint8_t *q = row + (size_t)x * 4u;
                            sum[0] += q[0]; sum[1] += q[1]; sum[2] += q[2]; sum[3] += q[3];
                            if (q[3] > maxa) maxa = q[3];
                            if (q[0] | q[1] | q[2] | q[3]) nz++;
                            nn++;
                        }
                    }
                    const uint8_t *c = tmp + (size_t)(h / 2u) * pitch + (size_t)(w / 2u) * 4u;
                    const uint8_t *c00 = tmp + (size_t)4u * pitch + (size_t)4u * 4u;
                    const uint8_t *c10 = tmp + (size_t)4u * pitch + (size_t)(w - 5u) * 4u;
                    const uint8_t *c01 = tmp + (size_t)(h - 5u) * pitch + (size_t)4u * 4u;
                    const uint8_t *c11 = tmp + (size_t)(h - 5u) * pitch + (size_t)(w - 5u) * 4u;
                    fprintf(stderr, "nm-g1058: pre-luma draw#%u fs=%s rb mean=%llu,%llu,%llu,%llu maxA=%llu nz=%llu/%llu centre=%u,%u,%u,%u corners=%u,%u,%u,%u|%u,%u,%u,%u|%u,%u,%u,%u|%u,%u,%u,%u\n",
                            nm1058_this, fs_entry ? fs_entry : "?",
                            nn ? sum[0] / nn : 0ull, nn ? sum[1] / nn : 0ull,
                            nn ? sum[2] / nn : 0ull, nn ? sum[3] / nn : 0ull,
                            maxa, nz, nn, c[0], c[1], c[2], c[3],
                            c00[0], c00[1], c00[2], c00[3], c10[0], c10[1], c10[2], c10[3],
                            c01[0], c01[1], c01[2], c01[3], c11[0], c11[1], c11[2], c11[3]);
                } else {
                    fprintf(stderr, "nm-g1058: pre-luma draw#%u rb failed: %s\n",
                            nm1058_this, rwhy[0] ? rwhy : "?");
                }
                free(tmp);
            }
        }
    }
    /* gl1061 diagnostic: read the GPU texture 3 (not the CPU shadow) at three texels
     * right after the textured fixed_frag draws, to separate an upload fault from a
     * sampling/sampler fault. */
    if ((nm1058_this == 2u || nm1058_this == 5u || nm1058_this == 8u) &&
        fstex[3] && fstex_real[3] && g_nm_rwa.texture_read) {
        static unsigned nm1061_tg;
        if (nm1061_tg < 4u) {
            nm1061_tg++;
            struct NmM1ResEntry te;
            (void)nm_m1_find_entry(fstex_tok[3], &te);
            const uint32_t tw = te.width ? te.width : 194u;
            const uint32_t th = te.height ? te.height : 237u;
            const unsigned pts[3][2] = { {0u, 0u}, {tw / 2u, th / 2u}, {tw - 1u, th - 1u} };
            for (unsigned pi = 0; pi < 3u; pi++) {
                const unsigned org[3] = { pts[pi][0], pts[pi][1], 0u };
                const unsigned sz[3] = { 1u, 1u, 1u };
                uint8_t px[4] = { 0, 0, 0, 0 };
                char twhy[128] = {};
                if (g_nm_rwa.texture_read(fstex[3], 0u, 0u, org, sz, px, 4u,
                                          twhy, sizeof(twhy)) == 0)
                    fprintf(stderr, "nm-g1061: gputex3 draw#%u tok=%llu %ux%u pt=(%u,%u) px=%u,%u,%u,%u\n",
                            nm1058_this, (unsigned long long)fstex_tok[3], tw, th,
                            pts[pi][0], pts[pi][1], px[0], px[1], px[2], px[3]);
                else
                    fprintf(stderr, "nm-g1061: gputex3 draw#%u read failed: %s\n",
                            nm1058_this, twhy[0] ? twhy : "?");
            }
        }
    }
    b->rp_drawn = 1;
    (void)++g_nm_m1_fence;
    return NM_V2_OK;
}
int32_t nm_v2_batch_dispatch_compute_indirect_ex(NmV2CommandBatch *batch, uint64_t ind_id, uint32_t ind_gen, uint16_t ind_kind, uint16_t ind_flags, uint64_t ind_offset, uint32_t lx, uint32_t ly, uint32_t lz, uint32_t num_wg_constid, const uint64_t *bound_token_ids, const uint32_t *bound_token_gens, const uint16_t *bound_token_kinds, const uint64_t *bound_offsets, const uint32_t *bound_slots, uint32_t bound_count, const uint8_t *push_consts, uint32_t push_const_bytes, uint64_t scratch_id, uint32_t scratch_gen, uint16_t scratch_kind, uint16_t scratch_flags, uint64_t scratch_offset) { return 0; }
int32_t nm_v2_batch_dispatch_compute_indirect_ex2(NmV2CommandBatch *batch, uint64_t ind_id, uint32_t ind_gen, uint16_t ind_kind, uint16_t ind_flags, uint64_t ind_offset, uint32_t lx, uint32_t ly, uint32_t lz, uint32_t num_wg_constid, const uint64_t *bound_token_ids, const uint32_t *bound_token_gens, const uint16_t *bound_token_kinds, const uint64_t *bound_offsets, const uint32_t *bound_slots, const uint8_t *bound_is_write, uint32_t bound_count, const uint8_t *push_consts, uint32_t push_const_bytes, uint64_t scratch_id, uint32_t scratch_gen, uint16_t scratch_kind, uint16_t scratch_flags, uint64_t scratch_offset) { return 0; }
int32_t nm_v2_batch_barrier(NmV2CommandBatch *batch, uint32_t flush_cache, uint32_t invalidate_cache) {
    (void)flush_cache; (void)invalidate_cache;
    NmM1Batch *b = (NmM1Batch *)batch;
    if (!b || b->magic != NM_M1_BATCH_MAGIC) return NM_V2_ERR_INVALID_ARG;
    return nm_m1_flush_gpu() == 0 ? NM_V2_OK : NM_V2_ERR_BACKEND;
}
int32_t nm_v2_batch_barrier_scoped(NmV2CommandBatch *batch, uint32_t flush_cache, uint32_t invalidate_cache, uint32_t src_stages, uint32_t dst_stages, uint32_t res_hints) {
    (void)flush_cache; (void)invalidate_cache; (void)src_stages; (void)dst_stages; (void)res_hints;
    NmM1Batch *b = (NmM1Batch *)batch;
    if (!b || b->magic != NM_M1_BATCH_MAGIC) return NM_V2_ERR_INVALID_ARG;
    return nm_m1_flush_gpu() == 0 ? NM_V2_OK : NM_V2_ERR_BACKEND;
}
int32_t nm_v2_batch_set_depth_bias(NmV2CommandBatch *batch, float depth_bias, float slope_scale, float clamp, uint32_t depth_clip_clamp, uint32_t flags) {
    NmM1Batch *b = (NmM1Batch *)batch;
    if (!b || b->magic != NM_M1_BATCH_MAGIC) return NM_V2_ERR_INVALID_ARG;
    b->depth_bias = depth_bias;
    b->depth_slope_scale = slope_scale;
    b->depth_bias_clamp = clamp;
    b->depth_clip_clamp = depth_clip_clamp;
    b->depth_bias_flags = flags;
    return NM_V2_OK;
}
int32_t nm_v2_batch_blit_copy_buffer_to_texture(NmV2CommandBatch *batch, uint64_t src_id, uint32_t src_gen, uint16_t src_kind, uint16_t src_flags, uint64_t src_offset, uint32_t src_bpr, uint64_t dst_id, uint32_t dst_gen, uint16_t dst_kind, uint16_t dst_flags, uint64_t dst_tex_byte_offset, uint32_t dst_tex_w, uint32_t dst_tex_h, uint32_t dst_tex_stride, uint32_t origin_x, uint32_t origin_y, uint32_t copy_w, uint32_t copy_h) {
    (void)src_gen; (void)src_kind; (void)src_flags; (void)dst_gen; (void)dst_kind; (void)dst_flags;
    (void)dst_tex_w; (void)dst_tex_h;
    NmM1Batch *b = (NmM1Batch *)batch;
    struct NmV2DeviceInternal *di = b ? (struct NmV2DeviceInternal *)b->dev : NULL;
    if (!b || b->magic != NM_M1_BATCH_MAGIC) return NM_V2_ERR_INVALID_ARG;
    if (!copy_w || !copy_h) return NM_V2_OK;
    struct NmM1ResEntry se, de;
    if (!nm_m1_find_entry(src_id, &se) || !se.ptr) {
        nm_mali_error(di, "blit buffer->texture: source (token %llu) has no host bytes",
                      (unsigned long long)src_id);
        return NM_V2_ERR_INVALID_ARG;
    }
    if (!nm_m1_find_entry(dst_id, &de) || !de.tex || !de.ptr) {
        nm_mali_error(di, "blit buffer->texture: destination (token %llu) is not a Mali texture",
                      (unsigned long long)dst_id);
        return NM_V2_ERR_INVALID_ARG;
    }
    const uint32_t bpp = nm_m1_fmt_bpp(de.pixel_format);
    const uint64_t row_bytes = (uint64_t)copy_w * bpp;
    const uint64_t src_pitch = (uint64_t)src_bpr;
    const uint64_t dst_pitch = dst_tex_stride ? (uint64_t)dst_tex_stride
                                              : (uint64_t)(de.width ? de.width : copy_w) * bpp;
    if (src_pitch < row_bytes || dst_pitch < (uint64_t)origin_x * bpp + row_bytes) {
        nm_mali_error(di, "blit buffer->texture: bad pitch src=%llu dst=%llu row=%llu",
                      (unsigned long long)src_pitch, (unsigned long long)dst_pitch,
                      (unsigned long long)row_bytes);
        return NM_V2_ERR_INVALID_ARG;
    }
    if ((uint64_t)origin_x + copy_w > (uint64_t)de.width ||
        (uint64_t)origin_y + copy_h > (uint64_t)de.height ||
        (uint64_t)origin_x + copy_w > (uint64_t)(de.stride ? de.stride / bpp : de.width)) {
        nm_mali_error(di, "blit buffer->texture: region %u,%u %ux%u out of %ux%u bounds",
                      origin_x, origin_y, copy_w, copy_h, de.width, de.height);
        return NM_V2_ERR_INVALID_ARG;
    }
    const uint64_t src_span = (uint64_t)(copy_h - 1u) * src_pitch + row_bytes;
    if ((uint64_t)src_offset > se.size || src_span > se.size - (uint64_t)src_offset) {
        nm_mali_error(di, "blit buffer->texture: source span %llu at %llu past %llu",
                      (unsigned long long)src_span, (unsigned long long)src_offset,
                      (unsigned long long)se.size);
        return NM_V2_ERR_INVALID_ARG;
    }
    const uint64_t dst_last = dst_tex_byte_offset +
                              (uint64_t)(origin_y + copy_h - 1u) * dst_pitch +
                              (uint64_t)origin_x * bpp + row_bytes;
    if (dst_last > de.size) {
        nm_mali_error(di, "blit buffer->texture: destination end %llu past %llu",
                      (unsigned long long)dst_last, (unsigned long long)de.size);
        return NM_V2_ERR_INVALID_ARG;
    }
    if (dst_tex_byte_offset == 0 && g_nm_rwa.ok && g_nm_rwa.texture_write) {
        char why[200] = {};
        const unsigned origin[3] = {origin_x, origin_y, 0u};
        const unsigned size[3] = {copy_w, copy_h, 1u};
        if (g_nm_rwa.texture_write(de.tex, 0u, 0u, origin, size,
                                   (const uint8_t *)se.ptr + src_offset,
                                   (size_t)src_pitch, why, sizeof(why)) != 0) {
            nm_mali_error(di, "rwa_texture_write(blit buffer->texture): %s", why[0] ? why : "failed");
            return NM_V2_ERR_BACKEND;
        }
    }
    for (uint32_t y = 0; y < copy_h; y++) {
        const uint8_t *sp = (const uint8_t *)se.ptr + src_offset + (uint64_t)y * src_pitch;
        uint8_t *dp = (uint8_t *)de.ptr + dst_tex_byte_offset +
                      (uint64_t)(origin_y + y) * dst_pitch + (uint64_t)origin_x * bpp;
        memcpy(dp, sp, (size_t)row_bytes);
    }
    return NM_V2_OK;
}
int32_t nm_v2_batch_blit_copy_texture_to_buffer(NmV2CommandBatch *batch, uint64_t src_id, uint32_t src_gen, uint16_t src_kind, uint16_t src_flags, uint64_t src_tex_byte_offset, uint32_t src_tex_w, uint32_t src_tex_h, uint32_t src_tex_stride, uint32_t origin_x, uint32_t origin_y, uint32_t copy_w, uint32_t copy_h, uint64_t dst_id, uint32_t dst_gen, uint16_t dst_kind, uint16_t dst_flags, uint64_t dst_offset, uint32_t dst_bpr) {
    (void)src_gen; (void)src_kind; (void)src_flags; (void)dst_gen; (void)dst_kind; (void)dst_flags;
    (void)src_tex_w; (void)src_tex_h;
    NmM1Batch *b = (NmM1Batch *)batch;
    struct NmV2DeviceInternal *di = b ? (struct NmV2DeviceInternal *)b->dev : NULL;
    if (!b || b->magic != NM_M1_BATCH_MAGIC) return NM_V2_ERR_INVALID_ARG;
    if (!copy_w || !copy_h) return NM_V2_OK;
    struct NmM1ResEntry se, de;
    if (!nm_m1_find_entry(src_id, &se) || !se.tex || !se.ptr) {
        nm_mali_error(di, "blit texture->buffer: source (token %llu) is not a Mali texture",
                      (unsigned long long)src_id);
        return NM_V2_ERR_INVALID_ARG;
    }
    if (!nm_m1_find_entry(dst_id, &de) || !de.ptr) {
        nm_mali_error(di, "blit texture->buffer: destination (token %llu) has no host bytes",
                      (unsigned long long)dst_id);
        return NM_V2_ERR_INVALID_ARG;
    }
    const uint32_t bpp = nm_m1_fmt_bpp(se.pixel_format);
    const uint64_t row_bytes = (uint64_t)copy_w * bpp;
    const uint64_t src_pitch = src_tex_stride ? (uint64_t)src_tex_stride
                                              : (uint64_t)(se.width ? se.width : copy_w) * bpp;
    const uint64_t dst_pitch = dst_bpr ? (uint64_t)dst_bpr : row_bytes;
    if (dst_pitch < row_bytes) {
        nm_mali_error(di, "blit texture->buffer: destination pitch %llu < row %llu",
                      (unsigned long long)dst_pitch, (unsigned long long)row_bytes);
        return NM_V2_ERR_INVALID_ARG;
    }
    if ((uint64_t)origin_x + copy_w > (uint64_t)se.width ||
        (uint64_t)origin_y + copy_h > (uint64_t)se.height) {
        nm_mali_error(di, "blit texture->buffer: source region %u,%u %ux%u out of %ux%u bounds",
                      origin_x, origin_y, copy_w, copy_h, se.width, se.height);
        return NM_V2_ERR_INVALID_ARG;
    }
    const uint64_t dst_span = (uint64_t)(copy_h - 1u) * dst_pitch + row_bytes;
    if ((uint64_t)dst_offset > de.size || dst_span > de.size - (uint64_t)dst_offset) {
        nm_mali_error(di, "blit texture->buffer: destination span %llu at %llu past %llu",
                      (unsigned long long)dst_span, (unsigned long long)dst_offset,
                      (unsigned long long)de.size);
        return NM_V2_ERR_INVALID_ARG;
    }
    if (src_tex_byte_offset == 0 && g_nm_rwa.ok && g_nm_rwa.texture_read) {
        nm_m1_upload_attachment(&se);
        char why[200] = {};
        const unsigned origin[3] = {origin_x, origin_y, 0u};
        const unsigned size[3] = {copy_w, copy_h, 1u};
        if (g_nm_rwa.texture_read(se.tex, 0u, 0u, origin, size,
                                  (uint8_t *)de.ptr + dst_offset, (size_t)dst_pitch,
                                  why, sizeof(why)) != 0) {
            nm_mali_error(di, "rwa_texture_read(blit texture->buffer): %s", why[0] ? why : "failed");
            return NM_V2_ERR_BACKEND;
        }
        return NM_V2_OK;
    }
    for (uint32_t y = 0; y < copy_h; y++) {
        const uint8_t *sp = (const uint8_t *)se.ptr + src_tex_byte_offset +
                            (uint64_t)(origin_y + y) * src_pitch + (uint64_t)origin_x * bpp;
        uint8_t *dp = (uint8_t *)de.ptr + dst_offset + (uint64_t)y * dst_pitch;
        memcpy(dp, sp, (size_t)row_bytes);
    }
    return NM_V2_OK;
}
