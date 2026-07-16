#include "watchface_app.h"

#include <math.h>
#include <stdlib.h>

#include "battery_service.h"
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
#include "esp_log.h"

LV_FONT_DECLARE(ui_font_Title);
LV_FONT_DECLARE(lv_font_montserrat_14);

#define WATCHFACE_STYLE_KEY "wf_style"

static const char *TAG = "watchface";

static lv_obj_t *screen;
static lv_obj_t *time_label;
static lv_obj_t *date_label;
static lv_obj_t *battery_label;
static lv_obj_t *service_label;
static lv_obj_t *sensor_label;
static lv_obj_t *session_label;
static lv_obj_t *battery_panel;
static lv_obj_t *motion_panel;
static lv_obj_t *health_panel;

// Style variables
static int current_style = 0;
static lv_obj_t *watchface_container = NULL;
static lv_obj_t *sport_step_bar = NULL;
static lv_obj_t *sport_step_lbl = NULL;
static lv_obj_t *minimal_battery_arc = NULL;

static bool events_subscribed;

static void event_handler(void *arg, esp_event_base_t base, int32_t id, void *data);
static void watchface_draw_style(int style);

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
    events_subscribed = false;
}

static void refresh_time(const event_time_t *time)
{
    if (ui_squareline_available()) {
        if (!ui_manager_lock(100)) return;
        ui_squareline_watchface_set_time(time->hour, time->minute, time->day, time->month,
                                         (unsigned)time->year);
        ui_manager_unlock();
        return;
    }
    if (time_label == NULL || date_label == NULL) return;
    if (!ui_manager_lock(100)) return;
    lv_label_set_text_fmt(time_label, "%02u:%02u", time->hour, time->minute);
    lv_label_set_text_fmt(date_label, "%02u/%02u/%04u", time->day, time->month,
                          (unsigned)time->year);
    ui_manager_unlock();
}

static void refresh_battery(const event_battery_t *battery)
{
    if (ui_squareline_available()) {
        if (!ui_manager_lock(100)) return;
        ui_squareline_watchface_set_battery(battery->percent, battery->charging);
        ui_manager_unlock();
        return;
    }

    if (minimal_battery_arc != NULL) {
        if (!ui_manager_lock(100)) return;
        lv_arc_set_value(minimal_battery_arc, battery->percent);
        ui_manager_unlock();
    }

    if (battery_label == NULL) return;
    if (!ui_manager_lock(100)) return;
    lv_label_set_text_fmt(battery_label, battery->charging ? "%d%% charging" : "%d%%",
                          battery->percent);
    lv_obj_set_style_text_color(battery_label,
                                battery->charging ? ui_theme_success() : ui_theme_accent(), 0);
    ui_manager_unlock();
}

static void refresh_sensor(const event_sensor_t *sensor)
{
    if (ui_squareline_available()) {
        if (!ui_manager_lock(100)) return;
        ui_squareline_watchface_set_temperature(sensor->temperature_c);
        ui_squareline_watchface_set_steps(sensor->step_count);
        ui_squareline_watchface_set_acceleration(sensor->accel_mag);
        ui_manager_unlock();
        return;
    }

    if (sport_step_lbl != NULL) {
        char step_buf[32];
        snprintf(step_buf, sizeof(step_buf), "%lu steps", (unsigned long)sensor->step_count);
        if (!ui_manager_lock(100)) return;
        lv_label_set_text(sport_step_lbl, step_buf);
        ui_manager_unlock();
    }
    if (sport_step_bar != NULL) {
        if (!ui_manager_lock(100)) return;
        lv_bar_set_value(sport_step_bar, (int)sensor->step_count, LV_ANIM_ON);
        ui_manager_unlock();
    }

    if (sensor_label == NULL) return;
    char sensor_buf[128];
    const long temp_tenths = lroundf(sensor->temperature_c * 10.0f);
    const long accel_hundredths = lroundf(sensor->accel_mag * 100.0f);
    snprintf(sensor_buf, sizeof(sensor_buf), "Temp %ld.%01ldC\nAcc %ld.%02ldg  Step %lu",
             temp_tenths / 10, labs(temp_tenths % 10),
             accel_hundredths / 100, labs(accel_hundredths % 100),
             (unsigned long)sensor->step_count);

    if (!ui_manager_lock(100)) return;
    lv_label_set_text(sensor_label, sensor_buf);
    ui_manager_unlock();
}

