/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* M2b bridge for NativeMetal's AIR C ABI on HakiOS S10 (iOS 16.5, Mali-G76).
 *
 * Real AIR -> NIR -> Bifrost compilation lives in libhakiosair.dylib
 * (tools/mesa/air/air_bifrost.c + air_to_nir.c + Mesa panfrost).  This bridge
 * loads it with dlopen() at first use and translates the results into the
 * NativeMetal nm_air_* structures; no NativeMetal ABI header depends on Mesa.
 */
#include <CommonCrypto/CommonDigest.h>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dlfcn.h>
#include <memory>
#include <mutex>
#include <new>
#include <string>
#include <type_traits>
#include <vector>

#include "air_to_nir/air_to_nir_cabi.h"
#include "air_to_nir/air_cache_cabi.h"
#include "air_to_nir/mtlb_parser.hpp"
#include "air_bifrost.h"

struct NmAirCompiler {
    uint32_t chip_id;
};

/* gl1052: one Metal [[texture(n)]] slot a compiled shader declares, with the
 * MTLTextureType and element class needed to build a matching default placeholder
 * texture when the encoder leaves the slot unbound.  elem_class: 0 float/half/unknown,
 * 1 uint, 2 int. */
typedef struct NmAirM2bTextureSlot {
    uint32_t index;
    uint32_t tex_type;
    uint32_t is_depth;
    uint32_t elem_class;
} NmAirM2bTextureSlot;

namespace {

/* M3: maps a compiled Bifrost binary (copied into a frontend shader resource)
 * back to the AIR bitcode + entry name so the Mali compute backend can compile
 * and dispatch it through libhakiosair's rwa_compute_create/rwa_dispatch. */
struct M2bBinaryCacheEntry {
    std::vector<uint8_t> binary;
    std::vector<uint8_t> bitcode;
    std::string entry;
    /* M3b: for a vertex stage, the Metal [[attribute(n)]] locations of its
     * active stage_in inputs in reflection order (used by the render path). */
    std::vector<uint32_t> vs_attr_locs;
    /* gl1051: every Metal [[buffer(n)]] slot this shader declares as a constant or
     * device buffer (and argument-buffer roots), so the render path can zero-placeholder
     * declared-but-unbound arguments instead of failing check_bindings(). */
    std::vector<uint32_t> buffer_slots;
    /* gl1052: every declared texture slot with its Metal type/depth/element class. */
    std::vector<NmAirM2bTextureSlot> texture_slots;
    /* gl1053: every declared API sampler slot (inline constexpr samplers excluded). */
    std::vector<uint32_t> sampler_slots;
    /* gl1057: the function constants this binary was specialised with, so the Mali
     * render backend can pass the same specialisation into air_to_nir instead of
     * taking every constant as zero (which folds CoreAnimation's fixed-function
     * fragment shaders onto the null texture). */
    std::vector<NmAirFuncConstValue> func_constants;
};
std::mutex g_m2b_bin_cache_mu;
std::vector<std::unique_ptr<M2bBinaryCacheEntry>> g_m2b_bin_cache;

} // namespace

extern "C" int nm_air_m2b_lookup_binary(const void *bin, size_t len,
                                        const unsigned char **bc, size_t *bc_len,
                                        const char **entry) {
    if (!bin || !len || !bc || !bc_len || !entry) return 0;
    std::lock_guard<std::mutex> lk(g_m2b_bin_cache_mu);
    for (const auto &e : g_m2b_bin_cache) {
        if (!e->binary.empty() && len >= e->binary.size() &&
            std::memcmp(bin, e->binary.data(), e->binary.size()) == 0) {
            *bc = e->bitcode.data();
            *bc_len = e->bitcode.size();
            *entry = e->entry.c_str();
            return 1;
        }
    }
    return 0;
}

/* M3b: the Metal attribute locations of a compiled vertex stage, in the order
 * rwa_air_result.inputs lists them (the order the frontend's NmV2VertexAttrDesc
 * entries are in). Returns 1 when the binary is known; *inout_count is set to
 * the full count and up to the caller's capacity entries are written. */
extern "C" int nm_air_m2b_vertex_locations(const void *bin, size_t len,
                                           uint32_t *out_locs, uint32_t *inout_count) {
    if (!bin || !len || !out_locs || !inout_count) return 0;
    std::lock_guard<std::mutex> lk(g_m2b_bin_cache_mu);
    for (const auto &e : g_m2b_bin_cache) {
        if (!e->binary.empty() && len >= e->binary.size() &&
            std::memcmp(bin, e->binary.data(), e->binary.size()) == 0) {
            const uint32_t n = (uint32_t)e->vs_attr_locs.size();
            const uint32_t cap = *inout_count;
            *inout_count = n;
            const uint32_t wr = n < cap ? n : cap;
            for (uint32_t i = 0; i < wr; i++) out_locs[i] = e->vs_attr_locs[i];
            return 1;
        }
    }
    return 0;
}

/* gl1051: Metal [[buffer(n)]] slots a compiled shader declares (constant/device buffers
 * and argument-buffer roots). Returns 1 when the binary is known; *inout_count is set
 * to the full count and up to the caller's capacity entries are written. */
extern "C" int nm_air_m2b_buffer_slots(const void *bin, size_t len,
                                       uint32_t *out_slots, uint32_t *inout_count) {
    if (!bin || !len || !out_slots || !inout_count) return 0;
    std::lock_guard<std::mutex> lk(g_m2b_bin_cache_mu);
    for (const auto &e : g_m2b_bin_cache) {
        if (!e->binary.empty() && len >= e->binary.size() &&
            std::memcmp(bin, e->binary.data(), e->binary.size()) == 0) {
            const uint32_t n = (uint32_t)e->buffer_slots.size();
            const uint32_t cap = *inout_count;
            *inout_count = n;
            const uint32_t wr = n < cap ? n : cap;
            for (uint32_t i = 0; i < wr; i++) out_slots[i] = e->buffer_slots[i];
            return 1;
        }
    }
    return 0;
}

/* gl1052: declared texture slots of a compiled shader (index, MTLTextureType, depth,
 * element class). Returns 1 when the binary is known; same count/capacity contract as
 * nm_air_m2b_buffer_slots. */
extern "C" int nm_air_m2b_texture_slots(const void *bin, size_t len,
                                        NmAirM2bTextureSlot *out_slots,
                                        uint32_t *inout_count) {
    if (!bin || !len || !out_slots || !inout_count) return 0;
    std::lock_guard<std::mutex> lk(g_m2b_bin_cache_mu);
    for (const auto &e : g_m2b_bin_cache) {
        if (!e->binary.empty() && len >= e->binary.size() &&
            std::memcmp(bin, e->binary.data(), e->binary.size()) == 0) {
            const uint32_t n = (uint32_t)e->texture_slots.size();
            const uint32_t cap = *inout_count;
            *inout_count = n;
            const uint32_t wr = n < cap ? n : cap;
            for (uint32_t i = 0; i < wr; i++) out_slots[i] = e->texture_slots[i];
            return 1;
        }
    }
    return 0;
}

/* gl1053: declared API sampler slots of a compiled shader. Returns 1 when the binary
 * is known; same count/capacity contract as nm_air_m2b_buffer_slots. */
