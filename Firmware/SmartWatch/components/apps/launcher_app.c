#include "launcher_app.h"
#include "logger.h"

#include "app_manager.h"
#include "battery_service.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "platform_display.h"
#include "src/misc/cache/instance/lv_image_cache.h"
#include "screen_manager.h"
#include "service_manager.h"
#include "steps_app.h"
#include "session_manager.h"
#include "ui_manager.h"
#include "ui_sound.h"

#define LAUNCHER_SCREEN_WIDTH 410
#define LAUNCHER_SCREEN_HEIGHT 502
#define LAUNCHER_SIDE_PADDING 22
#define LAUNCHER_TOP_PADDING 62
#define LAUNCHER_BOTTOM_PADDING 26
#define LAUNCHER_CONTAINER_WIDTH (LAUNCHER_SCREEN_WIDTH - (LAUNCHER_SIDE_PADDING * 2))
#define LAUNCHER_CONTAINER_HEIGHT \
    (LAUNCHER_SCREEN_HEIGHT - LAUNCHER_TOP_PADDING - LAUNCHER_BOTTOM_PADDING)
#define LAUNCHER_ITEM_WIDTH 106
#define LAUNCHER_ITEM_HEIGHT 125
#define LAUNCHER_COLUMNS 3
#define LAUNCHER_GRID_TOP_PADDING 8
#define LAUNCHER_GRID_BOTTOM_PADDING 20
#define LAUNCHER_ROW_GAP 28
#define LAUNCHER_ICON_SIZE 68
#define LAUNCHER_LABEL_GAP 6
#define LAUNCHER_SCROLL_IDLE_MS 250

typedef struct {
    const char *icon;
    const char *title;
    uint32_t icon_bg_color;
    app_id_t app_id;
    bool enabled;
} launcher_item_t;

LV_FONT_DECLARE(ui_font_Title);
LV_FONT_DECLARE(ui_font_Subtitle);
LV_FONT_DECLARE(lv_font_montserrat_32);

static lv_obj_t *screen;
static lv_obj_t *launcher_container;
static lv_obj_t *launcher_grid;
static lv_obj_t *launcher_grid_image;
static lv_obj_t *crash_modal;
static lv_draw_buf_t launcher_grid_bitmap;
static void launcher_begin_bitmap_frame(void);
static const char *TAG = "launcher_app";
static const char *PERF_TAG = "display_perf";
static volatile bool launcher_open_in_progress;

typedef struct {
    uint64_t total_us;
    uint32_t max_us;
    uint32_t count;
} launcher_timing_t;

static struct {
    int64_t start_us;
    int64_t wait_start_us;
    int64_t submit_start_us;
    uint32_t wait_us;
    uint32_t submit_us;
    uint32_t pixels;
    uint32_t bitmap_pixels_before;
    uint32_t bitmap_background_before;
} frame_timing;

static struct {
    lv_timer_t *idle_timer;
    int32_t list_y;
    uint32_t frames;
    uint64_t pixel_total;
    uint64_t bitmap_pixel_total;
    uint64_t bitmap_background_total;
    uint32_t pixel_max;
    int64_t first_us;
    int64_t last_us;
    uint32_t longest_gap_us;
    int64_t last_update_us;
    uint32_t updates;
    launcher_timing_t draw;
    launcher_timing_t spi_wait;
    launcher_timing_t flush_call;
    launcher_timing_t update_gap;
} scroll_perf;

static void launcher_add_timing(launcher_timing_t *timing, uint32_t duration_us)
{
    timing->total_us += duration_us;
    timing->count++;
    if (duration_us > timing->max_us) {
        timing->max_us = duration_us;
    }
}

static unsigned long launcher_avg_us(const launcher_timing_t *timing)
{
    return timing->count ? (unsigned long)(timing->total_us / timing->count) : 0;
}