static void refresh_services(void)
{
    if (service_label == NULL) return;
    const size_t degraded = service_manager_degraded_count();
    const size_t failed = service_manager_failed_count();
    if (!ui_manager_lock(100)) return;
    lv_label_set_text_fmt(service_label, "D:%u  F:%u",
                          (unsigned)degraded, (unsigned)failed);
    lv_obj_set_style_text_color(service_label,
                                failed > 0 ? ui_theme_danger() :
                                degraded > 0 ? ui_theme_warning() :
                                ui_theme_success(), 0);
    ui_manager_unlock();
}

static void refresh_session(const event_session_t *session)
{
    if (session_label == NULL) return;
    static const char *state_names[] = {"ACTIVE", "IDLE", "DIM", "SLEEP"};
    static const char *reason_names[] = {"BOOT", "INPUT", "TIMEOUT", "PWR", "BTN"};
    const char *state = session->state < 4 ? state_names[session->state] : "?";
    const char *reason = session->reason < 5 ? reason_names[session->reason] : "?";
    if (!ui_manager_lock(100)) return;
    lv_label_set_text_fmt(session_label, "%s  %s  %u%%", state, reason, session->brightness);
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
}

static void launcher_clicked(lv_event_t *event)
{
    (void)event;
    ui_sound_try_play_tap();
    ui_events_open_app(APP_ID_LAUNCHER);
}

static void watchface_long_pressed_cb(lv_event_t *e)
{
    ui_sound_try_play_tap();
    current_style = (current_style + 1) % 3;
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
}

