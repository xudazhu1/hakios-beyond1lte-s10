/*
 * HakiOS M2b: AIR -> NIR -> Bifrost (Mali-G76 / Bifrost v7) compile backend.
 *
 * Uses the project's AIR frontend (air_to_nir) and Mesa panfrost's Bifrost
 * compiler (bifrost_preprocess_nir + bifrost_compile_shader_nir, PAN_ARCH 7
 * code built into libpanfrost_bifrost.a).  No Gallium screen/device is needed;
 * the only driver helper called is panfrost_nir_lower_sysvals, the same pass
 * the Gallium panfrost driver runs before the backend.
 *
 * SPDX-License-Identifier: MIT
 */

#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "air_module.h"
#include "nir.h"
#include "nir_builder.h"
#include "nir_air.h"
#include "util/half_float.h"
#include "util/ralloc.h"
#include "util/u_dynarray.h"

#include "panfrost/compiler/bifrost_compile.h"

#include "air_bifrost_priv.h"

/* From Mesa's Gallium panfrost driver (panfrost/lib/pan_shader.h has the
 * direct prototype; it pulls in GenXML, so it is declared here instead).
 * bifrost_compile.c defines it in libpanfrost_bifrost.a. */
extern void bifrost_preprocess_nir(nir_shader *nir, unsigned gpu_id);

/* From panfrost driver pan_nir_lower_sysvals.c (linked into libhakiosair).
 * The real struct panfrost_sysvals is small; a 4 KiB scratch area is ample. */
extern bool panfrost_nir_lower_sysvals(nir_shader *s, unsigned arch, void *sysvals);

#define NAIR_BIFROST_GPU_ID 0x7000u /* Bifrost v7 (Mali-G76), pan_arch() == 7 */
#define NAIR_BIFROST_ARCH   7u

static void
nair_say(char *why, size_t why_size, const char *fmt, ...)
{
   if (!why || !why_size)
      return;
   va_list ap;
   va_start(ap, fmt);
   vsnprintf(why, why_size, fmt, ap);
   va_end(ap);
}

static void
nair_copy_str(char *dst, size_t dst_size, const char *src)
{
   if (!dst || !dst_size)
      return;
   if (!src)
      src = "";
   snprintf(dst, dst_size, "%s", src);
}

static uint32_t
nair_tex_type_from_name(const char *name)
{
   /* MTLTextureType: 1D=0, 1DArray=1, 2D=2, 2DArray=3, 2DMultisample=4,
    * Cube=5, CubeArray=6, 3D=7, 2DMultisampleArray=8, TextureBuffer=9. */
   if (!name)
      return 2u;
   bool is_array = strstr(name, "_array") != NULL;
   bool is_ms = strstr(name, "_ms") != NULL;
   if (strstr(name, "1d"))
      return is_array ? 1u : 0u;
   if (strstr(name, "3d"))
      return 7u;
   if (strstr(name, "cube"))
      return is_array ? 6u : 5u;
   if (strstr(name, "buffer"))
      return 9u;
   if (strstr(name, "2d"))
      return is_ms ? (is_array ? 8u : 4u) : (is_array ? 3u : 2u);
   return 2u;
}

static uint32_t
nair_stage_from_mesa(gl_shader_stage stage)
{
   switch (stage) {
   case MESA_SHADER_VERTEX: return RWA_AIR_STAGE_VERTEX;
   case MESA_SHADER_FRAGMENT: return RWA_AIR_STAGE_FRAGMENT;
   case MESA_SHADER_COMPUTE: return RWA_AIR_STAGE_COMPUTE;
   default: return RWA_AIR_STAGE_UNKNOWN;
   }
}

/* ---- finalize_for_gallium (same three passes as air_metal.c) ------------ */

static int
nair_type_size_vec4(const struct glsl_type *type, bool bindless)
{
   return glsl_count_attribute_slots(type, false);
}

static bool
nair_shift_ubo_index(nir_builder *b, nir_intrinsic_instr *intr, void *data)
{
   if (intr->intrinsic != nir_intrinsic_load_ubo &&
       intr->intrinsic != nir_intrinsic_get_ubo_size)
      return false;
   b->cursor = nir_before_instr(&intr->instr);
   nir_src_rewrite(&intr->src[0], nir_iadd_imm(b, intr->src[0].ssa, *(const unsigned *)data));
   return true;
}

