#include "settings_app.h"

#include <inttypes.h>
#include <stdio.h>

#include "app_manager.h"
#include "battery_service.h"
#include "esp_app_desc.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_system.h"
#include "screen_manager.h"
#include "session_manager.h"
#include "storage_manager.h"
#include "time_service.h"
#include "ui_Settings.h"
#include "ui_sound.h"
#include "ui_manager.h"
#include "ui_theme.h"
#include "ui_squareline.h"
#include "audio_service.h"

#define SETTINGS_SCREEN_WIDTH 410
#define SETTINGS_SCREEN_HEIGHT 502
#define SETTINGS_SIDE_PADDING 14
#define SETTINGS_TOP_PADDING 62
#define SETTINGS_BOTTOM_PADDING 16
#define SETTINGS_CONTAINER_WIDTH (SETTINGS_SCREEN_WIDTH - (SETTINGS_SIDE_PADDING * 2))
#define SETTINGS_CONTAINER_HEIGHT \
    (SETTINGS_SCREEN_HEIGHT - SETTINGS_TOP_PADDING - SETTINGS_BOTTOM_PADDING)
#define SETTINGS_ITEM_HEIGHT 76
#define SETTINGS_ITEM_RADIUS 20
#define SETTINGS_ICON_SIZE 38
#define SETTINGS_PAGE_ANIM_MS 180
#define SETTINGS_DEVICE_NAME "SmartWatch"
#define SETTINGS_HARDWARE_VERSION "ESP32-S3-Touch-AMOLED-2.06"
#define SETTINGS_TEXT_WIDTH 228

#define SETTINGS_KEY_SOUND_VOLUME       "set_snd_vol"
#define SETTINGS_KEY_BOOT_SOUND         "set_boot_snd"
#define SETTINGS_KEY_TOUCH_SOUND        "set_touch_snd"
#define SETTINGS_KEY_SILENT_MODE        "set_silent"
#define SETTINGS_KEY_MIC_GAIN_DB        "set_mic_gain"
#define SETTINGS_KEY_LANGUAGE           "set_lang"
#define SETTINGS_KEY_DEVELOPER_MODE     "set_dev"

#define SETTINGS_DEFAULT_SOUND_VOLUME   75U
#define SETTINGS_DEFAULT_BOOT_SOUND     1U
#define SETTINGS_DEFAULT_TOUCH_SOUND    0U
#define SETTINGS_DEFAULT_SILENT_MODE    0U
#define SETTINGS_DEFAULT_MIC_GAIN_DB    24U
#define SETTINGS_DEFAULT_LANGUAGE       0U
#define SETTINGS_DEFAULT_DEVELOPER_MODE 0U

typedef enum {
    SETTINGS_MAIN = 0,
    SETTINGS_DISPLAY,
    SETTINGS_SOUND,
    SETTINGS_POWER,
    SETTINGS_SYSTEM,
    SETTINGS_ABOUT,
} settings_page_t;

typedef enum {
    SETTINGS_ACTION_NONE = 0,
    SETTINGS_ACTION_DISPLAY_ACTIVE_BRIGHTNESS,
    SETTINGS_ACTION_DISPLAY_DIM_BRIGHTNESS,
    SETTINGS_ACTION_DISPLAY_DIM_TIMEOUT,
    SETTINGS_ACTION_DISPLAY_SLEEP_TIMEOUT,
    SETTINGS_ACTION_SOUND_VOLUME,
    SETTINGS_ACTION_SOUND_BOOT,
    SETTINGS_ACTION_SOUND_TOUCH,
    SETTINGS_ACTION_SOUND_SILENT,
    SETTINGS_ACTION_SOUND_MIC_GAIN,
    SETTINGS_ACTION_POWER_DEEP_SLEEP_TIMEOUT,
    SETTINGS_ACTION_POWER_RESTART,
    SETTINGS_ACTION_POWER_SHUTDOWN,
    SETTINGS_ACTION_SYSTEM_LANGUAGE,
    SETTINGS_ACTION_SYSTEM_DEVELOPER_MODE,
    SETTINGS_ACTION_SYSTEM_FACTORY_RESET,
    SETTINGS_ACTION_SYSTEM_OPEN_WATCHFACE,
} settings_action_t;

typedef struct {
    const char *icon;
    const char *title;
    const char *subtitle;
    void (*callback)(lv_event_t *);
    settings_page_t target_page;
    settings_action_t action;
} settings_item_t;

static const char *TAG = "settings_app";
LV_FONT_DECLARE(ui_font_Title);
LV_FONT_DECLARE(ui_font_Subtitle);

static lv_obj_t *screen;
static lv_obj_t *title_label;
static lv_obj_t *back_button;
static lv_obj_t *back_label;
static lv_obj_t *settings_container;
static settings_page_t current_page = SETTINGS_MAIN;

