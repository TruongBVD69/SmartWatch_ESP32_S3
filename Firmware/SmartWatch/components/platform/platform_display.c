#include "platform_display.h"

#include "bsp/display.h"
#include "platform.h"
#include "smartwatch_board.h"

platform_display_transfer_stats_t platform_display_get_transfer_stats(void)
{
    const bsp_display_transfer_stats_t stats = bsp_display_get_transfer_stats();
    return (platform_display_transfer_stats_t){
        .prepare_us = stats.prepare_us,
        .wait_us = stats.wait_us,
        .submit_us = stats.submit_us,
        .strips = stats.strips,
        .bitmap_pixels = stats.bitmap_pixels,
        .bitmap_background_pixels = stats.bitmap_background_pixels,
    };
}

bool platform_display_set_bitmap_source(const lv_area_t *area, int32_t bitmap_y1, int32_t bitmap_y2,
                                        const uint8_t *pixels, uint32_t stride)
{
    if (pixels == NULL) {
        return bsp_display_set_bitmap_source(0, 0, 0, 0, 0, 0, NULL, 0);
    }
    return bsp_display_set_bitmap_source(area->x1, area->y1, (uint32_t)lv_area_get_width(area),
                                         (uint32_t)lv_area_get_height(area), bitmap_y1, bitmap_y2, pixels, stride);
}

bool platform_display_is_ready(void)
{
    return platform_get_status()->display_ready;
}

lv_display_t *platform_display_get(void)
{
    return smartwatch_board_get_display();
}

bool platform_display_lock(uint32_t timeout_ms)
{
    return smartwatch_board_display_lock(timeout_ms);
}

void platform_display_unlock(void)
{
    smartwatch_board_display_unlock();
}

esp_err_t platform_display_set_brightness(uint8_t percent)
{
    if (!platform_display_is_ready()) {
        return ESP_ERR_INVALID_STATE;
    }
    if (!platform_display_lock(500)) {
        return ESP_ERR_TIMEOUT;
    }
    esp_err_t err = smartwatch_board_display_set_brightness(percent);
    platform_display_unlock();
    return err;
}

uint8_t platform_display_get_brightness(void)
{
    return smartwatch_board_display_get_brightness();
}

esp_err_t platform_display_set_backlight(bool enabled)
{
    if (!platform_display_is_ready()) {
        return ESP_ERR_INVALID_STATE;
    }
    if (!platform_display_lock(500)) {
        return ESP_ERR_TIMEOUT;
    }
    esp_err_t err = smartwatch_board_display_set_backlight(enabled);
    platform_display_unlock();
    return err;
}