static void
nair_finalize_for_bifrost(nir_shader *nir)
{
   /* panfrost's ubo_base = 1 (slot 0 is the default block) */
   static unsigned ubo_base = 1;
   NIR_PASS(_, nir, nir_shader_intrinsics_pass, nair_shift_ubo_index,
            nir_metadata_control_flow, &ubo_base);
   nir->info.num_ubos += 1;
   nir->info.first_ubo_is_default_ubo = true;

   /* Bifrost reports fs_position_is_sysval = true */
   NIR_PASS(_, nir, nir_lower_system_values);

   static const nir_lower_compute_system_values_options cs_opts = { 0 };
   NIR_PASS(_, nir, nir_lower_compute_system_values, &cs_opts);

   NIR_PASS(_, nir, nir_lower_io, nir_var_shader_in | nir_var_shader_out,
            nair_type_size_vec4, nir_lower_io_use_interpolated_input_intrinsics);
}

/* ---- reflection collection from air_shader_info -------------------------- */

static void
nair_fill_bindings(struct rwa_air_result *out, const struct air_shader_info *info)
{
   out->num_bindings = info->num_resources;
   if (!info->num_resources)
      return;
   out->bindings = calloc(info->num_resources, sizeof(*out->bindings));
   if (!out->bindings) {
      out->num_bindings = 0;
      return;
   }
   for (unsigned i = 0; i < info->num_resources; i++) {
      const struct air_resource *r = &info->resources[i];
      struct rwa_air_binding *b = &out->bindings[i];
      b->kind = (uint32_t)r->kind;
      b->index = r->index;
      b->size = r->size;
      b->read = r->read ? 1u : 0u;
      b->write = r->write ? 1u : 0u;
      b->argbuf_set = (r->argbuf_set == ~0u) ? RWA_AIR_NO_ARGBUF : r->argbuf_set;
      b->argbuf_id = r->argbuf_id;
      b->argbuf_offset = r->argbuf_offset;
      b->inline_sampler = r->inline_sampler ? 1u : 0u;
      b->sampler_state = r->sampler_state;
      if (r->inline_sampler) {
         b->address_s = (uint32_t)r->sampler.address[0];
         b->address_t = (uint32_t)r->sampler.address[1];
         b->address_r = (uint32_t)r->sampler.address[2];
         b->mag_filter = (uint32_t)r->sampler.mag_filter;
         b->min_filter = (uint32_t)r->sampler.min_filter;
         b->mip_filter = (uint32_t)r->sampler.mip_filter;
         b->unnormalized_coords = r->sampler.pixel_coord ? 1u : 0u;
         b->compare_func = r->sampler.compare_func;
         b->max_anisotropy = r->sampler.max_anisotropy;
         b->border_color = r->sampler.border_color;
         b->lod_min = _mesa_half_to_float(r->sampler.lod_min);
         b->lod_max = _mesa_half_to_float(r->sampler.lod_max);
      }
      b->tex_type = nair_tex_type_from_name(r->type_name);
      b->tex_is_depth = (r->type_name && strstr(r->type_name, "depth")) ? 1u : 0u;
      b->null_texture = r->null_texture ? 1u : 0u;
      nair_copy_str(b->name, sizeof(b->name), r->name);
      nair_copy_str(b->type_name, sizeof(b->type_name), r->type_name);
   }
}

