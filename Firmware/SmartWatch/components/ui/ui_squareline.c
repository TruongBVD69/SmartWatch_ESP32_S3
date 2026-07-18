#include "ui_squareline.h"

#include <stdint.h>

#include "ui.h"
#include "ui_events.h"
#include "ui_squareline_theme.h"

static bool initialized;
static bool launcher_configured;
static bool watchface_configured;
static bool launcher_screen_configured;
typedef struct {
    lv_point_t start;
    lv_point_t current;
    bool active;
    bool handled;
    int32_t min_dy;
    int32_t max_dx;
    app_id_t target_app;
} swipe_context_t;

static swipe_context_t watchface_swipe_ctx = {
    .min_dy = -30,
    .max_dx = 80,
    .target_app = APP_ID_LAUNCHER,
};
static swipe_context_t launcher_swipe_ctx = {
    .min_dy = 30,
    .max_dx = 80,
    .target_app = APP_ID_WATCHFACE,
};

static void configure_watchface(void);
static void configure_launcher(void);
static const char *weekday_name(unsigned day, unsigned month, unsigned year);
static void create_watchface_swipe_layer(lv_obj_t *parent);
static void create_launcher_swipe_layer(lv_obj_t *parent) __attribute__((unused));
static void attach_swipe_handler(lv_obj_t *obj, swipe_context_t *ctx);
static void create_page_indicator(lv_obj_t *parent, bool launcher_active);
static void watchface_swipe_cb(lv_event_t *event);

static void boot_fade_exec_cb(void *obj, int32_t value)
{
    lv_obj_set_style_text_opa((lv_obj_t *)obj, (lv_opa_t)value, 0);
}

static void squareline_open_app_cb(lv_event_t *event)
{
    const app_id_t app_id = (app_id_t)(intptr_t)lv_event_get_user_data(event);
    ui_events_open_app(app_id);
}

static void squareline_back_cb(lv_event_t *event)
{
    (void)event;
    ui_events_back();
}

esp_err_t ui_squareline_init(void)
{
    if (initialized) {
        return ESP_OK;
    }
    if (LV_EVENT_GET_COMP_CHILD == 0) {
        LV_EVENT_GET_COMP_CHILD = lv_event_register_id();
    }
    ui_WatchFace_screen_init();
    ui_Launcher_screen_init();
    ui_Settings_screen_init();
    ui_Notification_screen_init();
    ui_XiaoZhi_screen_init();
    ui_Music_screen_init();
    ui_Recorder_screen_init();
    ui_Boot_screen_init();
    ui_squareline_theme_apply_runtime();
    initialized = true;
    return ESP_OK;
}

bool ui_squareline_available(void)
{
    return initialized;
}

lv_obj_t *ui_squareline_create_screen(ui_squareline_screen_id_t screen_id)
{
    if (!initialized) {
        return NULL;
    }

    switch (screen_id) {
    case UI_SQUARELINE_SCREEN_WATCHFACE:
    default:
        configure_watchface();
        return ui_WatchFace;
    case UI_SQUARELINE_SCREEN_LAUNCHER:
        configure_launcher();
        return ui_Launcher;
    case UI_SQUARELINE_SCREEN_SETTINGS:
        return ui_Settings;
    case UI_SQUARELINE_SCREEN_DIAGNOSTICS:
        return NULL;
    case UI_SQUARELINE_SCREEN_BOOT:
        return ui_Boot;
    }
}

