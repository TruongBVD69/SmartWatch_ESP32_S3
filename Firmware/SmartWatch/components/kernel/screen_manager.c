#include "screen_manager.h"

#include "app_manager.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "platform_display.h"

static lv_obj_t *current;
static const char *TAG = "screen_manager";
static const char *PERF_TAG = "display_perf";
static bool perf_registered;

static struct {
    lv_obj_t *screen;
    int64_t render_start_us;
    uint32_t frame_pixels;
    int64_t first_submit_us;
    int64_t last_submit_us;
    uint32_t frames;
    uint32_t max_gap_us;
    uint64_t total_pixels;
    uint64_t total_render_us;
    bool is_settings;
    int64_t refresh_start_us;
    int64_t flush_start_us;
    uint32_t frame_flush_us;
    uint32_t frame_layout_us;
    platform_display_transfer_stats_t transfer_start;
    uint64_t total_layout_us;
    uint64_t total_draw_us;
    uint64_t total_flush_us;
    uint64_t total_prepare_us;
    uint64_t total_wait_us;
    uint64_t total_submit_us;
    uint64_t total_strips;
    uint64_t total_bitmap_pixels;
    uint64_t total_bitmap_background_pixels;
} display_perf;

static void display_perf_event_cb(lv_event_t *event)
{
    switch (lv_event_get_code(event)) {
    case LV_EVENT_REFR_START: {
        const app_t *app = app_manager_current();
        display_perf.is_settings = app != NULL && app->id == APP_ID_SETTINGS;
        if (display_perf.is_settings) {
            display_perf.refresh_start_us = esp_timer_get_time();
        }
        return;
    }
    case LV_EVENT_RENDER_START: {
        lv_obj_t *active = lv_display_get_screen_active(lv_event_get_target(event));
        if (display_perf.screen != active) {
            display_perf.screen = active;
            display_perf.frames = 0;
        }
        display_perf.render_start_us = esp_timer_get_time();
        display_perf.frame_pixels = 0;
        if (display_perf.is_settings) {
            display_perf.frame_layout_us = (uint32_t)(display_perf.render_start_us - display_perf.refresh_start_us);
            display_perf.frame_flush_us = 0;
            display_perf.transfer_start = platform_display_get_transfer_stats();
        }
        return;
    }
    case LV_EVENT_FLUSH_START:
        display_perf.frame_pixels += (uint32_t)lv_area_get_size(lv_event_get_param(event));
        if (display_perf.is_settings) {
            display_perf.flush_start_us = esp_timer_get_time();
        }
        return;
    case LV_EVENT_FLUSH_FINISH:
        if (display_perf.is_settings) {
            display_perf.frame_flush_us += (uint32_t)(esp_timer_get_time() - display_perf.flush_start_us);
        }
        return;
    case LV_EVENT_RENDER_READY:
        break;
    default:
        return;
    }

    if (display_perf.frame_pixels == 0) {
        return;
    }
    const int64_t now_us = esp_timer_get_time();
    if (display_perf.frames == 0) {
        display_perf.first_submit_us = now_us;
        display_perf.max_gap_us = 0;
        display_perf.total_pixels = 0;
        display_perf.total_render_us = 0;
        display_perf.total_layout_us = 0;
        display_perf.total_draw_us = 0;
        display_perf.total_flush_us = 0;
        display_perf.total_prepare_us = 0;
        display_perf.total_wait_us = 0;
        display_perf.total_submit_us = 0;
        display_perf.total_strips = 0;
        display_perf.total_bitmap_pixels = 0;
        display_perf.total_bitmap_background_pixels = 0;
    } else {
        const uint32_t gap_us = (uint32_t)(now_us - display_perf.last_submit_us);
        if (gap_us > display_perf.max_gap_us) {
            display_perf.max_gap_us = gap_us;
        }
    }
    display_perf.last_submit_us = now_us;
    display_perf.frames++;
    display_perf.total_pixels += display_perf.frame_pixels;
    const uint32_t render_us = (uint32_t)(now_us - display_perf.render_start_us);
    display_perf.total_render_us += render_us;
    if (display_perf.is_settings) {
        const platform_display_transfer_stats_t stats = platform_display_get_transfer_stats();
        const platform_display_transfer_stats_t start = display_perf.transfer_start;
        const uint32_t flush_us = display_perf.frame_flush_us;
        display_perf.total_layout_us += display_perf.frame_layout_us;
        display_perf.total_draw_us += render_us > flush_us ? render_us - flush_us : 0;
        display_perf.total_flush_us += flush_us;
        display_perf.total_prepare_us += (uint32_t)(stats.prepare_us - start.prepare_us);
        display_perf.total_wait_us += (uint32_t)(stats.wait_us - start.wait_us);
        display_perf.total_submit_us += (uint32_t)(stats.submit_us - start.submit_us);
        display_perf.total_strips += (uint32_t)(stats.strips - start.strips);
        display_perf.total_bitmap_pixels += (uint32_t)(stats.bitmap_pixels - start.bitmap_pixels);
        display_perf.total_bitmap_background_pixels +=
            (uint32_t)(stats.bitmap_background_pixels - start.bitmap_background_pixels);
    }

    const int64_t elapsed_us = now_us - display_perf.first_submit_us;
    if (elapsed_us >= 2000000) {
        // Skip the periodic low-rate redraws of an idle screen.
        if (display_perf.frames >= 8) {
            const uint32_t fps10 = (uint32_t)((display_perf.frames - 1) * 10000000ULL / elapsed_us);
            const app_t *app = app_manager_current();
            ESP_LOGI(PERF_TAG,
                     "Display perf: app=%s submit_fps=%lu.%lu frames=%lu pixels_avg=%lu"
                     " render_and_submit_avg_us=%lu max_gap_us=%lu",
                     app != NULL ? app->name : "transition",
                     (unsigned long)(fps10 / 10), (unsigned long)(fps10 % 10),
                     (unsigned long)display_perf.frames,
                     (unsigned long)(display_perf.total_pixels / display_perf.frames),
                     (unsigned long)(display_perf.total_render_us / display_perf.frames),
                     (unsigned long)display_perf.max_gap_us);
            if (display_perf.is_settings) {
                const uint32_t n = display_perf.frames;
                ESP_LOGI(PERF_TAG,
                         "Settings timing (us/frame): frames=%lu layout_avg=%lu draw_avg=%lu flush_avg=%lu"
                         " prepare_avg=%lu spi_wait_avg=%lu spi_submit_avg=%lu strips=%lu"
                         " bitmap_px_avg=%lu cached_bg_px_avg=%lu",
                         (unsigned long)n, (unsigned long)(display_perf.total_layout_us / n),
                         (unsigned long)(display_perf.total_draw_us / n),
                         (unsigned long)(display_perf.total_flush_us / n),
                         (unsigned long)(display_perf.total_prepare_us / n),
                         (unsigned long)(display_perf.total_wait_us / n),
                         (unsigned long)(display_perf.total_submit_us / n),
                         (unsigned long)display_perf.total_strips,
                         (unsigned long)(display_perf.total_bitmap_pixels / n),
                         (unsigned long)(display_perf.total_bitmap_background_pixels / n));
            }
        }
        display_perf.frames = 0;
    }
}

esp_err_t screen_manager_init(void)
{
    current = NULL;
    return platform_display_is_ready() ? ESP_OK : ESP_ERR_INVALID_STATE;
}

esp_err_t screen_manager_show(lv_obj_t *screen)
{
    if (screen == NULL) return ESP_ERR_INVALID_ARG;
    if (!platform_display_lock(500)) return ESP_ERR_TIMEOUT;
    lv_display_t *display = platform_display_get();
    if (!perf_registered) {
        lv_display_add_event_cb(display, display_perf_event_cb, LV_EVENT_REFR_START, NULL);
        lv_display_add_event_cb(display, display_perf_event_cb, LV_EVENT_RENDER_START, NULL);
        lv_display_add_event_cb(display, display_perf_event_cb, LV_EVENT_FLUSH_START, NULL);
        lv_display_add_event_cb(display, display_perf_event_cb, LV_EVENT_FLUSH_FINISH, NULL);
        lv_display_add_event_cb(display, display_perf_event_cb, LV_EVENT_RENDER_READY, NULL);
        perf_registered = true;
    }
    lv_screen_load(screen);
    current = screen;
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
