#include "watchface_app.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>

#include "battery_service.h"
#include "ble_service.h"
#include "event_bus.h"
#include "service_manager.h"
#include "session_manager.h"
#include "screen_manager.h"
#include "sensor_service.h"
#include "time_service.h"
#include "ui_events.h"
#include "ui_manager.h"
#include "ui_squareline.h"
#include "ui_theme.h"
#include "ui_sound.h"
#include "storage_manager.h"
#include "wifi_service.h"
#include "weather_service.h"
#include "esp_log.h"
#include "screens/ui_WatchFace.h"

LV_FONT_DECLARE(ui_font_H1);
LV_FONT_DECLARE(ui_font_Title);
LV_FONT_DECLARE(ui_font_Number_big);
LV_FONT_DECLARE(ui_font_Number_extra);
LV_FONT_DECLARE(lv_font_montserrat_14);

#define WATCHFACE_STYLE_KEY "wf_style"

static const char *TAG = "watchface";

static lv_obj_t *screen;

static weather_snapshot_t current_weather = {
    .temperature_c = 0.0f,
    .weather_code = -1,
    .is_day = true,
    .condition = "Set location",
    .location = "",
    .display_name = "",
    .state = WEATHER_STATE_IDLE,
    .last_error = ESP_OK,
};

// Redesigned layouts static pointers
static lv_obj_t *time_hour_lbl = NULL;
static lv_obj_t *time_min_lbl = NULL;
static lv_obj_t *date_lbl = NULL;
static lv_obj_t *battery_lbl = NULL;
static lv_obj_t *battery_bar = NULL;
static lv_obj_t *battery_arc = NULL;
static lv_obj_t *steps_lbl = NULL;
static lv_obj_t *steps_bar = NULL;
static lv_obj_t *steps_arc = NULL;
static lv_obj_t *temp_lbl = NULL;
static lv_obj_t *accel_lbl = NULL;
static lv_obj_t *accel_bar = NULL;
static lv_obj_t *services_lbl = NULL;
static lv_obj_t *session_lbl = NULL;
static lv_obj_t *wifi_icon_lbl = NULL;
static lv_obj_t *ble_icon_lbl = NULL;

// Weather layout static pointers
LV_IMG_DECLARE(ui_img_weather_sun_cloud_png);
LV_IMG_DECLARE(ui_img_weather_sun_png);
LV_IMG_DECLARE(ui_img_weather_cloud_png);
LV_IMG_DECLARE(ui_img_weather_cloud_fog_png);
LV_IMG_DECLARE(ui_img_weather_png);
LV_IMG_DECLARE(ui_img_step_png);
LV_IMG_DECLARE(ui_img_flash_png);
static lv_obj_t *weather_temp_lbl = NULL;
static lv_obj_t *weather_desc_lbl = NULL;
static lv_obj_t *weather_icon_img = NULL;
static lv_obj_t *weather_arc = NULL;

// Style variables
static int current_style = 0;
static lv_obj_t *watchface_container = NULL;

static bool events_subscribed;

static void event_handler(void *arg, esp_event_base_t base, int32_t id, void *data);
static void watchface_draw_style(int style);
static void refresh_weather(void);
static void refresh_connectivity(void);

static void format_temperature_text(char *buf, size_t buf_size, float temperature_c)
{
    const long temp_tenths = lroundf(temperature_c * 10.0f);
    const long abs_tenths = temp_tenths < 0 ? -temp_tenths : temp_tenths;
    snprintf(buf, buf_size, "%s%ld.%01ld°C",
             temp_tenths < 0 ? "-" : "", abs_tenths / 10, abs_tenths % 10);
}

static void watchface_subscribe_events(void)
{
    if (events_subscribed) {
        return;
    }

    event_bus_subscribe(EVENT_TIME_UPDATED, event_handler, NULL);
    event_bus_subscribe(EVENT_BATTERY_UPDATED, event_handler, NULL);
    event_bus_subscribe(EVENT_SENSOR_UPDATED, event_handler, NULL);
    event_bus_subscribe(EVENT_SERVICE_STATE, event_handler, NULL);
    event_bus_subscribe(EVENT_SESSION_STATE, event_handler, NULL);
    event_bus_subscribe(EVENT_WIFI, event_handler, NULL);
    event_bus_subscribe(EVENT_BLE, event_handler, NULL);
    event_bus_subscribe(EVENT_WEATHER, event_handler, NULL);
    events_subscribed = true;
}

static void watchface_unsubscribe_events(void)
{
    if (!events_subscribed) {
        return;
    }

    event_bus_unsubscribe(EVENT_TIME_UPDATED, event_handler);
    event_bus_unsubscribe(EVENT_BATTERY_UPDATED, event_handler);
    event_bus_unsubscribe(EVENT_SENSOR_UPDATED, event_handler);
    event_bus_unsubscribe(EVENT_SERVICE_STATE, event_handler);
    event_bus_unsubscribe(EVENT_SESSION_STATE, event_handler);
    event_bus_unsubscribe(EVENT_WIFI, event_handler);
    event_bus_unsubscribe(EVENT_BLE, event_handler);
    event_bus_unsubscribe(EVENT_WEATHER, event_handler);
    events_subscribed = false;
}

static void refresh_time(const event_time_t *time)
{
    if (!ui_manager_lock(100)) return;

    if (ui_squareline_available()) {
        ui_squareline_watchface_set_time(time->hour, time->minute, time->day, time->month,
                                         (unsigned)time->year);
    }

    if (time_hour_lbl != NULL) {
        if (time_min_lbl != NULL) {
            lv_label_set_text_fmt(time_hour_lbl, "%02u", time->hour);
            lv_label_set_text_fmt(time_min_lbl, "%02u", time->minute);
        } else {
            lv_label_set_text_fmt(time_hour_lbl, "%02u:%02u", time->hour, time->minute);
        }
    }

    if (date_lbl != NULL) {
        static const char *months[] = {
            "JAN", "FEB", "MAR", "APR", "MAY", "JUN",
            "JUL", "AUG", "SEP", "OCT", "NOV", "DEC"
        };
        static const char *wdays[] = {
            "SUNDAY", "MONDAY", "TUESDAY", "WEDNESDAY", "THURSDAY", "FRIDAY", "SATURDAY"
        };

        // Zeller's congruence for weekday calculation
        int y = (int)time->year;
        int m = (int)time->month;
        if (m < 3) {
            m += 12;
            y -= 1;
        }
        int k = y % 100;
        int j = y / 100;
        int h = ((int)time->day + (13 * (m + 1)) / 5 + k + k / 4 + j / 4 + (5 * j)) % 7;
        int wday_idx = (h + 6) % 7; // 0=Sunday, 1=Monday...

        const char *m_name = (time->month >= 1 && time->month <= 12) ? months[time->month - 1] : "---";
        const char *w_name = (wday_idx >= 0 && wday_idx < 7) ? wdays[wday_idx] : "---";

        if (current_style == 0) {
            lv_label_set_text_fmt(date_lbl, "%s, %02u %s", w_name, time->day, m_name);
        } else if (current_style == 1) {
            lv_label_set_text_fmt(date_lbl, "%02u %s %04u", time->day, m_name, (unsigned)time->year);
        } else {
            static const char *wdays_short[] = {"SUN", "MON", "TUE", "WED", "THU", "FRI", "SAT"};
            const char *w_name_short = (wday_idx >= 0 && wday_idx < 7) ? wdays_short[wday_idx] : "---";
            lv_label_set_text_fmt(date_lbl, "%s %02u/%02u", w_name_short, time->day, time->month);
        }
    }

    ui_manager_unlock();
}

