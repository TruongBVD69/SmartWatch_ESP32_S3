#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"
#include "lvgl.h"

typedef struct {
    uint32_t prepare_us;
    uint32_t wait_us;
    uint32_t submit_us;
    uint32_t strips;
    uint32_t bitmap_pixels;
    uint32_t bitmap_background_pixels;
} platform_display_transfer_stats_t;

/* Read cumulative LCD counters while holding the display lock. */
platform_display_transfer_stats_t platform_display_get_transfer_stats(void);
bool platform_display_set_bitmap_source(const lv_area_t *area, int32_t bitmap_y1, int32_t bitmap_y2,
                                        const uint8_t *pixels, uint32_t stride);
bool platform_display_is_ready(void);
lv_display_t *platform_display_get(void);
bool platform_display_lock(uint32_t timeout_ms);
void platform_display_unlock(void);
esp_err_t platform_display_set_brightness(uint8_t percent);
uint8_t platform_display_get_brightness(void);
esp_err_t platform_display_set_backlight(bool enabled);