static void
nair_fill_io_arrays(struct rwa_air_result *out, const struct air_shader_info *info)
{
   const uint32_t stage = out->stage;
   const unsigned nv = info->num_varyings;
   const unsigned na = info->num_vertex_attributes;

   if (stage == RWA_AIR_STAGE_VERTEX) {
      /* inputs: [[stage_in]] attributes */
      out->num_inputs = na;
      if (na) {
         out->inputs = calloc(na, sizeof(*out->inputs));
         if (!out->inputs) out->num_inputs = 0;
      }
      for (unsigned i = 0; i < out->num_inputs; i++) {
         const struct air_vertex_attribute *a = &info->vertex_attributes[i];
         struct rwa_air_io *io = &out->inputs[i];
         io->location = a->index;
         io->slot = a->location;
         io->components = a->components;
         io->compmask = a->components >= 8u ? 0xFFu : ((1u << a->components) - 1u);
         io->bit_size = a->bit_size;
         io->driver_location = a->driver_location;
         io->interp_mode = 0;
         io->used = a->used ? 1u : 0u;
         nair_copy_str(io->name, sizeof(io->name), a->name);
         nair_copy_str(io->type_name, sizeof(io->type_name), a->type_name);
      }
      /* outputs: varyings written by the VS */
      out->num_outputs = nv;
      if (nv) {
         out->outputs = calloc(nv, sizeof(*out->outputs));
         if (!out->outputs) out->num_outputs = 0;
      }
      for (unsigned i = 0; i < out->num_outputs; i++) {
         const struct air_varying *v = &info->varyings[i];
         struct rwa_air_io *io = &out->outputs[i];
         io->slot = v->slot;
         io->location = v->slot;
         io->components = v->components;
         io->compmask = v->components >= 8u ? 0xFFu : ((1u << v->components) - 1u);
         io->interp_mode = v->no_perspective ? 2u : (v->flat ? 1u : 0u);
         io->used = 1u;
         nair_copy_str(io->name, sizeof(io->name), v->name);
      }
   } else if (stage == RWA_AIR_STAGE_FRAGMENT) {
      /* inputs: varyings read by the FS */
      out->num_inputs = nv;
      if (nv) {
         out->inputs = calloc(nv, sizeof(*out->inputs));
         if (!out->inputs) out->num_inputs = 0;
      }
      for (unsigned i = 0; i < out->num_inputs; i++) {
         const struct air_varying *v = &info->varyings[i];
         struct rwa_air_io *io = &out->inputs[i];
         io->slot = v->slot;
         io->location = v->slot;
         io->components = v->components;
         io->compmask = v->components >= 8u ? 0xFFu : ((1u << v->components) - 1u);
         io->interp_mode = v->no_perspective ? 2u : (v->flat ? 1u : 0u);
         io->used = 1u;
         nair_copy_str(io->name, sizeof(io->name), v->name);
      }
      /* outputs: colour render targets the FS writes (location 0..N-1) */
      unsigned rt = info->num_render_targets;
      if (rt > 8u)
         rt = 8u;
      out->num_outputs = rt;
      if (rt) {
         out->outputs = calloc(rt, sizeof(*out->outputs));
         if (!out->outputs) out->num_outputs = 0;
      }
      for (unsigned i = 0; i < out->num_outputs; i++) {
         struct rwa_air_io *io = &out->outputs[i];
         io->location = i;
         io->slot = FRAG_RESULT_DATA0 + i;
         io->components = 4u;
         io->compmask = 0xFu;
         io->aliased_components = 0xFu;
         io->used = 1u;
      }
   }
   out->attr_read_mask = info->vertex_attributes_read;
}

/* ---- reflection-only / compile entry ------------------------------------ */