static void refresh_battery(const event_battery_t *battery)
{
    if (!ui_manager_lock(100)) return;

    if (ui_squareline_available()) {
        ui_squareline_watchface_set_battery(battery->percent, battery->charging);
    }

    if (battery_lbl != NULL) {
        if (battery->charging) {
            if (current_style == 1) {
                lv_label_set_text_fmt(battery_lbl, "BAT %d%%+", battery->percent);
            } else {
                lv_label_set_text_fmt(battery_lbl, "%d%%+", battery->percent);
            }
            lv_obj_set_style_text_color(battery_lbl, ui_theme_success(), 0);
        } else {
            if (current_style == 1) {
                lv_label_set_text_fmt(battery_lbl, "BAT %d%%", battery->percent);
            } else {
                lv_label_set_text_fmt(battery_lbl, "%d%%", battery->percent);
            }
            if (battery->percent < 20) {
                lv_obj_set_style_text_color(battery_lbl, ui_theme_danger(), 0);
            } else if (battery->percent < 50) {
                lv_obj_set_style_text_color(battery_lbl, ui_theme_warning(), 0);
            } else {
                lv_obj_set_style_text_color(battery_lbl, ui_theme_accent(), 0);
            }
        }
    }

    if (battery_arc != NULL) {
        lv_arc_set_value(battery_arc, battery->percent);
        if (battery->charging) {
            lv_obj_set_style_arc_color(battery_arc, ui_theme_success(), LV_PART_INDICATOR);
        } else if (battery->percent < 20) {
            lv_obj_set_style_arc_color(battery_arc, ui_theme_danger(), LV_PART_INDICATOR);
        } else if (battery->percent < 50) {
            lv_obj_set_style_arc_color(battery_arc, ui_theme_warning(), LV_PART_INDICATOR);
        } else {
            lv_obj_set_style_arc_color(battery_arc, ui_theme_accent(), LV_PART_INDICATOR);
        }
    }

    if (battery_bar != NULL) {
        lv_bar_set_value(battery_bar, battery->percent, LV_ANIM_ON);
        if (battery->charging) {
            lv_obj_set_style_bg_color(battery_bar, ui_theme_success(), LV_PART_INDICATOR);
        } else if (battery->percent < 20) {
            lv_obj_set_style_bg_color(battery_bar, ui_theme_danger(), LV_PART_INDICATOR);
        } else if (battery->percent < 50) {
            lv_obj_set_style_bg_color(battery_bar, ui_theme_warning(), LV_PART_INDICATOR);
        } else {
            lv_obj_set_style_bg_color(battery_bar, ui_theme_accent(), LV_PART_INDICATOR);
        }
    }

    ui_manager_unlock();
}

static void refresh_sensor(const event_sensor_t *sensor)
{
    if (!ui_manager_lock(100)) return;

    if (ui_squareline_available()) {
        ui_squareline_watchface_set_steps(sensor->step_count);
        ui_squareline_watchface_set_acceleration(sensor->accel_mag);
    }

    if (steps_lbl != NULL) {
        lv_label_set_text_fmt(steps_lbl, "%lu", (unsigned long)sensor->step_count);
    }

    if (steps_arc != NULL) {
        uint32_t percent = (sensor->step_count * 100) / 10000;
        if (percent > 100) percent = 100;
        lv_arc_set_value(steps_arc, (int)percent);
    }

    if (steps_bar != NULL) {
        lv_bar_set_value(steps_bar, (int)sensor->step_count, LV_ANIM_ON);
    }

    if (temp_lbl != NULL) {
        char temp_text[16];
        format_temperature_text(temp_text, sizeof(temp_text), sensor->temperature_c);
        lv_label_set_text(temp_lbl, temp_text);
    }

    if (accel_lbl != NULL) {
        const long accel_hundredths = lroundf(sensor->accel_mag * 100.0f);
        lv_label_set_text_fmt(accel_lbl, "%ld.%02ldg", accel_hundredths / 100, labs(accel_hundredths % 100));
    }

    if (accel_bar != NULL) {
        float val = sensor->accel_mag - 1.0f;
        if (val < 0.0f) val = 0.0f;
        float percent = (val / 2.0f) * 100.0f;
        if (percent > 100.0f) percent = 100.0f;
        lv_bar_set_value(accel_bar, (int)percent, LV_ANIM_ON);
    }

    ui_manager_unlock();
}

static void refresh_services(void)
{
    if (!ui_manager_lock(100)) return;

    if (services_lbl != NULL) {
        const size_t degraded = service_manager_degraded_count();
        const size_t failed = service_manager_failed_count();

        if (failed > 0) {
            lv_label_set_text_fmt(services_lbl, "%u ERR", (unsigned)failed);
            lv_obj_set_style_text_color(services_lbl, ui_theme_danger(), 0);
        } else if (degraded > 0) {
            lv_label_set_text_fmt(services_lbl, "%u WARN", (unsigned)degraded);
            lv_obj_set_style_text_color(services_lbl, ui_theme_warning(), 0);
        } else {
            lv_label_set_text(services_lbl, "SYS OK");
            lv_obj_set_style_text_color(services_lbl, ui_theme_success(), 0);
        }
    }

    ui_manager_unlock();
}

static void update_connectivity_labels_locked(void)
{
    if (wifi_icon_lbl != NULL) {
        const bool wifi_enabled = wifi_service_is_enabled();
        const wifi_state_t wifi_state = wifi_service_get_state();
        lv_label_set_text(wifi_icon_lbl, LV_SYMBOL_WIFI);
        if (wifi_state == WIFI_STATE_CONNECTED) {
            lv_obj_set_style_text_color(wifi_icon_lbl, ui_theme_success(), 0);
        } else if (wifi_enabled) {
            lv_obj_set_style_text_color(wifi_icon_lbl, ui_theme_warning(), 0);
        } else {
            lv_obj_set_style_text_color(wifi_icon_lbl, lv_color_hex(0x6B7280), 0);
        }
        lv_obj_clear_flag(wifi_icon_lbl, LV_OBJ_FLAG_HIDDEN);
    }

    if (ble_icon_lbl != NULL) {
        const bool ble_enabled = ble_service_is_enabled();
        const ble_state_t ble_state = ble_service_get_state();
        lv_label_set_text(ble_icon_lbl, LV_SYMBOL_BLUETOOTH);
        lv_obj_clear_flag(ble_icon_lbl, LV_OBJ_FLAG_HIDDEN);
        if (ble_state == BLE_STATE_CONNECTED) {
            lv_obj_set_style_text_color(ble_icon_lbl, ui_theme_success(), 0);
        } else if (ble_enabled) {
            lv_obj_set_style_text_color(ble_icon_lbl, ui_theme_accent(), 0);
        } else {
            lv_obj_set_style_text_color(ble_icon_lbl, lv_color_hex(0x6B7280), 0);
        }
    }
}

static void refresh_connectivity(void)
{
    if (!ui_manager_lock(100)) return;
    update_connectivity_labels_locked();
    ui_manager_unlock();
}

static void refresh_session(const event_session_t *session)
{
    if (!ui_manager_lock(100)) return;

    if (session_lbl != NULL) {
        static const char *state_names[] = {"ACTIVE", "IDLE", "DIM", "SLEEP"};
        const char *state = session->state < 4 ? state_names[session->state] : "UNKNOWN";
        lv_label_set_text_fmt(session_lbl, "%s %u%%", state, session->brightness);
    }

    ui_manager_unlock();
}

static lv_color_t weather_color_for_code(int code)
{
    if (code == 0 || code == 1) {
        return lv_color_hex(0xFFD60A);
    }
    if (code == 2 || code == 3) {
        return lv_color_hex(0x8E8E93);
    }
    if (code == 45 || code == 48) {
        return lv_color_hex(0xB0A7C0);
    }
    if ((code >= 51 && code <= 67) || (code >= 80 && code <= 82)) {
        return lv_color_hex(0x0A84FF);
    }
    if ((code >= 71 && code <= 77) || code == 85 || code == 86) {
        return lv_color_hex(0x64D2FF);
    }
    if (code >= 95 && code <= 99) {
        return lv_color_hex(0xFF9F0A);
    }
    return lv_color_hex(0x8E8E93);
}

static const lv_image_dsc_t *weather_icon_for_code(int code)
{
    if (code == 0 || code == 1) {
        return &ui_img_weather_sun_png;
    }
    if (code == 2) {
        return &ui_img_weather_sun_cloud_png;
    }
    if (code == 3) {
        return &ui_img_weather_cloud_png;
    }
    if (code == 45 || code == 48) {
        return &ui_img_weather_cloud_fog_png;
    }
    if ((code >= 51 && code <= 67) || (code >= 71 && code <= 77) ||
        (code >= 80 && code <= 82) || code == 85 || code == 86 ||
        (code >= 95 && code <= 99)) {
        return &ui_img_weather_png;
    }
    return &ui_img_weather_sun_cloud_png;
}