extern "C" int nm_air_m2b_sampler_slots(const void *bin, size_t len,
                                        uint32_t *out_slots, uint32_t *inout_count) {
    if (!bin || !len || !out_slots || !inout_count) return 0;
    std::lock_guard<std::mutex> lk(g_m2b_bin_cache_mu);
    for (const auto &e : g_m2b_bin_cache) {
        if (!e->binary.empty() && len >= e->binary.size() &&
            std::memcmp(bin, e->binary.data(), e->binary.size()) == 0) {
            const uint32_t n = (uint32_t)e->sampler_slots.size();
            const uint32_t cap = *inout_count;
            *inout_count = n;
            const uint32_t wr = n < cap ? n : cap;
            for (uint32_t i = 0; i < wr; i++) out_slots[i] = e->sampler_slots[i];
            return 1;
        }
    }
    return 0;
}

/* gl1057: the function constants a compiled shader specialisation was built with,
 * as (index, packed bits) pairs in the encoding air_to_nir consumes. Returns 1 when
 * the binary is known (even if it has no constants), with the same count/capacity
 * contract as nm_air_m2b_buffer_slots. */
extern "C" int nm_air_m2b_function_constants(const void *bin, size_t len,
                                             uint32_t *out_idx, uint64_t *out_bits,
                                             uint32_t *inout_count) {
    if (!bin || !len || !inout_count) return 0;
    std::lock_guard<std::mutex> lk(g_m2b_bin_cache_mu);
    for (const auto &e : g_m2b_bin_cache) {
        if (!e->binary.empty() && len >= e->binary.size() &&
            std::memcmp(bin, e->binary.data(), e->binary.size()) == 0) {
            const uint32_t n = (uint32_t)e->func_constants.size();
            const uint32_t cap = *inout_count;
            *inout_count = n;
            const uint32_t wr = n < cap ? n : cap;
            for (uint32_t i = 0; i < wr; i++) {
                const NmAirFuncConstValue &fc = e->func_constants[i];
                if (out_idx) out_idx[i] = fc.index;
                uint64_t bits = 0;
                const uint32_t nb = fc.size > 8u ? 8u : fc.size;
                if (nb) std::memcpy(&bits, fc.data, nb);
                if (out_bits) out_bits[i] = bits;
            }
            return 1;
        }
    }
    return 0;
}

