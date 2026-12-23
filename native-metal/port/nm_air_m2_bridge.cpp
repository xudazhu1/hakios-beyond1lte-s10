/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* M2a bridge for NativeMetal's AIR-to-NIR C ABI on HakiOS S10 (iOS 16.5).
 *
 * Real:  nm_air_metallib_list_functions() / free_functions() using upstream's
 *        self-contained MTLB/FAT + LLVM bitcode reader (mtlb_parser.cpp).
 * Stub: function constants, reflection, argument buffers, compilation, linker
 *        and disk cache (M2b replaces these with the Bifrost compiler backend).
 */
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

#include "air_to_nir/air_to_nir_cabi.h"
#include "air_to_nir/air_cache_cabi.h"
#include "air_to_nir/mtlb_parser.hpp"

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
    (void)metallib_bytes; (void)metallib_size; (void)function_name;
    if (out_fcs) *out_fcs = nullptr;
    if (out_count) *out_count = 0;
    return NM_AIR_ERR_BACKEND_UNAVAILABLE;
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
    (void)metallib_bytes; (void)metallib_size; (void)function_name;
    (void)func_constants; (void)func_constant_count;
    if (out_refl) std::memset(out_refl, 0, sizeof(*out_refl));
    return NM_AIR_ERR_BACKEND_UNAVAILABLE;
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
    (void)metallib_bytes; (void)metallib_size; (void)function_name; (void)buffer_index;
    (void)func_constants; (void)func_constant_count;
    if (out_argbuf) std::memset(out_argbuf, 0, sizeof(*out_argbuf));
    return NM_AIR_ERR_BACKEND_UNAVAILABLE;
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
    (void)chip_id;
    if (out_compiler) *out_compiler = nullptr;
    return NM_AIR_ERR_BACKEND_UNAVAILABLE;
}

extern "C" void
nm_air_compiler_destroy(NmAirCompiler *compiler) {
    (void)compiler;
}

extern "C" int
nm_air_compiler_has_mesa_backend(const NmAirCompiler *compiler) {
    (void)compiler;
    return 0;
}

extern "C" const char *
nm_air_compiler_revision(void) {
    return "HakiOS M2a AIR metadata bridge (Bifrost backend pending)";
}

extern "C" NmAirStatus
nm_air_compile(NmAirCompiler *compiler,
               const NmAirCompileRequest *req,
               NmAirCompiledShader *out_shader) {
    (void)compiler; (void)req;
    if (out_shader) std::memset(out_shader, 0, sizeof(*out_shader));
    return NM_AIR_ERR_BACKEND_UNAVAILABLE;
}

extern "C" NmAirStatus
nm_air_shader_clone(const NmAirCompiledShader *src, NmAirCompiledShader *dst) {
    (void)src;
    if (dst) std::memset(dst, 0, sizeof(*dst));
    return NM_AIR_ERR_BACKEND_UNAVAILABLE;
}

extern "C" void
nm_air_shader_free(NmAirCompiledShader *shader) {
    if (!shader) return;
    std::free(shader->ir3_bytes);
    std::free(shader->disasm_utf8);
    std::free(shader->nir_utf8);
    std::free(shader->error_detail_utf8);
    std::memset(shader, 0, sizeof(*shader));
}

extern "C" NmAirStatus
nm_air_link_vs_fs(const NmAirReflection *vs, const NmAirReflection *fs, NmAirVsFsLinkage *out_link) {
    (void)vs; (void)fs;
    if (out_link) std::memset(out_link, 0, sizeof(*out_link));
    return NM_AIR_ERR_BACKEND_UNAVAILABLE;
}

/* AIR cache ABI: M2a has no compiled shaders to cache. */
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
