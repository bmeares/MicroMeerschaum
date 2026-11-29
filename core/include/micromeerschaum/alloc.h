// SPDX-License-Identifier: Apache-2.0
#ifndef MICROMEERSCHAUM_ALLOC_H
#define MICROMEERSCHAUM_ALLOC_H

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Caller-controlled memory placement (e.g. PSRAM vs internal DRAM on ESP32-S3).
 * Passing NULL for an allocator, or leaving any function pointer NULL, falls
 * back to the standard C heap (malloc/realloc/free). */
typedef struct mm_allocator {
    void *(*alloc)(void *ctx, size_t size);
    void *(*realloc)(void *ctx, void *ptr, size_t size);
    void (*free)(void *ctx, void *ptr);
    void *ctx;
} mm_allocator;

void *mm_alloc(const mm_allocator *allocator, size_t size);
void *mm_calloc(const mm_allocator *allocator, size_t count, size_t size);
void *mm_realloc(const mm_allocator *allocator, void *ptr, size_t size);
void mm_free(const mm_allocator *allocator, void *ptr);
char *mm_strdup(const mm_allocator *allocator, const char *s);

#ifdef __cplusplus
}
#endif
#endif