namespace {

using rwa_compile_fn = int (*)(const void *, size_t, const char *,
                               const uint32_t *, const uint64_t *, uint32_t,
                               int, struct rwa_air_result *, char *, size_t);
using rwa_result_free_fn = void (*)(struct rwa_air_result *);
using rwa_list_fc_fn = int (*)(const void *, size_t, struct rwa_air_fc **, uint32_t *,
                               char *, size_t);
using rwa_free_fc_fn = void (*)(struct rwa_air_fc *);

struct RwaAirApi {
    void *handle = nullptr;
    rwa_compile_fn compile = nullptr;
    rwa_result_free_fn result_free = nullptr;
    rwa_list_fc_fn list_fc = nullptr;
    rwa_free_fc_fn free_fc = nullptr;
    bool ok = false;
};

const RwaAirApi &rwa_api() {
    static RwaAirApi api = [] {
        RwaAirApi a{};
        void *h = dlopen("/redwood/lib/libhakiosair.dylib", RTLD_LAZY | RTLD_LOCAL);
        if (!h) h = dlopen("/lib/libhakiosair.dylib", RTLD_LAZY | RTLD_LOCAL);
        if (!h) return a;
        a.handle = h;
        a.compile = reinterpret_cast<rwa_compile_fn>(dlsym(h, "rwa_air_compile"));
        a.result_free = reinterpret_cast<rwa_result_free_fn>(dlsym(h, "rwa_air_result_free"));
        a.list_fc = reinterpret_cast<rwa_list_fc_fn>(dlsym(h, "rwa_air_list_function_constants"));
        a.free_fc = reinterpret_cast<rwa_free_fc_fn>(dlsym(h, "rwa_air_free_function_constants"));
        a.ok = a.compile && a.result_free && a.list_fc && a.free_fc;
        return a;
    }();
    return api;
}

/* Extract one function's AIR bitcode module from a MTLB / FAT metallib.
 * Returns false when the container or function cannot be found/parsed. */
bool extract_bitcode(const uint8_t *metallib, size_t metallib_size,
                     const char *function_name,
                     const uint8_t **out_bc, size_t *out_size,
                     NmAirFunctionDesc *out_desc = nullptr,
                     uint32_t *out_air_major = nullptr, uint32_t *out_air_minor = nullptr) {
    if (!metallib || metallib_size == 0) return false;
    nm::air::MtlbArchive arc;
    std::string err;
    if (!nm::air::parse_mtlb(metallib, metallib_size, false, arc, err)) return false;
    const nm::air::MtlbFunctionEntry *f = nullptr;
    if (function_name && function_name[0]) {
        f = arc.find_function(function_name);
    } else if (arc.functions.size() == 1) {
        f = &arc.functions[0];
    }
    if (!f || !f->has_bitcode || !f->bitcode_ptr || f->bitcode_size == 0) return false;
    *out_bc = f->bitcode_ptr;
    *out_size = f->bitcode_size;
    if (out_desc) {
        out_desc->name = nullptr;
        out_desc->stage = f->type;
        out_desc->air_major = f->air_major;
        out_desc->air_minor = f->air_minor;
        out_desc->lang_major = f->lang_major;
        out_desc->lang_minor = f->lang_minor;
        out_desc->bitcode_size = f->bitcode_size;
        std::memcpy(out_desc->sha256, f->sha256, 32);
    }
    if (out_air_major) *out_air_major = f->air_major;
    if (out_air_minor) *out_air_minor = f->air_minor;
    return true;
}

bool req_bitcode(const NmAirCompileRequest *req,
                 const uint8_t **bc, size_t *bc_size, std::string &err) {
    if (!req) { err = "null request"; return false; }
    if (req->bitcode_bytes && req->bitcode_size) {
        *bc = req->bitcode_bytes; *bc_size = req->bitcode_size;
        return true;
    }
    if (req->metallib_bytes && req->metallib_size) {
        if (extract_bitcode(req->metallib_bytes, req->metallib_size, req->function_name,
                            bc, bc_size)) return true;
        err = "function not found in metallib (or invalid MTLB)";
        return false;
    }
    err = "compile request has neither bitcode_bytes nor metallib_bytes";
    return false;
}

uint64_t fc_bits(const NmAirFuncConstValue &fc) {
    uint64_t bits = 0;
    uint32_t n = fc.size > 8u ? 8u : fc.size;
    if (n) std::memcpy(&bits, fc.data, n);
    return bits;
}

uint32_t map_tex_dim_to_array(uint32_t tex_type) {
    return (tex_type == 1u || tex_type == 3u || tex_type == 6u || tex_type == 8u) ? 1u : 0u;
}

uint32_t map_binding_kind(const rwa_air_binding &rb) {
    switch (rb.kind) {
        case RWA_AIR_RES_CONSTANT_BUFFER: return NM_AIR_BIND_BUFFER_CONSTANT;
        case RWA_AIR_RES_DEVICE_BUFFER: return NM_AIR_BIND_BUFFER_DEVICE;
        case RWA_AIR_RES_THREADGROUP_BUFFER: return NM_AIR_BIND_BUFFER_THREADGROUP;
        case RWA_AIR_RES_TEXTURE:
        case RWA_AIR_RES_IMAGE: return NM_AIR_BIND_TEXTURE;
        case RWA_AIR_RES_SAMPLER:
            return rb.inline_sampler ? NM_AIR_BIND_INLINE_SAMPLER : NM_AIR_BIND_SAMPLER;
        default: return NM_AIR_BIND_BUFFER_DEVICE;
    }
}

uint32_t map_inline_address(uint32_t a) {
    /* air_sampler_address: 0=clamp_to_zero, 1=edge, 2=repeat, 3=mirrored, 4=clamp_to_border.
     * NmAirInlineSamplerInfo: 0=clamp_to_border/zero, 1=edge, 2=repeat, 3=mirrored. */
    return a <= 3u ? a : 0u;
}

void fill_nm_reflection(const rwa_air_result &res, NmAirReflection &r,
                        const NmAirCompileRequest *req,
                        uint8_t *binary, size_t binary_size,
                        const rwa_air_fc *fcs, uint32_t fc_count) {
    std::memset(&r, 0, sizeof(r));
    r.chip_id = 0u;
    r.stage = res.stage;
    r.binary_bytes = static_cast<uint32_t>(binary_size);
    r.sizedwords = static_cast<uint32_t>((binary_size + 3u) / 4u);
    r.instrlen_blocks = static_cast<uint32_t>((binary_size + 127u) / 128u);
    r.max_full_reg = -1;
    r.max_half_reg = -1;
    r.shared_size_bytes = res.shared_bytes;
    r.pvtmem_size_bytes = res.tls_size;
    r.subgroup_size = 16u;
    for (int i = 0; i < 3; ++i) r.local_size[i] = res.local_size[i];
    if (req && (req->local_size_override[0] || req->local_size_override[1] || req->local_size_override[2])) {
        for (int i = 0; i < 3; ++i) r.local_size[i] = req->local_size_override[i];
    }
    if (binary && binary_size > 0)
        CC_SHA256(binary, static_cast<CC_LONG>(binary_size), r.binary_sha256);
    if (res.flags & RWA_AIR_RESULT_WRITES_DEPTH) r.flags |= NM_AIR_REFL_WRITES_DEPTH;
    if (res.flags & RWA_AIR_RESULT_CAN_DISCARD) r.flags |= NM_AIR_REFL_HAS_KILL | NM_AIR_REFL_USES_DISCARD;
    if (res.flags & RWA_AIR_RESULT_WRITES_COVERAGE) r.flags |= NM_AIR_REFL_WRITES_SMASK;
    if (res.flags & RWA_AIR_RESULT_USES_BARRIER) r.flags |= NM_AIR_REFL_CS_HAS_BARRIER;

    r.consts_ubo_idx = -1;
    r.cs_local_id_regid = NM_AIR_INVALID_REGID;
    r.cs_wgid_constid = NM_AIR_INVALID_REGID;
    r.cs_wgsize_constid = NM_AIR_INVALID_REGID;
    r.cs_num_workgroups_constid = NM_AIR_INVALID_REGID;
    r.vs_vertex_id_regid = NM_AIR_INVALID_REGID;
    r.vs_instance_id_regid = NM_AIR_INVALID_REGID;
    r.vs_pos_regid = NM_AIR_INVALID_REGID;
    r.vs_psize_regid = NM_AIR_INVALID_REGID;
    r.vs_layer_regid = NM_AIR_INVALID_REGID;
    r.vs_viewport_regid = NM_AIR_INVALID_REGID;
    r.vs_clip_dist0_regid = NM_AIR_INVALID_REGID;
    r.vs_clip_dist1_regid = NM_AIR_INVALID_REGID;
    r.fs_face_regid = NM_AIR_INVALID_REGID;
    r.fs_sample_id_regid = NM_AIR_INVALID_REGID;
    r.fs_sample_mask_in_regid = NM_AIR_INVALID_REGID;
    r.fs_coord_xy_regid = NM_AIR_INVALID_REGID;
    r.fs_coord_zw_regid = NM_AIR_INVALID_REGID;
    for (int i = 0; i < 7; ++i) r.fs_ij_regid[i] = NM_AIR_INVALID_REGID;
    r.fs_depth_regid = NM_AIR_INVALID_REGID;
    r.fs_smask_out_regid = NM_AIR_INVALID_REGID;
    r.fs_stencilref_regid = NM_AIR_INVALID_REGID;
    for (int i = 0; i < 8; ++i) r.fs_mrt_regid[i] = NM_AIR_INVALID_REGID;
    r.fs_primid_loc = 0xFFu;
    r.fs_viewid_loc = 0xFFu;
    r.prefetch_bary_type = 0u;

    if (res.num_bindings && res.bindings) {
        /* Count argbuf sets to add synthetic root bindings. */
        std::vector<uint32_t> sets;
        for (uint32_t i = 0; i < res.num_bindings; ++i) {
            const rwa_air_binding &rb = res.bindings[i];
            if (rb.argbuf_set != RWA_AIR_NO_ARGBUF) {
                bool seen = false;
                for (uint32_t s : sets) if (s == rb.argbuf_set) { seen = true; break; }
                if (!seen) sets.push_back(rb.argbuf_set);
            }
        }
        const uint32_t total = res.num_bindings + static_cast<uint32_t>(sets.size());
        auto *arr = static_cast<NmAirBinding *>(std::calloc(total, sizeof(NmAirBinding)));
        if (arr) {
            uint32_t n = 0;
            for (uint32_t i = 0; i < res.num_bindings; ++i) {
                const rwa_air_binding &rb = res.bindings[i];
                NmAirBinding &b = arr[n++];
                b.kind = map_binding_kind(rb);
                b.metal_index = rb.argbuf_set != RWA_AIR_NO_ARGBUF ? rb.argbuf_set : rb.index;
                b.access = (rb.read ? NM_AIR_ACCESS_READ : 0u) | (rb.write ? NM_AIR_ACCESS_WRITE : 0u);
                b.address_space = (rb.kind == RWA_AIR_RES_CONSTANT_BUFFER) ? 2u
                                : (rb.kind == RWA_AIR_RES_DEVICE_BUFFER ||
                                   rb.kind == RWA_AIR_RES_TEXTURE ||
                                   rb.kind == RWA_AIR_RES_IMAGE) ? 1u
                                : (rb.kind == RWA_AIR_RES_THREADGROUP_BUFFER) ? 3u : 0u;
                if (rb.kind == RWA_AIR_RES_SAMPLER && rb.inline_sampler) {
                    b.desc_set = 0u;
                    b.desc_slot = 176u + (rb.index & 15u);
                    b.access = NM_AIR_ACCESS_READ;
                } else if (rb.argbuf_set != RWA_AIR_NO_ARGBUF) {
                    b.desc_set = 0u;
                    b.desc_slot = 256u + (rb.argbuf_set & 7u) * 32u + (rb.argbuf_id & 31u);
                    b.metal_index = rb.argbuf_set;
                    b.type_size = rb.argbuf_offset;
                } else if (rb.kind == RWA_AIR_RES_TEXTURE || rb.kind == RWA_AIR_RES_IMAGE) {
                    b.desc_set = 0u;
                    b.desc_slot = 32u + (rb.index & 127u);
                } else if (rb.kind == RWA_AIR_RES_SAMPLER) {
                    b.desc_set = 0u;
                    b.desc_slot = 160u + (rb.index & 15u);
                } else if ((res.stage == RWA_AIR_STAGE_VERTEX || res.stage == RWA_AIR_STAGE_FRAGMENT) &&
                           rb.kind == RWA_AIR_RES_CONSTANT_BUFFER && rb.index < NM_AIR_MAX_DIRECT_UBOS) {
                    /* gl1024: a direct constant buffer the hardware can reach through its
                     * own UBO slots (0..13) is marked as a direct UBO, so the frontend hands
                     * it over in the draw's extra_ubos list with the Metal buffer token and
                     * offset instead of packing an Adreno bindless descriptor. */
                    b.desc_set = NM_AIR_DIRECT_UBO_DESC_SET;
                    b.desc_slot = rb.index;
                } else {
                    b.desc_set = 0u;
                    b.desc_slot = rb.index < 32u ? rb.index : (rb.index & 31u);
                }
                b.tex_dim = rb.tex_type;
                b.tex_array = map_tex_dim_to_array(rb.tex_type);
                b.type_size = (rb.argbuf_set != RWA_AIR_NO_ARGBUF) ? rb.argbuf_offset : 0u;
                b.buffer_size = rb.size;
                std::snprintf(b.name, sizeof(b.name), "%s", rb.name);
                if (rb.kind == RWA_AIR_RES_IMAGE) b.access |= NM_AIR_ACCESS_WRITE;
            }
            for (uint32_t s : sets) {
                NmAirBinding &b = arr[n++];
                b.kind = NM_AIR_BIND_ARGUMENT_BUFFER;
                b.metal_index = s;
                b.desc_set = 0u;
                b.desc_slot = s < 32u ? s : (s & 31u);
                b.access = NM_AIR_ACCESS_READ | NM_AIR_ACCESS_WRITE;
                b.address_space = 1u;
                std::snprintf(b.name, sizeof(b.name), "__nm_argbuf_%u", s);
            }
            r.bindings = arr;
            r.binding_count = n;

            /* Inline constexpr samplers */
            std::vector<NmAirInlineSamplerInfo> is;
            for (uint32_t i = 0; i < res.num_bindings; ++i) {
                const rwa_air_binding &rb = res.bindings[i];
                if (rb.kind != RWA_AIR_RES_SAMPLER || !rb.inline_sampler) continue;
                NmAirInlineSamplerInfo info{};
                info.desc_slot = 176u + (rb.index & 15u);
                info.desc_set = 0u;
                info.address_s = map_inline_address(rb.address_s);
                info.address_t = map_inline_address(rb.address_t);
                info.address_r = map_inline_address(rb.address_r);
                info.mag_filter = rb.mag_filter;
                info.min_filter = rb.min_filter;
                info.mip_filter = rb.mip_filter;
                info.unnormalized_coords = rb.unnormalized_coords;
                info.compare_func = rb.compare_func;
                info.max_anisotropy = rb.max_anisotropy;
                info.border_color = rb.border_color;
                info.lod_min = rb.lod_min;
                info.lod_max = rb.lod_max;
                info.raw_state[0] = rb.sampler_state;
                info.raw_state[1] = 0;
                std::snprintf(info.global_name, sizeof(info.global_name), "%s", rb.name);
                is.push_back(info);
            }
            if (!is.empty()) {
                r.inline_samplers = static_cast<NmAirInlineSamplerInfo *>(
                    std::calloc(is.size(), sizeof(NmAirInlineSamplerInfo)));
                if (r.inline_samplers) {
                    std::memcpy(r.inline_samplers, is.data(), is.size() * sizeof(NmAirInlineSamplerInfo));
                    r.inline_sampler_count = static_cast<uint32_t>(is.size());
                }
            }
        }
    }

    auto fill_io = [](const struct rwa_air_io *src, uint32_t count, NmAirIoSlot **out_arr) {
        if (!count || !src) return;
        auto *arr = static_cast<NmAirIoSlot *>(std::calloc(count, sizeof(NmAirIoSlot)));
        if (!arr) return;
        for (uint32_t i = 0; i < count; ++i) {
            NmAirIoSlot &o = arr[i];
            o.location = src[i].location;
            o.slot = src[i].slot;
            o.regid = NM_AIR_INVALID_REGID;
            o.inloc = NM_AIR_INVALID_REGID;
            o.compmask = src[i].compmask;
            o.interp_mode = src[i].interp_mode;
            o.flat = (src[i].interp_mode == 1u) ? 1u : 0u;
            o.aliased_components = src[i].aliased_components;
            std::snprintf(o.name, sizeof(o.name), "%s", src[i].name);
        }
        *out_arr = arr;
    };
    fill_io(res.inputs, res.num_inputs, &r.inputs);
    r.input_count = res.inputs ? res.num_inputs : 0u;
    fill_io(res.outputs, res.num_outputs, &r.outputs);
    r.output_count = res.outputs ? res.num_outputs : 0u;

    uint32_t total_in = 0;
    for (uint32_t i = 0; i < r.input_count; ++i) total_in += (uint32_t)__builtin_popcount(r.inputs[i].compmask);
    r.total_in = total_in;
    r.varying_in = r.input_count;

    if (fcs && fc_count) {
        auto *fc_out = static_cast<NmAirFuncConstInfo *>(std::calloc(fc_count, sizeof(NmAirFuncConstInfo)));
        if (fc_out) {
            for (uint32_t i = 0; i < fc_count; ++i) {
                fc_out[i].index = fcs[i].index;
                fc_out[i].type = fcs[i].type;
                fc_out[i].required = fcs[i].required;
                fc_out[i].specialized = 0;
                std::snprintf(fc_out[i].name, sizeof(fc_out[i].name), "%s", fcs[i].name);
            }
            r.func_constants = fc_out;
            r.func_constant_count = fc_count;
        }
    }
}

} // namespace

