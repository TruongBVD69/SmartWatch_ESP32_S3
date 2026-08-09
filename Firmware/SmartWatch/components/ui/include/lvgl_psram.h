#pragma once

#include <stddef.h>

#include "esp_heap_caps.h"

/* Included directly by LVGL's allocator implementation through
 * LV_MEM_POOL_INCLUDE. The pool itself never needs DMA capability. */
static inline void *smartwatch_lvgl_psram_alloc(size_t size)
{
    return heap_caps_aligned_alloc(16, size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
}