static char display_brightness_value[24];
static char display_dim_value[24];
static char display_dim_timeout_value[24];
static char display_timeout_value[24];
static char power_battery_value[24];
static char power_sleep_value[24];
static char power_policy_value[40];
static char sound_volume_value[24];
static char sound_boot_value[16];
static char sound_touch_value[16];
static char sound_silent_value[16];
static char sound_mic_gain_value[24];
static char system_time_value[32];
static char system_language_value[24];
static char system_storage_value[32];
static char system_dev_value[16];
static char about_fw_value[64];
static char about_mac_value[24];
static char about_serial_value[24];

static void settings_show_main(void);
static void settings_show_display(void);
static void settings_show_sound(void);
static void settings_show_power(void);
static void settings_show_system(void);
static void settings_show_about(void);

static void settings_page_anim_exec_cb(void *obj, int32_t value)
{
    lv_obj_set_style_opa((lv_obj_t *)obj, (lv_opa_t)value, 0);
}

static void settings_page_title(settings_page_t page)
{
    switch (page) {
    case SETTINGS_DISPLAY: lv_label_set_text(title_label, "Display"); break;
    case SETTINGS_SOUND: lv_label_set_text(title_label, "Sound"); break;
    case SETTINGS_POWER: lv_label_set_text(title_label, "Power"); break;
    case SETTINGS_SYSTEM: lv_label_set_text(title_label, "System"); break;
    case SETTINGS_ABOUT: lv_label_set_text(title_label, "About"); break;
    case SETTINGS_MAIN:
    default:
        lv_label_set_text(title_label, "Settings");
        break;
    }
}

static void settings_update_back_button(void)
{
    if (back_label == NULL) {
        return;
    }
    lv_label_set_text(back_label, current_page == SETTINGS_MAIN ? LV_SYMBOL_LEFT : "Back");
}