extern "C" NmAirStatus
nm_air_metallib_list_functions(const uint8_t *metallib_bytes,
                               size_t metallib_size,
                               int verify_sha256,
                               NmAirFunctionDesc **out_funcs,
                               uint32_t *out_count) {
    if (!metallib_bytes || metallib_size == 0 || !out_funcs || !out_count) {
        return NM_AIR_ERR_INVALID_ARGUMENT;
    }
    *out_funcs = nullptr;
    *out_count = 0;

    nm::air::MtlbArchive arc;
    std::string err;
    if (!nm::air::parse_mtlb(metallib_bytes, metallib_size, verify_sha256 != 0, arc, err)) {
        return NM_AIR_ERR_INVALID_MTLB;
    }
    if (arc.functions.empty()) return NM_AIR_OK;

    if (arc.functions.size() > SIZE_MAX / sizeof(NmAirFunctionDesc)) {
        return NM_AIR_ERR_OUT_OF_MEMORY;
    }
    const size_t arr_bytes = arc.functions.size() * sizeof(NmAirFunctionDesc);
    size_t str_bytes = 0;
    for (const auto &f : arc.functions) {
        if (f.name.size() >= SIZE_MAX - str_bytes) return NM_AIR_ERR_OUT_OF_MEMORY;
        str_bytes += f.name.size() + 1u;
    }
    if (str_bytes > SIZE_MAX - arr_bytes) return NM_AIR_ERR_OUT_OF_MEMORY;

    auto *raw = static_cast<uint8_t *>(std::calloc(1u, arr_bytes + str_bytes));
    if (!raw) return NM_AIR_ERR_OUT_OF_MEMORY;

    auto *arr = reinterpret_cast<NmAirFunctionDesc *>(raw);
    char *str_dst = reinterpret_cast<char *>(raw + arr_bytes);
    for (size_t i = 0; i < arc.functions.size(); ++i) {
        const auto &f = arc.functions[i];
        std::memcpy(str_dst, f.name.data(), f.name.size());
        str_dst[f.name.size()] = '\0';
        arr[i].name = str_dst;
        str_dst += f.name.size() + 1u;
        arr[i].stage = f.type;
        arr[i].air_major = f.air_major;
        arr[i].air_minor = f.air_minor;
        arr[i].lang_major = f.lang_major;
        arr[i].lang_minor = f.lang_minor;
        arr[i].bitcode_size = f.bitcode_size;
        std::memcpy(arr[i].sha256, f.sha256, 32);
    }
    *out_funcs = arr;
    *out_count = static_cast<uint32_t>(arc.functions.size());
    return NM_AIR_OK;
}

