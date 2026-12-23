/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* M1 bring-up only: tiny stand-ins for the pm4-a740 ABI symbols referenced by the frontend.
 * Real Adreno descriptor/layout math is not used on S10; textures are not part of M1 bring-up. */
#include <stdint.h>
#include <string.h>

#include "pm4_a740/descriptors_a740.h"
#include "pm4_a740/ubwc_a740.h"
#include "pm4_a740/pm4_a740_cabi.h"

NmEmitStatus nm_a740_pack_buffer_descriptor(uint64_t gpu_va, uint64_t size_bytes, uint32_t out_dwords[16]) {
    (void)gpu_va; (void)size_bytes; if (out_dwords) memset(out_dwords, 0, 16 * sizeof(uint32_t));
    return NM_EMIT_OK;
}
NmEmitStatus nm_a740_pack_buffer_u8_descriptor(uint64_t gpu_va, uint64_t size_bytes, uint32_t out_dwords[16]) {
    (void)gpu_va; (void)size_bytes; if (out_dwords) memset(out_dwords, 0, 16 * sizeof(uint32_t));
    return NM_EMIT_OK;
}
NmEmitStatus nm_a740_pack_ubo_descriptor(uint64_t gpu_va, uint64_t size_bytes, uint32_t out_dwords[16]) {
    (void)gpu_va; (void)size_bytes; if (out_dwords) memset(out_dwords, 0, 16 * sizeof(uint32_t));
    return NM_EMIT_OK;
}
NmEmitStatus nm_a740_pack_texture_descriptor_ex(const NmA740TextureDescParams *params,
                                                const uint8_t swizzle_rgba[4], float min_lod_clamp,
                                                uint32_t out_dwords[16]) {
    (void)params; (void)swizzle_rgba; (void)min_lod_clamp;
    if (out_dwords) memset(out_dwords, 0, 16 * sizeof(uint32_t));
    return NM_EMIT_OK;
}
NmEmitStatus nm_a740_pack_null_texture_descriptor(uint32_t out_dwords[16]) {
    if (out_dwords) memset(out_dwords, 0, 16 * sizeof(uint32_t));
    return NM_EMIT_OK;
}
NmEmitStatus nm_a740_pack_sampler_descriptor(const NmA740SamplerDescParams *params, uint32_t out_dwords[16]) {
    (void)params; if (out_dwords) memset(out_dwords, 0, 16 * sizeof(uint32_t));
    return NM_EMIT_OK;
}
NmEmitStatus nm_a740_compute_ubwc4_layout(uint32_t width, uint32_t height, uint16_t pixel_format,
                                          uint32_t sample_count, uint32_t mip_levels, uint32_t layers,
                                          NmA740Ubwc4Layout *out_layout) {
    (void)width; (void)height; (void)pixel_format; (void)sample_count; (void)mip_levels; (void)layers;
    if (out_layout) memset(out_layout, 0, sizeof(*out_layout));
    return NM_EMIT_OK;
}
NmEmitStatus nm_a740_compute_ubwc4_mip_layout(uint32_t width, uint32_t height, uint16_t pixel_format,
                                              uint32_t sample_count, uint32_t mip_levels, uint32_t layers,
                                              NmA740Ubwc4MipLayout *out_mip_layout) {
    (void)width; (void)height; (void)pixel_format; (void)sample_count; (void)mip_levels; (void)layers;
    if (out_mip_layout) memset(out_mip_layout, 0, sizeof(*out_mip_layout));
    return NM_EMIT_OK;
}
NmEmitStatus nm_a740_compute_tiled63_layout(uint32_t width, uint32_t height, uint16_t pixel_format,
                                            uint32_t sample_count, uint32_t layers,
                                            NmA740Tiled63Layout *out_layout) {
    (void)width; (void)height; (void)pixel_format; (void)sample_count; (void)layers;
    if (out_layout) memset(out_layout, 0, sizeof(*out_layout));
    return NM_EMIT_OK;
}
NmEmitStatus nm_a740_compute_d32s8_stencil_plane_ubwc(uint32_t width, uint32_t height, uint32_t sample_count,
                                                      uint64_t *out_stencil_offset,
                                                      NmA740Tiled63Layout *out_stencil_layout) {
    (void)width; (void)height; (void)sample_count;
    if (out_stencil_offset) *out_stencil_offset = 0;
    if (out_stencil_layout) memset(out_stencil_layout, 0, sizeof(*out_stencil_layout));
    return NM_EMIT_OK;
}
void nm_pm4_a740_get_fb_guard_stats(NmPm4FbGuardStats *out_stats) {
    if (out_stats) memset(out_stats, 0, sizeof(*out_stats));
}
void nm_pm4_a740_get_pass_emit_stats(NmPm4PassEmitStats *out_stats) {
    if (out_stats) memset(out_stats, 0, sizeof(*out_stats));
}
uint64_t nm_pm4_a740_get_msaa_gmem_emitted(void) { return 0; }