static void launcher_report_scroll(void)
{
    if (scroll_perf.idle_timer != NULL) {
        lv_timer_delete(scroll_perf.idle_timer);
        scroll_perf.idle_timer = NULL;
    }

    if (scroll_perf.frames > 1 && scroll_perf.last_us > scroll_perf.first_us) {
        const uint32_t fps_tenths = (uint32_t)((scroll_perf.frames - 1) * 10000000ULL /
                                              (scroll_perf.last_us - scroll_perf.first_us));
        ESP_LOGI(PERF_TAG, "Launcher scroll: %lu.%lu FPS, frames=%lu, longest_gap=%lu us (LVGL submit)",
                 (unsigned long)(fps_tenths / 10), (unsigned long)(fps_tenths % 10),
                 (unsigned long)scroll_perf.frames, (unsigned long)scroll_perf.longest_gap_us);
    } else if (scroll_perf.frames > 0) {
        ESP_LOGI(PERF_TAG, "Launcher scroll: insufficient samples, frames=%lu (LVGL submit)",
                 (unsigned long)scroll_perf.frames);
    }
    if (scroll_perf.frames > 0 || scroll_perf.updates > 0) {
        ESP_LOGI(PERF_TAG,
                 "Launcher timing (us): frames=%lu draw_avg=%lu draw_max=%lu"
                 " spi_wait_avg=%lu spi_wait_max=%lu flush_call_avg=%lu flush_call_max=%lu"
                 " scroll_updates=%lu scroll_gap_samples=%lu scroll_gap_avg=%lu scroll_gap_max=%lu",
                 (unsigned long)scroll_perf.frames,
                 launcher_avg_us(&scroll_perf.draw), (unsigned long)scroll_perf.draw.max_us,
                 launcher_avg_us(&scroll_perf.spi_wait), (unsigned long)scroll_perf.spi_wait.max_us,
                 launcher_avg_us(&scroll_perf.flush_call), (unsigned long)scroll_perf.flush_call.max_us,
                 (unsigned long)scroll_perf.updates, (unsigned long)scroll_perf.update_gap.count,
                 launcher_avg_us(&scroll_perf.update_gap), (unsigned long)scroll_perf.update_gap.max_us);
    }
    if (scroll_perf.frames > 0) {
        ESP_LOGI(PERF_TAG, "Launcher pixels: frames=%lu pixels_avg=%lu pixels_max=%lu"
                 " bitmap_px_avg=%lu cached_bg_px_avg=%lu viewport=%dx%d",
                 (unsigned long)scroll_perf.frames,
                 (unsigned long)(scroll_perf.pixel_total / scroll_perf.frames),
                 (unsigned long)scroll_perf.pixel_max,
                 (unsigned long)(scroll_perf.bitmap_pixel_total / scroll_perf.frames),
                 (unsigned long)(scroll_perf.bitmap_background_total / scroll_perf.frames),
                 LAUNCHER_CONTAINER_WIDTH, LAUNCHER_CONTAINER_HEIGHT);
    }
    scroll_perf.frames = 0;
    scroll_perf.pixel_total = 0;
    scroll_perf.bitmap_pixel_total = 0;
    scroll_perf.bitmap_background_total = 0;
    scroll_perf.pixel_max = 0;
    scroll_perf.longest_gap_us = 0;
    scroll_perf.last_update_us = 0;
    scroll_perf.updates = 0;
    scroll_perf.draw = (launcher_timing_t){0};
    scroll_perf.spi_wait = (launcher_timing_t){0};
    scroll_perf.flush_call = (launcher_timing_t){0};
    scroll_perf.update_gap = (launcher_timing_t){0};
}

static void launcher_scroll_idle_cb(lv_timer_t *timer)
{
    (void)timer;
    launcher_report_scroll();
}

static void launcher_scroll_keep_sampling(void)
{
    if (scroll_perf.idle_timer == NULL) {
        scroll_perf.idle_timer = lv_timer_create(launcher_scroll_idle_cb, LAUNCHER_SCROLL_IDLE_MS, NULL);
    }
    if (scroll_perf.idle_timer != NULL) {
        lv_timer_reset(scroll_perf.idle_timer);
    } else {
        launcher_report_scroll();
    }
}

static void launcher_sample_frame(int64_t now_us)
{
    // One render cycle may send several SPI strips. Count the cycle only once,
    // when it contains a change in scroll position.
    const int32_t list_y = lv_obj_get_scroll_y(launcher_container);
    if (list_y == scroll_perf.list_y) {
        return;
    }
    scroll_perf.list_y = list_y;

    if (scroll_perf.frames == 0) {
        scroll_perf.first_us = now_us;
    } else {
        const uint32_t gap_us = (uint32_t)(now_us - scroll_perf.last_us);
        if (gap_us > scroll_perf.longest_gap_us) {
            scroll_perf.longest_gap_us = gap_us;
        }
    }
    scroll_perf.last_us = now_us;
    scroll_perf.frames++;
    scroll_perf.pixel_total += frame_timing.pixels;
    const platform_display_transfer_stats_t transfer = platform_display_get_transfer_stats();
    scroll_perf.bitmap_pixel_total += (uint32_t)(transfer.bitmap_pixels - frame_timing.bitmap_pixels_before);
    scroll_perf.bitmap_background_total += (uint32_t)(transfer.bitmap_background_pixels
                                                       - frame_timing.bitmap_background_before);
    if (frame_timing.pixels > scroll_perf.pixel_max) {
        scroll_perf.pixel_max = frame_timing.pixels;
    }

    // The render interval includes blocking waits and the driver calls that
    // swap and submit pixels. Keep those costs out of the drawing estimate.
    const uint32_t elapsed_us = (uint32_t)(now_us - frame_timing.start_us);
    const uint32_t flush_us = frame_timing.wait_us + frame_timing.submit_us;
    launcher_add_timing(&scroll_perf.draw, elapsed_us > flush_us ? elapsed_us - flush_us : 0);
    launcher_add_timing(&scroll_perf.spi_wait, frame_timing.wait_us);
    launcher_add_timing(&scroll_perf.flush_call, frame_timing.submit_us);
    launcher_scroll_keep_sampling();
}

