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
