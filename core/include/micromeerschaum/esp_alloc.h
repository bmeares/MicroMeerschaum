// SPDX-License-Identifier: Apache-2.0
#ifndef MICROMEERSCHAUM_ESP_ALLOC_H
#define MICROMEERSCHAUM_ESP_ALLOC_H

#include "micromeerschaum/alloc.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Strict PSRAM allocator (MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT). Returns NULL
 * if PSRAM is absent or exhausted. */
const mm_allocator *mm_esp_psram_allocator(void);

/* Prefers PSRAM and falls back to internal 8-bit RAM if unavailable. */
const mm_allocator *mm_esp_psram_prefer_allocator(void);

/* Strict internal DRAM allocator (MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT). */
const mm_allocator *mm_esp_internal_allocator(void);

#ifdef __cplusplus
}
#endif
#endif
