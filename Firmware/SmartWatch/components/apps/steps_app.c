#include "steps_app.h"

#include <math.h>
#include <stdio.h>

#include "app_manager.h"
#include "event_bus.h"
#include "screen_manager.h"
#include "sensor_service.h"
#include "ui_manager.h"
#include "ui_sound.h"
#include "ui_theme.h"

#define STEPS_SCREEN_WIDTH 410
#define STEPS_PANEL_WIDTH 362

LV_FONT_DECLARE(ui_font_Title);
LV_FONT_DECLARE(ui_font_Subtitle);
LV_FONT_DECLARE(lv_font_montserrat_14);
LV_FONT_DECLARE(lv_font_montserrat_32);

static lv_obj_t *screen;
static lv_obj_t *status_label;
static lv_obj_t *toggle_btn;
static lv_obj_t *toggle_label;
static lv_obj_t *steps_label;
static lv_obj_t *cadence_label;
static lv_obj_t *confidence_label;
static lv_obj_t *walking_label;
static lv_obj_t *accel_label;
static lv_obj_t *gyro_label;
static lv_obj_t *temperature_label;
static lv_obj_t *calibration_popup;
static lv_obj_t *calibration_label;
static lv_obj_t *calibration_bar;
static lv_timer_t *refresh_timer;
static bool events_subscribed;

static void format_fixed(char *buf, size_t buf_size, float value, int scale, const char *suffix)
{
    const int scaled = (int)(value * (float)scale + (value >= 0.0f ? 0.5f : -0.5f));
    const int abs_scaled = scaled < 0 ? -scaled : scaled;
    const int whole = abs_scaled / scale;
    const int frac = abs_scaled % scale;
    if (scale == 1000) {
        snprintf(buf, buf_size, "%s%d.%03d%s", scaled < 0 ? "-" : "", whole, frac, suffix);
    } else if (scale == 100) {
        snprintf(buf, buf_size, "%s%d.%02d%s", scaled < 0 ? "-" : "", whole, frac, suffix);
    } else {
        snprintf(buf, buf_size, "%s%d.%01d%s", scaled < 0 ? "-" : "", whole, frac, suffix);
    }
}