static void settings_apply_screen_style(void)
{
    lv_obj_set_style_bg_color(screen, lv_color_hex(0x05070B), 0);
    lv_obj_set_style_bg_opa(screen, LV_OPA_COVER, 0);
    lv_obj_clear_flag(screen, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_set_style_text_color(title_label, lv_color_hex(0xF5F7FA), 0);
    lv_obj_set_style_text_font(title_label, &ui_font_Title, 0);
    lv_obj_set_style_text_align(title_label, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_align(title_label, LV_ALIGN_TOP_MID, 0, 18);
}

static void settings_style_back_button(void)
{
    lv_obj_set_size(back_button, 84, 36);
    lv_obj_align(back_button, LV_ALIGN_TOP_LEFT, SETTINGS_SIDE_PADDING, 10);
    lv_obj_remove_flag(back_button, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_radius(back_button, 18, 0);
    lv_obj_set_style_bg_color(back_button, lv_color_hex(0x151B24), 0);
    lv_obj_set_style_bg_opa(back_button, LV_OPA_90, 0);
    lv_obj_set_style_border_width(back_button, 0, 0);
    lv_obj_set_style_shadow_width(back_button, 0, 0);

    lv_obj_set_style_text_color(back_label, lv_color_hex(0xF5F7FA), 0);
    lv_obj_set_style_text_font(back_label, &ui_font_Title, 0);
    lv_obj_center(back_label);
}

static void settings_style_container(void)
{
    lv_obj_set_size(settings_container, SETTINGS_CONTAINER_WIDTH, SETTINGS_CONTAINER_HEIGHT);
    lv_obj_align(settings_container, LV_ALIGN_TOP_MID, 0, SETTINGS_TOP_PADDING);
    lv_obj_set_style_radius(settings_container, 24, 0);
    lv_obj_set_style_bg_color(settings_container, lv_color_hex(0x090D13), 0);
    lv_obj_set_style_bg_opa(settings_container, LV_OPA_90, 0);
    lv_obj_set_style_border_width(settings_container, 0, 0);
    lv_obj_set_style_pad_left(settings_container, 10, 0);
    lv_obj_set_style_pad_right(settings_container, 10, 0);
    lv_obj_set_style_pad_top(settings_container, 10, 0);
    lv_obj_set_style_pad_bottom(settings_container, 10, 0);
    lv_obj_set_scroll_dir(settings_container, LV_DIR_VER);
    lv_obj_set_scrollbar_mode(settings_container, LV_SCROLLBAR_MODE_OFF);
    lv_obj_add_flag(settings_container, LV_OBJ_FLAG_SCROLL_MOMENTUM);
    lv_obj_add_flag(settings_container, LV_OBJ_FLAG_SCROLL_ELASTIC);
    lv_obj_remove_flag(settings_container, LV_OBJ_FLAG_SCROLL_CHAIN_HOR);
}

static void settings_create_header(void)
{
    title_label = ui_Label7;
    if (title_label == NULL) {
        title_label = lv_label_create(screen);
    }

    back_button = lv_button_create(screen);
    back_label = lv_label_create(back_button);
    settings_container = lv_obj_create(screen);

    settings_apply_screen_style();
    settings_style_back_button();
    settings_style_container();
}

static void settings_clear(void)
{
    if (settings_container == NULL) {
        return;
    }
    // Reuse a single screen and rebuild only the scrollable content area.
    lv_obj_clean(settings_container);
    lv_obj_scroll_to_y(settings_container, 0, LV_ANIM_OFF);
}

static lv_obj_t *settings_create_item(lv_obj_t *parent, const settings_item_t *item)
{
    // Every settings row is produced by one shared factory to keep the layout uniform.
    lv_obj_t *button = lv_button_create(parent);
    lv_obj_set_width(button, lv_pct(100));
    lv_obj_set_height(button, SETTINGS_ITEM_HEIGHT);
    lv_obj_remove_flag(button, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_radius(button, SETTINGS_ITEM_RADIUS, 0);
    lv_obj_set_style_bg_color(button, lv_color_hex(0x151B24), 0);
    lv_obj_set_style_bg_opa(button, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(button, 0, 0);
    lv_obj_set_style_shadow_width(button, 0, 0);
    lv_obj_set_style_pad_left(button, 12, 0);
    lv_obj_set_style_pad_right(button, 14, 0);
    lv_obj_set_style_pad_top(button, 8, 0);
    lv_obj_set_style_pad_bottom(button, 8, 0);

    lv_obj_t *icon_badge = lv_obj_create(button);
    lv_obj_set_size(icon_badge, SETTINGS_ICON_SIZE, SETTINGS_ICON_SIZE);
    lv_obj_align(icon_badge, LV_ALIGN_LEFT_MID, 0, 0);
    lv_obj_set_style_radius(icon_badge, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(icon_badge, lv_color_hex(0x222B37), 0);
    lv_obj_set_style_bg_opa(icon_badge, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(icon_badge, 0, 0);
    lv_obj_clear_flag(icon_badge, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *icon_label = lv_label_create(icon_badge);
    lv_label_set_text(icon_label, item->icon != NULL ? item->icon : "?");
    lv_obj_set_style_text_color(icon_label, lv_color_hex(0xF5F7FA), 0);
    lv_obj_set_style_text_font(icon_label, &ui_font_Title, 0);
    lv_obj_center(icon_label);

    lv_obj_t *title = lv_label_create(button);
    lv_label_set_text(title, item->title);
    lv_obj_set_width(title, SETTINGS_TEXT_WIDTH);
    lv_label_set_long_mode(title, LV_LABEL_LONG_DOT);
    lv_obj_align(title, LV_ALIGN_LEFT_MID, 52, item->subtitle != NULL ? -13 : 0);
    lv_obj_set_style_text_color(title, lv_color_hex(0xF5F7FA), 0);
    lv_obj_set_style_text_font(title, &ui_font_Title, 0);
    lv_obj_set_style_text_letter_space(title, 0, 0);

    if (item->subtitle != NULL && item->subtitle[0] != '\0') {
        lv_obj_t *subtitle = lv_label_create(button);
        lv_label_set_text(subtitle, item->subtitle);
        lv_obj_set_width(subtitle, SETTINGS_TEXT_WIDTH);
        lv_label_set_long_mode(subtitle, LV_LABEL_LONG_DOT);
        lv_obj_align(subtitle, LV_ALIGN_LEFT_MID, 52, 14);
        lv_obj_set_style_text_color(subtitle, lv_color_hex(0x90A0B8), 0);
        lv_obj_set_style_text_font(subtitle, &ui_font_Subtitle, 0);
        lv_obj_set_style_text_letter_space(subtitle, 0, 0);
    }

    lv_obj_t *arrow = lv_label_create(button);
    lv_label_set_text(arrow, ">");
    lv_obj_align(arrow, LV_ALIGN_RIGHT_MID, 0, 0);
    lv_obj_set_style_text_color(arrow, lv_color_hex(0x90A0B8), 0);
    lv_obj_set_style_text_font(arrow, &ui_font_Title, 0);

    if (item->callback != NULL) {
        lv_obj_add_event_cb(button, item->callback, LV_EVENT_CLICKED, (void *)item);
    }

    return button;
}

static void settings_animate_container(void)
{
    lv_obj_set_style_opa(settings_container, LV_OPA_TRANSP, 0);
    lv_anim_delete(settings_container, settings_page_anim_exec_cb);

    lv_anim_t anim;
    lv_anim_init(&anim);
    lv_anim_set_var(&anim, settings_container);
    lv_anim_set_exec_cb(&anim, settings_page_anim_exec_cb);
    lv_anim_set_values(&anim, LV_OPA_TRANSP, LV_OPA_COVER);
    lv_anim_set_time(&anim, SETTINGS_PAGE_ANIM_MS);
    lv_anim_start(&anim);
}

static void settings_begin_page(settings_page_t page)
{
    current_page = page;
    settings_page_title(page);
    settings_update_back_button();
    settings_clear();

    lv_obj_set_flex_flow(settings_container, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(settings_container, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER,
                          LV_FLEX_ALIGN_START);
    lv_obj_set_style_pad_row(settings_container, 10, 0);
}

static void settings_show_items(settings_page_t page, const settings_item_t *items, size_t count)
{
    settings_begin_page(page);
    for (size_t i = 0; i < count; ++i) {
        (void)settings_create_item(settings_container, &items[i]);
    }
    settings_animate_container();
}

static void settings_open_page(lv_event_t *event)
{
    const settings_item_t *item = (const settings_item_t *)lv_event_get_user_data(event);
    if (item == NULL) {
        return;
    }

    ui_sound_try_play_tap();
    switch (item->target_page) {
    case SETTINGS_DISPLAY: settings_show_display(); break;
    case SETTINGS_SOUND: settings_show_sound(); break;
    case SETTINGS_POWER: settings_show_power(); break;
    case SETTINGS_SYSTEM: settings_show_system(); break;
    case SETTINGS_ABOUT: settings_show_about(); break;
    case SETTINGS_MAIN:
    default:
        settings_show_main();
        break;
    }
}

static uint32_t settings_get_pref_u32(const char *key, uint32_t default_value)
{
    uint32_t value = 0;
    if (storage_manager_get_u32(key, &value) == ESP_OK) {
        return value;
    }
    return default_value;
}

static void settings_set_pref_u32(const char *key, uint32_t value)
{
    esp_err_t err = storage_manager_set_u32(key, value);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "Persist %s failed: %s", key, esp_err_to_name(err));
    }
}

static uint32_t settings_cycle_u32(uint32_t current, const uint32_t *options, size_t count)
{
    if (options == NULL || count == 0) {
        return current;
    }

    for (size_t i = 0; i < count; ++i) {
        if (options[i] == current) {
            return options[(i + 1U) % count];
        }
    }
    return options[0];
}

static const char *settings_language_name(uint32_t language)
{
    switch (language) {
    case 1: return "Vietnamese";
    case 0:
    default:
        return "English";
    }
}

static void settings_normalize_session_config(session_config_t *config)
{
    if (config == NULL) {
        return;
    }

    if (config->dim_timeout_ms <= config->idle_timeout_ms) {
        config->dim_timeout_ms = config->idle_timeout_ms + 5000U;
    }
    if (config->sleep_timeout_ms <= config->dim_timeout_ms) {
        config->sleep_timeout_ms = config->dim_timeout_ms + 10000U;
    }
    if (config->deep_sleep_timeout_ms <= config->sleep_timeout_ms) {
        config->deep_sleep_timeout_ms = config->sleep_timeout_ms + 60000U;
    }
}

static esp_err_t settings_apply_session_config(session_config_t *config)
{
    settings_normalize_session_config(config);
    return session_manager_set_config(config);
}

static void settings_show_current_page(void)
{
    switch (current_page) {
    case SETTINGS_DISPLAY: settings_show_display(); break;
    case SETTINGS_SOUND: settings_show_sound(); break;
    case SETTINGS_POWER: settings_show_power(); break;
    case SETTINGS_SYSTEM: settings_show_system(); break;
    case SETTINGS_ABOUT: settings_show_about(); break;
    case SETTINGS_MAIN:
    default:
        settings_show_main();
        break;
    }
}

static void settings_restore_defaults(void)
{
    session_config_t config = session_manager_get_config();
    config.idle_timeout_ms = 15000U;
    config.dim_timeout_ms = 30000U;
    config.sleep_timeout_ms = 45000U;
    config.deep_sleep_timeout_ms = 180000U;
    config.active_brightness = 100U;
    config.dim_brightness = 15U;
    (void)settings_apply_session_config(&config);

    settings_set_pref_u32(SETTINGS_KEY_SOUND_VOLUME, SETTINGS_DEFAULT_SOUND_VOLUME);
    settings_set_pref_u32(SETTINGS_KEY_BOOT_SOUND, SETTINGS_DEFAULT_BOOT_SOUND);
    settings_set_pref_u32(SETTINGS_KEY_TOUCH_SOUND, SETTINGS_DEFAULT_TOUCH_SOUND);
    settings_set_pref_u32(SETTINGS_KEY_SILENT_MODE, SETTINGS_DEFAULT_SILENT_MODE);
    settings_set_pref_u32(SETTINGS_KEY_MIC_GAIN_DB, SETTINGS_DEFAULT_MIC_GAIN_DB);
    settings_set_pref_u32(SETTINGS_KEY_LANGUAGE, SETTINGS_DEFAULT_LANGUAGE);
    settings_set_pref_u32(SETTINGS_KEY_DEVELOPER_MODE, SETTINGS_DEFAULT_DEVELOPER_MODE);
}

static void settings_handle_action(settings_action_t action)
{
    session_config_t session_config = session_manager_get_config();

    switch (action) {
    case SETTINGS_ACTION_DISPLAY_ACTIVE_BRIGHTNESS: {
        static const uint32_t options[] = {40U, 55U, 70U, 85U, 100U};
        session_config.active_brightness = (uint8_t)settings_cycle_u32(
            session_config.active_brightness, options, sizeof(options) / sizeof(options[0]));
        (void)settings_apply_session_config(&session_config);
        break;
    }
    case SETTINGS_ACTION_DISPLAY_DIM_BRIGHTNESS: {
        static const uint32_t options[] = {5U, 10U, 15U, 20U, 30U};
        session_config.dim_brightness = (uint8_t)settings_cycle_u32(
            session_config.dim_brightness, options, sizeof(options) / sizeof(options[0]));
        (void)settings_apply_session_config(&session_config);
        break;
    }
    case SETTINGS_ACTION_DISPLAY_DIM_TIMEOUT: {
        static const uint32_t options[] = {20000U, 30000U, 45000U, 60000U};
        session_config.dim_timeout_ms = settings_cycle_u32(
            session_config.dim_timeout_ms, options, sizeof(options) / sizeof(options[0]));
        (void)settings_apply_session_config(&session_config);
        break;
    }
    case SETTINGS_ACTION_DISPLAY_SLEEP_TIMEOUT: {
        static const uint32_t options[] = {30000U, 45000U, 60000U, 90000U};
        session_config.sleep_timeout_ms = settings_cycle_u32(
            session_config.sleep_timeout_ms, options, sizeof(options) / sizeof(options[0]));
        (void)settings_apply_session_config(&session_config);
        break;
    }
    case SETTINGS_ACTION_SOUND_VOLUME: {
        static const uint32_t options[] = {0U, 25U, 50U, 75U, 100U};
        uint32_t next = settings_cycle_u32(settings_get_pref_u32(SETTINGS_KEY_SOUND_VOLUME,
                                                                 SETTINGS_DEFAULT_SOUND_VOLUME),
                                           options, sizeof(options) / sizeof(options[0]));
        settings_set_pref_u32(SETTINGS_KEY_SOUND_VOLUME, next);
        (void)audio_service_set_volume((float)next);
        break;
    }
    case SETTINGS_ACTION_SOUND_BOOT:
        settings_set_pref_u32(SETTINGS_KEY_BOOT_SOUND,
                              !settings_get_pref_u32(SETTINGS_KEY_BOOT_SOUND,
                                                     SETTINGS_DEFAULT_BOOT_SOUND));
        break;
    case SETTINGS_ACTION_SOUND_TOUCH:
        settings_set_pref_u32(SETTINGS_KEY_TOUCH_SOUND,
                              !settings_get_pref_u32(SETTINGS_KEY_TOUCH_SOUND,
                                                     SETTINGS_DEFAULT_TOUCH_SOUND));
        break;
    case SETTINGS_ACTION_SOUND_SILENT: {
        const uint32_t enabled = !settings_get_pref_u32(SETTINGS_KEY_SILENT_MODE,
                                                        SETTINGS_DEFAULT_SILENT_MODE);
        settings_set_pref_u32(SETTINGS_KEY_SILENT_MODE, enabled);
        (void)audio_service_set_volume(enabled ? 0.0f :
                                       (float)settings_get_pref_u32(SETTINGS_KEY_SOUND_VOLUME,
                                                                    SETTINGS_DEFAULT_SOUND_VOLUME));
        break;
    }
    case SETTINGS_ACTION_SOUND_MIC_GAIN: {
        static const uint32_t options[] = {0U, 12U, 24U, 36U};
        uint32_t next = settings_cycle_u32(settings_get_pref_u32(SETTINGS_KEY_MIC_GAIN_DB,
                                                                 SETTINGS_DEFAULT_MIC_GAIN_DB),
                                           options, sizeof(options) / sizeof(options[0]));
        settings_set_pref_u32(SETTINGS_KEY_MIC_GAIN_DB, next);
        (void)audio_service_set_input_gain((float)next);
        break;
    }
    case SETTINGS_ACTION_POWER_DEEP_SLEEP_TIMEOUT: {
        static const uint32_t options[] = {120000U, 180000U, 300000U, 600000U, 900000U};
        session_config.deep_sleep_timeout_ms = settings_cycle_u32(
            session_config.deep_sleep_timeout_ms, options, sizeof(options) / sizeof(options[0]));
        (void)settings_apply_session_config(&session_config);
        break;
    }
    case SETTINGS_ACTION_POWER_RESTART:
        esp_restart();
        break;
    case SETTINGS_ACTION_POWER_SHUTDOWN:
        (void)session_manager_request_power_off();
        break;
    case SETTINGS_ACTION_SYSTEM_LANGUAGE:
        settings_set_pref_u32(SETTINGS_KEY_LANGUAGE,
                              settings_get_pref_u32(SETTINGS_KEY_LANGUAGE,
                                                    SETTINGS_DEFAULT_LANGUAGE) == 0U ? 1U : 0U);
        break;
    case SETTINGS_ACTION_SYSTEM_DEVELOPER_MODE:
        settings_set_pref_u32(SETTINGS_KEY_DEVELOPER_MODE,
                              !settings_get_pref_u32(SETTINGS_KEY_DEVELOPER_MODE,
                                                     SETTINGS_DEFAULT_DEVELOPER_MODE));
        break;
    case SETTINGS_ACTION_SYSTEM_FACTORY_RESET:
        settings_restore_defaults();
        break;
    case SETTINGS_ACTION_SYSTEM_OPEN_WATCHFACE:
        (void)app_manager_open(APP_ID_WATCHFACE, NULL);
        return;
    case SETTINGS_ACTION_NONE:
    default:
        break;
    }

    settings_show_current_page();
}

static void settings_action_event(lv_event_t *event)
{
    const settings_item_t *item = (const settings_item_t *)lv_event_get_user_data(event);
    if (item == NULL) {
        return;
    }
    ui_sound_try_play_tap();
    ESP_LOGI(TAG, "Selected item: %s", item->title);
    settings_handle_action(item->action);
}

static void settings_update_display_values(void)
{
    const session_config_t config = session_manager_get_config();
    snprintf(display_brightness_value, sizeof(display_brightness_value), "%u%%",
             config.active_brightness);
    snprintf(display_dim_value, sizeof(display_dim_value), "%u%%",
             config.dim_brightness);
    snprintf(display_dim_timeout_value, sizeof(display_dim_timeout_value), "%lus inactivity",
             (unsigned long)(config.dim_timeout_ms / 1000U));
    snprintf(display_timeout_value, sizeof(display_timeout_value), "%lus inactivity",
             (unsigned long)(config.sleep_timeout_ms / 1000U));
}

static void settings_update_power_values(void)
{
    platform_power_status_t power = {0};
    const session_config_t config = session_manager_get_config();

    if (battery_service_get(&power) == ESP_OK) {
        snprintf(power_battery_value, sizeof(power_battery_value), "%d%% %s",
                 power.battery_percent, power.charging ? "charging" : "battery");
    } else {
        snprintf(power_battery_value, sizeof(power_battery_value), "Unavailable");
    }

    snprintf(power_sleep_value, sizeof(power_sleep_value), "%lum inactivity",
             (unsigned long)(config.deep_sleep_timeout_ms / 60000U));
    snprintf(power_policy_value, sizeof(power_policy_value), "%s",
             power.vbus_present ? "Charging keeps screen-off only" : "Battery allows deep sleep");
}

static void settings_update_system_values(void)
{
    platform_datetime_t datetime = {0};
    if (time_service_get(&datetime) == ESP_OK) {
        snprintf(system_time_value, sizeof(system_time_value), "%02u/%02u/%04u %02u:%02u",
                 datetime.day, datetime.month, (unsigned)datetime.year,
                 datetime.hour, datetime.minute);
    } else {
        snprintf(system_time_value, sizeof(system_time_value), "RTC unavailable");
    }

    snprintf(system_language_value, sizeof(system_language_value), "%s",
             settings_language_name(settings_get_pref_u32(SETTINGS_KEY_LANGUAGE,
                                                         SETTINGS_DEFAULT_LANGUAGE)));

    const storage_manager_status_t *storage = storage_manager_status();
    snprintf(system_storage_value, sizeof(system_storage_value), "NVS %s / Assets %s",
             storage->nvs_ready ? "OK" : "OFF", storage->assets_ready ? "OK" : "OFF");

    snprintf(system_dev_value, sizeof(system_dev_value), "%s",
             settings_get_pref_u32(SETTINGS_KEY_DEVELOPER_MODE,
                                   SETTINGS_DEFAULT_DEVELOPER_MODE) ? "On" : "Off");
}

static void settings_update_sound_values(void)
{
    const uint32_t volume = settings_get_pref_u32(SETTINGS_KEY_SOUND_VOLUME,
                                                  SETTINGS_DEFAULT_SOUND_VOLUME);
    const bool boot_sound = settings_get_pref_u32(SETTINGS_KEY_BOOT_SOUND,
                                                  SETTINGS_DEFAULT_BOOT_SOUND) != 0U;
    const bool touch_sound = settings_get_pref_u32(SETTINGS_KEY_TOUCH_SOUND,
                                                   SETTINGS_DEFAULT_TOUCH_SOUND) != 0U;
    const bool silent_mode = settings_get_pref_u32(SETTINGS_KEY_SILENT_MODE,
                                                   SETTINGS_DEFAULT_SILENT_MODE) != 0U;
    const uint32_t mic_gain = settings_get_pref_u32(SETTINGS_KEY_MIC_GAIN_DB,
                                                    SETTINGS_DEFAULT_MIC_GAIN_DB);

    snprintf(sound_volume_value, sizeof(sound_volume_value), "%lu%%",
             (unsigned long)volume);
    snprintf(sound_boot_value, sizeof(sound_boot_value), "%s", boot_sound ? "On" : "Off");
    snprintf(sound_touch_value, sizeof(sound_touch_value), "%s", touch_sound ? "On" : "Off");
    snprintf(sound_silent_value, sizeof(sound_silent_value), "%s", silent_mode ? "On" : "Off");
    snprintf(sound_mic_gain_value, sizeof(sound_mic_gain_value), "%lu dB",
             (unsigned long)mic_gain);
}

static void settings_update_about_values(void)
{
    const esp_app_desc_t *desc = esp_app_get_description();
    uint8_t mac[6] = {0};
    esp_read_mac(mac, ESP_MAC_WIFI_STA);

    snprintf(about_fw_value, sizeof(about_fw_value), "%s", desc->version);
    snprintf(about_mac_value, sizeof(about_mac_value), "%02X:%02X:%02X:%02X:%02X:%02X",
             mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
    snprintf(about_serial_value, sizeof(about_serial_value), "%02X%02X%02X%02X%02X%02X",
             mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
}

static void settings_show_main(void)
{
    static const settings_item_t items[] = {
        {.icon = "D", .title = "Display", .subtitle = "Brightness and wake behavior",
         .callback = settings_open_page, .target_page = SETTINGS_DISPLAY},
        {.icon = "S", .title = "Sound", .subtitle = "Speaker and microphone profile",
         .callback = settings_open_page, .target_page = SETTINGS_SOUND},
        {.icon = "P", .title = "Power", .subtitle = "Battery and sleep controls",
         .callback = settings_open_page, .target_page = SETTINGS_POWER},
        {.icon = "Y", .title = "System", .subtitle = "Language, storage, developer",
         .callback = settings_open_page, .target_page = SETTINGS_SYSTEM},
        {.icon = "I", .title = "About", .subtitle = "Device and firmware information",
         .callback = settings_open_page, .target_page = SETTINGS_ABOUT},
    };

    settings_show_items(SETTINGS_MAIN, items, sizeof(items) / sizeof(items[0]));
}

static void settings_show_display(void)
{
    settings_update_display_values();

    static settings_item_t items[] = {
        {.icon = "B", .title = "Active Brightness", .subtitle = display_brightness_value,
         .callback = settings_action_event, .target_page = SETTINGS_DISPLAY,
         .action = SETTINGS_ACTION_DISPLAY_ACTIVE_BRIGHTNESS},
        {.icon = "D", .title = "Dim Brightness", .subtitle = display_dim_value,
         .callback = settings_action_event, .target_page = SETTINGS_DISPLAY,
         .action = SETTINGS_ACTION_DISPLAY_DIM_BRIGHTNESS},
        {.icon = "I", .title = "Dim After", .subtitle = display_dim_timeout_value,
         .callback = settings_action_event, .target_page = SETTINGS_DISPLAY,
         .action = SETTINGS_ACTION_DISPLAY_DIM_TIMEOUT},
        {.icon = "T", .title = "Screen Off After", .subtitle = display_timeout_value,
         .callback = settings_action_event, .target_page = SETTINGS_DISPLAY,
         .action = SETTINGS_ACTION_DISPLAY_SLEEP_TIMEOUT},
        {.icon = "W", .title = "Open Watch Face", .subtitle = "Return to the main watch screen",
         .callback = settings_action_event, .target_page = SETTINGS_DISPLAY,
         .action = SETTINGS_ACTION_SYSTEM_OPEN_WATCHFACE},
    };

    settings_show_items(SETTINGS_DISPLAY, items, sizeof(items) / sizeof(items[0]));
}

static void settings_show_sound(void)
{
    settings_update_sound_values();

    static settings_item_t items[] = {
        {.icon = "V", .title = "Volume", .subtitle = sound_volume_value,
         .callback = settings_action_event, .target_page = SETTINGS_SOUND,
         .action = SETTINGS_ACTION_SOUND_VOLUME},
        {.icon = "B", .title = "Boot Sound", .subtitle = sound_boot_value,
         .callback = settings_action_event, .target_page = SETTINGS_SOUND,
         .action = SETTINGS_ACTION_SOUND_BOOT},
        {.icon = "T", .title = "Touch Sound", .subtitle = sound_touch_value,
         .callback = settings_action_event, .target_page = SETTINGS_SOUND,
         .action = SETTINGS_ACTION_SOUND_TOUCH},
        {.icon = "M", .title = "Mic Gain", .subtitle = sound_mic_gain_value,
         .callback = settings_action_event, .target_page = SETTINGS_SOUND,
         .action = SETTINGS_ACTION_SOUND_MIC_GAIN},
        {.icon = "S", .title = "Silent Mode", .subtitle = sound_silent_value,
         .callback = settings_action_event, .target_page = SETTINGS_SOUND,
         .action = SETTINGS_ACTION_SOUND_SILENT},
    };

    settings_show_items(SETTINGS_SOUND, items, sizeof(items) / sizeof(items[0]));
}

static void settings_show_power(void)
{
    settings_update_power_values();

    static settings_item_t items[] = {
        {.icon = "%", .title = "Battery", .subtitle = power_battery_value,
         .callback = NULL, .target_page = SETTINGS_POWER, .action = SETTINGS_ACTION_NONE},
        {.icon = "C", .title = "Charging Policy", .subtitle = power_policy_value,
         .callback = NULL, .target_page = SETTINGS_POWER, .action = SETTINGS_ACTION_NONE},
        {.icon = "Z", .title = "Deep Sleep After", .subtitle = power_sleep_value,
         .callback = settings_action_event, .target_page = SETTINGS_POWER,
         .action = SETTINGS_ACTION_POWER_DEEP_SLEEP_TIMEOUT},
        {.icon = "R", .title = "Restart", .subtitle = "Software restart",
         .callback = settings_action_event, .target_page = SETTINGS_POWER,
         .action = SETTINGS_ACTION_POWER_RESTART},
        {.icon = "X", .title = "Shutdown", .subtitle = "Power off sequence",
         .callback = settings_action_event, .target_page = SETTINGS_POWER,
         .action = SETTINGS_ACTION_POWER_SHUTDOWN},
    };

    settings_show_items(SETTINGS_POWER, items, sizeof(items) / sizeof(items[0]));
}

static void settings_show_system(void)
{
    settings_update_system_values();

    static settings_item_t items[] = {
        {.icon = "L", .title = "Language", .subtitle = system_language_value,
         .callback = settings_action_event, .target_page = SETTINGS_SYSTEM,
         .action = SETTINGS_ACTION_SYSTEM_LANGUAGE},
        {.icon = "D", .title = "Date & Time", .subtitle = system_time_value,
         .callback = NULL, .target_page = SETTINGS_SYSTEM, .action = SETTINGS_ACTION_NONE},
        {.icon = "S", .title = "Storage", .subtitle = system_storage_value,
         .callback = NULL, .target_page = SETTINGS_SYSTEM, .action = SETTINGS_ACTION_NONE},
        {.icon = ">", .title = "Developer Mode", .subtitle = system_dev_value,
         .callback = settings_action_event, .target_page = SETTINGS_SYSTEM,
         .action = SETTINGS_ACTION_SYSTEM_DEVELOPER_MODE},
        {.icon = "F", .title = "Factory Reset", .subtitle = "Restore local defaults",
         .callback = settings_action_event, .target_page = SETTINGS_SYSTEM,
         .action = SETTINGS_ACTION_SYSTEM_FACTORY_RESET},
    };

    settings_show_items(SETTINGS_SYSTEM, items, sizeof(items) / sizeof(items[0]));
}

static void settings_show_about(void)
{
    settings_update_about_values();

    static settings_item_t items[] = {
        {.icon = "N", .title = "Device Name", .subtitle = SETTINGS_DEVICE_NAME,
         .callback = NULL, .target_page = SETTINGS_ABOUT, .action = SETTINGS_ACTION_NONE},
        {.icon = "F", .title = "Firmware Version", .subtitle = about_fw_value,
         .callback = NULL, .target_page = SETTINGS_ABOUT, .action = SETTINGS_ACTION_NONE},
        {.icon = "H", .title = "Hardware Version", .subtitle = SETTINGS_HARDWARE_VERSION,
         .callback = NULL, .target_page = SETTINGS_ABOUT, .action = SETTINGS_ACTION_NONE},
        {.icon = "M", .title = "MAC Address", .subtitle = about_mac_value,
         .callback = NULL, .target_page = SETTINGS_ABOUT, .action = SETTINGS_ACTION_NONE},
        {.icon = "S", .title = "Serial Number", .subtitle = about_serial_value,
         .callback = NULL, .target_page = SETTINGS_ABOUT, .action = SETTINGS_ACTION_NONE},
        {.icon = "L", .title = "License", .subtitle = "See repository license",
         .callback = NULL, .target_page = SETTINGS_ABOUT, .action = SETTINGS_ACTION_NONE},
    };

    settings_show_items(SETTINGS_ABOUT, items, sizeof(items) / sizeof(items[0]));
}

static void settings_back_event(lv_event_t *event)
{
    (void)event;
    ui_sound_try_play_tap();
    if (current_page == SETTINGS_MAIN) {
        esp_err_t err = app_manager_back();
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "Back stack empty");
        }
        return;
    }

    settings_show_main();
}

static esp_err_t settings_init(void)
{
    if (!ui_manager_lock(1000)) {
        return ESP_ERR_TIMEOUT;
    }

    screen = ui_squareline_create_screen(UI_SQUARELINE_SCREEN_SETTINGS);
    if (screen == NULL) {
        ui_manager_unlock();
        return ESP_ERR_INVALID_STATE;
    }

    settings_create_header();
    lv_obj_add_event_cb(back_button, settings_back_event, LV_EVENT_CLICKED, NULL);
    settings_show_main();
    ui_manager_unlock();
    return ESP_OK;
}

static esp_err_t settings_enter(void *param)
{
    (void)param;
    if (!ui_manager_lock(500)) {
        return ESP_ERR_TIMEOUT;
    }
    settings_show_main();
    ui_manager_unlock();
    return screen_manager_show(screen);
}

static esp_err_t settings_pause(void)
{
    return ESP_OK;
}

static esp_err_t settings_resume(void)
{
    if (!ui_manager_lock(500)) {
        return ESP_ERR_TIMEOUT;
    }
    settings_show_main();
    ui_manager_unlock();
    return screen_manager_show(screen);
}

const app_t *settings_app_descriptor(void)
{
    static const app_t app = {
        .id = APP_ID_SETTINGS,
        .name = "Settings",
        .init = settings_init,
        .enter = settings_enter,
        .pause = settings_pause,
        .resume = settings_resume,
    };
    return &app;
}