int
nair_bifrost_compile(const void *bitcode, size_t size, const char *entry,
                     const uint32_t *fc_index, const uint64_t *fc_bits, uint32_t fc_count,
                     int compile_binary, struct rwa_air_result *out,
                     char *why, size_t why_size)
{
   if (!out)
      return -1;
   memset(out, 0, sizeof(*out));
   if (!bitcode || size < 4) {
      nair_say(why, why_size, "%zu bytes is not a shader module", size);
      return -1;
   }

   void *mem_ctx = ralloc_context(NULL);
   if (!mem_ctx) {
      nair_say(why, why_size, "out of memory");
      return -1;
   }

   struct air_constant_value *constants = NULL;
   unsigned num_constants = air_module_function_constants(mem_ctx, bitcode, size, &constants);
   if (num_constants && constants && fc_count && fc_index && fc_bits) {
      for (uint32_t i = 0; i < fc_count; i++) {
         for (unsigned k = 0; k < num_constants; k++) {
            if (constants[k].index == fc_index[i]) {
               constants[k].bits = fc_bits[i];
               constants[k].supplied = true;
               break;
            }
         }
      }
   }

   const struct air_to_nir_options options = {
      .constants = constants,
      .num_constants = num_constants,
      .interface_only = compile_binary == 0,
   };
   struct air_shader_info info;
   memset(&info, 0, sizeof(info));
   const char *error = NULL;
   nir_shader *nir = air_to_nir(mem_ctx, bitcode, size, entry, &options,
                                &bifrost_nir_options_v6, &info, &error);
   if (!nir) {
      nair_say(why, why_size, "%s", error ? error : "the AIR module could not be translated");
      ralloc_free(mem_ctx);
      return -1;
   }

   out->stage = nair_stage_from_mesa(nir->info.stage);
   if (out->stage == RWA_AIR_STAGE_UNKNOWN) {
      nair_say(why, why_size, "stage %d is not an entry point this backend compiles",
               (int)nir->info.stage);
      ralloc_free(mem_ctx);
      return -1;
   }
   out->shared_bytes = info.threadgroup_bytes;
   out->local_size[0] = nir->info.workgroup_size[0];
   out->local_size[1] = nir->info.workgroup_size[1];
   out->local_size[2] = nir->info.workgroup_size[2];
   out->group_size_variable = nir->info.workgroup_size_variable ? 1u : 0u;

   nair_fill_bindings(out, &info);
   nair_fill_io_arrays(out, &info);

   if (!compile_binary) {
      ralloc_free(mem_ctx);
      return 0;
   }

   /* Match the panfrost Gallium driver's graphics CSO path. */
   if (nir->info.stage == MESA_SHADER_VERTEX)
      nir_lower_viewport_transform(nir);
   nair_finalize_for_bifrost(nir);
   bifrost_preprocess_nir(nir, NAIR_BIFROST_GPU_ID);

   struct {
      uint32_t storage[1024];
   } sysvals;
   memset(&sysvals, 0, sizeof(sysvals));
   panfrost_nir_lower_sysvals(nir, NAIR_BIFROST_ARCH, &sysvals);

   struct panfrost_compile_inputs inputs;
   memset(&inputs, 0, sizeof(inputs));
   inputs.gpu_id = NAIR_BIFROST_GPU_ID;
   inputs.no_idvs = true;
   inputs.pushable_ubos = 0;

   struct util_dynarray binary;
   util_dynarray_init(&binary, NULL);
   struct pan_shader_info psi;
   memset(&psi, 0, sizeof(psi));
   bifrost_compile_shader_nir(nir, &inputs, &binary, &psi);

   out->work_reg_count = psi.work_reg_count;
   out->tls_size = psi.tls_size;
   out->wls_size = psi.wls_size;
   out->push_count = psi.push.count;
   if (psi.fs.writes_depth)
      out->flags |= RWA_AIR_RESULT_WRITES_DEPTH;
   if (psi.fs.can_discard)
      out->flags |= RWA_AIR_RESULT_CAN_DISCARD;
   if (psi.writes_global)
      out->flags |= RWA_AIR_RESULT_WRITES_GLOBAL;
   if (psi.fs.early_fragment_tests)
      out->flags |= RWA_AIR_RESULT_EARLY_FRAGMENT_TESTS;
   if (psi.fs.writes_coverage)
      out->flags |= RWA_AIR_RESULT_WRITES_COVERAGE;
   if (psi.contains_barrier)
      out->flags |= RWA_AIR_RESULT_USES_BARRIER;

   if (binary.size) {
      out->binary = malloc(binary.size);
      if (!out->binary) {
         util_dynarray_fini(&binary);
         ralloc_free(mem_ctx);
         nair_bifrost_result_free(out);
         nair_say(why, why_size, "out of memory copying the Bifrost binary");
         return -1;
      }
      memcpy(out->binary, binary.data, binary.size);
      out->binary_size = binary.size;
   } else {
      nair_bifrost_result_free(out);
      ralloc_free(mem_ctx);
      nair_say(why, why_size, "the Bifrost compiler emitted no code");
      return -1;
   }

   util_dynarray_fini(&binary);
   ralloc_free(mem_ctx);
   return 0;
}

void
nair_bifrost_result_free(struct rwa_air_result *out)
{
   if (!out)
      return;
   free(out->binary);
   free(out->bindings);
   free(out->inputs);
   free(out->outputs);
   free(out->vertex_attrs);
   memset(out, 0, sizeof(*out));
}

/* ---- !air.function_constants metadata ----------------------------------- */

static const struct air_named_md *
nair_find_named_md(const struct air_module *m, const char *name)
{
   for (unsigned i = 0; i < m->num_named_md; i++)
      if (m->named_md[i].name && !strcmp(m->named_md[i].name, name))
         return &m->named_md[i];
   return NULL;
}

static bool
nair_md_int(const struct air_md *md, uint64_t *out)
{
   if (!md || md->kind != AIR_MD_VALUE || !md->value)
      return false;
   return air_const_uint(md->value, out);
}

