#include "screen_manager.h"

#include "esp_log.h"
#include "platform_display.h"

static lv_obj_t *current;
static const char *TAG = "screen_manager";

esp_err_t screen_manager_init(void)
{
    current = NULL;
    return platform_display_is_ready() ? ESP_OK : ESP_ERR_INVALID_STATE;
}

esp_err_t screen_manager_show(lv_obj_t *screen)
{
    if (screen == NULL) return ESP_ERR_INVALID_ARG;
    if (!platform_display_lock(500)) return ESP_ERR_TIMEOUT;
    lv_screen_load(screen);
    current = screen;
    lv_display_t *display = platform_display_get();
    lv_area_t full_area = {
        .x1 = 0,
        .y1 = 0,
        .x2 = lv_display_get_horizontal_resolution(display) - 1,
        .y2 = lv_display_get_vertical_resolution(display) - 1,
    };
    lv_result_t inv_area = lv_obj_invalidate_area(screen, &full_area);
    lv_result_t inv_obj = lv_obj_invalidate(screen);
    lv_timer_t *refr_timer = lv_display_get_refr_timer(display);
    if (refr_timer != NULL) {
        lv_timer_resume(refr_timer);
        lv_timer_ready(refr_timer);
    }
    ESP_LOGI(TAG, "show screen=%p active=%p refr_timer=%p inv_area=%d inv_obj=%d",
             (void *)screen, (void *)lv_screen_active(), (void *)refr_timer,
             (int)inv_area, (int)inv_obj);
    platform_display_unlock();
    return ESP_OK;
}

lv_obj_t *screen_manager_current(void) { return current; }
