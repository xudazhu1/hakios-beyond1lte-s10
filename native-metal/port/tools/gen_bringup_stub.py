#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
import os, re, sys
HERE = os.path.dirname(os.path.abspath(__file__))
HEADER = os.path.normpath(os.path.join(HERE, '../../objc/NativeAdrenoMetalV2/NativeMetalV2FFI.h'))
OUT = os.path.normpath(os.path.join(HERE, '../nm_v2_bringup_stub.c'))
h = open(HEADER).read()
h = re.sub(r'/\*.*?\*/', '', h, flags=re.S)
h = re.sub(r'//.*', '', h)
# remove preprocessor directives and struct/enum/typedef noise by looking for prototypes
protos = []
for m in re.finditer(r'(?ms)^[ \t]*((?:const[ \t]+)?(?:unsigned[ \t]+)?(?:int|char|void|[A-Za-z_][A-Za-z0-9_]*)[ \t]*(?:\*[ \t]*)*)\b(nm_v2_[A-Za-z0-9_]+)[ \t]*\(([^;{}]*?)\)[ \t]*;', h):
    ret, name, args = m.group(1).strip(), m.group(2), ' '.join(m.group(3).split())
    if name in [p[1] for p in protos]:
        continue
    protos.append((ret, name, args))
print('parsed prototypes:', len(protos))
names = [p[1] for p in protos]
if 'nm_v2_device_create' not in names:
    raise SystemExit('parse failed: nm_v2_device_create missing')

