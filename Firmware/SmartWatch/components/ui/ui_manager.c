#include "ui_manager.h"

#include "platform_display.h"
#include "screen_manager.h"
#include "ui_squareline.h"
#include "ui_theme.h"

LV_FONT_DECLARE(lv_font_montserrat_32);

#if LV_USE_SYSMON && LV_USE_PERF_MONITOR
static bool perf_monitor_initialized;
#endif

esp_err_t ui_init(void)
{
    if (!platform_display_is_ready()) return ESP_ERR_INVALID_STATE;
    if (!platform_display_lock(1000)) return ESP_ERR_TIMEOUT;
    ui_theme_init();
    esp_err_t err = ui_squareline_init();
#if LV_USE_SYSMON && LV_USE_PERF_MONITOR
    if (err == ESP_OK && !perf_monitor_initialized) {
        lv_sysmon_show_performance(NULL);
        perf_monitor_initialized = true;
    }
#endif
    platform_display_unlock();
    return err;
}

esp_err_t ui_manager_show_boot_screen(const char *text, uint32_t fade_in_ms)
{
    lv_display_t *display = NULL;

    if (!platform_display_is_ready()) {
        return ESP_ERR_INVALID_STATE;
    }
    if (!platform_display_lock(1000)) {
        return ESP_ERR_TIMEOUT;
    }
    display = platform_display_get();
    esp_err_t err = ui_squareline_show_boot(text, fade_in_ms);
    if (err == ESP_OK) {
        /* Flush the first boot frame before exposing the panel to the user. */
        lv_refr_now(display);
    }
    platform_display_unlock();
    if (err == ESP_OK) {
        /* Turn the panel on only after the boot screen is already loaded. */
        platform_display_set_brightness(100);
        platform_display_set_backlight(true);
    }
    return err;
}

bool ui_manager_lock(uint32_t timeout_ms) { return platform_display_lock(timeout_ms); }
void ui_manager_unlock(void) { platform_display_unlock(); }

lv_obj_t *ui_manager_create_screen(void)
{
    lv_obj_t *screen = lv_obj_create(NULL);
    ui_theme_apply_screen(screen);
    return screen;
}

static lv_obj_t *cached_frame_image;
static lv_obj_t *cached_frame_viewport;
static lv_area_t cached_frame_area;

void ui_manager_begin_cached_frame(lv_obj_t *image, const lv_draw_buf_t *bitmap, lv_obj_t *viewport)
{
    lv_display_t *display = lv_obj_get_display(image);
    if (bitmap->data == NULL || lv_obj_has_flag(image, LV_OBJ_FLAG_HIDDEN) ||
        lv_display_get_render_mode(display) != LV_DISPLAY_RENDER_MODE_PARTIAL ||
        lv_display_get_rotation(display) != LV_DISPLAY_ROTATION_0 ||
        lv_display_get_offset_x(display) != 0 || lv_display_get_offset_y(display) != 0 ||
        lv_display_get_screen_prev(display) != NULL ||
        lv_obj_get_child_count(lv_display_get_layer_top(display)) != 0 ||
        lv_obj_get_child_count(lv_display_get_layer_sys(display)) != 0) {
        return;
    }

    lv_area_t image_area;
    lv_obj_get_coords(image, &image_area);
    lv_obj_get_coords(viewport, &cached_frame_area);
    image_area.x2 = image_area.x1 + bitmap->header.w - 1;
    image_area.y2 = image_area.y1 + bitmap->header.h - 1;
    if (cached_frame_area.x1 < image_area.x1 || cached_frame_area.x2 > image_area.x2) {
        return;
    }

    const uint8_t *pixels = bitmap->data + (cached_frame_area.x1 - image_area.x1) * sizeof(uint16_t);
    if (platform_display_set_bitmap_source(&cached_frame_area, image_area.y1, image_area.y2,
                                          pixels, bitmap->header.stride)) {
        cached_frame_image = image;
        cached_frame_viewport = viewport;
    }
}

void ui_manager_end_cached_frame(void)
{
    if (cached_frame_image != NULL) {
        platform_display_set_bitmap_source(NULL, 0, 0, NULL, 0);
        cached_frame_image = NULL;
        cached_frame_viewport = NULL;
    }
}

void ui_manager_skip_cached_strip(lv_event_t *event)
{
    lv_obj_t *object = lv_event_get_target(event);
    if (object != cached_frame_image && object != cached_frame_viewport) {
        return;
    }
    const lv_layer_t *layer = lv_event_get_layer(event);
    const lv_area_t *area = &layer->buf_area;
    // Test the whole flush buffer, even if LVGL is drawing it in smaller tiles.
    if (layer->parent == NULL && area->x1 >= cached_frame_area.x1 && area->y1 >= cached_frame_area.y1 &&
        area->x2 <= cached_frame_area.x2 && area->y2 <= cached_frame_area.y2) {
        lv_event_stop_processing(event);
    }
}

void ui_manager_clamp_vertical_scroll(lv_event_t *event)
{
    lv_obj_t *object = lv_event_get_current_target(event);
    if (lv_event_get_target(event) != object) {
        return;
    }

    // LVGL 9.5 can apply one negative drag/throw delta past the bottom even
    // with elastic scrolling off. Correct it before the scroll is rendered.
    const int32_t y = lv_obj_get_scroll_y(object);
    const int32_t bottom = LV_MAX(0, y + lv_obj_get_scroll_bottom(object));
    const int32_t bounded_y = LV_CLAMP(0, y, bottom);
    if (y != bounded_y) {
        lv_obj_scroll_to_y(object, bounded_y, LV_ANIM_OFF);
        lv_event_stop_processing(event);
    }
}

lv_obj_t *ui_manager_create_back_button(lv_obj_t *parent, lv_event_cb_t callback,
                                        void *user_data)
{
    lv_obj_t *button = lv_button_create(parent);
    lv_obj_set_size(button, 66, 54);
    lv_obj_align(button, LV_ALIGN_TOP_LEFT, 22, 4);
    lv_obj_set_style_radius(button, 27, 0);
    lv_obj_set_style_bg_color(button, lv_color_hex(0x1C1C1E), 0);
    lv_obj_set_style_bg_opa(button, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(button, 0, 0);
    lv_obj_set_style_shadow_width(button, 0, 0);
    lv_obj_clear_flag(button, LV_OBJ_FLAG_SCROLLABLE);
    if (callback != NULL) {
        lv_obj_add_event_cb(button, callback, LV_EVENT_CLICKED, user_data);
    }

    lv_obj_t *label = lv_label_create(button);
    lv_label_set_text(label, LV_SYMBOL_LEFT);
    lv_obj_set_style_text_color(label, lv_color_white(), 0);
    lv_obj_set_style_text_font(label, &lv_font_montserrat_32, 0);
    lv_obj_center(label);
    return button;
}
