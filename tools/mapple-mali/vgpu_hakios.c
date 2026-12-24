// SPDX-License-Identifier: GPL-3.0-or-later
// vgpu_hakios.c: vgpu_backend implementation bridging open-mapple/mapple_gpu_mali
// onto HakiOS's existing HakiosMali IOUserClient (drivers/gpu/mali/hakios.mali.cpp)
// with zero kernel modifications.
#include "vgpu.h"
#include "iokit_compat.h"
#include <errno.h>
#include <pthread.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <mach/mach_time.h>
#include <CoreFoundation/CoreFoundation.h>
#include <IOSurface/IOSurfaceRef.h>

/* HakiosMali IOUserClient selectors (drivers/gpu/mali/hakios.mali.cpp) */
enum {
    HK_DRM_GEM_CLOSE        = 0x09,
    HK_PANFROST_SUBMIT      = 0x40,
    HK_PANFROST_WAIT_BO     = 0x41,
    HK_PANFROST_CREATE_BO   = 0x42,
    HK_PANFROST_MMAP_BO     = 0x43,
    HK_PANFROST_GET_PARAM   = 0x44,
    HK_PANFROST_GET_BO_OFF  = 0x45,
    HK_PANFROST_MADVISE     = 0x48,
    HK_MALI_WRITTEN         = 0x79,
    HK_MALI_SYNC            = 0x7a,
    HK_MALI_USER_MEMORY     = 0x7b,
    HK_MALI_SURFACE_SEQ     = 0x7c,
    HK_MALI_WAIT            = 0x7d,
    HK_MALI_SURFACE         = 0x7e,
};

struct hk_drm_gem_close { uint32_t handle, pad; };
struct hk_drm_panfrost_submit {
    uint64_t jc;
    uint64_t in_syncs;
    uint32_t in_sync_count;
    uint32_t out_sync;
    uint64_t bo_handles;
    uint32_t bo_handle_count;
    uint32_t requirements;
};
struct hk_drm_panfrost_wait_bo { uint32_t handle, pad; int64_t timeout_ns; };
struct hk_drm_panfrost_create_bo { uint32_t size, flags, handle, pad; uint64_t offset; };
struct hk_drm_panfrost_mmap_bo { uint32_t handle, flags; uint64_t offset; };
struct hk_drm_panfrost_get_param { uint32_t param, pad; uint64_t value; };
struct hk_drm_panfrost_get_bo_offset { uint32_t handle, pad; uint64_t offset; };
struct hk_drm_panfrost_madvise { uint32_t handle, madv, retained; };
struct hk_mali_surface {
    uint32_t surface, handle;
    uint64_t size;
    uint32_t offset, rowBytes, width, height, pixelFormat, planes;
};
struct hk_mali_user_memory { uint64_t address, size; uint32_t handle, flags; };
struct hk_mali_sync { uint32_t handle, flags; uint64_t offset, size; };
struct hk_mali_written { uint32_t handle, surface; };
struct hk_mali_wait { uint64_t seq; int64_t timeout_ns; };

#define HK_MAX_BOS      4096
#define HK_MAX_SYNCOBJS 512

struct hk_bo_info {
    bool active;
    bool imported;
    bool is_userptr;
    uint32_t create_flags;
    uint32_t surface_id;
    uint64_t gpu_va;
    uint64_t size;
    uint64_t last_seq;
    uint32_t plane_offset;
};

struct hk_syncobj {
    bool active;
    bool signaled;
    uint64_t seq;
};

typedef struct {
    io_connect_t conn;
    pthread_mutex_t lock;
    struct { mach_vm_address_t addr; uint32_t type; } *maps;
    size_t mapCount, mapCap;
    struct hk_bo_info bos[HK_MAX_BOS + 1];
    struct hk_syncobj syncs[HK_MAX_SYNCOBJS + 1];
} HakiosConn;

static int errno_for(kern_return_t kr)
{
    switch (kr) {
    case kIOReturnSuccess: return 0;
    case kIOReturnNoMemory: case kIOReturnNoResources: return -ENOMEM;
    case kIOReturnBadArgument: return -EINVAL;
    case kIOReturnNotPrivileged: case kIOReturnNotPermitted: return -EPERM;
    case kIOReturnNotFound: case kIOReturnNoDevice: return -ENOENT;
    case kIOReturnTimeout: return -ETIME;
    case kIOReturnBusy: return -EBUSY;
    case kIOReturnUnsupported: return -ENOTSUP;
    case kIOReturnAborted: return -EINTR;
    default: return -EIO;
    }
}