extern "C" void
nm_air_metallib_free_functions(NmAirFunctionDesc *funcs) {
    std::free(funcs);
}

extern "C" NmAirStatus
nm_air_metallib_list_function_constants(const uint8_t *metallib_bytes,
                                        size_t metallib_size,
                                        const char *function_name,
                                        NmAirFuncConstInfo **out_fcs,
                                        uint32_t *out_count) {
    if (out_fcs) *out_fcs = nullptr;
    if (out_count) *out_count = 0;
    if (!metallib_bytes || !metallib_size || !out_fcs || !out_count) {
        return NM_AIR_ERR_INVALID_ARGUMENT;
    }
    const auto &api = rwa_api();
    if (!api.ok) return NM_AIR_ERR_BACKEND_UNAVAILABLE;
    const uint8_t *bc = nullptr;
    size_t bc_size = 0;
    if (!extract_bitcode(metallib_bytes, metallib_size, function_name, &bc, &bc_size)) {
        return NM_AIR_ERR_FUNCTION_NOT_FOUND;
    }
    struct rwa_air_fc *fcs = nullptr;
    uint32_t count = 0;
    char why[256] = {};
    if (api.list_fc(bc, bc_size, &fcs, &count, why, sizeof(why)) != 0) {
        return NM_AIR_ERR_INVALID_BITCODE;
    }
    if (!count) {
        if (fcs) api.free_fc(fcs);
        return NM_AIR_OK;
    }
    auto *arr = static_cast<NmAirFuncConstInfo *>(std::calloc(count, sizeof(NmAirFuncConstInfo)));
    if (!arr) {
        api.free_fc(fcs);
        return NM_AIR_ERR_OUT_OF_MEMORY;
    }
    for (uint32_t i = 0; i < count; ++i) {
        arr[i].index = fcs[i].index;
        arr[i].type = fcs[i].type;
        arr[i].required = fcs[i].required;
        arr[i].specialized = 0;
        std::snprintf(arr[i].name, sizeof(arr[i].name), "%s", fcs[i].name);
    }
    api.free_fc(fcs);
    *out_fcs = arr;
    *out_count = count;
    return NM_AIR_OK;
}

extern "C" void
nm_air_metallib_free_function_constants(NmAirFuncConstInfo *fcs) {
    std::free(fcs);
}

extern "C" NmAirStatus
nm_air_metallib_inspect_reflection(const uint8_t *metallib_bytes,
                                   size_t metallib_size,
                                   const char *function_name,
                                   const NmAirFuncConstValue *func_constants,
                                   uint32_t func_constant_count,
                                   NmAirInspectedReflection *out_refl) {
    if (!out_refl) return NM_AIR_ERR_INVALID_ARGUMENT;
    std::memset(out_refl, 0, sizeof(*out_refl));
    if (!metallib_bytes || !metallib_size) return NM_AIR_ERR_INVALID_ARGUMENT;
    const auto &api = rwa_api();
    if (!api.ok) return NM_AIR_ERR_BACKEND_UNAVAILABLE;

    const uint8_t *bc = nullptr;
    size_t bc_size = 0;
    if (!extract_bitcode(metallib_bytes, metallib_size, function_name, &bc, &bc_size)) {
        return NM_AIR_ERR_FUNCTION_NOT_FOUND;
    }

    std::vector<uint32_t> idx;
    std::vector<uint64_t> bits;
    for (uint32_t i = 0; i < func_constant_count && func_constants; ++i) {
        idx.push_back(func_constants[i].index);
        bits.push_back(fc_bits(func_constants[i]));
    }

    struct rwa_air_result res{};
    char why[256] = {};
    if (api.compile(bc, bc_size, function_name, idx.data(), bits.data(),
                    static_cast<uint32_t>(idx.size()), 0, &res, why, sizeof(why)) != 0) {
        return NM_AIR_ERR_NIR_LOWERING_FAILED;
    }

    out_refl->stage = res.stage;
    std::vector<NmAirReflArgument> args;
    if (res.num_bindings && res.bindings) {
        for (uint32_t i = 0; i < res.num_bindings; ++i) {
            const rwa_air_binding &rb = res.bindings[i];
            if (rb.argbuf_set != RWA_AIR_NO_ARGBUF) continue; /* set members are not top-level arguments */
            if (rb.kind == RWA_AIR_RES_SAMPLER && rb.inline_sampler) continue; /* constexpr sampler */
            if (rb.null_texture) continue;
            NmAirReflArgument a{};
            std::snprintf(a.name, sizeof(a.name), "%s", rb.name);
            switch (rb.kind) {
                case RWA_AIR_RES_THREADGROUP_BUFFER: a.type = 1u; break; /* MTLArgumentTypeThreadgroupMemory */
                case RWA_AIR_RES_TEXTURE:
                case RWA_AIR_RES_IMAGE: a.type = 2u; break; /* MTLArgumentTypeTexture */
                case RWA_AIR_RES_SAMPLER: a.type = 3u; break; /* MTLArgumentTypeSampler */
                default: a.type = 0u; break; /* MTLArgumentTypeBuffer */
            }
            a.access = (rb.read && rb.write) ? 1u : (rb.write ? 2u : 0u);
            a.index = rb.index;
            a.active = 1u;
            a.array_length = 0u;
            a.buffer_alignment = 8u;
            a.buffer_data_size = rb.size;
            a.buffer_data_type = 0u;
            a.buffer_type_idx = UINT32_MAX;
            a.pointer_type_idx = UINT32_MAX;
            if (rb.kind == RWA_AIR_RES_TEXTURE || rb.kind == RWA_AIR_RES_IMAGE) {
                a.texture_type = rb.tex_type;
                a.texture_data_type = 3u; /* MTLDataTypeFloat */
                a.is_depth_texture = rb.tex_is_depth;
                a.is_multisampled = (rb.tex_type == 4u || rb.tex_type == 8u) ? 1u : 0u;
            }
            args.push_back(a);
        }
    }
    api.result_free(&res);

    if (!args.empty()) {
        auto *arr = static_cast<NmAirReflArgument *>(
            std::calloc(args.size(), sizeof(NmAirReflArgument)));
        if (!arr) {
            nm_air_free_inspected_reflection(out_refl);
            return NM_AIR_ERR_OUT_OF_MEMORY;
        }
        std::memcpy(arr, args.data(), args.size() * sizeof(NmAirReflArgument));
        out_refl->arguments = arr;
        out_refl->argument_count = static_cast<uint32_t>(args.size());
    }
    out_refl->types = nullptr;
    out_refl->type_count = 0;
    out_refl->members = nullptr;
    out_refl->member_count = 0;
    return NM_AIR_OK;
}