special = r'''
/* ---- M1 bring-up fake backend (only enough for the NativeMetal frontend to enumerate and make objects) ---- */
static pthread_mutex_t g_nm_m1_lock = PTHREAD_MUTEX_INITIALIZER;
static uint64_t g_nm_m1_token = 1;
static uint64_t g_nm_m1_fence = 1;
static uint64_t g_nm_m1_va = 0x100000000ull;
#define NM_M1_MAX_RES 1024
static struct { uint64_t token; void *ptr; uint64_t size; } g_nm_m1_res[NM_M1_MAX_RES];
static unsigned g_nm_m1_nres, g_nm_m1_allocs, g_nm_m1_batches;

#define NM_M1_MAX_OPS 256
typedef struct NmM1Op { int op; uint64_t src, dst, src_off, dst_off, size; uint32_t fill; } NmM1Op;
typedef struct NmM1Batch { uint64_t magic; unsigned nops; NmM1Op ops[NM_M1_MAX_OPS]; } NmM1Batch;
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

static int32_t nm_m1_make_res(NmV2Device *dev, uint16_t kind, uint64_t size_bytes, uint32_t align_bytes,
                              uint16_t pixel_format, uint16_t layout, uint32_t width, uint32_t height,
                              uint32_t stride_bytes, uint16_t flags, NmV2ResourceInfo *out_res) {
    (void)dev; (void)align_bytes; (void)pixel_format; (void)layout; (void)width; (void)height; (void)stride_bytes; (void)flags;
    if (!out_res) return NM_V2_ERR_INVALID_ARG;
    void *p = nm_m1_alloc_aligned(size_bytes);
    if (!p) return NM_V2_ERR_BACKEND;
    pthread_mutex_lock(&g_nm_m1_lock);
    uint64_t tok = g_nm_m1_token++;
    if (g_nm_m1_nres < NM_M1_MAX_RES) {
        g_nm_m1_res[g_nm_m1_nres].token = tok;
        g_nm_m1_res[g_nm_m1_nres].ptr = p;
        g_nm_m1_res[g_nm_m1_nres].size = size_bytes ? size_bytes : 4096u;
        g_nm_m1_nres++;
    }
    uint64_t va = g_nm_m1_va;
    uint64_t sz = size_bytes ? ((size_bytes + 0xffffull) & ~0xffffull) : 0x10000ull;
    g_nm_m1_va += sz + 0x10000ull;
    unsigned allocs = ++g_nm_m1_allocs;
    pthread_mutex_unlock(&g_nm_m1_lock);
    memset(out_res, 0, sizeof(*out_res));
    out_res->token_id = tok;
    out_res->token_generation = 1u;
    out_res->token_kind = kind;
    out_res->token_flags = flags;
    out_res->gpu_va = va;
    out_res->size_bytes = size_bytes ? size_bytes : 4096u;
    out_res->cpu_ptr = p;
    out_res->coherency_mode = 2u; /* HostImportExplicitMaint */
    out_res->stride_bytes = stride_bytes;
    if (allocs <= 16u) fprintf(stderr, "[nm-m1] resource_alloc #%u kind=%u size=%llu token=%llu va=0x%llx\n",
        allocs, (unsigned)kind, (unsigned long long)size_bytes, (unsigned long long)tok, (unsigned long long)va);
    return NM_V2_OK;
}

int32_t nm_v2_device_create(uint32_t accelerator_port, NmV2Device **out_dev) {
    if (!out_dev) return NM_V2_ERR_INVALID_ARG;
    *out_dev = (NmV2Device *)calloc(1, 64);
    fprintf(stderr, "[nm-m1] device_create port=%u dev=%p\n", accelerator_port, (void *)*out_dev);
    return *out_dev ? NM_V2_OK : NM_V2_ERR_BACKEND;
}
void nm_v2_device_destroy(NmV2Device *dev) {
    fprintf(stderr, "[nm-m1] device_destroy dev=%p\n", (void *)dev);
    free(dev);
}
uint32_t nm_v2_device_copy_last_error(NmV2Device *dev, char *buf, uint32_t buf_len) {
    (void)dev;
    const char *msg = "nm-m1 bring-up stub backend";
    if (buf && buf_len) { strncpy(buf, msg, buf_len - 1); buf[buf_len - 1] = 0; return (uint32_t)strlen(buf); }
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
int32_t nm_v2_device_wait_idle(NmV2Device *dev, uint64_t timeout_ns) { (void)dev; (void)timeout_ns; return NM_V2_OK; }
int32_t nm_v2_device_set_priority(NmV2Device *dev, uint32_t foreground, uint32_t background) { (void)dev; (void)foreground; (void)background; return NM_V2_OK; }
int32_t nm_v2_device_purge_pools(NmV2Device *dev) { (void)dev; return NM_V2_OK; }
int32_t nm_v2_device_sweep_idle_pools(NmV2Device *dev, uint64_t max_idle_ms, uint64_t *out_next_retry_ms) { (void)dev; (void)max_idle_ms; if (out_next_retry_ms) *out_next_retry_ms = 0; return NM_V2_OK; }
int32_t nm_v2_device_fence_state(NmV2Device *dev, uint64_t *out_submitted, uint64_t *out_completed) { (void)dev; if (out_submitted) *out_submitted = g_nm_m1_fence; if (out_completed) *out_completed = g_nm_m1_fence; return NM_V2_OK; }
uint32_t nm_v2_device_status_flags(NmV2Device *dev) { (void)dev; return 0u; }
int32_t nm_v2_device_trim_on_pressure(NmV2Device *dev, uint32_t *out_under_pressure) { (void)dev; if (out_under_pressure) *out_under_pressure = 0; return NM_V2_OK; }
int32_t nm_v2_device_dpu_ubwc_scanout_mode(NmV2Device *dev) { (void)dev; return 0; }
int32_t nm_v2_resource_wait_idle(NmV2Device *dev, uint64_t timeout_ns, uint32_t token_gen, uint16_t token_kind, uint16_t token_flags, uint64_t token_id) { (void)dev; (void)timeout_ns; (void)token_gen; (void)token_kind; (void)token_flags; (void)token_id; return NM_V2_OK; }

int32_t nm_v2_resource_alloc_ex(NmV2Device *dev, uint16_t kind, uint64_t size_bytes, uint32_t align_bytes,
                                uint16_t pixel_format, uint16_t layout, uint32_t width, uint32_t height,
                                uint32_t stride_bytes, uint64_t host_import_addr, uint32_t gpu_access_mask,
                                uint32_t *out_gpu_access_mask, NmV2ResourceInfo *out_res) {
    (void)host_import_addr; if (out_gpu_access_mask) *out_gpu_access_mask = gpu_access_mask;
    return nm_m1_make_res(dev, kind, size_bytes, align_bytes, pixel_format, layout, width, height, stride_bytes, 0u, out_res);
}
int32_t nm_v2_resource_alloc(NmV2Device *dev, uint16_t kind, uint64_t size_bytes, uint32_t align_bytes,
                             uint16_t pixel_format, uint32_t width, uint32_t height, uint32_t stride_bytes,
                             uint64_t host_import_addr, NmV2ResourceInfo *out_res) {
    (void)host_import_addr;
    return nm_m1_make_res(dev, kind, size_bytes, align_bytes, pixel_format, 0u, width, height, stride_bytes, 0u, out_res);
}
int32_t nm_v2_resource_alloc_with_layout(NmV2Device *dev, uint16_t kind, uint64_t size_bytes, uint32_t align_bytes,
                                         uint16_t pixel_format, uint16_t layout, uint32_t width, uint32_t height,
                                         uint32_t stride_bytes, uint64_t host_import_addr, NmV2ResourceInfo *out_res) {
    (void)host_import_addr;
    return nm_m1_make_res(dev, kind, size_bytes, align_bytes, pixel_format, layout, width, height, stride_bytes, 0u, out_res);
}
int32_t nm_v2_resource_create_view(NmV2Device *dev, uint64_t parent_id, uint32_t parent_gen, uint16_t parent_kind,
                                   uint16_t parent_flags, uint16_t view_kind, uint64_t byte_offset,
                                   uint64_t view_size_bytes, uint16_t pixel_format, uint32_t width,
                                   uint32_t height, uint32_t stride_bytes, NmV2ResourceInfo *out_res) {
    (void)parent_id; (void)parent_gen; (void)parent_kind; (void)parent_flags; (void)byte_offset;
    return nm_m1_make_res(dev, view_kind, view_size_bytes, 4096u, pixel_format, 0u, width, height, stride_bytes, 0u, out_res);
}
int32_t nm_v2_resource_create_view_with_layout(NmV2Device *dev, uint64_t parent_id, uint32_t parent_gen,
                                               uint16_t parent_kind, uint16_t parent_flags, uint16_t view_kind,
                                               uint16_t view_layout, uint64_t byte_offset, uint64_t view_size_bytes,
                                               uint16_t pixel_format, uint32_t width, uint32_t height,
                                               uint32_t stride_bytes, NmV2ResourceInfo *out_res) {
    (void)parent_id; (void)parent_gen; (void)parent_kind; (void)parent_flags; (void)byte_offset;
    return nm_m1_make_res(dev, view_kind, view_size_bytes, 4096u, pixel_format, view_layout, width, height, stride_bytes, 0u, out_res);
}
int32_t nm_v2_resource_alloc_in_heap(NmV2Device *dev, uint64_t heap_id, uint32_t heap_gen, uint16_t heap_kind,
                                     uint16_t heap_flags, uint16_t res_kind, uint64_t byte_offset,
                                     uint64_t size_bytes, uint32_t align_bytes, uint16_t pixel_format,
                                     uint16_t layout, uint32_t width, uint32_t height, uint32_t stride_bytes,
                                     NmV2ResourceInfo *out_res) {
    (void)heap_id; (void)heap_gen; (void)heap_kind; (void)heap_flags; (void)byte_offset;
    return nm_m1_make_res(dev, res_kind, size_bytes, align_bytes, pixel_format, layout, width, height, stride_bytes, 0u, out_res);
}
static void nm_m1_free_res(uint64_t token) {
    pthread_mutex_lock(&g_nm_m1_lock);
    for (unsigned i = 0; i < g_nm_m1_nres; i++) {
        if (g_nm_m1_res[i].token == token) {
            free(g_nm_m1_res[i].ptr);
            g_nm_m1_res[i] = g_nm_m1_res[--g_nm_m1_nres];
            break;
        }
    }
    pthread_mutex_unlock(&g_nm_m1_lock);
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
    (void)dev; (void)token_id; (void)token_generation; (void)token_kind; (void)token_flags; return NM_V2_OK;
}
int32_t nm_v2_resource_mark_cpu_written_range(NmV2Device *dev, uint64_t token_id, uint32_t token_generation,
                                              uint16_t token_kind, uint16_t token_flags, uint64_t byte_offset,
                                              uint64_t byte_len) {
    (void)dev; (void)token_id; (void)token_generation; (void)token_kind; (void)token_flags; (void)byte_offset; (void)byte_len; return NM_V2_OK;
}
int32_t nm_v2_resources_mark_cpu_written_batch(NmV2Device *dev, const NmV2ResourceInfo *infos, size_t count) {
    (void)dev; (void)infos; (void)count; return NM_V2_OK;
}
int32_t nm_v2_resource_prepare_cpu_read(NmV2Device *dev, uint64_t token_id, uint32_t token_generation,
                                        uint16_t token_kind, uint16_t token_flags) {
    (void)dev; (void)token_id; (void)token_generation; (void)token_kind; (void)token_flags; return NM_V2_OK;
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
    (void)dev; if (!out_batch) return NM_V2_ERR_INVALID_ARG;
    NmM1Batch *b = (NmM1Batch *)calloc(1, sizeof(*b));
    if (!b) return NM_V2_ERR_BACKEND;
    b->magic = NM_M1_BATCH_MAGIC;
    *out_batch = (NmV2CommandBatch *)b;
    pthread_mutex_lock(&g_nm_m1_lock); unsigned n = ++g_nm_m1_batches; pthread_mutex_unlock(&g_nm_m1_lock);
    if (n <= 8u) fprintf(stderr, "[nm-m1] batch_create #%u batch=%p\n", n, (void *)b);
    return NM_V2_OK;
}
void nm_v2_batch_destroy(NmV2CommandBatch *batch) { free(batch); }
uint32_t nm_v2_batch_op_count(const NmV2CommandBatch *batch) { (void)batch; return 0u; }
int32_t nm_v2_batch_commit(NmV2Device *dev, NmV2CommandBatch *batch, uint64_t *out_fence_value) {
    (void)dev;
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
    fprintf(stderr, "[nm-m1] batch_commit fence=%llu ops=%u\n", (unsigned long long)f, done);
    return NM_V2_OK;
}
int32_t nm_v2_batch_commit_with_seeds(NmV2Device *dev, NmV2CommandBatch *batch, const NmV2ImportSeed *import_seeds,
                                      uint32_t import_seed_count, uint64_t *out_fence_value) {
    (void)import_seeds; (void)import_seed_count;
    return nm_v2_batch_commit(dev, batch, out_fence_value);
}
int32_t nm_v2_wait_fence(NmV2Device *dev, uint64_t fence_value, uint64_t timeout_ns) {
    (void)dev; (void)fence_value; (void)timeout_ns; return NM_V2_OK;
}
uint32_t nm_v2_required_linear_bytes_per_row(uint16_t pixel_format, uint32_t width) {
    (void)pixel_format; return ((width * 4u) + 255u) & ~255u;
}
uint32_t nm_v2_required_linear_bytes_per_row_msaa(uint16_t pixel_format, uint32_t width, uint32_t sample_count) {
    (void)pixel_format; (void)sample_count; return ((width * 4u) + 255u) & ~255u;
}
uint32_t nm_v2_bytes_per_pixel(uint16_t pixel_format) { (void)pixel_format; return 4u; }
uint32_t nm_v2_format_block_info(uint16_t pixel_format, uint32_t *out_block_w, uint32_t *out_block_h, uint32_t *out_bytes_per_block) {
    (void)pixel_format; if (out_block_w) *out_block_w = 1u; if (out_block_h) *out_block_h = 1u; if (out_bytes_per_block) *out_bytes_per_block = 4u; return 1u;
}
uint32_t nm_v2_is_bc_format(uint16_t pixel_format) { (void)pixel_format; return 0u; }
uint32_t nm_v2_block_size_bytes(uint16_t pixel_format) { (void)pixel_format; return 4u; }
uint32_t nm_v2_block_width(uint16_t pixel_format) { (void)pixel_format; return 1u; }
uint32_t nm_v2_block_height(uint16_t pixel_format) { (void)pixel_format; return 1u; }
uint16_t nm_v2_map_mtl_pixel_format(uint64_t mtl_fmt) { return (uint16_t)mtl_fmt; }
'''