static int hk_call(io_connect_t conn, uint32_t sel, void *buf, size_t sz)
{
    size_t out = sz;
    return errno_for(IOConnectCallStructMethod(conn, sel, buf, sz, buf, &out));
}

static int64_t abs_mono_to_rel_ns(int64_t abs_ns)
{
    if (abs_ns <= 0) return 0;
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    int64_t now = (int64_t)ts.tv_sec * 1000000000LL + (int64_t)ts.tv_nsec;
    if (abs_ns <= now) return 0;
    int64_t diff = abs_ns - now;
    return diff > 10000000000LL ? 10000000000LL : diff;
}

static int hakios_open(void **out)
{
    io_service_t svc = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("HakiosMali"));
    if (!svc) return -ENODEV;
    io_connect_t conn = MACH_PORT_NULL;
    kern_return_t kr = IOServiceOpen(svc, mach_task_self(), 0, &conn);
    IOObjectRelease(svc);
    if (kr != kIOReturnSuccess) return errno_for(kr);
    HakiosConn *c = calloc(1, sizeof *c);
    if (!c) { IOServiceClose(conn); return -ENOMEM; }
    c->conn = conn;
    pthread_mutex_init(&c->lock, NULL);
    *out = c;
    return 0;
}

static void hakios_close(void *conn)
{
    HakiosConn *c = conn;
    if (!c) return;
    IOServiceClose(c->conn);
    pthread_mutex_destroy(&c->lock);
    free(c->maps);
    free(c);
}

