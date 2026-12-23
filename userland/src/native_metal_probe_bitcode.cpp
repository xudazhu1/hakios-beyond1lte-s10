/*
 * M3 test probe helper: extract one function's AIR bitcode from a system
 * .metallib (MTLB/FAT32) with the repo's self-contained mtlb_parser.
 * The returned pointer is into the caller's NSData buffer.
 */
#include <cstddef>
#include <cstdint>
#include <string>

#include "air_to_nir/mtlb_parser.hpp"

extern "C" const void *nm_probe_extract_bitcode(const void *metallib, size_t length,
                                                const char *function_name, size_t *out_length) {
    if (out_length) *out_length = 0;
    if (!metallib || length == 0) return nullptr;
    nm::air::MtlbArchive arc;
    std::string err;
    if (!nm::air::parse_mtlb((const uint8_t *)metallib, length, false, arc, err)) return nullptr;
    const nm::air::MtlbFunctionEntry *f = nullptr;
    if (function_name && function_name[0]) {
        f = arc.find_function(function_name);
    } else if (!arc.functions.empty()) {
        f = &arc.functions[0];
    }
    if (!f || !f->has_bitcode || !f->bitcode_ptr || f->bitcode_size == 0) return nullptr;
    if (out_length) *out_length = f->bitcode_size;
    return f->bitcode_ptr;
}