extern "C" void
nm_air_free_inspected_reflection(NmAirInspectedReflection *refl) {
    if (!refl) return;
    std::free(refl->arguments);
    std::free(refl->types);
    std::free(refl->members);
    std::memset(refl, 0, sizeof(*refl));
}

extern "C" NmAirStatus
nm_air_metallib_inspect_argument_buffer(const uint8_t *metallib_bytes,
                                        size_t metallib_size,
                                        const char *function_name,
                                        uint32_t buffer_index,
                                        const NmAirFuncConstValue *func_constants,
                                        uint32_t func_constant_count,
                                        NmAirInspectedArgBuf *out_argbuf) {
    if (!out_argbuf) return NM_AIR_ERR_INVALID_ARGUMENT;
    std::memset(out_argbuf, 0, sizeof(*out_argbuf));
    if (!metallib_bytes || !metallib_size) return NM_AIR_ERR_INVALID_ARGUMENT;
    const auto &api = rwa_api();
    if (!api.ok) return NM_AIR_ERR_BACKEND_UNAVAILABLE;
    const uint8_t *bc = nullptr;
    size_t bc_size = 0;
    if (!extract_bitcode(metallib_bytes, metallib_size, function_name, &bc, &bc_size)) {
        return NM_AIR_ERR_FUNCTION_NOT_FOUND;
    }
    std::vector<uint32_t> idx;
    std::vector<uint64_t> bits;
    for (uint32_t i = 0; i < func_constant_count && func_constants; ++i) {
        idx.push_back(func_constants[i].index);
        bits.push_back(fc_bits(func_constants[i]));
    }
    struct rwa_air_result res{};
    char why[256] = {};
    if (api.compile(bc, bc_size, function_name, idx.data(), bits.data(),
                    static_cast<uint32_t>(idx.size()), 0, &res, why, sizeof(why)) != 0) {
        return NM_AIR_ERR_NIR_LOWERING_FAILED;
    }
    std::vector<NmAirArgBufSlot> slots;
    uint32_t max_end = 0;
    if (res.num_bindings && res.bindings) {
        for (uint32_t i = 0; i < res.num_bindings; ++i) {
            const rwa_air_binding &rb = res.bindings[i];
            if (rb.argbuf_set != buffer_index) continue;
            NmAirArgBufSlot s{};
            s.argument_index = rb.argbuf_id;
            switch (rb.kind) {
                case RWA_AIR_RES_CONSTANT_BUFFER: s.kind = NM_AIR_ARGBUF_CONSTANT; break;
                case RWA_AIR_RES_DEVICE_BUFFER:
                case RWA_AIR_RES_THREADGROUP_BUFFER: s.kind = NM_AIR_ARGBUF_BUFFER; break;
                case RWA_AIR_RES_TEXTURE:
                case RWA_AIR_RES_IMAGE: s.kind = NM_AIR_ARGBUF_TEXTURE; break;
                case RWA_AIR_RES_SAMPLER: s.kind = NM_AIR_ARGBUF_SAMPLER; break;
                default: s.kind = NM_AIR_ARGBUF_BUFFER; break;
            }
            s.byte_offset = rb.argbuf_offset;
            s.byte_size = (s.kind == NM_AIR_ARGBUF_CONSTANT && rb.size) ? rb.size : 8u;
            s.nested_layout = UINT32_MAX;
            if (s.byte_offset + s.byte_size > max_end) max_end = s.byte_offset + s.byte_size;
            slots.push_back(s);
        }
    }
    api.result_free(&res);
    if (slots.empty()) return NM_AIR_ERR_INVALID_ARGUMENT;

    auto *layouts = static_cast<NmAirArgBufLayout *>(std::calloc(1, sizeof(NmAirArgBufLayout)));
    auto *slot_arr = static_cast<NmAirArgBufSlot *>(std::calloc(slots.size(), sizeof(NmAirArgBufSlot)));
    if (!layouts || !slot_arr) {
        std::free(layouts); std::free(slot_arr);
        return NM_AIR_ERR_OUT_OF_MEMORY;
    }
    layouts[0].encoded_length = max_end;
    layouts[0].alignment = 8u;
    layouts[0].slot_start = 0;
    layouts[0].slot_count = static_cast<uint32_t>(slots.size());
    std::memcpy(slot_arr, slots.data(), slots.size() * sizeof(NmAirArgBufSlot));
    out_argbuf->layouts = layouts;
    out_argbuf->layout_count = 1u;
    out_argbuf->slots = slot_arr;
    out_argbuf->slot_count = static_cast<uint32_t>(slots.size());
    return NM_AIR_OK;
}

extern "C" void
nm_air_free_inspected_argument_buffer(NmAirInspectedArgBuf *argbuf) {
    if (!argbuf) return;
    std::free(argbuf->layouts);
    std::free(argbuf->slots);
    std::memset(argbuf, 0, sizeof(*argbuf));
}

extern "C" NmAirStatus
nm_air_compiler_create(uint32_t chip_id, NmAirCompiler **out_compiler) {
    if (!out_compiler) return NM_AIR_ERR_INVALID_ARGUMENT;
    *out_compiler = nullptr;
    if (!rwa_api().ok) return NM_AIR_ERR_BACKEND_UNAVAILABLE;
    auto *c = new (std::nothrow) NmAirCompiler();
    if (!c) return NM_AIR_ERR_OUT_OF_MEMORY;
    c->chip_id = chip_id;
    *out_compiler = c;
    return NM_AIR_OK;
}

extern "C" void
nm_air_compiler_destroy(NmAirCompiler *compiler) {
    delete compiler;
}

extern "C" int
nm_air_compiler_has_mesa_backend(const NmAirCompiler *compiler) {
    return (compiler && rwa_api().ok) ? 1 : 0;
}

extern "C" const char *
nm_air_compiler_revision(void) {
    return "HakiOS M2b AIR->NIR->Bifrost (Mali-G76, Mesa 25.0.7 panfrost)";
}