static int hakios_ioctl(void *conn, enum vgpu_selector sel, void *arg, size_t size)
{
    HakiosConn *c = conn;
    (void)size;

    switch (sel) {
    case VGPU_SEL_GET_VERSION: {
        struct vgpu_version *v = arg;
        struct hk_drm_panfrost_get_param p0 = { .param = 0 }, p1 = { .param = 1 };
        (void)hk_call(c->conn, HK_PANFROST_GET_PARAM, &p0, sizeof p0);
        (void)hk_call(c->conn, HK_PANFROST_GET_PARAM, &p1, sizeof p1);
        memset(v, 0, sizeof *v);
        v->major = VGPU_UAPI_MAJOR;
        v->minor = 0; /* baseline synchronous uapi: no completion page / submit batch required */
        v->gpu_id = (uint32_t)((p0.value << 16) | (p1.value & 0xffffu));
        v->page_size = (uint32_t)getpagesize();
        snprintf(v->name, sizeof v->name, "Mali-G76 MC12");
        return 0;
    }

    case VGPU_SEL_GET_PARAM: {
        struct vgpu_get_param *p = arg;
        if (p->param == VGPU_PARAM_SELECTED_COHERENCY) {
            p->value = VGPU_COHERENCY_NONE;
            return 0;
        }
        if (p->param == VGPU_PARAM_ALLOWED_JM_CTX_PRIORITIES) {
            p->value = 0x3;
            return 0;
        }
        if (p->param == VGPU_PARAM_SYSTEM_TIMESTAMP) {
            p->value = mach_absolute_time();
            return 0;
        }
        if (p->param == VGPU_PARAM_SYSTEM_TIMESTAMP_FREQUENCY) {
            mach_timebase_info_data_t tb;
            mach_timebase_info(&tb);
            p->value = tb.numer ? (1000000000ull * tb.denom) / tb.numer : 24000000ull;
            return 0;
        }
        struct hk_drm_panfrost_get_param req = { .param = p->param, .pad = 0, .value = 0 };
        int r = hk_call(c->conn, HK_PANFROST_GET_PARAM, &req, sizeof req);
        if (r == 0) p->value = req.value;
        return r;
    }

    case VGPU_SEL_CREATE_BO: {
        struct vgpu_create_bo *b = arg;
        struct hk_drm_panfrost_create_bo req = {
            .size = b->size,
            .flags = b->flags & (VGPU_BO_NOEXEC | VGPU_BO_HEAP),
            .handle = 0,
            .pad = 0,
            .offset = 0,
        };
        int r = hk_call(c->conn, HK_PANFROST_CREATE_BO, &req, sizeof req);
        if (r != 0) return r;
        b->handle = req.handle;
        b->offset = req.offset;
        if (req.handle > 0 && req.handle <= HK_MAX_BOS) {
            pthread_mutex_lock(&c->lock);
            c->bos[req.handle] = (struct hk_bo_info){
                .active = true,
                .imported = false,
                .create_flags = b->flags,
                .gpu_va = req.offset,
                .plane_offset = 0,
            };
            pthread_mutex_unlock(&c->lock);
        }
        return 0;
    }

    case VGPU_SEL_MMAP_BO: {
        struct vgpu_mmap_bo *m = arg;
        struct hk_drm_panfrost_mmap_bo req = { .handle = m->handle, .flags = m->flags, .offset = 0 };
        int r = hk_call(c->conn, HK_PANFROST_MMAP_BO, &req, sizeof req);
        if (r != 0) return r;
        /* HakiosMali expects memoryType == handle in IOConnectMapMemory64 */
        m->offset = (uint64_t)m->handle;
        return 0;
    }

    case VGPU_SEL_GET_BO_OFFSET: {
        struct vgpu_get_bo_offset *o = arg;
        if (o->handle > 0 && o->handle <= HK_MAX_BOS) {
            pthread_mutex_lock(&c->lock);
            if (c->bos[o->handle].active && c->bos[o->handle].gpu_va != 0) {
                o->offset = c->bos[o->handle].gpu_va + c->bos[o->handle].plane_offset;
                pthread_mutex_unlock(&c->lock);
                return 0;
            }
            pthread_mutex_unlock(&c->lock);
        }
        struct hk_drm_panfrost_get_bo_offset req = { .handle = o->handle, .pad = 0, .offset = 0 };
        int r = hk_call(c->conn, HK_PANFROST_GET_BO_OFF, &req, sizeof req);
        if (r == 0) o->offset = req.offset;
        return r;
    }

    case VGPU_SEL_GEM_CLOSE: {
        struct vgpu_gem_close *g = arg;
        if (g->handle > 0 && g->handle <= HK_MAX_BOS) {
            pthread_mutex_lock(&c->lock);
            memset(&c->bos[g->handle], 0, sizeof c->bos[g->handle]);
            pthread_mutex_unlock(&c->lock);
        }
        struct hk_drm_gem_close req = { .handle = g->handle, .pad = 0 };
        return hk_call(c->conn, HK_DRM_GEM_CLOSE, &req, sizeof req);
    }

    case VGPU_SEL_IMPORT_IOSURFACE: {
        struct vgpu_import_iosurface *imp = arg;
        struct hk_mali_surface req;
        memset(&req, 0, sizeof req);
        req.surface = imp->surface_id;
        int r = hk_call(c->conn, HK_MALI_SURFACE, &req, sizeof req);
        if (r != 0 || req.handle == 0) return r ? r : -ENOENT;

        struct hk_drm_panfrost_get_bo_offset off = { .handle = req.handle, .pad = 0, .offset = 0 };
        r = hk_call(c->conn, HK_PANFROST_GET_BO_OFF, &off, sizeof off);
        if (r != 0 || off.offset == 0) return r ? r : -EIO;

        uint32_t plane_off = req.offset;
        uint32_t bpr = req.rowBytes;
        uint32_t w = req.width;
        uint32_t h = req.height;
        uint64_t sz = req.size;

        if (imp->plane > 0) {
            IOSurfaceRef surf = IOSurfaceLookup(imp->surface_id);
            if (surf) {
                const uint8_t *base0 = (const uint8_t *)IOSurfaceGetBaseAddress(surf);
                const uint8_t *baseP = (const uint8_t *)IOSurfaceGetBaseAddressOfPlane(surf, imp->plane);
                if (base0 && baseP && baseP >= base0) {
                    plane_off = (uint32_t)(baseP - base0);
                }
                size_t pbpr = IOSurfaceGetBytesPerRowOfPlane(surf, imp->plane);
                size_t pw = IOSurfaceGetWidthOfPlane(surf, imp->plane);
                size_t ph = IOSurfaceGetHeightOfPlane(surf, imp->plane);
                if (pbpr) bpr = (uint32_t)pbpr;
                if (pw) w = (uint32_t)pw;
                if (ph) h = (uint32_t)ph;
                CFRelease(surf);
            }
        }
        if (sz > plane_off) sz -= plane_off;

        imp->handle = req.handle;
        imp->offset = off.offset + plane_off;
        imp->size = sz;
        imp->bytes_per_row = bpr;
        imp->pixel_format = req.pixelFormat;
        imp->width = w;
        imp->height = h;

        if (req.handle <= HK_MAX_BOS) {
            pthread_mutex_lock(&c->lock);
            c->bos[req.handle] = (struct hk_bo_info){
                .active = true,
                .imported = true,
                .is_userptr = false,
                .create_flags = VGPU_BO_NOEXEC,
                .surface_id = imp->surface_id,
                .gpu_va = off.offset,
                .size = sz,
                .last_seq = 0,
                .plane_offset = plane_off,
            };
            pthread_mutex_unlock(&c->lock);
        }
        return 0;
    }

    case VGPU_SEL_IMPORT_USERPTR: {
        struct vgpu_import_userptr *u = arg;
        struct hk_mali_user_memory req = {
            .address = u->addr,
            .size = u->size,
            .handle = 0,
            .flags = 0,
        };
        int r = hk_call(c->conn, HK_MALI_USER_MEMORY, &req, sizeof req);
        if (r != 0 || req.handle == 0) return r ? r : -ENOMEM;

        struct hk_drm_panfrost_get_bo_offset off = { .handle = req.handle, .pad = 0, .offset = 0 };
        r = hk_call(c->conn, HK_PANFROST_GET_BO_OFF, &off, sizeof off);
        if (r != 0 || off.offset == 0) {
            struct hk_drm_gem_close cl = { .handle = req.handle, .pad = 0 };
            (void)hk_call(c->conn, HK_DRM_GEM_CLOSE, &cl, sizeof cl);
            return r ? r : -EIO;
        }
        u->handle = req.handle;
        u->offset = off.offset;
        if (req.handle <= HK_MAX_BOS) {
            pthread_mutex_lock(&c->lock);
            c->bos[req.handle] = (struct hk_bo_info){
                .active = true,
                .imported = true,
                .is_userptr = true,
                .create_flags = VGPU_BO_NOEXEC,
                .surface_id = 0,
                .gpu_va = off.offset,
                .size = u->size,
                .last_seq = 0,
                .plane_offset = 0,
            };
            pthread_mutex_unlock(&c->lock);
        }
        return 0;
    }

    case VGPU_SEL_SYNC_BO: {
        struct vgpu_sync_bo *sb = arg;
        const struct vgpu_bo_sync_op *ops = (const struct vgpu_bo_sync_op *)(uintptr_t)sb->ops;
        if (!ops && sb->op_count) return -EINVAL;
        for (uint32_t i = 0; i < sb->op_count; i++) {
            struct hk_mali_sync req = {
                .handle = ops[i].handle,
                .flags = 0,
                .offset = ops[i].offset,
                .size = ops[i].size,
            };
            (void)hk_call(c->conn, HK_MALI_SYNC, &req, sizeof req);
        }
        return 0;
    }

    case VGPU_SEL_SUBMIT: {
        struct vgpu_submit *s = arg;
        /* HakiosMali::submit() skips userptr BOs (cached user memory); clean their
         * CPU D-cache lines to DRAM before the non-coherent Mali-G76 reads them. */
        const uint32_t *hs = (const uint32_t *)(uintptr_t)s->bo_handles;
        uint32_t up_handles[64];
        uint64_t up_sizes[64];
        uint32_t up_count = 0;
        if (hs && s->bo_handle_count > 0) {
            pthread_mutex_lock(&c->lock);
            for (uint32_t i = 0; i < s->bo_handle_count; i++) {
                uint32_t h = hs[i] & ~0xc0000000u; /* strip kMaliSubmitWritten / kMaliSubmitSampled */
                if (h > 0 && h <= HK_MAX_BOS && c->bos[h].active && c->bos[h].is_userptr && c->bos[h].size > 0) {
                    if (up_count < 64) {
                        up_handles[up_count] = h;
                        up_sizes[up_count] = c->bos[h].size;
                        up_count++;
                    }
                }
            }
            pthread_mutex_unlock(&c->lock);
            for (uint32_t i = 0; i < up_count; i++) {
                struct hk_mali_sync sy = {
                    .handle = up_handles[i],
                    .flags = 0,
                    .offset = 0,
                    .size = up_sizes[i],
                };
                (void)hk_call(c->conn, HK_MALI_SYNC, &sy, sizeof sy);
            }
        }
        struct hk_drm_panfrost_submit req;
        memset(&req, 0, sizeof req);
        req.jc = s->jc;
        req.bo_handles = s->bo_handles;
        req.bo_handle_count = s->bo_handle_count;
        req.requirements = s->requirements;
        int r = hk_call(c->conn, HK_PANFROST_SUBMIT, &req, sizeof req);
        if (r != 0) return r;
        uint64_t seq = req.jc;
        s->seq = (uint32_t)seq;
        if (up_count > 0 && seq != 0) {
            pthread_mutex_lock(&c->lock);
            for (uint32_t i = 0; i < up_count; i++) {
                uint32_t h = up_handles[i];
                if (c->bos[h].active && c->bos[h].is_userptr)
                    c->bos[h].last_seq = seq;
            }
            pthread_mutex_unlock(&c->lock);
        }
        if (s->out_sync > 0 && s->out_sync <= HK_MAX_SYNCOBJS) {
            pthread_mutex_lock(&c->lock);
            if (c->syncs[s->out_sync].active) {
                c->syncs[s->out_sync].seq = seq;
                c->syncs[s->out_sync].signaled = (seq == 0);
            }
            pthread_mutex_unlock(&c->lock);
        }
        return 0;
    }

    case VGPU_SEL_WAIT_BO: {
        struct vgpu_wait_bo *w = arg;
        struct hk_drm_panfrost_wait_bo req = {
            .handle = w->handle,
            .pad = 0,
            .timeout_ns = abs_mono_to_rel_ns(w->timeout_ns),
        };
        int r = hk_call(c->conn, HK_PANFROST_WAIT_BO, &req, sizeof req);
        if (r == 0 && w->handle > 0 && w->handle <= HK_MAX_BOS) {
            uint64_t up_sz = 0;
            pthread_mutex_lock(&c->lock);
            if (c->bos[w->handle].active && c->bos[w->handle].is_userptr && c->bos[w->handle].last_seq != 0) {
                up_sz = c->bos[w->handle].size;
                c->bos[w->handle].last_seq = 0;
            }
            pthread_mutex_unlock(&c->lock);
            if (up_sz > 0) {
                struct hk_mali_sync sy = { .handle = w->handle, .flags = 0, .offset = 0, .size = up_sz };
                (void)hk_call(c->conn, HK_MALI_SYNC, &sy, sizeof sy);
            }
        }
        return r;
    }

    case VGPU_SEL_MADVISE: {
        struct vgpu_madvise *m = arg;
        struct hk_drm_panfrost_madvise req = { .handle = m->handle, .madv = m->madv, .retained = 0 };
        int r = hk_call(c->conn, HK_PANFROST_MADVISE, &req, sizeof req);
        if (r == 0) m->retained = req.retained;
        return r;
    }

    case VGPU_SEL_SYNCOBJ_CREATE: {
        struct vgpu_syncobj_create *sc = arg;
        pthread_mutex_lock(&c->lock);
        uint32_t h = 0;
        for (uint32_t i = 1; i <= HK_MAX_SYNCOBJS; i++) {
            if (!c->syncs[i].active) {
                c->syncs[i].active = true;
                c->syncs[i].signaled = (sc->flags & VGPU_SYNCOBJ_CREATE_SIGNALED) != 0;
                c->syncs[i].seq = 0;
                h = i;
                break;
            }
        }
        pthread_mutex_unlock(&c->lock);
        if (!h) return -ENOMEM;
        sc->handle = h;
        return 0;
    }

    case VGPU_SEL_SYNCOBJ_DESTROY: {
        struct vgpu_syncobj_destroy *sd = arg;
        if (sd->handle == 0 || sd->handle > HK_MAX_SYNCOBJS) return -ENOENT;
        pthread_mutex_lock(&c->lock);
        c->syncs[sd->handle] = (struct hk_syncobj){0};
        pthread_mutex_unlock(&c->lock);
        return 0;
    }

    case VGPU_SEL_SYNCOBJ_RESET: {
        struct vgpu_syncobj_array *sa = arg;
        const uint32_t *hs = (const uint32_t *)(uintptr_t)sa->handles;
        pthread_mutex_lock(&c->lock);
        for (uint32_t i = 0; i < sa->count_handles; i++) {
            if (hs[i] > 0 && hs[i] <= HK_MAX_SYNCOBJS && c->syncs[hs[i]].active) {
                c->syncs[hs[i]].signaled = false;
                c->syncs[hs[i]].seq = 0;
            }
        }
        pthread_mutex_unlock(&c->lock);
        return 0;
    }

    case VGPU_SEL_SYNCOBJ_SIGNAL: {
        struct vgpu_syncobj_array *sa = arg;
        const uint32_t *hs = (const uint32_t *)(uintptr_t)sa->handles;
        pthread_mutex_lock(&c->lock);
        for (uint32_t i = 0; i < sa->count_handles; i++) {
            if (hs[i] > 0 && hs[i] <= HK_MAX_SYNCOBJS && c->syncs[hs[i]].active) {
                c->syncs[hs[i]].signaled = true;
                c->syncs[hs[i]].seq = 0;
            }
        }
        pthread_mutex_unlock(&c->lock);
        return 0;
    }

    case VGPU_SEL_SYNCOBJ_TRANSFER: {
        struct vgpu_syncobj_transfer *st = arg;
        if (st->src == 0 || st->src > HK_MAX_SYNCOBJS || st->dst == 0 || st->dst > HK_MAX_SYNCOBJS)
            return -ENOENT;
        pthread_mutex_lock(&c->lock);
        if (c->syncs[st->src].active && c->syncs[st->dst].active) {
            c->syncs[st->dst].seq = c->syncs[st->src].seq;
            c->syncs[st->dst].signaled = c->syncs[st->src].signaled;
        }
        pthread_mutex_unlock(&c->lock);
        return 0;
    }

    case VGPU_SEL_SYNCOBJ_WAIT: {
        struct vgpu_syncobj_wait *sw = arg;
        const uint32_t *hs = (const uint32_t *)(uintptr_t)sw->handles;
        if (!hs || sw->count_handles == 0) return 0;
        uint64_t max_seq = 0;
        bool any_signaled = false;
        uint32_t first_sig = 0;

        pthread_mutex_lock(&c->lock);
        for (uint32_t i = 0; i < sw->count_handles; i++) {
            uint32_t h = hs[i];
            if (h == 0 || h > HK_MAX_SYNCOBJS || !c->syncs[h].active) continue;
            if (c->syncs[h].signaled) {
                if (!any_signaled) { any_signaled = true; first_sig = i; }
            } else if (c->syncs[h].seq > max_seq) {
                max_seq = c->syncs[h].seq;
            }
        }
        pthread_mutex_unlock(&c->lock);

        if (!(sw->flags & VGPU_SYNCOBJ_WAIT_ALL) && any_signaled) {
            sw->first_signaled = first_sig;
            return 0;
        }
        if (max_seq != 0) {
            struct hk_mali_wait w = {
                .seq = max_seq,
                .timeout_ns = abs_mono_to_rel_ns(sw->timeout_nsec),
            };
            int r = hk_call(c->conn, HK_MALI_WAIT, &w, sizeof w);
            if (r != 0) return r;
            uint32_t inv_h[64];
            uint64_t inv_sz[64];
            uint32_t inv_n = 0;
            pthread_mutex_lock(&c->lock);
            for (uint32_t i = 0; i < sw->count_handles; i++) {
                uint32_t h = hs[i];
                if (h > 0 && h <= HK_MAX_SYNCOBJS && c->syncs[h].active &&
                    c->syncs[h].seq != 0 && c->syncs[h].seq <= max_seq) {
                    c->syncs[h].signaled = true;
                    c->syncs[h].seq = 0;
                }
            }
            for (uint32_t h = 1; h <= HK_MAX_BOS && inv_n < 64; h++) {
                if (c->bos[h].active && c->bos[h].is_userptr &&
                    c->bos[h].last_seq != 0 && c->bos[h].last_seq <= max_seq) {
                    inv_h[inv_n] = h;
                    inv_sz[inv_n] = c->bos[h].size;
                    c->bos[h].last_seq = 0;
                    inv_n++;
                }
            }
            pthread_mutex_unlock(&c->lock);
            for (uint32_t i = 0; i < inv_n; i++) {
                struct hk_mali_sync sy = { .handle = inv_h[i], .flags = 0, .offset = 0, .size = inv_sz[i] };
                (void)hk_call(c->conn, HK_MALI_SYNC, &sy, sizeof sy);
            }
            sw->first_signaled = 0;
            return 0;
        }
        if (any_signaled) {
            sw->first_signaled = first_sig;
            return 0;
        }
        return -ETIME;
    }

    case VGPU_SEL_QUERY_BO_INFO: {
        struct vgpu_query_bo_info *q = arg;
        q->extra_flags = 0;
        q->create_flags = 0;
        if (q->handle > 0 && q->handle <= HK_MAX_BOS) {
            pthread_mutex_lock(&c->lock);
            if (c->bos[q->handle].active) {
                q->extra_flags = c->bos[q->handle].imported ? VGPU_BO_IS_IMPORTED : 0;
                q->create_flags = c->bos[q->handle].create_flags;
            }
            pthread_mutex_unlock(&c->lock);
        }
        return 0;
    }

    case VGPU_SEL_JM_CTX_CREATE: {
        struct vgpu_jm_ctx *ctx = arg;
        ctx->handle = 1;
        return 0;
    }

    case VGPU_SEL_JM_CTX_DESTROY:
        return 0;

    case VGPU_SEL_SURFACE_DAMAGE: {
        struct vgpu_surface_damage *sd = arg;
        const struct vgpu_damage_rect *rects = (const struct vgpu_damage_rect *)(uintptr_t)sd->rects;
        if (!rects || sd->count == 0) return 0;
        uint32_t n = sd->count > 16 ? 16 : sd->count;
        uint32_t hs[16], sids[16];
        uint32_t matched = 0;
        pthread_mutex_lock(&c->lock);
        for (uint32_t i = 0; i < n; i++) {
            uint32_t sid = rects[i].surface_id;
            if (!sid) continue;
            for (uint32_t h = 1; h <= HK_MAX_BOS; h++) {
                if (c->bos[h].active && c->bos[h].imported && !c->bos[h].is_userptr && c->bos[h].surface_id == sid) {
                    hs[matched] = h;
                    sids[matched] = sid;
                    matched++;
                    break;
                }
            }
        }
        pthread_mutex_unlock(&c->lock);
        for (uint32_t i = 0; i < matched; i++) {
            struct hk_mali_written wr = { .handle = hs[i], .surface = sids[i] };
            (void)hk_call(c->conn, HK_MALI_WRITTEN, &wr, sizeof wr);
        }
        return 0;
    }

    case VGPU_SEL_SUBMIT_BATCH:
    case VGPU_SEL_SURFACE_PROMISE:
    default:
        return -ENOTSUP;
    }
}