static uint32_t
nair_fc_type_from_name(const char *s)
{
   if (!s)
      return RWA_AIR_FC_UINT32;
   if (!strcmp(s, "bool")) return RWA_AIR_FC_BOOL;
   if (!strcmp(s, "char") || !strcmp(s, "i8")) return RWA_AIR_FC_INT8;
   if (!strcmp(s, "uchar") || !strcmp(s, "u8")) return RWA_AIR_FC_UINT8;
   if (!strcmp(s, "short") || !strcmp(s, "i16")) return RWA_AIR_FC_INT16;
   if (!strcmp(s, "ushort") || !strcmp(s, "u16")) return RWA_AIR_FC_UINT16;
   if (!strcmp(s, "int") || !strcmp(s, "i32")) return RWA_AIR_FC_INT32;
   if (!strcmp(s, "uint") || !strcmp(s, "u32")) return RWA_AIR_FC_UINT32;
   if (!strcmp(s, "float")) return RWA_AIR_FC_FLOAT;
   if (!strcmp(s, "half")) return RWA_AIR_FC_HALF;
   if (!strcmp(s, "long") || !strcmp(s, "i64")) return RWA_AIR_FC_INT64;
   if (!strcmp(s, "ulong") || !strcmp(s, "u64")) return RWA_AIR_FC_UINT64;
   if (!strcmp(s, "bfloat") || !strcmp(s, "bfloat16")) return RWA_AIR_FC_BFLOAT;
   return RWA_AIR_FC_UINT32;
}

int
nair_bifrost_list_function_constants(const void *bitcode, size_t size,
                                     struct rwa_air_fc **out, uint32_t *out_count,
                                     char *why, size_t why_size)
{
   if (out)
      *out = NULL;
   if (out_count)
      *out_count = 0;
   if (!bitcode || size < 4) {
      nair_say(why, why_size, "%zu bytes is not a shader module", size);
      return -1;
   }

   void *mem_ctx = ralloc_context(NULL);
   if (!mem_ctx) {
      nair_say(why, why_size, "out of memory");
      return -1;
   }
   const char *error = NULL;
   struct air_module *m = air_module_read(mem_ctx, bitcode, size, &error);
   if (!m) {
      nair_say(why, why_size, "%s", error ? error : "the AIR bitcode could not be read");
      ralloc_free(mem_ctx);
      return -1;
   }
   const struct air_named_md *n = nair_find_named_md(m, "air.function_constants");
   const unsigned count = n ? n->num_ops : 0u;
   if (!count) {
      ralloc_free(mem_ctx);
      return 0;
   }

   struct rwa_air_fc *fcs = calloc(count, sizeof(*fcs));
   if (!fcs) {
      ralloc_free(mem_ctx);
      nair_say(why, why_size, "out of memory");
      return -1;
   }

   uint32_t nout = 0;
   for (unsigned i = 0; i < count; i++) {
      const struct air_md *node = n->ops[i];
      if (!node || node->kind != AIR_MD_NODE)
         continue;
      const char *type_name = NULL;
      const char *fc_name = NULL;
      bool have_index = false;
      uint64_t index = 0;
      bool have_required = false;
      uint64_t required = 0;
      for (unsigned k = 0; k < node->num_ops; k++) {
         const struct air_md *op = node->ops[k];
         if (!op)
            continue;
         if (op->kind == AIR_MD_STRING) {
            const char *s = air_md_string(op);
            if (!s)
               continue;
            if (!type_name)
               type_name = s;
            if (!have_index)
               fc_name = s;
         } else if (op->kind == AIR_MD_VALUE) {
            uint64_t v = 0;
            if (!nair_md_int(op, &v))
               continue;
            if (!have_index) {
               have_index = true;
               index = v;
            } else if (!have_required) {
               have_required = true;
               required = v;
            }
         }
      }
      if (!have_index)
         continue;
      struct rwa_air_fc *fc = &fcs[nout++];
      fc->index = (uint32_t)index;
      fc->type = nair_fc_type_from_name(type_name);
      fc->required = (have_required && required) ? 1u : 0u;
      nair_copy_str(fc->name, sizeof(fc->name), fc_name);
   }

   ralloc_free(mem_ctx);
   if (out)
      *out = fcs;
   else
      free(fcs);
   if (out_count)
      *out_count = nout;
   return 0;
}

void
nair_bifrost_free_function_constants(struct rwa_air_fc *fcs)
{
   free(fcs);
}
