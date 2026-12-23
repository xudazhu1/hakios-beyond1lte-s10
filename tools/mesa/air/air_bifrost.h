/*
 * HakiOS M2b: AIR -> NIR -> Bifrost (Mesa panfrost, Mali-G76 / Bifrost v7)
 * compile-only API exported from libhakiosair.dylib for NativeMetal's
 * nm_air_* C ABI bridge (native-metal/port/nm_air_m2_bridge.cpp).
 *
 * This header is plain C (C++-safe) and mentions no NIR/Gallium types so the
 * NativeMetal side can include it without Mesa headers.
 *
 * SPDX-License-Identifier: MIT
 */

#ifndef RWA_AIR_BIFROST_H
#define RWA_AIR_BIFROST_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Same numeric values as NativeMetal's NmAirShaderStage (air_to_nir_cabi.h). */
#define RWA_AIR_STAGE_VERTEX   UINT32_C(0)
#define RWA_AIR_STAGE_FRAGMENT UINT32_C(1)
#define RWA_AIR_STAGE_COMPUTE  UINT32_C(2)
#define RWA_AIR_STAGE_VISIBLE  UINT32_C(4)
#define RWA_AIR_STAGE_UNKNOWN  UINT32_C(255)

/* Same numeric values as air_module.h's enum air_resource_kind. */
enum rwa_air_resource_kind {
   RWA_AIR_RES_CONSTANT_BUFFER = 0,
   RWA_AIR_RES_DEVICE_BUFFER = 1,
   RWA_AIR_RES_THREADGROUP_BUFFER = 2,
   RWA_AIR_RES_TEXTURE = 3,
   RWA_AIR_RES_IMAGE = 4,
   RWA_AIR_RES_SAMPLER = 5,
};

#define RWA_AIR_NO_ARGBUF UINT32_C(0xFFFFFFFF)

/* Same numeric values as NmAirFuncConstType (air_to_nir_cabi.h). */
enum rwa_air_fc_type {
   RWA_AIR_FC_BOOL = 1,
   RWA_AIR_FC_INT8 = 2,
   RWA_AIR_FC_UINT8 = 3,
   RWA_AIR_FC_INT16 = 4,
   RWA_AIR_FC_UINT16 = 5,
   RWA_AIR_FC_INT32 = 6,
   RWA_AIR_FC_UINT32 = 7,
   RWA_AIR_FC_FLOAT = 8,
   RWA_AIR_FC_HALF = 9,
   RWA_AIR_FC_INT64 = 10,
   RWA_AIR_FC_UINT64 = 11,
   RWA_AIR_FC_BFLOAT = 12,
};

struct rwa_air_binding {
   uint32_t kind;          /* enum rwa_air_resource_kind */
   uint32_t index;         /* Metal [[buffer(n)]] / [[texture(n)]] / [[sampler(n)]] index */
   uint32_t size;          /* air.buffer_size when present */
   uint32_t read, write;   /* declared access */
   uint32_t argbuf_set;    /* RWA_AIR_NO_ARGBUF when not an argument-buffer member */
   uint32_t argbuf_id;     /* [[id(n)]] inside the set */
   uint32_t argbuf_offset; /* byte offset in the set */
   uint32_t inline_sampler;
   uint64_t sampler_state; /* raw apple constexpr sampler word */
   uint32_t address_s, address_t, address_r;
   uint32_t mag_filter, min_filter, mip_filter;
   uint32_t unnormalized_coords, compare_func, max_anisotropy, border_color;
   float lod_min, lod_max;
   uint32_t tex_type;      /* MTLTextureType numeric value */
   uint32_t tex_is_depth;
   uint32_t null_texture;
   char name[64];
   char type_name[64];
};

struct rwa_air_io {
   uint32_t location;
   uint32_t slot;
   uint32_t components;
   uint32_t compmask;
   uint32_t bit_size;
   uint32_t driver_location;
   uint32_t interp_mode;   /* 0 smooth, 1 flat, 2 noperspective */
   uint32_t used;
   uint32_t aliased_components;
   char name[64];
   char type_name[64];
};

/* rwa_air_result.flags */
enum rwa_air_result_flags {
   RWA_AIR_RESULT_WRITES_DEPTH = 1u << 0,
   RWA_AIR_RESULT_CAN_DISCARD = 1u << 1,
   RWA_AIR_RESULT_WRITES_GLOBAL = 1u << 2,
   RWA_AIR_RESULT_EARLY_FRAGMENT_TESTS = 1u << 3,
   RWA_AIR_RESULT_WRITES_COVERAGE = 1u << 4,
   RWA_AIR_RESULT_USES_BARRIER = 1u << 5,
   RWA_AIR_RESULT_USES_SUBGROUPS = 1u << 6,
};

struct rwa_air_result {
   uint32_t stage;         /* RWA_AIR_STAGE_* */
   uint32_t local_size[3];
   uint32_t group_size_variable;
   uint32_t shared_bytes;  /* static threadgroup memory */
   uint32_t work_reg_count;
   uint32_t tls_size;
   uint32_t wls_size;
   uint32_t push_count;    /* uniform words pushed as fast-access uniforms */
   uint32_t flags;         /* enum rwa_air_result_flags */
   uint32_t attr_read_mask;
   uint32_t num_bindings;
   struct rwa_air_binding *bindings;
   uint32_t num_inputs;
   struct rwa_air_io *inputs;
   uint32_t num_outputs;
   struct rwa_air_io *outputs;
   uint32_t num_vattrs;
   struct rwa_air_io *vertex_attrs;
   void *binary;           /* Bifrost machine code (malloc'd) */
   size_t binary_size;
};

struct rwa_air_fc {
   uint32_t index;
   uint32_t type;          /* enum rwa_air_fc_type */
   uint32_t required;
   char name[64];
};

/*
 * Compile one AIR module (raw or 0x0B17C0DE-wrapped LLVM bitcode) to Bifrost.
 * Function constants are passed as parallel arrays of (index, 64-bit bits).
 * compile_binary == 0 stops after AIR -> NIR interface translation and fills
 * only the reflection fields (binary is NULL).
 *
 * Returns 0 on success, -1 on failure with a sentence in `why`.
 */
int rwa_air_compile(const void *bitcode, size_t size, const char *entry,
                    const uint32_t *fc_index, const uint64_t *fc_bits, uint32_t fc_count,
                    int compile_binary, struct rwa_air_result *out,
                    char *why, size_t why_size);
void rwa_air_result_free(struct rwa_air_result *out);

int rwa_air_list_function_constants(const void *bitcode, size_t size,
                                    struct rwa_air_fc **out, uint32_t *out_count,
                                    char *why, size_t why_size);
void rwa_air_free_function_constants(struct rwa_air_fc *fcs);

#ifdef __cplusplus
}
#endif

#endif /* RWA_AIR_BIFROST_H */