special_names = set(re.findall(r'\b(nm_v2_[A-Za-z0-9_]+)\s*\(', special))

out = []
out.append('/* SPDX-License-Identifier: BSD-2-Clause-Patent */')
out.append('/* M1 bring-up only: fake FFI stubs for the NativeMetal ObjC frontend on HakiOS S10. Generator: native-metal/port/tools/gen_bringup_stub.py */')
out.append('#define _GNU_SOURCE')
out.append('#include <stdint.h>')
out.append('#include <stddef.h>')
out.append('#include <stdlib.h>')
out.append('#include <string.h>')
out.append('#include <stdio.h>')
out.append('#include <pthread.h>')
out.append('#include "NativeMetalV2FFI.h"')
out.append(special)

for ret, name, args in protos:
    if name in special_names:
        continue
    call_args = '' if args in ('', 'void') else args
    if ret.strip() == 'void':
        body = '{ '
        if call_args not in ('', 'void'):
            body += '(void)0; '
        body += '}'
        out.append('%s %s(%s) %s' % (ret, name, args or 'void', body))
    else:
        zero = 'NULL' if ('*' in ret or 'void' in ret) else '0'
        out.append('%s %s(%s) { return %s; }' % (ret, name, args or 'void', zero))

open(OUT, 'w').write('\n'.join(out) + '\n')
print('wrote', OUT, 'lines', len(out), 'special', len(special_names), 'defaults', len(protos) - len(special_names & set(names)))
missing_special = special_names - set(names)
if missing_special:
    print('WARNING special names not in parsed protos:', sorted(missing_special))