static void launcher_display_event_cb(lv_event_t *event)
{
    lv_display_t *display = lv_event_get_target(event);
    if (lv_display_get_screen_active(display) != screen) {
        return;
    }

    const int64_t now_us = esp_timer_get_time();
    switch (lv_event_get_code(event)) {
    case LV_EVENT_RENDER_START: {
        frame_timing.start_us = now_us;
        frame_timing.wait_us = 0;
        frame_timing.submit_us = 0;
        frame_timing.pixels = 0;
        const platform_display_transfer_stats_t transfer = platform_display_get_transfer_stats();
        frame_timing.bitmap_pixels_before = transfer.bitmap_pixels;
        frame_timing.bitmap_background_before = transfer.bitmap_background_pixels;
        launcher_begin_bitmap_frame();
        break;
    }
    case LV_EVENT_FLUSH_WAIT_START:
        frame_timing.wait_start_us = now_us;
        break;
    case LV_EVENT_FLUSH_WAIT_FINISH:
        frame_timing.wait_us += (uint32_t)(now_us - frame_timing.wait_start_us);
        break;
    case LV_EVENT_FLUSH_START: {
        // These are the final flush rectangles, including the panel alignment.
        const lv_area_t *area = lv_event_get_param(event);
        frame_timing.pixels += (uint32_t)lv_area_get_size(area);
        frame_timing.submit_start_us = now_us;
        break;
    }
    case LV_EVENT_FLUSH_FINISH:
        frame_timing.submit_us += (uint32_t)(now_us - frame_timing.submit_start_us);
        break;
    case LV_EVENT_RENDER_READY:
        ui_manager_end_cached_frame();
        launcher_sample_frame(now_us);
        break;
    default:
        break;
    }
}

static void launcher_scroll_update_cb(lv_event_t *event)
{
    if (lv_screen_active() != screen || lv_event_get_target(event) != lv_event_get_current_target(event)) {
        return;
    }

    const int64_t now_us = esp_timer_get_time();
    if (scroll_perf.last_update_us > 0) {
        launcher_add_timing(&scroll_perf.update_gap, (uint32_t)(now_us - scroll_perf.last_update_us));
    }
    scroll_perf.last_update_us = now_us;
    scroll_perf.updates++;
    launcher_scroll_keep_sampling();
}

static const launcher_item_t LAUNCHER_ITEMS[] = {
    {.icon = NULL, .title = "Watch Face", .icon_bg_color = 0x007AFF, .app_id = APP_ID_WATCHFACE, .enabled = true},
    {.icon = LV_SYMBOL_SETTINGS, .title = "Settings", .icon_bg_color = 0x5856D6, .app_id = APP_ID_SETTINGS, .enabled = true},
    {.icon = LV_SYMBOL_POWER, .title = "Diagnostics", .icon_bg_color = 0xFF453A, .app_id = APP_ID_DIAGNOSTICS, .enabled = true},
    {.icon = LV_SYMBOL_VIDEO, .title = "Video Player", .icon_bg_color = 0x00C7BE, .app_id = APP_ID_VIDEOPLAYER, .enabled = true},
    {.icon = LV_SYMBOL_PLAY, .title = "YouTube", .icon_bg_color = 0xD52C35, .app_id = APP_ID_YOUTUBE, .enabled = true},
    {.icon = "AI", .title = "XiaoZhi AI", .icon_bg_color = 0xFF2D55, .app_id = APP_ID_XIAOZHI, .enabled = false},
    {.icon = LV_SYMBOL_AUDIO, .title = "Music", .icon_bg_color = 0xFF2D55, .app_id = APP_ID_MUSIC, .enabled = true},
    {.icon = NULL, .title = "Recorder", .icon_bg_color = 0xFF375F, .app_id = APP_ID_RECORDER, .enabled = true},
    {.icon = NULL, .title = "Camera Ctrl", .icon_bg_color = 0x34C759, .app_id = APP_ID_CAMERA, .enabled = true},
    {.icon = NULL, .title = "Steps", .icon_bg_color = 0x30D158, .app_id = APP_ID_STEPS, .enabled = true},
};

static struct {
    lv_obj_t *button;
    lv_obj_t *title;
} launcher_tiles[sizeof(LAUNCHER_ITEMS) / sizeof(LAUNCHER_ITEMS[0])];

static void launcher_begin_bitmap_frame(void)
{
    if (crash_modal != NULL || lv_screen_active() != screen ||
        (!lv_obj_is_scrolling(launcher_container) && lv_obj_get_scroll_y(launcher_container) == scroll_perf.list_y)) {
        return;
    }
    for (size_t i = 0; i < sizeof(launcher_tiles) / sizeof(launcher_tiles[0]); ++i) {
        if (lv_obj_has_state(launcher_tiles[i].button, LV_STATE_PRESSED)) {
            return;
        }
    }
    if (launcher_grid_image != NULL &&
        lv_obj_get_style_translate_y(launcher_container, LV_PART_MAIN) == 0) {
        ui_manager_begin_cached_frame(launcher_grid_image, &launcher_grid_bitmap, launcher_container);
    }
}

