#include "ui_manager.h"

#include "platform_display.h"
#include "screen_manager.h"
#include "ui_squareline.h"
#include "ui_theme.h"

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