esp_err_t ui_squareline_show_boot(const char *text, uint32_t fade_in_ms)
{
    if (!initialized || ui_Boot == NULL || ui_Label9 == NULL) {
        return ESP_ERR_INVALID_STATE;
    }

    ui_squareline_theme_apply_screen(ui_Boot);
    lv_obj_remove_flag(ui_Boot, LV_OBJ_FLAG_SCROLLABLE);

    if (text != NULL) {
        lv_label_set_text(ui_Label9, text);
    }
    lv_obj_set_width(ui_Label9, 320);
    lv_obj_set_style_text_align(ui_Label9, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_color(ui_Label9, lv_color_hex(0xFFFFFF), 0);
    lv_obj_set_style_text_opa(ui_Label9, LV_OPA_TRANSP, 0);
    lv_obj_center(ui_Label9);

    lv_anim_delete(ui_Label9, boot_fade_exec_cb);

    lv_screen_load(ui_Boot);

    lv_anim_t anim;
    lv_anim_init(&anim);
    lv_anim_set_var(&anim, ui_Label9);
    lv_anim_set_exec_cb(&anim, boot_fade_exec_cb);
    lv_anim_set_values(&anim, LV_OPA_TRANSP, LV_OPA_COVER);
    lv_anim_set_time(&anim, fade_in_ms > 0 ? fade_in_ms : 1);
    lv_anim_start(&anim);

    return ESP_OK;
}

bool ui_squareline_watchface_bind(lv_obj_t **time_label, lv_obj_t **date_label,
                                  lv_obj_t **battery_label)
{
    if (!initialized || ui_WatchFace == NULL) {
        return false;
    }
    if (time_label != NULL) {
        *time_label = NULL;
    }
    if (date_label != NULL) {
        *date_label = NULL;
    }
    if (battery_label != NULL) {
        *battery_label = NULL;
    }
    return true;
}

static lv_obj_t *launcher_button_label(lv_obj_t *button)
{
    if (button == NULL) {
        return NULL;
    }

    lv_obj_t *child = lv_obj_get_child(button, 0);
    if (child != NULL) {
        return child;
    }

    child = lv_label_create(button);
    if (child == NULL) {
        return NULL;
    }
    lv_obj_center(child);
    return child;
}

static void launcher_set_button(lv_obj_t *button, const char *text, bool enabled)
{
    lv_obj_t *label = launcher_button_label(button);
    if (label != NULL) {
        lv_label_set_text(label, text);
        lv_obj_center(label);
    }

    if (enabled) {
        lv_obj_clear_state(button, LV_STATE_DISABLED);
        lv_obj_set_style_opa(button, LV_OPA_COVER, 0);
    } else {
        lv_obj_add_state(button, LV_STATE_DISABLED);
        lv_obj_set_style_opa(button, LV_OPA_60, 0);
    }
}

static void configure_watchface(void)
{
    if (watchface_configured || ui_WatchFace == NULL) {
        return;
    }
    lv_obj_add_flag(ui_WatchFace, LV_OBJ_FLAG_CLICKABLE);
    attach_swipe_handler(ui_WatchFace, &watchface_swipe_ctx);
    create_watchface_swipe_layer(ui_WatchFace);
    create_page_indicator(ui_WatchFace, false);
    watchface_configured = true;
}

static void configure_launcher(void)
{
    if (launcher_screen_configured || ui_Launcher == NULL) {
        return;
    }

    lv_obj_add_flag(ui_Launcher, LV_OBJ_FLAG_CLICKABLE);
    attach_swipe_handler(ui_Launcher, &launcher_swipe_ctx);
    create_page_indicator(ui_Launcher, true);
    launcher_screen_configured = true;
}

static void create_page_indicator(lv_obj_t *parent, bool launcher_active)
{
    if (parent == NULL) {
        return;
    }

    lv_obj_t *indicator = lv_obj_create(parent);
    lv_obj_set_size(indicator, 16, 30);
    lv_obj_align(indicator, LV_ALIGN_RIGHT_MID, -8, 0);
    lv_obj_set_style_bg_opa(indicator, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(indicator, 0, 0);
    lv_obj_set_style_pad_all(indicator, 0, 0);
    lv_obj_clear_flag(indicator, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *watchface_dot = lv_obj_create(indicator);
    lv_obj_set_size(watchface_dot, 6, 6);
    lv_obj_align(watchface_dot, LV_ALIGN_TOP_MID, 0, 2);
    lv_obj_set_style_radius(watchface_dot, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_border_width(watchface_dot, 0, 0);
    lv_obj_set_style_shadow_width(watchface_dot, 0, 0);
    lv_obj_set_style_bg_opa(watchface_dot, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(watchface_dot,
                              launcher_active ? lv_color_hex(0x5C5C5C) : lv_color_hex(0xF4F4F4),
                              0);

    lv_obj_t *launcher_dot = lv_obj_create(indicator);
    lv_obj_set_size(launcher_dot, 6, 6);
    lv_obj_align(launcher_dot, LV_ALIGN_BOTTOM_MID, 0, -2);
    lv_obj_set_style_radius(launcher_dot, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_border_width(launcher_dot, 0, 0);
    lv_obj_set_style_shadow_width(launcher_dot, 0, 0);
    lv_obj_set_style_bg_opa(launcher_dot, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(launcher_dot,
                              launcher_active ? lv_color_hex(0xF4F4F4) : lv_color_hex(0x5C5C5C),
                              0);
}

static void create_watchface_swipe_layer(lv_obj_t *parent)
{
    if (parent == NULL) {
        return;
    }

    lv_obj_add_flag(parent, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_move_foreground(parent);

    lv_obj_t *layer = lv_obj_create(parent);
    lv_obj_set_size(layer, lv_pct(100), lv_pct(100));
    lv_obj_align(layer, LV_ALIGN_CENTER, 0, 0);
    lv_obj_set_style_bg_opa(layer, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(layer, 0, 0);
    lv_obj_set_style_shadow_width(layer, 0, 0);
    lv_obj_clear_flag(layer, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(layer, LV_OBJ_FLAG_CLICKABLE);
    attach_swipe_handler(layer, &watchface_swipe_ctx);
    lv_obj_move_foreground(layer);
}

static void __attribute__((unused)) create_launcher_swipe_layer(lv_obj_t *parent)
{
    if (parent == NULL) {
        return;
    }

    lv_obj_t *layer = lv_obj_create(parent);
    lv_obj_set_size(layer, lv_pct(100), lv_pct(100));
    lv_obj_align(layer, LV_ALIGN_CENTER, 0, 0);
    lv_obj_set_style_bg_opa(layer, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(layer, 0, 0);
    lv_obj_set_style_shadow_width(layer, 0, 0);
    lv_obj_clear_flag(layer, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(layer, LV_OBJ_FLAG_CLICKABLE);
    attach_swipe_handler(layer, &launcher_swipe_ctx);
    lv_obj_move_foreground(layer);
}

static void attach_swipe_handler(lv_obj_t *obj, swipe_context_t *ctx)
{
    if (obj == NULL || ctx == NULL) {
        return;
    }

    lv_obj_add_event_cb(obj, watchface_swipe_cb, LV_EVENT_PRESSED, ctx);
    lv_obj_add_event_cb(obj, watchface_swipe_cb, LV_EVENT_PRESSING, ctx);
    lv_obj_add_event_cb(obj, watchface_swipe_cb, LV_EVENT_RELEASED, ctx);
}

static void watchface_swipe_cb(lv_event_t *event)
{
    swipe_context_t *ctx = lv_event_get_user_data(event);
    const lv_event_code_t code = lv_event_get_code(event);
    lv_indev_t *indev = lv_event_get_indev(event);
    if (indev == NULL) {
        indev = lv_indev_active();
    }
    if (indev == NULL || ctx == NULL) {
        return;
    }

    if (code == LV_EVENT_PRESSED) {
        lv_indev_get_point(indev, &ctx->start);
        ctx->current = ctx->start;
        ctx->active = true;
        ctx->handled = false;
        return;
    }

    if (code == LV_EVENT_PRESSING && ctx->active) {
        lv_indev_get_point(indev, &ctx->current);
        const int32_t dx = ctx->current.x - ctx->start.x;
        const int32_t dy = ctx->current.y - ctx->start.y;
        if (!ctx->handled && ((ctx->min_dy < 0 && dy < ctx->min_dy) ||
                              (ctx->min_dy > 0 && dy > ctx->min_dy)) &&
            LV_ABS(dx) < ctx->max_dx) {
            ctx->handled = true;
            ctx->active = false;
            ui_events_open_app(ctx->target_app);
        }
        return;
    }

    if (code == LV_EVENT_RELEASED && ctx->active) {
        lv_indev_get_point(indev, &ctx->current);
        const int32_t dx = ctx->current.x - ctx->start.x;
        const int32_t dy = ctx->current.y - ctx->start.y;
        ctx->active = false;
        if (!ctx->handled && ((ctx->min_dy < 0 && dy < ctx->min_dy) ||
                              (ctx->min_dy > 0 && dy > ctx->min_dy)) &&
            LV_ABS(dx) < ctx->max_dx) {
            ctx->handled = true;
            ui_events_open_app(ctx->target_app);
        }
    }
}

static const char *weekday_name(unsigned day, unsigned month, unsigned year)
{
    static const char *weekday_names[] = {
        "SUN", "MON", "TUE", "WED", "THU", "FRI", "SAT"
    };

    if (day == 0U || month == 0U || month > 12U) {
        return "---";
    }

    int y = (int)year;
    int m = (int)month;
    if (m < 3) {
        m += 12;
        y -= 1;
    }

    const int k = y % 100;
    const int j = y / 100;
    const int h = ((int)day + (13 * (m + 1)) / 5 + k + k / 4 + j / 4 + (5 * j)) % 7;
    const int weekday = (h + 6) % 7; /* Zeller: 0=Saturday -> convert to 0=Sunday */
    return weekday_names[weekday];
}

void ui_squareline_watchface_set_time(unsigned hour, unsigned minute, unsigned day,
                                      unsigned month, unsigned year)
{
    static const char *month_names[] = {
        "JAN", "FEB", "MAR", "APR", "MAY", "JUN",
        "JUL", "AUG", "SEP", "OCT", "NOV", "DEC"
    };

    if (!initialized) {
        return;
    }

    if (ui_label_hour_1 != NULL) {
        const unsigned tens = (hour / 10U) % 10U;
        lv_label_set_text_fmt(ui_label_hour_1, "%u", tens);
        lv_obj_set_style_opa(ui_label_hour_1, LV_OPA_COVER, LV_PART_MAIN | LV_STATE_DEFAULT);
    }
    if (ui_label_hour_2 != NULL) {
        lv_label_set_text_fmt(ui_label_hour_2, "%u", hour % 10U);
    }
    if (ui_label_min != NULL) {
        lv_label_set_text_fmt(ui_label_min, "%02u", minute % 100U);
    }

    if (ui_day != NULL) {
        lv_label_set_text(ui_day, weekday_name(day, month, year));
    }
    if (ui_month != NULL) {
        const char *month_name = (month >= 1U && month <= 12U) ? month_names[month - 1U] : "--";
        lv_label_set_text_fmt(ui_month, "%02u %s", day % 100U, month_name);
    }
    if (ui_year != NULL) {
        lv_label_set_text_fmt(ui_year, "%04u", year % 10000U);
    }
}

void ui_squareline_watchface_set_battery(int percent, bool charging)
{
    if (!initialized || ui_labelbattery == NULL) {
        return;
    }

    lv_label_set_text_fmt(ui_labelbattery, charging ? "%d%%+" : "%d%%", percent);
    if (ui_flash != NULL) {
        if (charging) {
            lv_obj_clear_flag(ui_flash, LV_OBJ_FLAG_HIDDEN);
        } else {
            lv_obj_add_flag(ui_flash, LV_OBJ_FLAG_HIDDEN);
        }
    }
}

void ui_squareline_watchface_set_temperature(float temperature_c)
{
    if (!initialized) {
        return;
    }

    const int rounded_temp = (int)((temperature_c >= 0.0f) ? temperature_c + 0.5f
                                                           : temperature_c - 0.5f);
    if (ui_degree_1 != NULL) {
        lv_label_set_text_fmt(ui_degree_1, "%d\xC2\xB0", rounded_temp);
    }
}

void ui_squareline_watchface_set_steps(uint32_t step_count)
{
    if (!initialized || ui_stepgroup == NULL) {
        return;
    }

    lv_obj_t *step_label = ui_comp_get_child(ui_stepgroup, UI_COMP_STEPGROUP_LABEL1);
    if (step_label != NULL) {
        lv_label_set_text_fmt(step_label, "%lu", (unsigned long)step_count);
    }
}

void ui_squareline_watchface_set_acceleration(float accel_mag)
{
    (void)accel_mag;
}

void ui_squareline_launcher_setup(void)
{
    if (!initialized || launcher_configured) {
        return;
    }

    launcher_set_button(ui_btnsettings, "Settings", true);
    launcher_set_button(ui_btndiagnostics, "Diagnostics", true);
    launcher_set_button(ui_btnabout, "WatchFace", true);
    launcher_set_button(ui_btnmusic, "Music", true);
    launcher_set_button(ui_btnrecorder, "Camera", true);
    launcher_set_button(ui_btnxiaozhi, "XiaoZhi", false);

    ui_squareline_bind_open_app(ui_btnsettings, APP_ID_SETTINGS);
    ui_squareline_bind_open_app(ui_btndiagnostics, APP_ID_DIAGNOSTICS);
    ui_squareline_bind_open_app(ui_btnabout, APP_ID_WATCHFACE);
    ui_squareline_bind_open_app(ui_btnmusic, APP_ID_MUSIC);
    ui_squareline_bind_open_app(ui_btnrecorder, APP_ID_CAMERA);

    launcher_configured = true;
}

void ui_squareline_bind_open_app(lv_obj_t *obj, app_id_t app_id)
{
    if (obj == NULL) {
        return;
    }
    lv_obj_add_event_cb(obj, squareline_open_app_cb, LV_EVENT_CLICKED,
                        (void *)(intptr_t)app_id);
}

void ui_squareline_bind_back(lv_obj_t *obj)
{
    if (obj == NULL) {
        return;
    }
    lv_obj_add_event_cb(obj, squareline_back_cb, LV_EVENT_CLICKED, NULL);
}