static void launcher_build_grid_cache(void)
{
    if (launcher_grid_bitmap.data != NULL) {
        return;
    }

    const int64_t start_us = esp_timer_get_time();
    lv_obj_update_layout(launcher_grid);
    const uint32_t width = (uint32_t)lv_obj_get_width(launcher_grid);
    const uint32_t height = (uint32_t)lv_obj_get_height(launcher_grid);
    const uint32_t stride = lv_draw_buf_width_to_stride(width, LV_COLOR_FORMAT_RGB565);
    const uint32_t bytes = stride * height;
    const size_t tile_count = sizeof(launcher_tiles) / sizeof(launcher_tiles[0]);
    void *pixels = bytes > 0 ? heap_caps_aligned_alloc(LV_DRAW_BUF_ALIGN, bytes,
                                                      MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) : NULL;

    if (pixels == NULL ||
        lv_draw_buf_init(&launcher_grid_bitmap, width, height, LV_COLOR_FORMAT_RGB565,
                         stride, pixels, bytes) != LV_RESULT_OK ||
        lv_snapshot_take_to_draw_buf(launcher_grid, LV_COLOR_FORMAT_RGB565, &launcher_grid_bitmap) != LV_RESULT_OK) {
        heap_caps_free(pixels);
        launcher_grid_bitmap = (lv_draw_buf_t){0};
        ESP_LOGW(TAG, "Launcher grid cache: snapshot unavailable");
        return;
    }

    lv_image_set_src(launcher_grid_image, &launcher_grid_bitmap);
    if (lv_image_get_src(launcher_grid_image) != &launcher_grid_bitmap) {
        lv_image_cache_drop(&launcher_grid_bitmap);
        heap_caps_free(pixels);
        launcher_grid_bitmap = (lv_draw_buf_t){0};
        ESP_LOGW(TAG, "Launcher grid cache: image source unavailable");
        return;
    }

    // Keep hit targets above the bitmap. Draw the original button only while pressed.
    lv_obj_set_style_bg_opa(launcher_grid, LV_OPA_TRANSP, LV_PART_MAIN);
    for (size_t i = 0; i < tile_count; ++i) {
        lv_obj_set_style_opa_layered(launcher_tiles[i].button, LV_OPA_TRANSP, LV_PART_MAIN);
        lv_obj_set_style_opa_layered(launcher_tiles[i].button, LV_OPA_COVER, LV_STATE_PRESSED);
        lv_obj_add_flag(launcher_tiles[i].title, LV_OBJ_FLAG_HIDDEN);
    }
    lv_obj_remove_flag(launcher_grid_image, LV_OBJ_FLAG_HIDDEN);
    ESP_LOGI(PERF_TAG, "Launcher grid cache: size=%lux%lu psram_bytes=%lu build_us=%lu",
             (unsigned long)width, (unsigned long)height, (unsigned long)bytes,
             (unsigned long)(esp_timer_get_time() - start_us));
}

static void launcher_release_grid_cache(void)
{
    if (launcher_grid_bitmap.data == NULL) {
        return;
    }

    lv_obj_add_flag(launcher_grid_image, LV_OBJ_FLAG_HIDDEN);
    lv_image_set_src(launcher_grid_image, NULL);
    lv_image_cache_drop(&launcher_grid_bitmap);
    heap_caps_free(launcher_grid_bitmap.data);
    launcher_grid_bitmap = (lv_draw_buf_t){0};
    lv_obj_set_style_bg_opa(launcher_grid, LV_OPA_COVER, LV_PART_MAIN);
    for (size_t i = 0; i < sizeof(launcher_tiles) / sizeof(launcher_tiles[0]); ++i) {
        lv_obj_remove_local_style_prop(launcher_tiles[i].button, LV_STYLE_OPA_LAYERED, LV_PART_MAIN);
        lv_obj_remove_local_style_prop(launcher_tiles[i].button, LV_STYLE_OPA_LAYERED, LV_STATE_PRESSED);
        lv_obj_remove_flag(launcher_tiles[i].title, LV_OBJ_FLAG_HIDDEN);
    }
}

static void launcher_screen_event_cb(lv_event_t *event)
{
    if (lv_event_get_code(event) == LV_EVENT_SCREEN_LOADED) {
        launcher_build_grid_cache();
        scroll_perf.list_y = lv_obj_get_scroll_y(launcher_container);
    } else {
        launcher_report_scroll();
        launcher_release_grid_cache();
    }
}

static void launcher_open_async_cb(void *arg)
{
    const app_id_t app_id = (app_id_t)(uintptr_t)arg;
    ESP_LOGI(TAG, "Opening app id=%d", (int)app_id);
    esp_err_t err = app_manager_open(app_id, NULL);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "Open app id=%d failed: %s", (int)app_id, esp_err_to_name(err));
    }
    launcher_open_in_progress = false;
}

static void launcher_item_event_cb(lv_event_t *e)
{
    const launcher_item_t *item = (const launcher_item_t *)lv_event_get_user_data(e);
    if (item == NULL || !item->enabled) {
        return;
    }
    if (launcher_open_in_progress) {
        ESP_LOGW(TAG, "Open already in progress");
        return;
    }
    ui_sound_try_play_tap();
    ESP_LOGI(TAG, "Selected %s app_id=%d", item->title, (int)item->app_id);
    launcher_open_in_progress = true;
    if (lv_async_call(launcher_open_async_cb, (void *)(uintptr_t)item->app_id) != LV_RESULT_OK) {
        launcher_open_in_progress = false;
        ESP_LOGW(TAG, "Failed to schedule app open");
    }
}