static void refresh_weather(void)
{
    if (!ui_manager_lock(100)) return;

    (void)weather_service_get_snapshot(&current_weather);
    const bool weather_ready = current_weather.state == WEATHER_STATE_READY;
    const lv_color_t weather_color = weather_ready
                                         ? weather_color_for_code(current_weather.weather_code)
                                         : lv_color_hex(0x6B7280);

    if (weather_temp_lbl != NULL) {
        if (weather_ready) {
            char temp_text[16];
            format_temperature_text(temp_text, sizeof(temp_text), current_weather.temperature_c);
            lv_label_set_text(weather_temp_lbl, temp_text);
        } else {
            lv_label_set_text(weather_temp_lbl, "--.-°C");
        }
    }
    if (weather_ready && ui_squareline_available()) {
        ui_squareline_watchface_set_temperature(current_weather.temperature_c);
    }
    if (weather_desc_lbl != NULL) {
        lv_label_set_text(weather_desc_lbl, current_weather.condition);
    }
    if (weather_icon_img != NULL) {
        lv_image_set_src(weather_icon_img, weather_ready
                                               ? weather_icon_for_code(current_weather.weather_code)
                                               : &ui_img_weather_sun_cloud_png);
        lv_obj_set_style_image_recolor(weather_icon_img, weather_color, 0);
        lv_obj_set_style_image_recolor_opa(weather_icon_img, weather_ready ? LV_OPA_70 : LV_OPA_50, 0);
        lv_obj_set_style_opa(weather_icon_img, weather_ready ? LV_OPA_COVER : LV_OPA_60, 0);
    }
    if (weather_arc != NULL) {
        lv_obj_set_style_arc_color(weather_arc, weather_color, LV_PART_INDICATOR);
        lv_arc_set_value(weather_arc, weather_ready ? 100 : 25);
    }

    ui_manager_unlock();
}

static void event_handler(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    (void)arg;
    (void)base;
    if (id == EVENT_TIME_UPDATED) refresh_time(data);
    if (id == EVENT_BATTERY_UPDATED) refresh_battery(data);
    if (id == EVENT_SENSOR_UPDATED) refresh_sensor(data);
    if (id == EVENT_SERVICE_STATE) refresh_services();
    if (id == EVENT_SESSION_STATE) refresh_session(data);
    if (id == EVENT_WIFI || id == EVENT_BLE || id == EVENT_SERVICE_STATE) refresh_connectivity();
    if (id == EVENT_WEATHER) refresh_weather();
}

static void launcher_clicked(lv_event_t *event)
{
    (void)event;
    ui_sound_try_play_tap();
    ui_events_open_app(APP_ID_LAUNCHER);
}

static void watchface_long_pressed_cb(lv_event_t *e)
{
    (void)e;
    ui_sound_try_play_tap();
    current_style = (current_style + 1) % 3;
    ESP_LOGI(TAG, "Watchface long pressed! Switching style to: %d", current_style);
    storage_manager_set_u32(WATCHFACE_STYLE_KEY, current_style);
    watchface_draw_style(current_style);

    // Refresh with latest data immediately
    platform_datetime_t time;
    if (time_service_get(&time) == ESP_OK) {
        const event_time_t event_data = {
            .year = time.year, .month = time.month, .day = time.day,
            .hour = time.hour, .minute = time.minute, .second = time.second,
        };
        refresh_time(&event_data);
    }
    platform_power_status_t power;
    if (battery_service_get(&power) == ESP_OK) {
        const event_battery_t event_data = {
            .present = power.battery_present, .charging = power.charging,
            .percent = power.battery_percent, .millivolts = power.battery_mv,
        };
        refresh_battery(&event_data);
    }
    platform_imu_sample_t imu;
    if (sensor_service_read(&imu) == ESP_OK) {
        sensor_service_step_state_t step_state = {0};
        (void)sensor_service_get_step_state(&step_state);
        const event_sensor_t event_data = {
            .temperature_c = imu.temperature_c,
            .accel_mag = sqrtf(imu.accel_x * imu.accel_x + imu.accel_y * imu.accel_y + imu.accel_z * imu.accel_z),
            .gyro_mag = sqrtf(imu.gyro_x * imu.gyro_x + imu.gyro_y * imu.gyro_y + imu.gyro_z * imu.gyro_z),
            .step_count = step_state.step_count,
            .cadence_spm = step_state.cadence_spm,
            .step_confidence = step_state.step_confidence,
            .walking = step_state.walking,
        };
        refresh_sensor(&event_data);
    }
    refresh_weather();
}