static void *hakios_mmap(void *conn, uint64_t token, size_t size)
{
    HakiosConn *c = conn;
    mach_vm_address_t addr = 0;
    mach_vm_size_t len = size;
    kern_return_t kr = IOConnectMapMemory64(c->conn, (uint32_t)token, mach_task_self(), &addr, &len, kIOMapAnywhere);
    if (kr != kIOReturnSuccess) { errno = -errno_for(kr); return NULL; }
    pthread_mutex_lock(&c->lock);
    if (c->mapCount == c->mapCap) {
        c->mapCap = c->mapCap ? c->mapCap * 2 : 64;
        c->maps = realloc(c->maps, c->mapCap * sizeof *c->maps);
    }
    c->maps[c->mapCount].addr = addr;
    c->maps[c->mapCount].type = (uint32_t)token;
    c->mapCount++;
    pthread_mutex_unlock(&c->lock);
    return (void *)(uintptr_t)addr;
}

static int hakios_munmap(void *conn, void *p, size_t size)
{
    HakiosConn *c = conn;
    (void)size;
    mach_vm_address_t addr = (mach_vm_address_t)(uintptr_t)p;
    pthread_mutex_lock(&c->lock);
    for (size_t i = 0; i < c->mapCount; i++) {
        if (c->maps[i].addr != addr) continue;
        uint32_t type = c->maps[i].type;
        c->maps[i] = c->maps[--c->mapCount];
        pthread_mutex_unlock(&c->lock);
        return errno_for(IOConnectUnmapMemory64(c->conn, type, mach_task_self(), addr));
    }
    pthread_mutex_unlock(&c->lock);
    return -EINVAL;
}

const struct vgpu_backend vgpu_backend_iokit = {
    "hakios-mali", hakios_open, hakios_close, hakios_ioctl, hakios_mmap, hakios_munmap
};