static void watchface_draw_style(int style)
{
    if (!ui_manager_lock(100)) return;

    if (watchface_container == NULL) {
        watchface_container = lv_obj_create(screen);
        lv_obj_set_size(watchface_container, 412, 502);
        lv_obj_set_style_bg_opa(watchface_container, LV_OPA_TRANSP, 0);
        lv_obj_set_style_border_width(watchface_container, 0, 0);
        lv_obj_set_style_pad_all(watchface_container, 0, 0);
        lv_obj_align(watchface_container, LV_ALIGN_CENTER, 0, 0);
        lv_obj_clear_flag(watchface_container, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_remove_flag(watchface_container, LV_OBJ_FLAG_CLICKABLE);
    } else {
        lv_obj_clean(watchface_container);
    }

    // Reset pointers
    time_label = NULL;
    date_label = NULL;
    battery_label = NULL;
    sensor_label = NULL;
    service_label = NULL;
    session_label = NULL;
    sport_step_bar = NULL;
    sport_step_lbl = NULL;
    minimal_battery_arc = NULL;

    if (style == 0) {
        // STYLE 0: Default full layout
        lv_obj_t *brand = lv_label_create(watchface_container);
        lv_label_set_text(brand, "SmartWatch OS");
        lv_obj_set_style_text_color(brand, ui_theme_text_primary(), 0);
        lv_obj_align(brand, LV_ALIGN_TOP_MID, 0, 20);

        battery_panel = lv_obj_create(watchface_container);
        ui_theme_apply_panel(battery_panel);
        lv_obj_set_size(battery_panel, 162, 54);
        lv_obj_align(battery_panel, LV_ALIGN_TOP_LEFT, 20, 48);
        lv_obj_clear_flag(battery_panel, LV_OBJ_FLAG_SCROLLABLE);

        lv_obj_t *battery_title = lv_label_create(battery_panel);
        lv_label_set_text(battery_title, "Battery");
        lv_obj_set_style_text_color(battery_title, ui_theme_text_secondary(), 0);
        lv_obj_align(battery_title, LV_ALIGN_TOP_LEFT, 0, 0);

        battery_label = lv_label_create(battery_panel);
        lv_label_set_text(battery_label, "--%");
        lv_obj_set_style_text_color(battery_label, ui_theme_accent(), 0);
        lv_obj_align(battery_label, LV_ALIGN_BOTTOM_LEFT, 0, 0);

        lv_obj_t *session_panel = lv_obj_create(watchface_container);
        ui_theme_apply_panel(session_panel);
        lv_obj_set_size(session_panel, 162, 54);
        lv_obj_align(session_panel, LV_ALIGN_TOP_RIGHT, -20, 48);
        lv_obj_clear_flag(session_panel, LV_OBJ_FLAG_SCROLLABLE);

        lv_obj_t *session_title = lv_label_create(session_panel);
        lv_label_set_text(session_title, "Session");
        lv_obj_set_style_text_color(session_title, ui_theme_text_secondary(), 0);
        lv_obj_align(session_title, LV_ALIGN_TOP_LEFT, 0, 0);

        session_label = lv_label_create(session_panel);
        lv_label_set_text(session_label, "ACTIVE");
        lv_obj_set_style_text_color(session_label, ui_theme_text_primary(), 0);
        lv_obj_align(session_label, LV_ALIGN_BOTTOM_LEFT, 0, 0);

        time_label = lv_label_create(watchface_container);
        lv_label_set_text(time_label, "--:--");
#if LV_FONT_MONTSERRAT_32
        lv_obj_set_style_text_font(time_label, &lv_font_montserrat_32, 0);
#else
        lv_obj_set_style_text_font(time_label, &ui_font_Title, 0);
#endif
        lv_obj_set_style_text_color(time_label, ui_theme_text_primary(), 0);
        lv_obj_align(time_label, LV_ALIGN_CENTER, 0, -26);

        date_label = lv_label_create(watchface_container);
        lv_label_set_text(date_label, "--/--/----");
        lv_obj_set_style_text_color(date_label, ui_theme_text_secondary(), 0);
        lv_obj_align(date_label, LV_ALIGN_CENTER, 0, 18);

        motion_panel = lv_obj_create(watchface_container);
        ui_theme_apply_panel(motion_panel);
        lv_obj_set_size(motion_panel, 162, 84);
        lv_obj_align(motion_panel, LV_ALIGN_BOTTOM_LEFT, 20, -92);
        lv_obj_clear_flag(motion_panel, LV_OBJ_FLAG_SCROLLABLE);

        lv_obj_t *motion_title = lv_label_create(motion_panel);
        lv_label_set_text(motion_title, "Motion");
        lv_obj_set_style_text_color(motion_title, ui_theme_text_secondary(), 0);
        lv_obj_align(motion_title, LV_ALIGN_TOP_LEFT, 0, 0);

        sensor_label = lv_label_create(motion_panel);
        lv_obj_set_width(sensor_label, 132);
        lv_label_set_long_mode(sensor_label, LV_LABEL_LONG_MODE_WRAP);
        lv_label_set_text(sensor_label, "Temp --.-C");
        lv_obj_set_style_text_color(sensor_label, ui_theme_text_primary(), 0);
        lv_obj_align(sensor_label, LV_ALIGN_BOTTOM_LEFT, 0, 0);

        health_panel = lv_obj_create(watchface_container);
        ui_theme_apply_panel(health_panel);
        lv_obj_set_size(health_panel, 162, 84);
        lv_obj_align(health_panel, LV_ALIGN_BOTTOM_RIGHT, -20, -92);
        lv_obj_clear_flag(health_panel, LV_OBJ_FLAG_SCROLLABLE);

        lv_obj_t *health_title = lv_label_create(health_panel);
        lv_label_set_text(health_title, "Platform");
        lv_obj_set_style_text_color(health_title, ui_theme_text_secondary(), 0);
        lv_obj_align(health_title, LV_ALIGN_TOP_LEFT, 0, 0);

        service_label = lv_label_create(health_panel);
        lv_obj_set_width(service_label, 132);
        lv_label_set_long_mode(service_label, LV_LABEL_LONG_MODE_WRAP);
        lv_label_set_text(service_label, "D:0 F:0");
        lv_obj_set_style_text_color(service_label, ui_theme_success(), 0);
        lv_obj_align(service_label, LV_ALIGN_BOTTOM_LEFT, 0, 0);
    }
    else if (style == 1) {
        // STYLE 1: Minimalist Design
        time_label = lv_label_create(watchface_container);
        lv_label_set_text(time_label, "--:--");
#if LV_FONT_MONTSERRAT_32
        lv_obj_set_style_text_font(time_label, &lv_font_montserrat_32, 0);
#else
        lv_obj_set_style_text_font(time_label, &ui_font_Title, 0);
#endif
        lv_obj_set_style_text_color(time_label, lv_color_hex(0xFFFFFF), 0);
        lv_obj_align(time_label, LV_ALIGN_CENTER, 0, -40);

        date_label = lv_label_create(watchface_container);
        lv_label_set_text(date_label, "--/--/----");
        lv_obj_set_style_text_font(date_label, &lv_font_montserrat_14, 0);
        lv_obj_set_style_text_color(date_label, lv_color_hex(0x8E8E93), 0);
        lv_obj_align(date_label, LV_ALIGN_CENTER, 0, 8);

        // Circular battery indicator arc
        minimal_battery_arc = lv_arc_create(watchface_container);
        lv_obj_set_size(minimal_battery_arc, 180, 180);
        lv_obj_align(minimal_battery_arc, LV_ALIGN_CENTER, 0, -16);
        lv_arc_set_bg_angles(minimal_battery_arc, 120, 60);
        lv_arc_set_value(minimal_battery_arc, 0);
        lv_obj_remove_style(minimal_battery_arc, NULL, LV_PART_KNOB);
        lv_obj_clear_flag(minimal_battery_arc, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_set_style_arc_color(minimal_battery_arc, lv_color_hex(0x2C2C2E), LV_PART_MAIN);
        lv_obj_set_style_arc_color(minimal_battery_arc, lv_color_hex(0xFF9500), LV_PART_INDICATOR);

        battery_label = lv_label_create(watchface_container);
        lv_label_set_text(battery_label, "--%");
        lv_obj_set_style_text_color(battery_label, lv_color_hex(0xFF9500), 0);
        lv_obj_set_style_text_font(battery_label, &lv_font_montserrat_14, 0);
        lv_obj_align(battery_label, LV_ALIGN_CENTER, 0, 50);
    }
    else if (style == 2) {
        // STYLE 2: Sport Activity layout
        time_label = lv_label_create(watchface_container);
        lv_label_set_text(time_label, "--:--");
#if LV_FONT_MONTSERRAT_32
        lv_obj_set_style_text_font(time_label, &lv_font_montserrat_32, 0);
#else
        lv_obj_set_style_text_font(time_label, &ui_font_Title, 0);
#endif
        lv_obj_set_style_text_color(time_label, lv_color_hex(0xFFFFFF), 0);
        lv_obj_align(time_label, LV_ALIGN_TOP_MID, 0, 54);

        date_label = lv_label_create(watchface_container);
        lv_label_set_text(date_label, "--/--/----");
        lv_obj_set_style_text_color(date_label, lv_color_hex(0x8E8E93), 0);
        lv_obj_align(date_label, LV_ALIGN_TOP_MID, 0, 94);

        // Center card for Steps
        lv_obj_t *sport_card = lv_obj_create(watchface_container);
        lv_obj_set_size(sport_card, 320, 160);
        lv_obj_align(sport_card, LV_ALIGN_CENTER, 0, 48);
        lv_obj_set_style_bg_color(sport_card, lv_color_hex(0x1C1C1E), 0);
        lv_obj_set_style_bg_opa(sport_card, LV_OPA_COVER, 0);
        lv_obj_set_style_border_color(sport_card, lv_color_hex(0x2C2C2E), 0);
        lv_obj_set_style_border_width(sport_card, 1, 0);
        lv_obj_set_style_radius(sport_card, 18, 0);
        lv_obj_set_style_pad_all(sport_card, 12, 0);
        lv_obj_clear_flag(sport_card, LV_OBJ_FLAG_SCROLLABLE);

        lv_obj_t *sport_sym = lv_label_create(sport_card);
        lv_label_set_text(sport_sym, "Steps");
        lv_obj_set_style_text_color(sport_sym, lv_color_hex(0x30D158), 0);
        lv_obj_align(sport_sym, LV_ALIGN_TOP_LEFT, 12, 10);

        sport_step_lbl = lv_label_create(sport_card);
        lv_label_set_text(sport_step_lbl, "0 steps");
        lv_obj_set_style_text_font(sport_step_lbl, &ui_font_Title, 0);
        lv_obj_set_style_text_color(sport_step_lbl, lv_color_hex(0xFFFFFF), 0);
        lv_obj_align(sport_step_lbl, LV_ALIGN_TOP_LEFT, 12, 34);

        sport_step_bar = lv_bar_create(sport_card);
        lv_obj_set_size(sport_step_bar, 270, 14);
        lv_obj_align(sport_step_bar, LV_ALIGN_CENTER, 0, 16);
        lv_obj_set_style_bg_color(sport_step_bar, lv_color_hex(0x2C2C2E), LV_PART_MAIN);
        lv_obj_set_style_bg_color(sport_step_bar, lv_color_hex(0x30D158), LV_PART_INDICATOR);
        lv_bar_set_range(sport_step_bar, 0, 10000);
        lv_bar_set_value(sport_step_bar, 0, LV_ANIM_OFF);

        sensor_label = lv_label_create(sport_card);
        lv_label_set_text(sensor_label, "Temp --.-C");
        lv_obj_set_style_text_color(sensor_label, lv_color_hex(0x8E8E93), 0);
        lv_obj_align(sensor_label, LV_ALIGN_BOTTOM_LEFT, 12, -8);

        battery_label = lv_label_create(sport_card);
        lv_label_set_text(battery_label, "--%");
        lv_obj_set_style_text_color(battery_label, lv_color_hex(0xFF9500), 0);
        lv_obj_align(battery_label, LV_ALIGN_BOTTOM_RIGHT, -12, -8);
    }

    ui_manager_unlock();
}

static esp_err_t watchface_init(void)
{
    if (!ui_manager_lock(1000)) return ESP_ERR_TIMEOUT;
    
    if (ui_squareline_available()) {
        screen = ui_squareline_create_screen(UI_SQUARELINE_SCREEN_WATCHFACE);
        if (screen != NULL) {
            (void)ui_squareline_watchface_bind(&time_label, &date_label, &battery_label);
            sensor_label = NULL;
            service_label = NULL;
            session_label = NULL;
            battery_panel = NULL;
            motion_panel = NULL;
            health_panel = NULL;
            watchface_container = NULL;
            sport_step_bar = NULL;
            sport_step_lbl = NULL;
            minimal_battery_arc = NULL;
            lv_obj_add_event_cb(screen, watchface_long_pressed_cb, LV_EVENT_LONG_PRESSED, NULL);
            ui_manager_unlock();
            return ESP_OK;
        }
    }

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

    ui_manager_unlock();

    // Load persisted style index
    uint32_t val = 0;
    if (storage_manager_get_u32(WATCHFACE_STYLE_KEY, &val) == ESP_OK) {
        current_style = (int)val;
    }

    watchface_container = NULL;
    watchface_draw_style(current_style);

    return ESP_OK;
}

static esp_err_t watchface_enter(void *param)
{
    (void)param;
    ESP_LOGI(TAG, "enter screen=%p squareline=%d", (void *)screen, ui_squareline_available());
    watchface_subscribe_events();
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
    return screen_manager_show(screen);
}

static esp_err_t watchface_pause(void)
{
    watchface_unsubscribe_events();
    return ESP_OK;
}

static esp_err_t watchface_exit(void)
{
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