static lv_obj_t *steps_create_metric(lv_obj_t *parent, const char *name, int32_t x, int32_t y)
{
    lv_obj_t *card = lv_obj_create(parent);
    lv_obj_set_size(card, 174, 72);
    lv_obj_align(card, LV_ALIGN_TOP_LEFT, x, y);
    lv_obj_set_style_bg_color(card, lv_color_hex(0x1C1C1E), 0);
    lv_obj_set_style_bg_opa(card, LV_OPA_COVER, 0);
    lv_obj_set_style_border_color(card, lv_color_hex(0x2C2C2E), 0);
    lv_obj_set_style_border_width(card, 1, 0);
    lv_obj_set_style_radius(card, 8, 0);
    lv_obj_set_style_pad_all(card, 10, 0);
    lv_obj_clear_flag(card, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *title = lv_label_create(card);
    lv_label_set_text(title, name);
    lv_obj_set_style_text_color(title, ui_theme_text_secondary(), 0);
    lv_obj_set_style_text_font(title, &lv_font_montserrat_14, 0);
    lv_obj_align(title, LV_ALIGN_TOP_LEFT, 0, 0);

    lv_obj_t *value = lv_label_create(card);
    lv_label_set_text(value, "--");
    lv_obj_set_width(value, 150);
    lv_label_set_long_mode(value, LV_LABEL_LONG_DOT);
    lv_obj_set_style_text_color(value, ui_theme_text_primary(), 0);
    lv_obj_set_style_text_font(value, &ui_font_Subtitle, 0);
    lv_obj_align(value, LV_ALIGN_BOTTOM_LEFT, 0, 0);
    return value;
}

static void steps_update_calibration_popup(const sensor_service_step_state_t *step)
{
    if (calibration_popup == NULL || calibration_label == NULL || calibration_bar == NULL) {
        return;
    }
    if (!step->enabled || !step->calibrating) {
        lv_obj_add_flag(calibration_popup, LV_OBJ_FLAG_HIDDEN);
        return;
    }

    char text[40];
    snprintf(text, sizeof(text), "Calibrating IMU %u%%", step->calibration_percent);
    lv_label_set_text(calibration_label, text);
    lv_bar_set_value(calibration_bar, step->calibration_percent, LV_ANIM_ON);
    lv_obj_remove_flag(calibration_popup, LV_OBJ_FLAG_HIDDEN);
    lv_obj_move_foreground(calibration_popup);
}

static void steps_update_locked(void)
{
    sensor_service_step_state_t step = {0};
    platform_imu_sample_t imu = {0};
    const bool has_step = sensor_service_get_step_state(&step) == ESP_OK;
    const bool has_imu = sensor_service_read(&imu) == ESP_OK;
    const float accel_mag = has_imu ? sqrtf(imu.accel_x * imu.accel_x +
                                            imu.accel_y * imu.accel_y +
                                            imu.accel_z * imu.accel_z) : 0.0f;
    const float gyro_mag = has_imu ? sqrtf(imu.gyro_x * imu.gyro_x +
                                           imu.gyro_y * imu.gyro_y +
                                           imu.gyro_z * imu.gyro_z) : 0.0f;

    if (status_label != NULL) {
        if (!step.enabled) {
            lv_label_set_text(status_label, "IMU Off");
            lv_obj_set_style_text_color(status_label, ui_theme_danger(), 0);
        } else if (step.calibrating) {
            lv_label_set_text(status_label, "Calibrating");
            lv_obj_set_style_text_color(status_label, ui_theme_warning(), 0);
        } else {
            lv_label_set_text(status_label, "IMU On");
            lv_obj_set_style_text_color(status_label, ui_theme_success(), 0);
        }
    }
    if (toggle_label != NULL) {
        lv_label_set_text(toggle_label, step.enabled ? "Turn Off IMU" : "Turn On IMU");
    }
    if (toggle_btn != NULL) {
        lv_obj_set_style_bg_color(toggle_btn, step.enabled ? lv_color_hex(0xFF453A) : ui_theme_success(), 0);
    }
    if (steps_label != NULL) {
        lv_label_set_text_fmt(steps_label, "%lu", has_step ? (unsigned long)step.step_count : 0UL);
    }
    if (cadence_label != NULL) {
        lv_label_set_text_fmt(cadence_label, "%u spm", has_step ? step.cadence_spm : 0U);
    }
    if (confidence_label != NULL) {
        lv_label_set_text_fmt(confidence_label, "%u%%", has_step ? step.step_confidence : 0U);
    }
    if (walking_label != NULL) {
        if (!has_step) {
            lv_label_set_text(walking_label, "--");
        } else if (!step.enabled) {
            lv_label_set_text(walking_label, "Off");
        } else if (step.calibrating) {
            lv_label_set_text(walking_label, "Calibrating");
        } else {
            lv_label_set_text(walking_label, step.walking ? "Walking" : "Idle");
        }
    }
    if (accel_label != NULL) {
        char accel_text[24];
        format_fixed(accel_text, sizeof(accel_text), accel_mag, 1000, "g");
        lv_label_set_text(accel_label, accel_text);
    }
    if (gyro_label != NULL) {
        char gyro_text[24];
        format_fixed(gyro_text, sizeof(gyro_text), gyro_mag, 100, " dps");
        lv_label_set_text(gyro_label, gyro_text);
    }
    if (temperature_label != NULL) {
        char temp_text[16];
        format_fixed(temp_text, sizeof(temp_text), has_imu ? imu.temperature_c : 0.0f, 10, "°C");
        lv_label_set_text(temperature_label, temp_text);
    }
    if (has_step) {
        steps_update_calibration_popup(&step);
    }
}

static void steps_update(void)
{
    if (!ui_manager_lock(100)) {
        return;
    }
    steps_update_locked();
    ui_manager_unlock();
}

static void steps_timer_cb(lv_timer_t *timer)
{
    (void)timer;
    steps_update();
}

static void sensor_event_handler(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    (void)arg;
    (void)base;
    (void)data;
    if (id == EVENT_SENSOR_UPDATED) {
        steps_update();
    }
}

static void steps_toggle_click(lv_event_t *event)
{
    (void)event;
    ui_sound_try_play_tap();
    (void)sensor_service_set_enabled(!sensor_service_is_enabled());
    steps_update();
}

static void steps_back_click(lv_event_t *event)
{
    (void)event;
    ui_sound_try_play_tap();
    app_manager_back();
}

static esp_err_t steps_init(void)
{
    if (!ui_manager_lock(1000)) {
        return ESP_ERR_TIMEOUT;
    }

    screen = ui_manager_create_screen();
    lv_obj_set_style_bg_color(screen, lv_color_hex(0x000000), 0);
    lv_obj_set_style_bg_opa(screen, LV_OPA_COVER, 0);

    lv_obj_t *header = lv_label_create(screen);
    lv_label_set_text(header, "Steps");
    lv_obj_set_style_text_color(header, ui_theme_text_primary(), 0);
    lv_obj_set_style_text_font(header, &ui_font_Title, 0);
    lv_obj_align(header, LV_ALIGN_TOP_MID, 0, 18);

    status_label = lv_label_create(screen);
    lv_label_set_text(status_label, "Tracking");
    lv_obj_set_style_text_font(status_label, &lv_font_montserrat_14, 0);
    lv_obj_align(status_label, LV_ALIGN_TOP_MID, 0, 48);

    lv_obj_t *panel = lv_obj_create(screen);
    lv_obj_set_size(panel, STEPS_PANEL_WIDTH, 336);
    lv_obj_align(panel, LV_ALIGN_TOP_MID, 0, 78);
    lv_obj_set_style_bg_opa(panel, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(panel, 0, 0);
    lv_obj_set_style_pad_all(panel, 0, 0);
    lv_obj_clear_flag(panel, LV_OBJ_FLAG_SCROLLABLE);

    steps_label = steps_create_metric(panel, "Steps", 0, 0);
    cadence_label = steps_create_metric(panel, "Cadence", 188, 0);
    confidence_label = steps_create_metric(panel, "Confidence", 0, 84);
    walking_label = steps_create_metric(panel, "State", 188, 84);
    accel_label = steps_create_metric(panel, "Acceleration", 0, 168);
    gyro_label = steps_create_metric(panel, "Gyro", 188, 168);
    temperature_label = steps_create_metric(panel, "Temperature", 94, 252);

    toggle_btn = lv_button_create(screen);
    lv_obj_set_size(toggle_btn, 154, 44);
    lv_obj_align(toggle_btn, LV_ALIGN_BOTTOM_LEFT, 34, -18);
    lv_obj_set_style_radius(toggle_btn, 8, 0);
    lv_obj_add_event_cb(toggle_btn, steps_toggle_click, LV_EVENT_CLICKED, NULL);
    toggle_label = lv_label_create(toggle_btn);
    lv_label_set_text(toggle_label, "Turn Off");
    lv_obj_center(toggle_label);

    lv_obj_t *back_btn = lv_button_create(screen);
    lv_obj_set_size(back_btn, 154, 44);
    lv_obj_align(back_btn, LV_ALIGN_BOTTOM_RIGHT, -34, -18);
    lv_obj_set_style_radius(back_btn, 8, 0);
    lv_obj_set_style_bg_color(back_btn, lv_color_hex(0x2C2C2E), 0);
    lv_obj_add_event_cb(back_btn, steps_back_click, LV_EVENT_CLICKED, NULL);
    lv_obj_t *back_label = lv_label_create(back_btn);
    lv_label_set_text(back_label, LV_SYMBOL_LEFT " Back");
    lv_obj_center(back_label);

    calibration_popup = lv_obj_create(screen);
    lv_obj_set_size(calibration_popup, 300, 112);
    lv_obj_center(calibration_popup);
    lv_obj_set_style_bg_color(calibration_popup, lv_color_hex(0x1C1C1E), 0);
    lv_obj_set_style_bg_opa(calibration_popup, LV_OPA_90, 0);
    lv_obj_set_style_border_color(calibration_popup, ui_theme_warning(), 0);
    lv_obj_set_style_border_width(calibration_popup, 1, 0);
    lv_obj_set_style_radius(calibration_popup, 8, 0);
    lv_obj_set_style_pad_all(calibration_popup, 16, 0);
    lv_obj_clear_flag(calibration_popup, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_flag(calibration_popup, LV_OBJ_FLAG_HIDDEN);

    calibration_label = lv_label_create(calibration_popup);
    lv_label_set_text(calibration_label, "Calibrating IMU 0%");
    lv_obj_set_style_text_color(calibration_label, ui_theme_text_primary(), 0);
    lv_obj_set_style_text_font(calibration_label, &ui_font_Subtitle, 0);
    lv_obj_align(calibration_label, LV_ALIGN_TOP_MID, 0, 2);

    calibration_bar = lv_bar_create(calibration_popup);
    lv_obj_set_size(calibration_bar, 250, 10);
    lv_obj_align(calibration_bar, LV_ALIGN_BOTTOM_MID, 0, -8);
    lv_obj_set_style_bg_color(calibration_bar, lv_color_hex(0x2C2C2E), 0);
    lv_obj_set_style_bg_color(calibration_bar, ui_theme_warning(), LV_PART_INDICATOR);
    lv_bar_set_range(calibration_bar, 0, 100);
    lv_bar_set_value(calibration_bar, 0, LV_ANIM_OFF);

    steps_update_locked();
    ui_manager_unlock();
    return ESP_OK;
}

static esp_err_t steps_enter(void *param)
{
    (void)param;
    if (!events_subscribed) {
        event_bus_subscribe(EVENT_SENSOR_UPDATED, sensor_event_handler, NULL);
        events_subscribed = true;
    }
    if (refresh_timer == NULL) {
        refresh_timer = lv_timer_create(steps_timer_cb, 1000, NULL);
    }
    steps_update();
    return screen_manager_show(screen);
}

static esp_err_t steps_exit(void)
{
    if (events_subscribed) {
        event_bus_unsubscribe(EVENT_SENSOR_UPDATED, sensor_event_handler);
        events_subscribed = false;
    }
    if (refresh_timer != NULL) {
        lv_timer_delete(refresh_timer);
        refresh_timer = NULL;
    }
    return ESP_OK;
}

static esp_err_t steps_resume(void)
{
    return steps_enter(NULL);
}

const app_t *steps_app_descriptor(void)
{
    static const app_t app = {
        .id = APP_ID_STEPS,
        .name = "steps",
        .init = steps_init,
        .enter = steps_enter,
        .exit = steps_exit,
        .pause = steps_exit,
        .resume = steps_resume,
    };
    return &app;
}
