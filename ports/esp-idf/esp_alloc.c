// SPDX-License-Identifier: Apache-2.0
#include "micromeerschaum/esp_alloc.h"

#include "esp_heap_caps.h"

static void *caps_alloc(void *ctx, size_t size)
{
    uint32_t caps = *(const uint32_t *)ctx;
    return heap_caps_malloc(size, caps);
}

static void *caps_realloc(void *ctx, void *ptr, size_t size)
{
    uint32_t caps = *(const uint32_t *)ctx;
    return heap_caps_realloc(ptr, size, caps);
}

static void caps_free(void *ctx, void *ptr)
{
    (void)ctx;
    heap_caps_free(ptr);
}

static void *prefer_psram_alloc(void *ctx, size_t size)
{
    (void)ctx;
    void *p = heap_caps_malloc(size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!p) p = heap_caps_malloc(size, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    return p;
}

static void *prefer_psram_realloc(void *ctx, void *ptr, size_t size)
{
    (void)ctx;
    void *p = heap_caps_realloc(ptr, size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!p) p = heap_caps_realloc(ptr, size, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    return p;
}

const mm_allocator *mm_esp_psram_allocator(void)
{
    static uint32_t caps = MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT;
    static const mm_allocator a = {caps_alloc, caps_realloc, caps_free, &caps};
    return &a;
}

const mm_allocator *mm_esp_psram_prefer_allocator(void)
{
    static const mm_allocator a = {prefer_psram_alloc, prefer_psram_realloc, caps_free, NULL};
    return &a;
}

const mm_allocator *mm_esp_internal_allocator(void)
{
    static uint32_t caps = MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT;
    static const mm_allocator a = {caps_alloc, caps_realloc, caps_free, &caps};
    return &a;
}
