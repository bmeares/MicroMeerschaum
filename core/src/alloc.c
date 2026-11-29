// SPDX-License-Identifier: Apache-2.0
#include "micromeerschaum/alloc.h"

#include <stdint.h>
#include <stdlib.h>
#include <string.h>

void *mm_alloc(const mm_allocator *a, size_t size)
{
    if (!size) size = 1u;
    if (a && a->alloc) return a->alloc(a->ctx, size);
    return malloc(size);
}

void *mm_calloc(const mm_allocator *a, size_t count, size_t size)
{
    if (!count || !size) {
        void *p = mm_alloc(a, 1u);
        if (p) memset(p, 0, 1u);
        return p;
    }
    if (count > SIZE_MAX / size) return NULL;
    size_t total = count * size;
    void *p = mm_alloc(a, total);
    if (p) memset(p, 0, total);
    return p;
}

void *mm_realloc(const mm_allocator *a, void *ptr, size_t size)
{
    if (!ptr) return mm_alloc(a, size);
    if (!size) {
        mm_free(a, ptr);
        return NULL;
    }
    if (a && a->realloc) return a->realloc(a->ctx, ptr, size);
    return realloc(ptr, size);
}

void mm_free(const mm_allocator *a, void *ptr)
{
    if (!ptr) return;
    if (a && a->free) {
        a->free(a->ctx, ptr);
        return;
    }
    free(ptr);
}

char *mm_strdup(const mm_allocator *a, const char *s)
{
    if (!s) return NULL;
    size_t n = strlen(s) + 1u;
    char *copy = mm_alloc(a, n);
    if (copy) memcpy(copy, s, n);
    return copy;
}