static void watchface_draw_style(int style)
{
    if (!ui_manager_lock(100)) return;

    if (watchface_container == NULL) {
        watchface_container = lv_obj_create(screen);
        lv_obj_set_size(watchface_container, 410, 502);
        lv_obj_set_style_bg_opa(watchface_container, LV_OPA_TRANSP, 0);
        lv_obj_set_style_border_width(watchface_container, 0, 0);
        lv_obj_set_style_pad_all(watchface_container, 0, 0);
        lv_obj_align(watchface_container, LV_ALIGN_CENTER, 0, 0);
        lv_obj_clear_flag(watchface_container, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_remove_flag(watchface_container, LV_OBJ_FLAG_CLICKABLE);
    } else {
        lv_obj_clean(watchface_container);
    }

    // Move to background to ensure swipes on the main screen are captured
    lv_obj_move_background(watchface_container);

    // Reset pointers
    time_hour_lbl = NULL;
    time_min_lbl = NULL;
    date_lbl = NULL;
    battery_lbl = NULL;
    battery_bar = NULL;
    battery_arc = NULL;
    steps_lbl = NULL;
    steps_bar = NULL;
    steps_arc = NULL;
    temp_lbl = NULL;
    accel_lbl = NULL;
    accel_bar = NULL;
    services_lbl = NULL;
    session_lbl = NULL;
    wifi_icon_lbl = NULL;
    ble_icon_lbl = NULL;
    weather_temp_lbl = NULL;
    weather_desc_lbl = NULL;
    weather_icon_img = NULL;
    weather_arc = NULL;

    if (style == 0) {
        // STYLE 0: Apple Watch Ultra "Wayfinder" Modular Style
        // Apply a premium dark grey background gradient to the watchface
        lv_obj_set_style_bg_opa(watchface_container, LV_OPA_COVER, 0);
        lv_obj_set_style_bg_color(watchface_container, lv_color_hex(0x0A0D14), 0);
        lv_obj_set_style_bg_grad_color(watchface_container, lv_color_hex(0x020205), 0);
        lv_obj_set_style_bg_grad_dir(watchface_container, LV_GRAD_DIR_VER, 0);

        lv_obj_t *brand = lv_label_create(watchface_container);
        lv_label_set_text(brand, "ULTRA MODULAR");
        lv_obj_set_style_text_color(brand, ui_theme_text_secondary(), 0);
        lv_obj_set_style_text_font(brand, &lv_font_montserrat_14, 0);
        lv_obj_align(brand, LV_ALIGN_TOP_MID, 0, 15);

        lv_obj_t *weather_complication = lv_obj_create(watchface_container);
        lv_obj_set_size(weather_complication, 110, 36);
        lv_obj_align(weather_complication, LV_ALIGN_TOP_LEFT, 25, 45);
        lv_obj_set_style_bg_color(weather_complication, lv_color_hex(0x1C1C1E), 0);
        lv_obj_set_style_bg_opa(weather_complication, LV_OPA_60, 0);
        lv_obj_set_style_border_color(weather_complication, lv_color_hex(0x2C2C2E), 0);
        lv_obj_set_style_border_width(weather_complication, 1, 0);
        lv_obj_set_style_radius(weather_complication, 18, 0);
        lv_obj_set_style_pad_all(weather_complication, 0, 0);
        lv_obj_clear_flag(weather_complication, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_remove_flag(weather_complication, LV_OBJ_FLAG_CLICKABLE);

        weather_icon_img = lv_image_create(weather_complication);
        lv_image_set_src(weather_icon_img, &ui_img_weather_sun_cloud_png);
        lv_obj_align(weather_icon_img, LV_ALIGN_LEFT_MID, 6, 0);

        weather_temp_lbl = lv_label_create(weather_complication);
        lv_label_set_text(weather_temp_lbl, "--.-°C");
        lv_obj_set_style_text_font(weather_temp_lbl, &lv_font_montserrat_14, 0);
        lv_obj_set_style_text_color(weather_temp_lbl, ui_theme_text_primary(), 0);
        lv_obj_align(weather_temp_lbl, LV_ALIGN_RIGHT_MID, -10, 0);

        // Battery complication (Top Right): Glassmorphism Capsule
        lv_obj_t *battery_complication = lv_obj_create(watchface_container);
        lv_obj_set_size(battery_complication, 80, 36);
        lv_obj_align(battery_complication, LV_ALIGN_TOP_RIGHT, -25, 45);
        lv_obj_set_style_bg_color(battery_complication, lv_color_hex(0x1C1C1E), 0);
        lv_obj_set_style_bg_opa(battery_complication, LV_OPA_60, 0);
        lv_obj_set_style_border_color(battery_complication, lv_color_hex(0x2C2C2E), 0);
        lv_obj_set_style_border_width(battery_complication, 1, 0);
        lv_obj_set_style_radius(battery_complication, 18, 0);
        lv_obj_set_style_pad_all(battery_complication, 0, 0);
        lv_obj_clear_flag(battery_complication, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_remove_flag(battery_complication, LV_OBJ_FLAG_CLICKABLE);

        battery_lbl = lv_label_create(battery_complication);
        lv_label_set_text(battery_lbl, "--%");
        lv_obj_set_style_text_font(battery_lbl, &lv_font_montserrat_14, 0);
        lv_obj_set_style_text_color(battery_lbl, ui_theme_accent(), 0);
        lv_obj_align(battery_lbl, LV_ALIGN_CENTER, 0, 0);

        // Center Split Clock: Hours in White, Minutes in Glowing Neon Orange
        time_hour_lbl = lv_label_create(watchface_container);
        lv_label_set_text(time_hour_lbl, "--");
        lv_obj_set_style_text_font(time_hour_lbl, &ui_font_Number_big, 0);
        lv_obj_set_style_text_color(time_hour_lbl, ui_theme_text_primary(), 0);
        lv_obj_align(time_hour_lbl, LV_ALIGN_CENTER, -75, -60);

        time_min_lbl = lv_label_create(watchface_container);
        lv_label_set_text(time_min_lbl, "--");
        lv_obj_set_style_text_font(time_min_lbl, &ui_font_Number_big, 0);
        lv_obj_set_style_text_color(time_min_lbl, lv_color_hex(0xFF4500), 0); // Orange Minutes
        lv_obj_align(time_min_lbl, LV_ALIGN_CENTER, 75, -60);

        // Blinking colon in the center
        lv_obj_t *colon = lv_label_create(watchface_container);
        lv_label_set_text(colon, ":");
        lv_obj_set_style_text_font(colon, &ui_font_Number_big, 0);
        lv_obj_set_style_text_color(colon, lv_color_hex(0xFF4500), 0);
        lv_obj_align(colon, LV_ALIGN_CENTER, 0, -60);

        // Date: Pill glassmorphism badge below clock
        lv_obj_t *date_badge = lv_obj_create(watchface_container);
        lv_obj_set_size(date_badge, 180, 32);
        lv_obj_align(date_badge, LV_ALIGN_CENTER, 0, 0);
        lv_obj_set_style_bg_color(date_badge, lv_color_hex(0xFF4500), 0);
        lv_obj_set_style_bg_opa(date_badge, LV_OPA_20, 0);
        lv_obj_set_style_border_color(date_badge, lv_color_hex(0xFF4500), 0);
        lv_obj_set_style_border_width(date_badge, 1, 0);
        lv_obj_set_style_radius(date_badge, 16, 0);
        lv_obj_set_style_pad_all(date_badge, 0, 0);
        lv_obj_clear_flag(date_badge, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_remove_flag(date_badge, LV_OBJ_FLAG_CLICKABLE);

        date_lbl = lv_label_create(date_badge);
        lv_label_set_text(date_lbl, "---, -- ---");
        lv_obj_set_style_text_font(date_lbl, &lv_font_montserrat_14, 0);
        lv_obj_set_style_text_color(date_lbl, lv_color_hex(0xFF4500), 0);
        lv_obj_center(date_lbl);

        // Center-Lower Steps Goal panel
        lv_obj_t *steps_panel = lv_obj_create(watchface_container);
        lv_obj_set_size(steps_panel, 370, 48);
        lv_obj_align(steps_panel, LV_ALIGN_CENTER, 0, 55);
        lv_obj_set_style_bg_color(steps_panel, lv_color_hex(0x1C1C1E), 0);
        lv_obj_set_style_bg_opa(steps_panel, LV_OPA_40, 0);
        lv_obj_set_style_border_width(steps_panel, 0, 0);
        lv_obj_set_style_radius(steps_panel, 12, 0);
        lv_obj_set_style_pad_all(steps_panel, 8, 0);
        lv_obj_clear_flag(steps_panel, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_remove_flag(steps_panel, LV_OBJ_FLAG_CLICKABLE);

        lv_obj_t *steps_icon = lv_image_create(steps_panel);
        lv_image_set_src(steps_icon, &ui_img_step_png);
        lv_obj_align(steps_icon, LV_ALIGN_LEFT_MID, 10, 0);

        steps_lbl = lv_label_create(steps_panel);
        lv_label_set_text(steps_lbl, "---");
        lv_obj_set_style_text_font(steps_lbl, &ui_font_Title, 0);
        lv_obj_set_style_text_color(steps_lbl, ui_theme_text_primary(), 0);
        lv_obj_align(steps_lbl, LV_ALIGN_RIGHT_MID, -10, 0);

        steps_bar = lv_bar_create(steps_panel);
        lv_obj_set_size(steps_bar, 220, 8);
        lv_obj_align(steps_bar, LV_ALIGN_CENTER, -5, 0);
        lv_obj_set_style_bg_color(steps_bar, lv_color_hex(0x2C2C2E), LV_PART_MAIN);
        lv_obj_set_style_bg_color(steps_bar, ui_theme_success(), LV_PART_INDICATOR);
        lv_bar_set_range(steps_bar, 0, 10000);
        lv_bar_set_value(steps_bar, 0, LV_ANIM_OFF);

        // Bottom complications (3 glassmorphism cards)
        // Card 1: Sensors (Temp & Motion) with Sky Blue Accents
        lv_obj_t *card_sensors = lv_obj_create(watchface_container);
        ui_theme_apply_panel(card_sensors);
        lv_obj_set_size(card_sensors, 110, 80);
        lv_obj_align(card_sensors, LV_ALIGN_BOTTOM_LEFT, 20, -25);
        lv_obj_set_style_border_color(card_sensors, ui_theme_accent(), 0);
        lv_obj_set_style_border_width(card_sensors, 1, 0);
        lv_obj_set_style_bg_opa(card_sensors, LV_OPA_30, 0);
        lv_obj_clear_flag(card_sensors, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_remove_flag(card_sensors, LV_OBJ_FLAG_CLICKABLE);

        lv_obj_t *lbl_sens_title = lv_label_create(card_sensors);
        lv_label_set_text(lbl_sens_title, "SENSORS");
        lv_obj_set_style_text_font(lbl_sens_title, &lv_font_montserrat_14, 0);
        lv_obj_set_style_text_color(lbl_sens_title, ui_theme_accent(), 0); // Sky blue text header
        lv_obj_align(lbl_sens_title, LV_ALIGN_TOP_LEFT, 0, 0);

        temp_lbl = lv_label_create(card_sensors);
        lv_label_set_text(temp_lbl, "--.-°C");
        lv_obj_set_style_text_font(temp_lbl, &lv_font_montserrat_14, 0);
        lv_obj_set_style_text_color(temp_lbl, ui_theme_text_primary(), 0);
        lv_obj_align(temp_lbl, LV_ALIGN_BOTTOM_LEFT, 0, -16);

        accel_lbl = lv_label_create(card_sensors);
        lv_label_set_text(accel_lbl, "-.--g");
        lv_obj_set_style_text_font(accel_lbl, &lv_font_montserrat_14, 0);
        lv_obj_set_style_text_color(accel_lbl, ui_theme_text_primary(), 0);
        lv_obj_align(accel_lbl, LV_ALIGN_BOTTOM_LEFT, 0, 0);

        // Card 2: Session with White Accents
        lv_obj_t *card_session = lv_obj_create(watchface_container);
        ui_theme_apply_panel(card_session);
        lv_obj_set_size(card_session, 110, 80);
        lv_obj_align(card_session, LV_ALIGN_BOTTOM_MID, 0, -25);
        lv_obj_set_style_border_color(card_session, lv_color_hex(0x444446), 0);
        lv_obj_set_style_border_width(card_session, 1, 0);
        lv_obj_set_style_bg_opa(card_session, LV_OPA_30, 0);
        lv_obj_clear_flag(card_session, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_remove_flag(card_session, LV_OBJ_FLAG_CLICKABLE);

        lv_obj_t *lbl_sess_title = lv_label_create(card_session);
        lv_label_set_text(lbl_sess_title, "SESSION");
        lv_obj_set_style_text_font(lbl_sess_title, &lv_font_montserrat_14, 0);
        lv_obj_set_style_text_color(lbl_sess_title, ui_theme_text_secondary(), 0);
        lv_obj_align(lbl_sess_title, LV_ALIGN_TOP_LEFT, 0, 0);

        session_lbl = lv_label_create(card_session);
        lv_label_set_text(session_lbl, "---");
        lv_obj_set_style_text_font(session_lbl, &lv_font_montserrat_14, 0);
        lv_obj_set_style_text_color(session_lbl, ui_theme_text_primary(), 0);
        lv_obj_align(session_lbl, LV_ALIGN_BOTTOM_LEFT, 0, 0);

        // Card 3: System Wifi/Services with Neon Green Accents
        lv_obj_t *card_system = lv_obj_create(watchface_container);
        ui_theme_apply_panel(card_system);
        lv_obj_set_size(card_system, 110, 80);
        lv_obj_align(card_system, LV_ALIGN_BOTTOM_RIGHT, -20, -25);
        lv_obj_set_style_border_color(card_system, ui_theme_success(), 0);
        lv_obj_set_style_border_width(card_system, 1, 0);
        lv_obj_set_style_bg_opa(card_system, LV_OPA_30, 0);
        lv_obj_clear_flag(card_system, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_remove_flag(card_system, LV_OBJ_FLAG_CLICKABLE);

        lv_obj_t *lbl_sys_title = lv_label_create(card_system);
        lv_label_set_text(lbl_sys_title, "SYSTEM");
        lv_obj_set_style_text_font(lbl_sys_title, &lv_font_montserrat_14, 0);
        lv_obj_set_style_text_color(lbl_sys_title, ui_theme_success(), 0); // Green text header
        lv_obj_align(lbl_sys_title, LV_ALIGN_TOP_LEFT, 0, 0);

        services_lbl = lv_label_create(card_system);
        lv_label_set_text(services_lbl, "---");
        lv_obj_set_style_text_font(services_lbl, &lv_font_montserrat_14, 0);
        lv_obj_set_style_text_color(services_lbl, ui_theme_success(), 0);
        lv_obj_align(services_lbl, LV_ALIGN_BOTTOM_LEFT, 0, 0);
    }
    else if (style == 1) {
        // STYLE 1: Garmin Fenix/Forerunner "Active Sport" Dashboard
        // Dark metallic grey background
        lv_obj_set_style_bg_opa(watchface_container, LV_OPA_COVER, 0);
        lv_obj_set_style_bg_color(watchface_container, lv_color_hex(0x020202), 0);

        // Tactile Sport Bezel Ring (Green)
        lv_obj_t *bezel = lv_arc_create(watchface_container);
        lv_obj_set_size(bezel, 396, 396);
        lv_obj_align(bezel, LV_ALIGN_CENTER, 0, -25);
        lv_arc_set_rotation(bezel, 0);
        lv_arc_set_bg_angles(bezel, 0, 360);
        lv_arc_set_value(bezel, 360);
        lv_obj_remove_style(bezel, NULL, LV_PART_KNOB);
        lv_obj_clear_flag(bezel, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_set_style_arc_width(bezel, 4, LV_PART_MAIN);
        lv_obj_set_style_arc_width(bezel, 4, LV_PART_INDICATOR);
        lv_obj_set_style_arc_color(bezel, lv_color_hex(0x30D158), LV_PART_MAIN);
        lv_obj_set_style_arc_color(bezel, lv_color_hex(0x30D158), LV_PART_INDICATOR);

        // Left Column Clock (Vertical Hours and Minutes) - Pulled inward to clear bezel ring
        time_hour_lbl = lv_label_create(watchface_container);
        lv_label_set_text(time_hour_lbl, "--");
        lv_obj_set_style_text_font(time_hour_lbl, &ui_font_Number_extra, 0);
        lv_obj_set_style_text_color(time_hour_lbl, ui_theme_text_primary(), 0);
        lv_obj_align(time_hour_lbl, LV_ALIGN_LEFT_MID, 50, -65);

        time_min_lbl = lv_label_create(watchface_container);
        lv_label_set_text(time_min_lbl, "--");
        lv_obj_set_style_text_font(time_min_lbl, &ui_font_Number_extra, 0);
        lv_obj_set_style_text_color(time_min_lbl, lv_color_hex(0xD4AF37), 0); // Gold clock accent
        lv_obj_align(time_min_lbl, LV_ALIGN_LEFT_MID, 50, 35);

        // Right Column Stacked Complications (Floating minimalist layout) - Pulled inward
        // Weather Card
        lv_obj_t *weather_card = lv_obj_create(watchface_container);
        lv_obj_set_size(weather_card, 110, 36);
        lv_obj_align(weather_card, LV_ALIGN_RIGHT_MID, -50, -85);
        lv_obj_set_style_bg_opa(weather_card, LV_OPA_TRANSP, 0);
        lv_obj_set_style_border_width(weather_card, 0, 0);
        lv_obj_set_style_pad_all(weather_card, 0, 0);
        lv_obj_clear_flag(weather_card, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_remove_flag(weather_card, LV_OBJ_FLAG_CLICKABLE);

        weather_icon_img = lv_image_create(weather_card);
        lv_image_set_src(weather_icon_img, &ui_img_weather_sun_cloud_png);
        lv_obj_align(weather_icon_img, LV_ALIGN_LEFT_MID, 10, 0);

        weather_temp_lbl = lv_label_create(weather_card);
        lv_label_set_text(weather_temp_lbl, "--.-°C");
        lv_obj_set_style_text_font(weather_temp_lbl, &lv_font_montserrat_14, 0);
        lv_obj_set_style_text_color(weather_temp_lbl, ui_theme_text_primary(), 0);
        lv_obj_align(weather_temp_lbl, LV_ALIGN_RIGHT_MID, -12, 0);

        // Date Card
        lv_obj_t *date_card = lv_obj_create(watchface_container);
        lv_obj_set_size(date_card, 110, 30);
        lv_obj_align(date_card, LV_ALIGN_RIGHT_MID, -50, -45);
        lv_obj_set_style_bg_opa(date_card, LV_OPA_TRANSP, 0);
        lv_obj_set_style_border_width(date_card, 0, 0);
        lv_obj_set_style_pad_all(date_card, 0, 0);
        lv_obj_clear_flag(date_card, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_remove_flag(date_card, LV_OBJ_FLAG_CLICKABLE);

        date_lbl = lv_label_create(date_card);
        lv_label_set_text(date_lbl, "--- --/--");
        lv_obj_set_style_text_font(date_lbl, &lv_font_montserrat_14, 0);
        lv_obj_set_style_text_color(date_lbl, ui_theme_text_primary(), 0);
        lv_obj_center(date_lbl);

        // Battery Card
        lv_obj_t *battery_card = lv_obj_create(watchface_container);
        lv_obj_set_size(battery_card, 110, 36);
        lv_obj_align(battery_card, LV_ALIGN_RIGHT_MID, -50, -5);
        lv_obj_set_style_bg_opa(battery_card, LV_OPA_TRANSP, 0);
        lv_obj_set_style_border_width(battery_card, 0, 0);
        lv_obj_set_style_pad_all(battery_card, 0, 0);
        lv_obj_clear_flag(battery_card, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_remove_flag(battery_card, LV_OBJ_FLAG_CLICKABLE);

        battery_lbl = lv_label_create(battery_card);
        lv_label_set_text(battery_lbl, "BAT --%");
        lv_obj_set_style_text_font(battery_lbl, &lv_font_montserrat_14, 0);
        lv_obj_set_style_text_color(battery_lbl, ui_theme_accent(), 0);
        lv_obj_align(battery_lbl, LV_ALIGN_CENTER, 0, 0);

        // System Card
        lv_obj_t *sys_card = lv_obj_create(watchface_container);
        lv_obj_set_size(sys_card, 110, 28);
        lv_obj_align(sys_card, LV_ALIGN_RIGHT_MID, -50, 35);
        lv_obj_set_style_bg_opa(sys_card, LV_OPA_TRANSP, 0);
        lv_obj_set_style_border_width(sys_card, 0, 0);
        lv_obj_set_style_pad_all(sys_card, 0, 0);
        lv_obj_clear_flag(sys_card, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_remove_flag(sys_card, LV_OBJ_FLAG_CLICKABLE);

        services_lbl = lv_label_create(sys_card);
        lv_label_set_text(services_lbl, "---");
        lv_obj_set_style_text_font(services_lbl, &lv_font_montserrat_14, 0);
        lv_obj_center(services_lbl);

        // Bottom double rows (Steps progress & Dynamic motion bar) - Placed safely inside bezel bottom Y bounds
        lv_obj_t *steps_tag = lv_label_create(watchface_container);
        lv_label_set_text(steps_tag, "STEPS GOAL");
        lv_obj_set_style_text_font(steps_tag, &lv_font_montserrat_14, 0);
        lv_obj_set_style_text_color(steps_tag, ui_theme_text_secondary(), 0);
        lv_obj_align(steps_tag, LV_ALIGN_BOTTOM_LEFT, 110, -145);

        steps_lbl = lv_label_create(watchface_container);
        lv_label_set_text(steps_lbl, "---");
        lv_obj_set_style_text_font(steps_lbl, &lv_font_montserrat_14, 0);
        lv_obj_set_style_text_color(steps_lbl, ui_theme_text_primary(), 0);
        lv_obj_align(steps_lbl, LV_ALIGN_BOTTOM_RIGHT, -110, -145);

        steps_bar = lv_bar_create(watchface_container);
        lv_obj_set_size(steps_bar, 200, 8);
        lv_obj_align(steps_bar, LV_ALIGN_BOTTOM_MID, 0, -130);
        lv_obj_set_style_bg_color(steps_bar, lv_color_hex(0x1C1C1E), LV_PART_MAIN);
        lv_obj_set_style_bg_color(steps_bar, ui_theme_success(), LV_PART_INDICATOR);
        lv_bar_set_range(steps_bar, 0, 10000);
        lv_bar_set_value(steps_bar, 0, LV_ANIM_OFF);

        lv_obj_t *motion_bar_label = lv_label_create(watchface_container);
        lv_label_set_text(motion_bar_label, "MOTION INDEX");
        lv_obj_set_style_text_font(motion_bar_label, &lv_font_montserrat_14, 0);
        lv_obj_set_style_text_color(motion_bar_label, ui_theme_text_secondary(), 0);
        lv_obj_align(motion_bar_label, LV_ALIGN_BOTTOM_LEFT, 110, -105);

        accel_lbl = lv_label_create(watchface_container);
        lv_label_set_text(accel_lbl, "-.--g");
        lv_obj_set_style_text_font(accel_lbl, &lv_font_montserrat_14, 0);
        lv_obj_set_style_text_color(accel_lbl, ui_theme_text_primary(), 0);
        lv_obj_align(accel_lbl, LV_ALIGN_BOTTOM_RIGHT, -110, -105);

        accel_bar = lv_bar_create(watchface_container);
        lv_obj_set_size(accel_bar, 200, 8);
        lv_obj_align(accel_bar, LV_ALIGN_BOTTOM_MID, 0, -90);
        lv_obj_set_style_bg_color(accel_bar, lv_color_hex(0x1C1C1E), LV_PART_MAIN);
        lv_obj_set_style_bg_color(accel_bar, ui_theme_accent(), LV_PART_INDICATOR);
        lv_bar_set_range(accel_bar, 0, 100);
        lv_bar_set_value(accel_bar, 0, LV_ANIM_OFF);
    }
    else if (style == 2) {
        // STYLE 2: Premium Analog-Digital Hybrid Chronograph
        // Pure deep blue-black background
        lv_obj_set_style_bg_opa(watchface_container, LV_OPA_COVER, 0);
        lv_obj_set_style_bg_color(watchface_container, lv_color_hex(0x050B14), 0);

        lv_obj_t *brand = lv_label_create(watchface_container);
        lv_label_set_text(brand, "CHRONOGRAPH");
        lv_obj_set_style_text_color(brand, lv_color_hex(0xD4AF37), 0); // Gold brand text
        lv_obj_set_style_text_font(brand, &lv_font_montserrat_14, 0);
        lv_obj_align(brand, LV_ALIGN_TOP_MID, 0, 15);

        // Thin Bezel Ring
        lv_obj_t *bezel = lv_arc_create(watchface_container);
        lv_obj_set_size(bezel, 380, 380);
        lv_obj_align(bezel, LV_ALIGN_CENTER, 0, -25);
        lv_arc_set_rotation(bezel, 0);
        lv_arc_set_bg_angles(bezel, 0, 360);
        lv_arc_set_value(bezel, 360);
        lv_obj_remove_style(bezel, NULL, LV_PART_KNOB);
        lv_obj_clear_flag(bezel, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_set_style_arc_width(bezel, 2, LV_PART_MAIN);
        lv_obj_set_style_arc_width(bezel, 2, LV_PART_INDICATOR);
        lv_obj_set_style_arc_color(bezel, lv_color_hex(0x2C2C2E), LV_PART_MAIN);
        lv_obj_set_style_arc_color(bezel, lv_color_hex(0x2C2C2E), LV_PART_INDICATOR);

        // Cardinal Hour Markers (12, 3, 6, 9) - Placed precisely to prevent overlapping the dials
        lv_obj_t *mark_12 = lv_label_create(watchface_container);
        lv_label_set_text(mark_12, "12");
        lv_obj_set_style_text_font(mark_12, &ui_font_Title, 0);
        lv_obj_set_style_text_color(mark_12, lv_color_hex(0xD4AF37), 0); // Gold 12
        lv_obj_align(mark_12, LV_ALIGN_TOP_MID, 0, 62);

        lv_obj_t *mark_3 = lv_label_create(watchface_container);
        lv_label_set_text(mark_3, "3");
        lv_obj_set_style_text_font(mark_3, &ui_font_Title, 0);
        lv_obj_set_style_text_color(mark_3, lv_color_hex(0xFFFFFF), 0);
        lv_obj_align(mark_3, LV_ALIGN_RIGHT_MID, -32, -25);

        lv_obj_t *mark_6 = lv_label_create(watchface_container);
        lv_label_set_text(mark_6, "6");
        lv_obj_set_style_text_font(mark_6, &ui_font_Title, 0);
        lv_obj_set_style_text_color(mark_6, lv_color_hex(0xFFFFFF), 0);
        lv_obj_align(mark_6, LV_ALIGN_BOTTOM_MID, 0, -90);

        lv_obj_t *mark_9 = lv_label_create(watchface_container);
        lv_label_set_text(mark_9, "9");
        lv_obj_set_style_text_font(mark_9, &ui_font_Title, 0);
        lv_obj_set_style_text_color(mark_9, lv_color_hex(0xFFFFFF), 0);
        lv_obj_align(mark_9, LV_ALIGN_LEFT_MID, 32, -25);

        // Sub-dial Left (9 o'clock) - Step Goal (Shifted left to clear the time window)
        lv_obj_t *steps_group = lv_obj_create(watchface_container);
        lv_obj_set_size(steps_group, 90, 90);
        lv_obj_set_style_bg_opa(steps_group, LV_OPA_TRANSP, 0);
        lv_obj_set_style_border_width(steps_group, 0, 0);
        lv_obj_set_style_pad_all(steps_group, 0, 0);
        lv_obj_align(steps_group, LV_ALIGN_LEFT_MID, 38, -25);
        lv_obj_clear_flag(steps_group, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_remove_flag(steps_group, LV_OBJ_FLAG_CLICKABLE);

        steps_arc = lv_arc_create(steps_group);
        lv_obj_set_size(steps_arc, 80, 80);
        lv_obj_center(steps_arc);
        lv_arc_set_rotation(steps_arc, 135);
        lv_arc_set_bg_angles(steps_arc, 0, 270);
        lv_arc_set_value(steps_arc, 0);
        lv_obj_remove_style(steps_arc, NULL, LV_PART_KNOB);
        lv_obj_clear_flag(steps_arc, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_set_style_arc_width(steps_arc, 6, LV_PART_MAIN);
        lv_obj_set_style_arc_width(steps_arc, 6, LV_PART_INDICATOR);
        lv_obj_set_style_arc_color(steps_arc, lv_color_hex(0x1F2937), LV_PART_MAIN);
        lv_obj_set_style_arc_color(steps_arc, ui_theme_success(), LV_PART_INDICATOR);

        lv_obj_t *steps_icon = lv_label_create(steps_group);
        lv_label_set_text(steps_icon, "Steps");
        lv_obj_set_style_text_font(steps_icon, &lv_font_montserrat_14, 0);
        lv_obj_set_style_text_color(steps_icon, ui_theme_text_secondary(), 0);
        lv_obj_align(steps_icon, LV_ALIGN_CENTER, 0, -10);

        steps_lbl = lv_label_create(steps_group);
        lv_label_set_text(steps_lbl, "---");
        lv_obj_set_style_text_font(steps_lbl, &lv_font_montserrat_14, 0);
        lv_obj_set_style_text_color(steps_lbl, ui_theme_text_primary(), 0);
        lv_obj_align(steps_lbl, LV_ALIGN_CENTER, 0, 8);

        // Sub-dial Right (3 o'clock) - Battery Goal (Shifted right to clear the time window)
        lv_obj_t *battery_group = lv_obj_create(watchface_container);
        lv_obj_set_size(battery_group, 90, 90);
        lv_obj_set_style_bg_opa(battery_group, LV_OPA_TRANSP, 0);
        lv_obj_set_style_border_width(battery_group, 0, 0);
        lv_obj_set_style_pad_all(battery_group, 0, 0);
        lv_obj_align(battery_group, LV_ALIGN_RIGHT_MID, -38, -25);
        lv_obj_clear_flag(battery_group, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_remove_flag(battery_group, LV_OBJ_FLAG_CLICKABLE);

        battery_arc = lv_arc_create(battery_group);
        lv_obj_set_size(battery_arc, 80, 80);
        lv_obj_center(battery_arc);
        lv_arc_set_rotation(battery_arc, 135);
        lv_arc_set_bg_angles(battery_arc, 0, 270);
        lv_arc_set_value(battery_arc, 0);
        lv_obj_remove_style(battery_arc, NULL, LV_PART_KNOB);
        lv_obj_clear_flag(battery_arc, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_set_style_arc_width(battery_arc, 6, LV_PART_MAIN);
        lv_obj_set_style_arc_width(battery_arc, 6, LV_PART_INDICATOR);
        lv_obj_set_style_arc_color(battery_arc, lv_color_hex(0x1F2937), LV_PART_MAIN);
        lv_obj_set_style_arc_color(battery_arc, ui_theme_accent(), LV_PART_INDICATOR);

        lv_obj_t *bat_icon = lv_label_create(battery_group);
        lv_label_set_text(bat_icon, "Battery");
        lv_obj_set_style_text_font(bat_icon, &lv_font_montserrat_14, 0);
        lv_obj_set_style_text_color(bat_icon, ui_theme_text_secondary(), 0);
        lv_obj_align(bat_icon, LV_ALIGN_CENTER, 0, -10);

        battery_lbl = lv_label_create(battery_group);
        lv_label_set_text(battery_lbl, "---");
        lv_obj_set_style_text_font(battery_lbl, &lv_font_montserrat_14, 0);
        lv_obj_set_style_text_color(battery_lbl, ui_theme_text_primary(), 0);
        lv_obj_align(battery_lbl, LV_ALIGN_CENTER, 0, 8);

        // Sub-dial Bottom (6 o'clock) - Weather Complication Sub-dial (Shifted down to clear middle window)
        lv_obj_t *weather_group = lv_obj_create(watchface_container);
        lv_obj_set_size(weather_group, 90, 90);
        lv_obj_set_style_bg_opa(weather_group, LV_OPA_TRANSP, 0);
        lv_obj_set_style_border_width(weather_group, 0, 0);
        lv_obj_set_style_pad_all(weather_group, 0, 0);
        lv_obj_align(weather_group, LV_ALIGN_CENTER, 0, 85);
        lv_obj_clear_flag(weather_group, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_remove_flag(weather_group, LV_OBJ_FLAG_CLICKABLE);

        weather_arc = lv_arc_create(weather_group);
        lv_obj_set_size(weather_arc, 80, 80);
        lv_obj_center(weather_arc);
        lv_arc_set_rotation(weather_arc, 135);
        lv_arc_set_bg_angles(weather_arc, 0, 270);
        lv_arc_set_value(weather_arc, 100);
        lv_obj_remove_style(weather_arc, NULL, LV_PART_KNOB);
        lv_obj_clear_flag(weather_arc, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_set_style_arc_width(weather_arc, 2, LV_PART_MAIN);
        lv_obj_set_style_arc_width(weather_arc, 2, LV_PART_INDICATOR);
        lv_obj_set_style_arc_color(weather_arc, lv_color_hex(0x1F2937), LV_PART_MAIN);
        lv_obj_set_style_arc_color(weather_arc, lv_color_hex(0x2C2C2E), LV_PART_INDICATOR);

        weather_icon_img = lv_image_create(weather_group);
        lv_image_set_src(weather_icon_img, &ui_img_weather_sun_cloud_png);
        lv_obj_align(weather_icon_img, LV_ALIGN_CENTER, 0, -15);

        weather_temp_lbl = lv_label_create(weather_group);
        lv_label_set_text(weather_temp_lbl, "--.-°C");
        lv_obj_set_style_text_font(weather_temp_lbl, &lv_font_montserrat_14, 0);
        lv_obj_set_style_text_color(weather_temp_lbl, ui_theme_text_primary(), 0);
        lv_obj_align(weather_temp_lbl, LV_ALIGN_CENTER, 0, 15);

        // Center Digital Display Window (Time & Date) inside a Gold/Amber Circle
        lv_obj_t *time_window = lv_obj_create(watchface_container);
        ui_theme_apply_panel(time_window);
        lv_obj_set_size(time_window, 110, 110);
        lv_obj_align(time_window, LV_ALIGN_CENTER, 0, -25);
        lv_obj_set_style_radius(time_window, LV_RADIUS_CIRCLE, 0); // Convert to perfect circle
        lv_obj_set_style_border_color(time_window, lv_color_hex(0xD4AF37), 0); // Gold border
        lv_obj_set_style_border_width(time_window, 2, 0);
        lv_obj_clear_flag(time_window, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_remove_flag(time_window, LV_OBJ_FLAG_CLICKABLE);

        time_hour_lbl = lv_label_create(time_window);
        lv_label_set_text(time_hour_lbl, "--:--");
        lv_obj_set_style_text_font(time_hour_lbl, &ui_font_Title, 0); // Use a compact pre-declared font
        lv_obj_set_style_text_color(time_hour_lbl, ui_theme_text_primary(), 0);
        lv_obj_align(time_hour_lbl, LV_ALIGN_CENTER, 0, -12);

        date_lbl = lv_label_create(time_window);
        lv_label_set_text(date_lbl, "--- --/--");
        lv_obj_set_style_text_font(date_lbl, &lv_font_montserrat_14, 0); // Montserrat 14 is fully compiled and active
        lv_obj_set_style_text_color(date_lbl, lv_color_hex(0xD4AF37), 0); // Gold date text
        lv_obj_align(date_lbl, LV_ALIGN_CENTER, 0, 16);
    }

    lv_obj_t *connectivity = lv_obj_create(watchface_container);
    lv_obj_set_size(connectivity, 76, 26);
    lv_obj_align(connectivity, LV_ALIGN_TOP_MID, 0, 38);
    lv_obj_set_style_bg_opa(connectivity, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(connectivity, 0, 0);
    lv_obj_set_style_pad_all(connectivity, 0, 0);
    lv_obj_clear_flag(connectivity, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_remove_flag(connectivity, LV_OBJ_FLAG_CLICKABLE);

    wifi_icon_lbl = lv_label_create(connectivity);
    lv_obj_set_style_text_font(wifi_icon_lbl, &lv_font_montserrat_14, 0);
    lv_obj_align(wifi_icon_lbl, LV_ALIGN_LEFT_MID, 14, 0);

    ble_icon_lbl = lv_label_create(connectivity);
    lv_obj_set_style_text_font(ble_icon_lbl, &lv_font_montserrat_14, 0);
    lv_obj_align(ble_icon_lbl, LV_ALIGN_RIGHT_MID, -14, 0);

    update_connectivity_labels_locked();

    ui_manager_unlock();

    // Refresh weather immediately for the active layout
    refresh_weather();
}

static esp_err_t watchface_init(void)
{
    if (!ui_manager_lock(1000)) return ESP_ERR_TIMEOUT;
    
    if (ui_squareline_available()) {
        screen = ui_squareline_create_screen(UI_SQUARELINE_SCREEN_WATCHFACE);
        if (screen != NULL) {
            // Hide the default squareline watchface elements to prepare for our premium designs
            if (ui_battery) lv_obj_add_flag(ui_battery, LV_OBJ_FLAG_HIDDEN);
            if (ui_date_group) lv_obj_add_flag(ui_date_group, LV_OBJ_FLAG_HIDDEN);
            if (ui_hour_group) lv_obj_add_flag(ui_hour_group, LV_OBJ_FLAG_HIDDEN);
            if (ui_label_min) lv_obj_add_flag(ui_label_min, LV_OBJ_FLAG_HIDDEN);
            if (ui_stepgroup) lv_obj_add_flag(ui_stepgroup, LV_OBJ_FLAG_HIDDEN);
            if (ui_weather_group_1) lv_obj_add_flag(ui_weather_group_1, LV_OBJ_FLAG_HIDDEN);

            // Register long press event on the screen
            lv_obj_add_event_cb(screen, watchface_long_pressed_cb, LV_EVENT_LONG_PRESSED, NULL);
        }
    } else {
        screen = ui_manager_create_screen();
        lv_obj_set_style_bg_color(screen, lv_color_hex(0x000000), 0);
        lv_obj_set_style_bg_opa(screen, LV_OPA_COVER, 0);

        // Register long press event on the screen
        lv_obj_add_event_cb(screen, watchface_long_pressed_cb, LV_EVENT_LONG_PRESSED, NULL);

        // Launcher button at the bottom
        lv_obj_t *launcher = lv_button_create(screen);
        lv_obj_set_size(launcher, 132, 44);
        lv_obj_align(launcher, LV_ALIGN_BOTTOM_MID, 0, -24);
        lv_obj_set_style_radius(launcher, 22, 0);
        lv_obj_set_style_bg_color(launcher, lv_color_hex(0x2C2C2E), 0);
        lv_obj_add_event_cb(launcher, launcher_clicked, LV_EVENT_CLICKED, NULL);
        lv_obj_t *label = lv_label_create(launcher);
        lv_label_set_text(label, "Launcher");
        lv_obj_center(label);
    }

    ui_manager_unlock();

    // Load persisted style index
    uint32_t val = 0;
    if (storage_manager_get_u32(WATCHFACE_STYLE_KEY, &val) == ESP_OK) {
        current_style = (int)val;
    }

    watchface_container = NULL;
    watchface_draw_style(current_style);

    if (!ui_manager_lock(1000)) {
        return ESP_ERR_TIMEOUT;
    }

    if (screen != NULL) {
        // Explicitly make the base screen clickable
        lv_obj_add_flag(screen, LV_OBJ_FLAG_CLICKABLE);

        // Register long press callback to any clickable children (like SquareLine's swipe transparent layer)
        // to prevent them from intercepting/eating the long press event.
        uint32_t child_cnt = lv_obj_get_child_count(screen);
        for (uint32_t i = 0; i < child_cnt; i++) {
            lv_obj_t *child = lv_obj_get_child(screen, i);
            if (child != NULL && lv_obj_has_flag(child, LV_OBJ_FLAG_CLICKABLE)) {
                lv_obj_add_event_cb(child, watchface_long_pressed_cb, LV_EVENT_LONG_PRESSED, NULL);
            }
        }
    }

    ui_manager_unlock();
    return ESP_OK;
}

static esp_err_t watchface_enter(void *param)
{
    (void)param;
    ESP_LOGI(TAG, "enter screen=%p squareline=%d", (void *)screen, ui_squareline_available());
    platform_datetime_t time;
    if (time_service_get(&time) == ESP_OK) {
        const event_time_t event = {
            .year = time.year, .month = time.month, .day = time.day,
            .hour = time.hour, .minute = time.minute, .second = time.second,
        };
        refresh_time(&event);
    }
    platform_power_status_t power;
    if (battery_service_get(&power) == ESP_OK) {
        const event_battery_t event = {
            .present = power.battery_present, .charging = power.charging,
            .percent = power.battery_percent, .millivolts = power.battery_mv,
        };
        refresh_battery(&event);
    }
    platform_imu_sample_t imu;
    if (sensor_service_read(&imu) == ESP_OK) {
        sensor_service_step_state_t step_state = {0};
        (void)sensor_service_get_step_state(&step_state);
        const event_sensor_t event = {
            .temperature_c = imu.temperature_c,
            .accel_mag = sqrtf(imu.accel_x * imu.accel_x +
                               imu.accel_y * imu.accel_y +
                               imu.accel_z * imu.accel_z),
            .gyro_mag = sqrtf(imu.gyro_x * imu.gyro_x +
                              imu.gyro_y * imu.gyro_y +
                              imu.gyro_z * imu.gyro_z),
            .step_count = step_state.step_count,
            .cadence_spm = step_state.cadence_spm,
            .step_confidence = step_state.step_confidence,
            .walking = step_state.walking,
        };
        refresh_sensor(&event);
    }
    const session_status_t session = session_manager_get_status();
    const event_session_t session_event = {
        .state = session.state,
        .reason = session.reason,
        .brightness = session.brightness,
        .idle_ms = session.idle_ms,
    };
    refresh_session(&session_event);
    refresh_services();
    refresh_connectivity();
    (void)weather_service_set_active(true);
    refresh_weather();
    esp_err_t err = screen_manager_show(screen);
    if (err == ESP_OK) {
        watchface_subscribe_events();
    }
    return err;
}

static esp_err_t watchface_pause(void)
{
    (void)weather_service_set_active(false);
    watchface_unsubscribe_events();
    return ESP_OK;
}

static esp_err_t watchface_exit(void)
{
    (void)weather_service_set_active(false);
    watchface_unsubscribe_events();
    return ESP_OK;
}

const app_t *watchface_app_descriptor(void)
{
    static const app_t app = {
        .id = APP_ID_WATCHFACE, .name = "WatchFace", .init = watchface_init,
        .enter = watchface_enter, .exit = watchface_exit, .pause = watchface_pause,
    };
    return &app;
}