extern "C" NmAirStatus
nm_air_compile(NmAirCompiler *compiler,
               const NmAirCompileRequest *req,
               NmAirCompiledShader *out_shader) {
    if (!out_shader) return NM_AIR_ERR_INVALID_ARGUMENT;
    std::memset(out_shader, 0, sizeof(*out_shader));
    if (!compiler || !req) return NM_AIR_ERR_INVALID_ARGUMENT;
    const auto &api = rwa_api();
    if (!api.ok) return NM_AIR_ERR_BACKEND_UNAVAILABLE;
    if (req->linked_function_count || req->visible_function_table_count ||
        req->stitched_function_count || req->missing_linked_function_count) {
        auto *msg = static_cast<char *>(std::malloc(96));
        if (msg) std::snprintf(msg, 96, "linked/stitched AIR functions are not supported by the Bifrost backend yet");
        out_shader->error_detail_utf8 = msg;
        return NM_AIR_ERR_MISSING_LINKED_FUNCTION;
    }

    std::string err;
    const uint8_t *bc = nullptr;
    size_t bc_size = 0;
    if (!req_bitcode(req, &bc, &bc_size, err)) {
        out_shader->error_detail_utf8 = strdup(err.c_str());
        return NM_AIR_ERR_INVALID_BITCODE;
    }

    std::vector<uint32_t> idx;
    std::vector<uint64_t> bits;
    std::vector<NmAirFuncConstValue> fc_vals;
    for (uint32_t i = 0; i < req->func_constant_count && req->func_constants; ++i) {
        idx.push_back(req->func_constants[i].index);
        bits.push_back(fc_bits(req->func_constants[i]));
        fc_vals.push_back(req->func_constants[i]);
    }

    struct rwa_air_result res{};
    char why[512] = {};
    if (api.compile(bc, bc_size, req->function_name, idx.data(), bits.data(),
                    static_cast<uint32_t>(idx.size()), 1, &res, why, sizeof(why)) != 0) {
        out_shader->error_detail_utf8 = strdup(why[0] ? why : "Bifrost compile failed");
        api.result_free(&res);
        return NM_AIR_ERR_IR3_COMPILE_FAILED;
    }
    if (!res.binary || res.binary_size == 0) {
        out_shader->error_detail_utf8 = strdup("Bifrost compiler produced no binary");
        api.result_free(&res);
        return NM_AIR_ERR_IR3_COMPILE_FAILED;
    }

    struct rwa_air_fc *fcs = nullptr;
    uint32_t fc_count = 0;
    api.list_fc(bc, bc_size, &fcs, &fc_count, nullptr, 0);

    auto *bin = static_cast<uint8_t *>(std::malloc(res.binary_size));
    if (!bin) {
        if (fcs) api.free_fc(fcs);
        api.result_free(&res);
        return NM_AIR_ERR_OUT_OF_MEMORY;
    }
    std::memcpy(bin, res.binary, res.binary_size);
    out_shader->ir3_bytes = bin;
    out_shader->ir3_byte_count = res.binary_size;

    fill_nm_reflection(res, out_shader->reflection, req, bin, res.binary_size, fcs, fc_count);
    {
        std::vector<uint32_t> vs_locs;
        if (res.stage == RWA_AIR_STAGE_VERTEX && res.inputs) {
            for (uint32_t i = 0; i < res.num_inputs; i++)
                vs_locs.push_back(res.inputs[i].location);
        }
        std::vector<uint32_t> buf_slots;
        for (uint32_t i = 0; i < res.num_bindings && res.bindings; i++) {
            const rwa_air_binding &rb = res.bindings[i];
            uint32_t slot = 0xFFFFFFFFu;
            if (rb.argbuf_set != RWA_AIR_NO_ARGBUF) {
                slot = rb.argbuf_set;
            } else if (rb.kind == RWA_AIR_RES_CONSTANT_BUFFER ||
                       rb.kind == RWA_AIR_RES_DEVICE_BUFFER) {
                slot = rb.index;
            }
            if (slot == 0xFFFFFFFFu || slot >= 32u) continue;
            bool seen = false;
            for (uint32_t s : buf_slots) if (s == slot) { seen = true; break; }
            if (!seen) buf_slots.push_back(slot);
        }
        std::vector<NmAirM2bTextureSlot> tex_slots;
        for (uint32_t i = 0; i < res.num_bindings && res.bindings; i++) {
            const rwa_air_binding &rb = res.bindings[i];
            if (rb.argbuf_set != RWA_AIR_NO_ARGBUF) continue;
            if (rb.kind != RWA_AIR_RES_TEXTURE) continue;
            if (rb.index >= 16u) continue;
            bool seen = false;
            for (const auto &x : tex_slots) if (x.index == rb.index) { seen = true; break; }
            if (seen) continue;
            NmAirM2bTextureSlot ts{};
            ts.index = rb.index;
            ts.tex_type = rb.tex_type;
            ts.is_depth = rb.tex_is_depth ? 1u : 0u;
            ts.elem_class = 0u;
            if (rb.type_name[0]) {
                if (strstr(rb.type_name, "uint")) ts.elem_class = 1u;
                else if (strstr(rb.type_name, "int")) ts.elem_class = 2u;
            }
            tex_slots.push_back(ts);
        }
        std::vector<uint32_t> samp_slots;
        for (uint32_t i = 0; i < res.num_bindings && res.bindings; i++) {
            const rwa_air_binding &rb = res.bindings[i];
            if (rb.argbuf_set != RWA_AIR_NO_ARGBUF) continue;
            if (rb.kind != RWA_AIR_RES_SAMPLER) continue;
            if (rb.inline_sampler) continue;
            if (rb.index >= 16u) continue;
            bool seen = false;
            for (uint32_t s : samp_slots) if (s == rb.index) { seen = true; break; }
            if (!seen) samp_slots.push_back(rb.index);
        }
        std::lock_guard<std::mutex> lk(g_m2b_bin_cache_mu);
        bool exists = false;
        for (const auto &e : g_m2b_bin_cache) {
            if (e->binary.size() == res.binary_size &&
                std::memcmp(e->binary.data(), bin, res.binary_size) == 0) {
                exists = true;
                if (e->vs_attr_locs.empty() && !vs_locs.empty())
                    e->vs_attr_locs = vs_locs;
                if (e->buffer_slots.empty() && !buf_slots.empty())
                    e->buffer_slots = buf_slots;
                if (e->texture_slots.empty() && !tex_slots.empty())
                    e->texture_slots = tex_slots;
                if (e->sampler_slots.empty() && !samp_slots.empty())
                    e->sampler_slots = samp_slots;
                if (e->func_constants.empty() && !fc_vals.empty())
                    e->func_constants = fc_vals;
                break;
            }
        }
        if (!exists) {
            auto e = std::make_unique<M2bBinaryCacheEntry>();
            e->binary.assign(bin, bin + res.binary_size);
            e->bitcode.assign(bc, bc + bc_size);
            if (req->function_name) e->entry = req->function_name;
            e->vs_attr_locs = std::move(vs_locs);
            e->buffer_slots = std::move(buf_slots);
            e->texture_slots = std::move(tex_slots);
            e->sampler_slots = std::move(samp_slots);
            e->func_constants = std::move(fc_vals);
            g_m2b_bin_cache.push_back(std::move(e));
        }
    }
    if (fcs) api.free_fc(fcs);
    api.result_free(&res);
    return NM_AIR_OK;
}