static void launcher_create_item(lv_obj_t *parent, size_t index)
{
    const launcher_item_t *item = &LAUNCHER_ITEMS[index];
    // Create an item wrapper (non-clickable, layout-only)
    lv_obj_t *wrapper = lv_obj_create(parent);
    lv_obj_remove_style_all(wrapper);
    lv_obj_set_size(wrapper, LAUNCHER_ITEM_WIDTH, LAUNCHER_ITEM_HEIGHT);
    lv_obj_clear_flag(wrapper, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_remove_flag(wrapper, LV_OBJ_FLAG_CLICKABLE);

    // Circular Button
    lv_obj_t *btn = lv_button_create(wrapper);
    lv_obj_set_size(btn, LAUNCHER_ICON_SIZE, LAUNCHER_ICON_SIZE);
    lv_obj_align(btn, LV_ALIGN_TOP_MID, 0, 0);
    lv_obj_set_style_radius(btn, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(btn, lv_color_hex(item->icon_bg_color), 0);
    lv_obj_set_style_bg_opa(btn, item->enabled ? LV_OPA_COVER : LV_OPA_40, 0);
    lv_obj_set_style_border_width(btn, 0, 0);
    lv_obj_set_style_shadow_width(btn, 0, 0);
    lv_obj_clear_flag(btn, LV_OBJ_FLAG_SCROLLABLE);

    if (item->app_id == APP_ID_CAMERA) {
        lv_obj_set_style_pad_all(btn, 0, 0);
        // Camera body (Rounded rectangle)
        lv_obj_t *cam_body = lv_obj_create(btn);
        lv_obj_set_size(cam_body, 36, 24);
        lv_obj_align(cam_body, LV_ALIGN_CENTER, 0, 3);
        lv_obj_set_style_bg_color(cam_body, lv_color_white(), 0);
        lv_obj_set_style_bg_opa(cam_body, LV_OPA_COVER, 0);
        lv_obj_set_style_border_width(cam_body, 0, 0);
        lv_obj_set_style_radius(cam_body, 5, 0);
        lv_obj_set_style_pad_all(cam_body, 0, 0);
        lv_obj_clear_flag(cam_body, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_remove_flag(cam_body, LV_OBJ_FLAG_CLICKABLE);

        // Camera top hump/shutter
        lv_obj_t *cam_top = lv_obj_create(btn);
        lv_obj_set_size(cam_top, 12, 6);
        lv_obj_align_to(cam_top, cam_body, LV_ALIGN_OUT_TOP_LEFT, 6, 1);
        lv_obj_set_style_bg_color(cam_top, lv_color_white(), 0);
        lv_obj_set_style_bg_opa(cam_top, LV_OPA_COVER, 0);
        lv_obj_set_style_border_width(cam_top, 0, 0);
        lv_obj_set_style_radius(cam_top, 2, 0);
        lv_obj_clear_flag(cam_top, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_remove_flag(cam_top, LV_OBJ_FLAG_CLICKABLE);

        // Camera lens (Circles matching background to look like a cutout)
        lv_obj_t *cam_lens = lv_obj_create(cam_body);
        lv_obj_set_size(cam_lens, 16, 16);
        lv_obj_center(cam_lens);
        lv_obj_set_style_bg_color(cam_lens, lv_color_hex(item->icon_bg_color), 0);
        lv_obj_set_style_bg_opa(cam_lens, LV_OPA_COVER, 0);
        lv_obj_set_style_border_width(cam_lens, 0, 0);
        lv_obj_set_style_radius(cam_lens, LV_RADIUS_CIRCLE, 0);
        lv_obj_set_style_pad_all(cam_lens, 0, 0);
        lv_obj_clear_flag(cam_lens, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_remove_flag(cam_lens, LV_OBJ_FLAG_CLICKABLE);

        // Camera inner sensor dot
        lv_obj_t *cam_dot = lv_obj_create(cam_lens);
        lv_obj_set_size(cam_dot, 6, 6);
        lv_obj_center(cam_dot);
        lv_obj_set_style_bg_color(cam_dot, lv_color_white(), 0);
        lv_obj_set_style_bg_opa(cam_dot, LV_OPA_COVER, 0);
        lv_obj_set_style_border_width(cam_dot, 0, 0);
        lv_obj_set_style_radius(cam_dot, LV_RADIUS_CIRCLE, 0);
        lv_obj_clear_flag(cam_dot, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_remove_flag(cam_dot, LV_OBJ_FLAG_CLICKABLE);
    } else if (item->app_id == APP_ID_RECORDER) {
        lv_obj_set_style_pad_all(btn, 0, 0);

        lv_obj_t *record_ring = lv_obj_create(btn);
        lv_obj_set_size(record_ring, 34, 34);
        lv_obj_center(record_ring);
        lv_obj_set_style_bg_opa(record_ring, LV_OPA_TRANSP, 0);
        lv_obj_set_style_border_color(record_ring, lv_color_white(), 0);
        lv_obj_set_style_border_width(record_ring, 3, 0);
        lv_obj_set_style_radius(record_ring, LV_RADIUS_CIRCLE, 0);
        lv_obj_set_style_pad_all(record_ring, 0, 0);
        lv_obj_clear_flag(record_ring, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_remove_flag(record_ring, LV_OBJ_FLAG_CLICKABLE);

        lv_obj_t *record_dot = lv_obj_create(btn);
        lv_obj_set_size(record_dot, 18, 18);
        lv_obj_center(record_dot);
        lv_obj_set_style_bg_color(record_dot, lv_color_white(), 0);
        lv_obj_set_style_bg_opa(record_dot, LV_OPA_COVER, 0);
        lv_obj_set_style_border_width(record_dot, 0, 0);
        lv_obj_set_style_radius(record_dot, LV_RADIUS_CIRCLE, 0);
        lv_obj_set_style_pad_all(record_dot, 0, 0);
        lv_obj_clear_flag(record_dot, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_remove_flag(record_dot, LV_OBJ_FLAG_CLICKABLE);
    } else if (item->app_id == APP_ID_WATCHFACE) {
        lv_obj_set_style_pad_all(btn, 0, 0);
        // Draw custom clock face icon
        // Outer dial circle
        lv_obj_t *dial = lv_obj_create(btn);
        lv_obj_set_size(dial, 28, 28);
        lv_obj_center(dial);
        lv_obj_set_style_bg_opa(dial, LV_OPA_TRANSP, 0);
        lv_obj_set_style_border_color(dial, lv_color_white(), 0);
        lv_obj_set_style_border_width(dial, 2, 0);
        lv_obj_set_style_radius(dial, LV_RADIUS_CIRCLE, 0);
        lv_obj_set_style_pad_all(dial, 0, 0);
        lv_obj_clear_flag(dial, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_remove_flag(dial, LV_OBJ_FLAG_CLICKABLE);

        // Center hub dot
        lv_obj_t *hub = lv_obj_create(btn);
        lv_obj_set_size(hub, 4, 4);
        lv_obj_center(hub);
        lv_obj_set_style_bg_color(hub, lv_color_white(), 0);
        lv_obj_set_style_bg_opa(hub, LV_OPA_COVER, 0);
        lv_obj_set_style_border_width(hub, 0, 0);
        lv_obj_set_style_radius(hub, LV_RADIUS_CIRCLE, 0);
        lv_obj_clear_flag(hub, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_remove_flag(hub, LV_OBJ_FLAG_CLICKABLE);

        // Hour hand pointing up (12 o'clock)
        lv_obj_t *hour_hand = lv_obj_create(btn);
        lv_obj_set_size(hour_hand, 2, 7);
        lv_obj_align(hour_hand, LV_ALIGN_CENTER, 0, -3);
        lv_obj_set_style_bg_color(hour_hand, lv_color_white(), 0);
        lv_obj_set_style_bg_opa(hour_hand, LV_OPA_COVER, 0);
        lv_obj_set_style_border_width(hour_hand, 0, 0);
        lv_obj_set_style_radius(hour_hand, 1, 0);
        lv_obj_clear_flag(hour_hand, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_remove_flag(hour_hand, LV_OBJ_FLAG_CLICKABLE);

        // Minute hand pointing right (3 o'clock)
        lv_obj_t *min_hand = lv_obj_create(btn);
        lv_obj_set_size(min_hand, 9, 2);
        lv_obj_align(min_hand, LV_ALIGN_CENTER, 4, 0);
        lv_obj_set_style_bg_color(min_hand, lv_color_white(), 0);
        lv_obj_set_style_bg_opa(min_hand, LV_OPA_COVER, 0);
        lv_obj_set_style_border_width(min_hand, 0, 0);
        lv_obj_set_style_radius(min_hand, 1, 0);
        lv_obj_clear_flag(min_hand, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_remove_flag(min_hand, LV_OBJ_FLAG_CLICKABLE);
    } else {
        // Icon label inside the button (using Montserrat 32px for large watchOS-like symbols!)
        lv_obj_t *icon_label = lv_label_create(btn);
        lv_label_set_text(icon_label, item->icon != NULL ? item->icon : "?");
        lv_obj_set_style_text_color(icon_label, lv_color_hex(0xFFFFFFFF), 0);
        lv_obj_set_style_text_font(icon_label, &lv_font_montserrat_32, 0);
        lv_obj_center(icon_label);
        lv_obj_remove_flag(icon_label, LV_OBJ_FLAG_CLICKABLE);
    }

    // Title label under the button
    lv_obj_t *title = lv_label_create(wrapper);
    lv_label_set_text(title, item->title);
    lv_obj_set_width(title, 96);
    lv_obj_align(title, LV_ALIGN_TOP_MID, 0, LAUNCHER_ICON_SIZE + LAUNCHER_LABEL_GAP);
    lv_label_set_long_mode(title, LV_LABEL_LONG_DOT);
    lv_obj_set_style_text_align(title, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_color(title, lv_color_hex(item->enabled ? 0xFFFFFFFF : 0x666666), 0);
    lv_obj_set_style_text_font(title, &ui_font_Subtitle, 0);
    lv_obj_remove_flag(title, LV_OBJ_FLAG_CLICKABLE);

    if (item->enabled) {
        lv_obj_add_event_cb(btn, launcher_item_event_cb, LV_EVENT_CLICKED, (void *)item);
    } else {
        lv_obj_add_state(btn, LV_STATE_DISABLED);
    }

    launcher_tiles[index].button = btn;
    launcher_tiles[index].title = title;
}

static void launcher_page_anim_exec_cb(void *obj, int32_t value)
{
    lv_obj_set_style_translate_y((lv_obj_t *)obj, value, 0);
}

static void launcher_animate_container(void)
{
    lv_obj_set_style_opa(launcher_container, LV_OPA_COVER, 0);
    lv_obj_set_style_translate_y(launcher_container, LAUNCHER_SCREEN_HEIGHT, 0);
    lv_anim_delete(launcher_container, launcher_page_anim_exec_cb);

    lv_anim_t anim;
    lv_anim_init(&anim);
    lv_anim_set_var(&anim, launcher_container);
    lv_anim_set_exec_cb(&anim, launcher_page_anim_exec_cb);
    lv_anim_set_values(&anim, LAUNCHER_SCREEN_HEIGHT, 0);
    lv_anim_set_time(&anim, 180);
    lv_anim_set_path_cb(&anim, lv_anim_path_ease_out);
    lv_anim_start(&anim);
}

static esp_err_t launcher_init(void)
{
    if (!ui_manager_lock(1000)) return ESP_ERR_TIMEOUT;

    // Create a custom watchOS styled screen
    screen = ui_manager_create_screen();
    lv_obj_set_style_bg_color(screen, lv_color_hex(0x000000), 0);
    lv_obj_set_style_bg_opa(screen, LV_OPA_COVER, 0);
    lv_obj_remove_flag(screen, LV_OBJ_FLAG_SCROLLABLE);

    // Title
    lv_obj_t *title_label = lv_label_create(screen);
    lv_label_set_text(title_label, "Apps");
    lv_obj_set_style_text_color(title_label, lv_color_hex(0xFFFFFFFF), 0);
    lv_obj_set_style_text_font(title_label, &ui_font_Title, 0);
    lv_obj_align(title_label, LV_ALIGN_TOP_MID, 0, 18);

    // Scroll viewport for the bitmap and the grid of interactive targets.
    launcher_container = lv_obj_create(screen);
    lv_obj_remove_style_all(launcher_container);
    lv_obj_set_size(launcher_container, LAUNCHER_CONTAINER_WIDTH, LAUNCHER_CONTAINER_HEIGHT);
    lv_obj_align(launcher_container, LV_ALIGN_TOP_MID, 0, LAUNCHER_TOP_PADDING);
    // Cover the dirty list region without redrawing the screen background below it.
    lv_obj_set_style_bg_color(launcher_container, lv_color_hex(0x000000), 0);
    lv_obj_set_style_bg_opa(launcher_container, LV_OPA_COVER, 0);

    lv_obj_set_scroll_dir(launcher_container, LV_DIR_VER);
    lv_obj_set_scrollbar_mode(launcher_container, LV_SCROLLBAR_MODE_OFF);
    lv_obj_add_flag(launcher_container, LV_OBJ_FLAG_SCROLL_MOMENTUM);
    lv_obj_remove_flag(launcher_container, LV_OBJ_FLAG_SCROLL_ELASTIC);
    lv_obj_add_event_cb(launcher_container, ui_manager_clamp_vertical_scroll, LV_EVENT_SCROLL | LV_EVENT_PREPROCESS, NULL);
    lv_obj_remove_flag(launcher_container, LV_OBJ_FLAG_SCROLL_CHAIN_HOR);
    lv_obj_add_event_cb(screen, launcher_screen_event_cb, LV_EVENT_SCREEN_LOADED, NULL);
    lv_obj_add_event_cb(screen, launcher_screen_event_cb, LV_EVENT_SCREEN_UNLOADED, NULL);
    lv_obj_add_event_cb(launcher_container, launcher_scroll_update_cb, LV_EVENT_SCROLL, NULL);
    lv_obj_add_event_cb(launcher_container, ui_manager_skip_cached_strip, LV_EVENT_DRAW_MAIN | LV_EVENT_PREPROCESS, NULL);
    lv_display_t *display = lv_obj_get_display(screen);
    const lv_event_code_t timing_events[] = {
        LV_EVENT_RENDER_START, LV_EVENT_RENDER_READY,
        LV_EVENT_FLUSH_START, LV_EVENT_FLUSH_FINISH,
        LV_EVENT_FLUSH_WAIT_START, LV_EVENT_FLUSH_WAIT_FINISH,
    };
    for (size_t i = 0; i < sizeof(timing_events) / sizeof(timing_events[0]); ++i) {
        lv_display_add_event_cb(display, launcher_display_event_cb, timing_events[i], NULL);
    }

    const size_t count = sizeof(LAUNCHER_ITEMS) / sizeof(LAUNCHER_ITEMS[0]);
    const size_t rows = (count + LAUNCHER_COLUMNS - 1) / LAUNCHER_COLUMNS;
    const int32_t grid_height = LAUNCHER_GRID_TOP_PADDING + LAUNCHER_GRID_BOTTOM_PADDING
                               + (int32_t)(rows * LAUNCHER_ITEM_HEIGHT + (rows - 1) * LAUNCHER_ROW_GAP);

    launcher_grid_image = lv_image_create(launcher_container);
    lv_obj_add_event_cb(launcher_grid_image, ui_manager_skip_cached_strip, LV_EVENT_DRAW_MAIN | LV_EVENT_PREPROCESS, NULL);
    lv_obj_align(launcher_grid_image, LV_ALIGN_TOP_LEFT, 0, 0);
    lv_obj_remove_flag(launcher_grid_image, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(launcher_grid_image, LV_OBJ_FLAG_HIDDEN);

    launcher_grid = lv_obj_create(launcher_container);
    lv_obj_remove_style_all(launcher_grid);
    lv_obj_set_size(launcher_grid, LAUNCHER_CONTAINER_WIDTH, grid_height);
    lv_obj_align(launcher_grid, LV_ALIGN_TOP_LEFT, 0, 0);
    lv_obj_remove_flag(launcher_grid, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_bg_color(launcher_grid, lv_color_black(), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(launcher_grid, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_pad_left(launcher_grid, 2, 0);
    lv_obj_set_style_pad_right(launcher_grid, 2, 0);
    lv_obj_set_style_pad_top(launcher_grid, LAUNCHER_GRID_TOP_PADDING, 0);
    lv_obj_set_style_pad_bottom(launcher_grid, LAUNCHER_GRID_BOTTOM_PADDING, 0);
    lv_obj_set_layout(launcher_grid, LV_LAYOUT_FLEX);
    lv_obj_set_flex_flow(launcher_grid, LV_FLEX_FLOW_ROW_WRAP);
    lv_obj_set_flex_align(launcher_grid, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START);
    lv_obj_set_style_pad_row(launcher_grid, LAUNCHER_ROW_GAP, 0);
    lv_obj_set_style_pad_column(launcher_grid, 20, 0);
    for (size_t i = 0; i < count; ++i) {
        launcher_create_item(launcher_grid, i);
    }

    ui_manager_unlock();
    return ESP_OK;
}

static void crash_dismiss_click_cb(lv_event_t *e)
{
    (void)e;
    ui_sound_try_play_tap();
    if (crash_modal) {
        if (ui_manager_lock(100)) {
            lv_obj_delete(crash_modal);
            crash_modal = NULL;
            ui_manager_unlock();
        }
    }
    logger_clear_crash_record();
}

static void check_and_show_crash_recovery(void)
{
    if (logger_has_crash_record()) {
        esp_reset_reason_t reason = logger_get_last_crash_reason();
        const char *reason_str = "Software Panic";
        if (reason == ESP_RST_INT_WDT) reason_str = "Interrupt Watchdog";
        else if (reason == ESP_RST_TASK_WDT) reason_str = "Task Watchdog Timeout";
        else if (reason == ESP_RST_PANIC) reason_str = "Core CPU Exception";

        if (!ui_manager_lock(100)) return;

        // Create overlay modal container
        crash_modal = lv_obj_create(screen);
        lv_obj_set_size(crash_modal, 360, 240);
        lv_obj_center(crash_modal);
        lv_obj_set_style_bg_color(crash_modal, lv_color_hex(0x1C1C1E), 0);
        lv_obj_set_style_bg_opa(crash_modal, LV_OPA_COVER, 0);
        lv_obj_set_style_border_color(crash_modal, lv_color_hex(0xFF453A), 0); // Apple Red border
        lv_obj_set_style_border_width(crash_modal, 2, 0);
        lv_obj_set_style_radius(crash_modal, 18, 0);
        lv_obj_set_style_pad_all(crash_modal, 16, 0);
        lv_obj_clear_flag(crash_modal, LV_OBJ_FLAG_SCROLLABLE);

        // Alert title
        lv_obj_t *title = lv_label_create(crash_modal);
        lv_label_set_text(title, "System Recovery");
        lv_obj_set_style_text_color(title, lv_color_hex(0xFF453A), 0);
        lv_obj_set_style_text_font(title, &ui_font_Title, 0);
        lv_obj_align(title, LV_ALIGN_TOP_MID, 0, 8);

        // Alert message
        lv_obj_t *msg = lv_label_create(crash_modal);
        lv_obj_set_width(msg, 320);
        lv_label_set_text_fmt(msg, "Watch restarted after a crash.\n\nReason: %s", reason_str);
        lv_obj_set_style_text_align(msg, LV_TEXT_ALIGN_CENTER, 0);
        lv_obj_set_style_text_color(msg, lv_color_hex(0xFFFFFFFF), 0);
        lv_obj_set_style_text_font(msg, &ui_font_Subtitle, 0);
        lv_obj_align(msg, LV_ALIGN_TOP_MID, 0, 48);

        // Dismiss Button
        lv_obj_t *btn = lv_button_create(crash_modal);
        lv_obj_set_size(btn, 140, 42);
        lv_obj_align(btn, LV_ALIGN_BOTTOM_MID, 0, -8);
        lv_obj_set_style_radius(btn, 21, 0);
        lv_obj_set_style_bg_color(btn, lv_color_hex(0xFF453A), 0);
        lv_obj_add_event_cb(btn, crash_dismiss_click_cb, LV_EVENT_CLICKED, NULL);
        
        lv_obj_t *btn_lbl = lv_label_create(btn);
        lv_label_set_text(btn_lbl, "Dismiss");
        lv_obj_set_style_text_color(btn_lbl, lv_color_hex(0xFFFFFFFF), 0);
        lv_obj_center(btn_lbl);

        ui_manager_unlock();
    }
}

static esp_err_t launcher_enter(void *param)
{
    (void)param;
    esp_err_t err = screen_manager_show(screen);
    if (err != ESP_OK) {
        return err;
    }

    if (ui_manager_lock(200)) {
        launcher_animate_container();
        ui_manager_unlock();
    }

    check_and_show_crash_recovery();
    return ESP_OK;
}

const app_t *launcher_app_descriptor(void)
{
    static const app_t app = {
        .id = APP_ID_LAUNCHER, .name = "Launcher", .init = launcher_init, .enter = launcher_enter,
    };
    return &app;
}
