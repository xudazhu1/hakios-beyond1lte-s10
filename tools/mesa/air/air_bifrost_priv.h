/*
 * Internal entry points of air_bifrost.c (SPDX-License-Identifier: MIT).
 * libair is built with hidden visibility, so air_metal.c wraps these into the
 * exported rwa_air_* names of air_bifrost.h.
 */
#ifndef AIR_BIFROST_PRIV_H
#define AIR_BIFROST_PRIV_H

#include "air_bifrost.h"

#ifdef __cplusplus
extern "C" {
#endif

int nair_bifrost_compile(const void *bitcode, size_t size, const char *entry,
                         const uint32_t *fc_index, const uint64_t *fc_bits, uint32_t fc_count,
                         int compile_binary, struct rwa_air_result *out,
                         char *why, size_t why_size);
void nair_bifrost_result_free(struct rwa_air_result *out);
int nair_bifrost_list_function_constants(const void *bitcode, size_t size,
                                         struct rwa_air_fc **out, uint32_t *out_count,
                                         char *why, size_t why_size);
void nair_bifrost_free_function_constants(struct rwa_air_fc *fcs);

#ifdef __cplusplus
}
#endif

#endif /* AIR_BIFROST_PRIV_H */