namespace {
void free_nm_reflection_arrays(NmAirReflection &r) {
    std::free(r.bindings);
    std::free(r.inputs);
    std::free(r.outputs);
    std::free(r.func_constants);
    std::free(r.ubo_ranges);
    std::free(r.inline_samplers);
    std::free(r.imm_words);
    r.bindings = nullptr; r.inputs = nullptr; r.outputs = nullptr;
    r.func_constants = nullptr; r.ubo_ranges = nullptr; r.inline_samplers = nullptr;
    r.imm_words = nullptr;
}
}

extern "C" NmAirStatus
nm_air_shader_clone(const NmAirCompiledShader *src, NmAirCompiledShader *dst) {
    if (!dst) return NM_AIR_ERR_INVALID_ARGUMENT;
    std::memset(dst, 0, sizeof(*dst));
    if (!src) return NM_AIR_ERR_INVALID_ARGUMENT;

    auto dup_bytes = [](uint8_t *&d, const uint8_t *s, size_t n) -> bool {
        if (!s || !n) return true;
        d = static_cast<uint8_t *>(std::malloc(n));
        if (!d) return false;
        std::memcpy(d, s, n);
        return true;
    };
    auto dup_str = [](char *&d, const char *s) -> bool {
        if (!s) return true;
        d = strdup(s);
        return d != nullptr;
    };
    auto dup_arr = [](auto *&d, const auto *s, uint32_t n) -> bool {
        using T = std::remove_pointer_t<std::remove_reference_t<decltype(d)>>;
        if (!s || !n) return true;
        d = static_cast<T *>(std::calloc(n, sizeof(T)));
        if (!d) return false;
        std::memcpy(d, s, (size_t)n * sizeof(T));
        return true;
    };

    dst->reflection = src->reflection;
    free_nm_reflection_arrays(dst->reflection); /* null out pointer fields copied from src */
    bool ok = true;
    ok = ok && dup_bytes(dst->ir3_bytes, src->ir3_bytes, src->ir3_byte_count);
    if (ok) dst->ir3_byte_count = src->ir3_byte_count;
    ok = ok && dup_str(dst->disasm_utf8, src->disasm_utf8);
    if (ok) dst->disasm_bytes = dst->disasm_utf8 ? src->disasm_bytes : 0;
    ok = ok && dup_str(dst->nir_utf8, src->nir_utf8);
    if (ok) dst->nir_bytes = dst->nir_utf8 ? src->nir_bytes : 0;
    ok = ok && dup_str(dst->error_detail_utf8, src->error_detail_utf8);
    const NmAirReflection &sr = src->reflection;
    NmAirReflection &dr = dst->reflection;
    ok = ok && dup_arr(dr.bindings, sr.bindings, sr.binding_count);
    ok = ok && dup_arr(dr.inputs, sr.inputs, sr.input_count);
    ok = ok && dup_arr(dr.outputs, sr.outputs, sr.output_count);
    ok = ok && dup_arr(dr.func_constants, sr.func_constants, sr.func_constant_count);
    ok = ok && dup_arr(dr.ubo_ranges, sr.ubo_ranges, sr.ubo_range_count);
    ok = ok && dup_arr(dr.inline_samplers, sr.inline_samplers, sr.inline_sampler_count);
    ok = ok && dup_arr(dr.imm_words, sr.imm_words, sr.imm_word_count);
    if (!ok) {
        nm_air_shader_free(dst);
        return NM_AIR_ERR_OUT_OF_MEMORY;
    }
    return NM_AIR_OK;
}

extern "C" void
nm_air_shader_free(NmAirCompiledShader *shader) {
    if (!shader) return;
    std::free(shader->ir3_bytes);
    std::free(shader->disasm_utf8);
    std::free(shader->nir_utf8);
    std::free(shader->error_detail_utf8);
    free_nm_reflection_arrays(shader->reflection);
    std::memset(shader, 0, sizeof(*shader));
}

extern "C" NmAirStatus
nm_air_link_vs_fs(const NmAirReflection *vs, const NmAirReflection *fs, NmAirVsFsLinkage *out_link) {
    if (!out_link) return NM_AIR_ERR_INVALID_ARGUMENT;
    std::memset(out_link, 0, sizeof(*out_link));
    if (!vs || !fs) return NM_AIR_ERR_INVALID_ARGUMENT;
    /* Bifrost does not use Adreno's VPC/VS_OUTPUT register packing; report no
     * fixed-function locations (0xFF) so NativeMetal's A740 PM4 path stays off. */
    out_link->pos_loc = 0xFFu;
    out_link->psize_loc = 0xFFu;
    out_link->layer_loc = 0xFFu;
    out_link->viewport_loc = 0xFFu;
    out_link->primid_loc = 0xFFu;
    out_link->viewid_loc = 0xFFu;
    out_link->clip_dist_03_loc = 0xFFu;
    out_link->clip_dist_47_loc = 0xFFu;
    uint32_t vo = vs->output_count;
    if (vo > 32u) vo = 32u;
    out_link->vs_out_count = vo;
    out_link->sp_out_reg_count = (vo + 1u) / 2u;
    out_link->sp_vpc_dst_count = (vo + 3u) / 4u;
    return NM_AIR_OK;
}

/* AIR cache ABI: M2b compiles through the Bifrost backend without a disk cache. */
extern "C" NmAirStatus
nm_air_cache_compute_key(uint32_t chip_id, const NmAirCompileRequest *req, NmAirCacheKey *out_key) {
    (void)chip_id; (void)req;
    if (out_key) std::memset(out_key, 0, sizeof(*out_key));
    return NM_AIR_ERR_BACKEND_UNAVAILABLE;
}

extern "C" NmAirCacheStatus
nm_air_cache_load(const char *cache_dir, uint32_t chip_id, const NmAirCacheKey *key,
                  NmAirCompiledShader *out_shader) {
    (void)cache_dir; (void)chip_id; (void)key;
    if (out_shader) std::memset(out_shader, 0, sizeof(*out_shader));
    return NM_AIR_CACHE_MISS;
}

extern "C" NmAirCacheStatus
nm_air_cache_load_pack(const char *pack_path, uint32_t chip_id, const NmAirCacheKey *key,
                       NmAirCompiledShader *out_shader) {
    return nm_air_cache_load(pack_path, chip_id, key, out_shader);
}

extern "C" NmAirCacheStatus
nm_air_cache_load_pack_ex(const char *pack_path, uint32_t chip_id, const NmAirCacheKey *key,
                          int allow_mmap, NmAirCompiledShader *out_shader) {
    (void)allow_mmap;
    return nm_air_cache_load(pack_path, chip_id, key, out_shader);
}

extern "C" NmAirCacheStatus
nm_air_cache_store(const char *cache_dir, const NmAirCacheKey *key, const NmAirCompiledShader *shader) {
    (void)cache_dir; (void)key; (void)shader;
    return NM_AIR_CACHE_ERR_INVALID;
}

extern "C" NmAirStatus
nm_air_compile_cached(NmAirCompiler *compiler, const char *cache_dir,
                      const NmAirCompileRequest *req, NmAirCompiledShader *out_shader,
                      int *out_cache_hit) {
    (void)cache_dir;
    if (out_cache_hit) *out_cache_hit = 0;
    return nm_air_compile(compiler, req, out_shader);
}
