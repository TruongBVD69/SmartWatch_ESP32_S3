#include "settings_app.h"

#include <inttypes.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <sys/statvfs.h>

#include "app_manager.h"
#include "battery_service.h"
#include "esp_app_desc.h"
#include "esp_attr.h"
#include "esp_flash.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_ota_ops.h"
#include "esp_partition.h"
#include "esp_spiffs.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "screen_manager.h"
#include "service_manager.h"
#include "session_manager.h"
#include "storage_manager.h"
#include "storage_service.h"
#include "time_service.h"
#include "ui_Settings.h"
#include "ui_sound.h"
#include "ui_manager.h"
#include "ui_theme.h"
#include "ui_squareline.h"
#include "audio_service.h"
#include "wifi_service.h"
#include "ble_service.h"
#include "weather_service.h"
#include "esp_event.h"
#include "event_bus.h"
#include "src/misc/cache/instance/lv_image_cache.h"

#define SETTINGS_SCREEN_WIDTH 410
#define SETTINGS_SCREEN_HEIGHT 502
#define SETTINGS_SIDE_PADDING 22
#define SETTINGS_TOP_PADDING 62
#define SETTINGS_BOTTOM_PADDING 26
#define SETTINGS_CONTAINER_WIDTH (SETTINGS_SCREEN_WIDTH - (SETTINGS_SIDE_PADDING * 2))
#define SETTINGS_CONTAINER_HEIGHT \
    (SETTINGS_SCREEN_HEIGHT - SETTINGS_TOP_PADDING - SETTINGS_BOTTOM_PADDING)
#define SETTINGS_ITEM_HEIGHT 76
#define SETTINGS_ITEM_GAP 10
#define SETTINGS_ITEM_RADIUS 20
#define SETTINGS_ICON_SIZE 38
#define SETTINGS_PAGE_ANIM_MS 180
#define SETTINGS_CACHE_IDLE_MS 300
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
#define SETTINGS_KEY_WEATHER_PROVINCE   "weather_prov"
#define SETTINGS_KEY_WEATHER_WARD       "weather_ward"

#define SETTINGS_DEFAULT_SOUND_VOLUME   75U
#define SETTINGS_DEFAULT_BOOT_SOUND     1U
#define SETTINGS_DEFAULT_TOUCH_SOUND    0U
#define SETTINGS_DEFAULT_SILENT_MODE    0U
#define SETTINGS_DEFAULT_MIC_GAIN_DB    24U
#define SETTINGS_DEFAULT_LANGUAGE       0U
#define SETTINGS_DEFAULT_DEVELOPER_MODE 0U

#define SETTINGS_WEATHER_LOCATION_FILE  "/assets/vn_locations.csv"
#define SETTINGS_WEATHER_MAX_PROVINCES  34
#define SETTINGS_WEATHER_MAX_WARDS      180
#define SETTINGS_WEATHER_PROVINCE_LEN   32
#define SETTINGS_WEATHER_WARD_LEN       48
#define SETTINGS_WEATHER_PROVINCE_OPTIONS_LEN 1024
#define SETTINGS_WEATHER_WARD_OPTIONS_LEN     6144

typedef enum {
    SETTINGS_MAIN = 0,
    SETTINGS_DISPLAY,
    SETTINGS_SOUND,
    SETTINGS_WIFI,
    SETTINGS_BLUETOOTH,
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
    SETTINGS_ACTION_SYSTEM_DATE_TIME,
    SETTINGS_ACTION_SYSTEM_WEATHER_ENABLED,
    SETTINGS_ACTION_SYSTEM_WEATHER_PROVINCE,
    SETTINGS_ACTION_SYSTEM_WEATHER_WARD,
    SETTINGS_ACTION_SYSTEM_STORAGE,
    SETTINGS_ACTION_SYSTEM_DEVELOPER_MODE,
    SETTINGS_ACTION_SYSTEM_FACTORY_RESET,
    SETTINGS_ACTION_SYSTEM_OPEN_WATCHFACE,
    SETTINGS_ACTION_SYSTEM_UPDATE,
} settings_action_t;

typedef enum {
    SETTINGS_INTERACT_PAGE = 0,
    SETTINGS_INTERACT_SLIDER,
    SETTINGS_INTERACT_ROLLER,
    SETTINGS_INTERACT_TOGGLE,
    SETTINGS_INTERACT_BUTTON,
    SETTINGS_INTERACT_INFO,
} settings_interact_t;

typedef struct {
    const char *icon;
    const char *title;
    const char *subtitle;
    void (*callback)(lv_event_t *);
    settings_page_t target_page;
    settings_action_t action;
    uint32_t icon_bg_color;
    settings_interact_t interact;
} settings_item_t;

static const char *TAG = "settings_app";
LV_FONT_DECLARE(ui_font_Title);
LV_FONT_DECLARE(ui_font_Subtitle);
LV_FONT_DECLARE(lv_font_montserrat_14);

static lv_obj_t *screen;
static lv_obj_t *title_label;
static lv_obj_t *back_button;
static lv_obj_t *back_label;
static lv_obj_t *settings_container;
static lv_draw_buf_t settings_list_bitmap;
static lv_obj_t *settings_list_image;
static lv_obj_t *settings_cached_list;
static bool settings_scroll_pending;
static lv_timer_t *settings_cache_timer;
static bool settings_active;

// OSD notification
static lv_obj_t *osd_bg = NULL;
static lv_obj_t *osd_label = NULL;
static lv_timer_t *osd_timer = NULL;

// Overlay for slider/roller
static lv_obj_t *overlay_container = NULL;
static settings_action_t overlay_action = SETTINGS_ACTION_NONE;
static settings_page_t current_page = SETTINGS_MAIN;

typedef enum {
    SETTINGS_DATE_YEAR = 0,
    SETTINGS_DATE_MONTH,
    SETTINGS_DATE_DAY,
    SETTINGS_DATE_HOUR,
    SETTINGS_DATE_MINUTE,
    SETTINGS_DATE_SECOND,
    SETTINGS_DATE_FIELD_COUNT,
} settings_date_field_t;

static platform_datetime_t edit_datetime;
static lv_obj_t *date_value_labels[SETTINGS_DATE_FIELD_COUNT];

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
static char system_weather_status[48];
static char system_weather_value[128];
static char system_weather_province_value[SETTINGS_WEATHER_PROVINCE_LEN];
static char system_weather_ward_value[SETTINGS_WEATHER_WARD_LEN];
static char system_language_value[24];
static char system_storage_value[32];
static char system_dev_value[16];
static char about_fw_value[64];
static char about_mac_value[24];
static char about_serial_value[24];

static const char *const weather_vn_fallback_provinces[] = {
    "Ha Noi",
    "Hue",
    "Lai Chau",
    "Dien Bien",
    "Son La",
    "Lang Son",
    "Quang Ninh",
    "Thanh Hoa",
    "Nghe An",
    "Ha Tinh",
    "Cao Bang",
    "Tuyen Quang",
    "Lao Cai",
    "Thai Nguyen",
    "Phu Tho",
    "Bac Ninh",
    "Hung Yen",
    "Hai Phong",
    "Ninh Binh",
    "Quang Tri",
    "Da Nang",
    "Quang Ngai",
    "Gia Lai",
    "Dak Lak",
    "Khanh Hoa",
    "Lam Dong",
    "Ho Chi Minh",
    "Dong Nai",
    "Tay Ninh",
    "Can Tho",
    "Vinh Long",
    "Dong Thap",
    "Ca Mau",
    "An Giang",
};

EXT_RAM_BSS_ATTR static char weather_province_codes[SETTINGS_WEATHER_MAX_PROVINCES][3];
EXT_RAM_BSS_ATTR static char weather_province_names[SETTINGS_WEATHER_MAX_PROVINCES][SETTINGS_WEATHER_PROVINCE_LEN];
EXT_RAM_BSS_ATTR static uint32_t weather_province_values[SETTINGS_WEATHER_MAX_PROVINCES];
static size_t weather_province_count;
static bool weather_provinces_loaded;
EXT_RAM_BSS_ATTR static char weather_province_options[SETTINGS_WEATHER_PROVINCE_OPTIONS_LEN];

EXT_RAM_BSS_ATTR static char weather_ward_names[SETTINGS_WEATHER_MAX_WARDS][SETTINGS_WEATHER_WARD_LEN];
EXT_RAM_BSS_ATTR static uint32_t weather_ward_values[SETTINGS_WEATHER_MAX_WARDS];
static size_t weather_ward_count;
EXT_RAM_BSS_ATTR static char weather_ward_options[SETTINGS_WEATHER_WARD_OPTIONS_LEN];
static char weather_selected_province[SETTINGS_WEATHER_PROVINCE_LEN];
static char weather_selected_ward[SETTINGS_WEATHER_WARD_LEN];

static void settings_show_main(void);
static void settings_show_display(void);
static void settings_show_sound(void);
static void settings_show_wifi(void);
static void settings_show_bluetooth(void);
static void settings_show_power(void);
static void settings_show_system(void);
static void settings_show_about(void);
static void settings_show_items(settings_page_t page, const settings_item_t *items, size_t count);
static uint32_t settings_get_pref_u32(const char *key, uint32_t default_value);
static void settings_set_pref_u32(const char *key, uint32_t value);
static const char *settings_language_name(uint32_t language);
static void settings_normalize_session_config(session_config_t *config);
static esp_err_t settings_apply_session_config(session_config_t *config);
static void settings_show_current_page(void);
static void settings_apply_audio_preferences(void);
static void settings_update_toggle_row(lv_obj_t *button, bool is_on, const char *subtitle);
static void settings_handle_action(settings_action_t action);
static void storage_refresh_cb(lv_event_t *e);
static void settings_open_text_input(const char *title, const char *default_text, bool password,
                                     bool is_ble, bool is_weather);
static void settings_weather_load_provinces(void);
static const char *settings_weather_get_saved_province(void);
static const char *settings_weather_get_saved_ward(void);
static uint32_t settings_weather_province_index(void);
static bool settings_weather_load_wards_for_province(const char *province);
static uint32_t settings_weather_ward_index(void);
static void settings_weather_apply_location(const char *province, const char *ward);
static void settings_format_temperature(char *buf, size_t buf_size, float temperature_c);
static void settings_format_weather_value(char *buf, size_t buf_size,
                                          const weather_snapshot_t *weather);

static void settings_page_anim_exec_cb(void *obj, int32_t value)
{
    lv_obj_set_style_translate_x((lv_obj_t *)obj, value, 0);
}

static void settings_page_title(settings_page_t page)
{
    switch (page) {
    case SETTINGS_DISPLAY: lv_label_set_text(title_label, "Display"); break;
    case SETTINGS_SOUND: lv_label_set_text(title_label, "Sound"); break;
    case SETTINGS_WIFI: lv_label_set_text(title_label, "Wi-Fi"); break;
    case SETTINGS_BLUETOOTH: lv_label_set_text(title_label, "Bluetooth"); break;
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
    lv_label_set_text(back_label, LV_SYMBOL_LEFT);
}

static void settings_apply_screen_style(void)
{
    lv_obj_set_style_bg_color(screen, lv_color_hex(0x000000), 0);
    lv_obj_set_style_bg_opa(screen, LV_OPA_COVER, 0);
    lv_obj_clear_flag(screen, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_set_style_text_color(title_label, lv_color_hex(0xFFFFFFFF), 0);
    lv_obj_set_style_text_font(title_label, &ui_font_Title, 0);
    lv_obj_set_style_text_align(title_label, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_align(title_label, LV_ALIGN_TOP_MID, 0, 18);
}

static void settings_style_container(void)
{
    lv_obj_set_size(settings_container, SETTINGS_CONTAINER_WIDTH, SETTINGS_CONTAINER_HEIGHT);
    lv_obj_align(settings_container, LV_ALIGN_TOP_MID, 0, SETTINGS_TOP_PADDING);
    lv_obj_set_style_radius(settings_container, 0, 0);
    lv_obj_set_style_bg_opa(settings_container, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(settings_container, 0, 0);
    lv_obj_set_style_pad_left(settings_container, 0, 0);
    lv_obj_set_style_pad_right(settings_container, 0, 0);
    lv_obj_set_style_pad_top(settings_container, 4, 0);
    lv_obj_set_style_pad_bottom(settings_container, 20, 0);
    lv_obj_set_scroll_dir(settings_container, LV_DIR_VER);
    lv_obj_set_scrollbar_mode(settings_container, LV_SCROLLBAR_MODE_OFF);
    lv_obj_add_flag(settings_container, LV_OBJ_FLAG_SCROLL_MOMENTUM);
    lv_obj_remove_flag(settings_container, LV_OBJ_FLAG_SCROLL_ELASTIC);
    lv_obj_remove_flag(settings_container, LV_OBJ_FLAG_SCROLL_CHAIN_HOR);
}

static void settings_create_header(void)
{
    title_label = ui_Label7;
    if (title_label == NULL) {
        title_label = lv_label_create(screen);
    }

    back_button = ui_manager_create_back_button(screen, NULL, NULL);
    back_label = lv_obj_get_child(back_button, 0);
    settings_container = lv_obj_create(screen);

    settings_apply_screen_style();
    settings_style_container();
}

static void settings_clear(void)
{
    if (settings_container == NULL) {
        return;
    }
    if (settings_cache_timer != NULL) {
        lv_timer_delete(settings_cache_timer);
        settings_cache_timer = NULL;
    }
    settings_list_image = NULL;
    settings_cached_list = NULL;
    settings_scroll_pending = false;
    // Reuse a single screen and rebuild only the scrollable content area.
    lv_obj_clean(settings_container);
    if (settings_list_bitmap.data != NULL) {
        lv_image_cache_drop(&settings_list_bitmap);
        heap_caps_free(settings_list_bitmap.data);
        settings_list_bitmap = (lv_draw_buf_t){0};
    }
    lv_obj_scroll_to_y(settings_container, 0, LV_ANIM_OFF);
}

static void settings_screen_unloaded_cb(lv_event_t *event)
{
    (void)event;
    lv_anim_delete(settings_container, settings_page_anim_exec_cb);
    lv_obj_set_style_translate_x(settings_container, 0, LV_PART_MAIN);
    lv_obj_add_flag(overlay_container, LV_OBJ_FLAG_HIDDEN);
    overlay_action = SETTINGS_ACTION_NONE;
    settings_clear();
}

static lv_obj_t *settings_create_item(lv_obj_t *parent, const settings_item_t *item)
{
    // Every settings row is produced by one shared factory to keep the layout uniform.
    lv_obj_t *button = lv_button_create(parent);
    lv_obj_set_width(button, lv_pct(100));
    lv_obj_set_height(button, SETTINGS_ITEM_HEIGHT);
    lv_obj_remove_flag(button, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_radius(button, SETTINGS_ITEM_RADIUS, 0);
    lv_obj_set_style_bg_color(button, lv_color_hex(0x1C1C1E), 0);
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
    lv_obj_set_style_bg_color(icon_badge, lv_color_hex(item->icon_bg_color != 0 ? item->icon_bg_color : 0x8E8E93), 0);
    lv_obj_set_style_bg_opa(icon_badge, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(icon_badge, 0, 0);
    lv_obj_clear_flag(icon_badge, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_remove_flag(icon_badge, LV_OBJ_FLAG_CLICKABLE);

    if (item->target_page == SETTINGS_DISPLAY && item->icon == NULL) {
        lv_obj_set_style_pad_all(icon_badge, 0, 0);
        // Draw custom monitor/display icon
        // Monitor panel
        lv_obj_t *panel = lv_obj_create(icon_badge);
        lv_obj_set_size(panel, 22, 15);
        lv_obj_align(panel, LV_ALIGN_TOP_MID, 0, 7);
        lv_obj_set_style_bg_color(panel, lv_color_white(), 0);
        lv_obj_set_style_bg_opa(panel, LV_OPA_COVER, 0);
        lv_obj_set_style_border_width(panel, 0, 0);
        lv_obj_set_style_radius(panel, 3, 0);
        lv_obj_set_style_pad_all(panel, 0, 0);
        lv_obj_clear_flag(panel, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_remove_flag(panel, LV_OBJ_FLAG_CLICKABLE);

        // Monitor panel screen cutout (to look like a real monitor with border)
        lv_obj_t *screen_cut = lv_obj_create(panel);
        lv_obj_set_size(screen_cut, 18, 11);
        lv_obj_center(screen_cut);
        lv_obj_set_style_bg_color(screen_cut, lv_color_hex(item->icon_bg_color != 0 ? item->icon_bg_color : 0x8E8E93), 0);
        lv_obj_set_style_bg_opa(screen_cut, LV_OPA_COVER, 0);
        lv_obj_set_style_border_width(screen_cut, 0, 0);
        lv_obj_set_style_radius(screen_cut, 1, 0);
        lv_obj_clear_flag(screen_cut, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_remove_flag(screen_cut, LV_OBJ_FLAG_CLICKABLE);

        // Stand neck
        lv_obj_t *neck = lv_obj_create(icon_badge);
        lv_obj_set_size(neck, 4, 5);
        lv_obj_align(neck, LV_ALIGN_TOP_MID, 0, 22);
        lv_obj_set_style_bg_color(neck, lv_color_white(), 0);
        lv_obj_set_style_bg_opa(neck, LV_OPA_COVER, 0);
        lv_obj_set_style_border_width(neck, 0, 0);
        lv_obj_set_style_radius(neck, 0, 0);
        lv_obj_clear_flag(neck, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_remove_flag(neck, LV_OBJ_FLAG_CLICKABLE);

        // Base
        lv_obj_t *base = lv_obj_create(icon_badge);
        lv_obj_set_size(base, 12, 2);
        lv_obj_align(base, LV_ALIGN_TOP_MID, 0, 27);
        lv_obj_set_style_bg_color(base, lv_color_white(), 0);
        lv_obj_set_style_bg_opa(base, LV_OPA_COVER, 0);
        lv_obj_set_style_border_width(base, 0, 0);
        lv_obj_set_style_radius(base, 0, 0);
        lv_obj_clear_flag(base, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_remove_flag(base, LV_OBJ_FLAG_CLICKABLE);
    } else if (item->target_page == SETTINGS_SYSTEM && item->icon == NULL) {
        lv_obj_set_style_pad_all(icon_badge, 0, 0);
        // Draw custom microchip icon
        lv_obj_t *chip_body = lv_obj_create(icon_badge);
        lv_obj_set_size(chip_body, 20, 20);
        lv_obj_center(chip_body);
        lv_obj_set_style_bg_color(chip_body, lv_color_white(), 0);
        lv_obj_set_style_bg_opa(chip_body, LV_OPA_COVER, 0);
        lv_obj_set_style_border_width(chip_body, 0, 0);
        lv_obj_set_style_radius(chip_body, 4, 0);
        lv_obj_set_style_pad_all(chip_body, 0, 0);
        lv_obj_clear_flag(chip_body, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_remove_flag(chip_body, LV_OBJ_FLAG_CLICKABLE);

        lv_obj_t *chip_core = lv_obj_create(chip_body);
        lv_obj_set_size(chip_core, 8, 8);
        lv_obj_center(chip_core);
        lv_obj_set_style_bg_color(chip_core, lv_color_hex(item->icon_bg_color != 0 ? item->icon_bg_color : 0x8E8E93), 0);
        lv_obj_set_style_bg_opa(chip_core, LV_OPA_COVER, 0);
        lv_obj_set_style_border_width(chip_core, 0, 0);
        lv_obj_set_style_radius(chip_core, 1, 0);
        lv_obj_clear_flag(chip_core, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_remove_flag(chip_core, LV_OBJ_FLAG_CLICKABLE);

        // Left pins
        for (int i = 0; i < 2; i++) {
            lv_obj_t *pin = lv_obj_create(icon_badge);
            lv_obj_set_size(pin, 3, 2);
            lv_obj_align(pin, LV_ALIGN_CENTER, -11, -4 + i * 8);
            lv_obj_set_style_bg_color(pin, lv_color_white(), 0);
            lv_obj_set_style_bg_opa(pin, LV_OPA_COVER, 0);
            lv_obj_set_style_border_width(pin, 0, 0);
            lv_obj_clear_flag(pin, LV_OBJ_FLAG_SCROLLABLE);
            lv_obj_remove_flag(pin, LV_OBJ_FLAG_CLICKABLE);
        }
        // Right pins
        for (int i = 0; i < 2; i++) {
            lv_obj_t *pin = lv_obj_create(icon_badge);
            lv_obj_set_size(pin, 3, 2);
            lv_obj_align(pin, LV_ALIGN_CENTER, 11, -4 + i * 8);
            lv_obj_set_style_bg_color(pin, lv_color_white(), 0);
            lv_obj_set_style_bg_opa(pin, LV_OPA_COVER, 0);
            lv_obj_set_style_border_width(pin, 0, 0);
            lv_obj_clear_flag(pin, LV_OBJ_FLAG_SCROLLABLE);
            lv_obj_remove_flag(pin, LV_OBJ_FLAG_CLICKABLE);
        }
        // Top pins
        for (int i = 0; i < 2; i++) {
            lv_obj_t *pin = lv_obj_create(icon_badge);
            lv_obj_set_size(pin, 2, 3);
            lv_obj_align(pin, LV_ALIGN_CENTER, -4 + i * 8, -11);
            lv_obj_set_style_bg_color(pin, lv_color_white(), 0);
            lv_obj_set_style_bg_opa(pin, LV_OPA_COVER, 0);
            lv_obj_set_style_border_width(pin, 0, 0);
            lv_obj_clear_flag(pin, LV_OBJ_FLAG_SCROLLABLE);
            lv_obj_remove_flag(pin, LV_OBJ_FLAG_CLICKABLE);
        }
        // Bottom pins
        for (int i = 0; i < 2; i++) {
            lv_obj_t *pin = lv_obj_create(icon_badge);
            lv_obj_set_size(pin, 2, 3);
            lv_obj_align(pin, LV_ALIGN_CENTER, -4 + i * 8, 11);
            lv_obj_set_style_bg_color(pin, lv_color_white(), 0);
            lv_obj_set_style_bg_opa(pin, LV_OPA_COVER, 0);
            lv_obj_set_style_border_width(pin, 0, 0);
            lv_obj_clear_flag(pin, LV_OBJ_FLAG_SCROLLABLE);
            lv_obj_remove_flag(pin, LV_OBJ_FLAG_CLICKABLE);
        }
    } else {
        lv_obj_t *icon_label = lv_label_create(icon_badge);
        lv_label_set_text(icon_label, item->icon != NULL ? item->icon : "?");
        lv_obj_set_style_text_color(icon_label, lv_color_hex(0xFFFFFFFF), 0);
        lv_obj_set_style_text_font(icon_label, &lv_font_montserrat_14, 0);
        lv_obj_center(icon_label);
        lv_obj_remove_flag(icon_label, LV_OBJ_FLAG_CLICKABLE);
    }

    const bool has_subtitle = (item->subtitle != NULL && item->subtitle[0] != '\0');

    // Create a text container to stack title and subtitle vertically using Flexbox
    lv_obj_t *text_container = lv_obj_create(button);
    lv_obj_set_size(text_container, SETTINGS_TEXT_WIDTH, LV_SIZE_CONTENT);
    lv_obj_align(text_container, LV_ALIGN_LEFT_MID, 52, 0);
    lv_obj_set_style_bg_opa(text_container, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(text_container, 0, 0);
    lv_obj_set_style_pad_all(text_container, 0, 0);
    lv_obj_clear_flag(text_container, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_remove_flag(text_container, LV_OBJ_FLAG_CLICKABLE);

    lv_obj_set_layout(text_container, LV_LAYOUT_FLEX);
    lv_obj_set_flex_flow(text_container, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(text_container, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START);
    lv_obj_set_style_pad_row(text_container, 4, 0); // 4px space between title and subtitle

    lv_obj_t *title = lv_label_create(text_container);
    lv_label_set_text(title, item->title);
    lv_obj_set_width(title, lv_pct(100));
    lv_label_set_long_mode(title, LV_LABEL_LONG_DOT);
    lv_obj_set_style_text_color(title, lv_color_hex(0xFFFFFFFF), 0);
    lv_obj_set_style_text_font(title, &ui_font_Title, 0);
    lv_obj_set_style_text_letter_space(title, 0, 0);

    if (has_subtitle) {
        lv_obj_t *subtitle = lv_label_create(text_container);
        lv_label_set_text(subtitle, item->subtitle);
        lv_obj_set_width(subtitle, lv_pct(100));
        lv_label_set_long_mode(subtitle, LV_LABEL_LONG_DOT);
        lv_obj_set_style_text_color(subtitle, lv_color_hex(0x9A9A9A), 0);
        lv_obj_set_style_text_font(subtitle, &ui_font_Subtitle, 0);
        lv_obj_set_style_text_letter_space(subtitle, 0, 0);
    }

    if (item->interact == SETTINGS_INTERACT_TOGGLE && item->callback != NULL) {
        // Toggle switch on the right side
        lv_obj_t *sw = lv_switch_create(button);
        lv_obj_set_size(sw, 48, 26);
        lv_obj_align(sw, LV_ALIGN_RIGHT_MID, 0, 0);
        lv_obj_set_style_bg_color(sw, lv_color_hex(0x3A3A3C), LV_PART_MAIN);
        lv_obj_set_style_bg_color(sw, lv_color_hex(0x00C7BE), LV_PART_INDICATOR | LV_STATE_CHECKED);
        lv_obj_set_style_bg_color(sw, lv_color_hex(0xFFFFFF), LV_PART_KNOB);
        lv_obj_set_style_pad_all(sw, -3, LV_PART_KNOB);
        lv_obj_remove_flag(sw, LV_OBJ_FLAG_CLICKABLE); // button click handles it

        // Check initial state
        bool is_on = false;
        switch (item->action) {
        case SETTINGS_ACTION_SOUND_BOOT:
            is_on = settings_get_pref_u32(SETTINGS_KEY_BOOT_SOUND, SETTINGS_DEFAULT_BOOT_SOUND) != 0;
            break;
        case SETTINGS_ACTION_SOUND_TOUCH:
            is_on = settings_get_pref_u32(SETTINGS_KEY_TOUCH_SOUND, SETTINGS_DEFAULT_TOUCH_SOUND) != 0;
            break;
        case SETTINGS_ACTION_SOUND_SILENT:
            is_on = settings_get_pref_u32(SETTINGS_KEY_SILENT_MODE, SETTINGS_DEFAULT_SILENT_MODE) != 0;
            break;
        case SETTINGS_ACTION_SYSTEM_DEVELOPER_MODE:
            is_on = settings_get_pref_u32(SETTINGS_KEY_DEVELOPER_MODE, SETTINGS_DEFAULT_DEVELOPER_MODE) != 0;
            break;
        case SETTINGS_ACTION_SYSTEM_WEATHER_ENABLED:
            is_on = weather_service_is_enabled();
            break;
        default: break;
        }
        if (is_on) {
            lv_obj_add_state(sw, LV_STATE_CHECKED);
        }

        lv_obj_add_event_cb(button, item->callback, LV_EVENT_CLICKED, (void *)item);
    } else if (item->callback != NULL) {
        lv_obj_t *arrow = lv_label_create(button);
        lv_label_set_text(arrow, LV_SYMBOL_RIGHT);
        lv_obj_align(arrow, LV_ALIGN_RIGHT_MID, 0, 0);
        lv_obj_set_style_text_color(arrow, lv_color_hex(0x55555A), 0);
        lv_obj_set_style_text_font(arrow, &lv_font_montserrat_14, 0);

        lv_obj_add_event_cb(button, item->callback, LV_EVENT_CLICKED, (void *)item);
    }

    return button;
}

static void settings_animate_container(void)
{
    lv_obj_set_style_opa(settings_container, LV_OPA_COVER, 0);
    lv_obj_set_style_translate_x(settings_container, SETTINGS_SCREEN_WIDTH, 0);
    lv_anim_delete(settings_container, settings_page_anim_exec_cb);

    lv_anim_t anim;
    lv_anim_init(&anim);
    lv_anim_set_var(&anim, settings_container);
    lv_anim_set_exec_cb(&anim, settings_page_anim_exec_cb);
    lv_anim_set_values(&anim, SETTINGS_SCREEN_WIDTH, 0);
    lv_anim_set_time(&anim, SETTINGS_PAGE_ANIM_MS);
    lv_anim_set_path_cb(&anim, lv_anim_path_ease_out);
    lv_anim_start(&anim);
}

// ─── OSD Notification ───────────────────────────────────────────

static void osd_hide_cb(lv_timer_t *timer)
{
    if (osd_bg) lv_obj_add_flag(osd_bg, LV_OBJ_FLAG_HIDDEN);
    lv_timer_del(timer);
    osd_timer = NULL;
}

static void settings_show_osd(const char *fmt, ...)
{
    if (!osd_label) return;
    char buf[64];
    va_list args;
    va_start(args, fmt);
    vsnprintf(buf, sizeof(buf), fmt, args);
    va_end(args);

    lv_label_set_text(osd_label, buf);
    lv_obj_remove_flag(osd_bg, LV_OBJ_FLAG_HIDDEN);

    if (osd_timer) {
        lv_timer_reset(osd_timer);
    } else {
        osd_timer = lv_timer_create(osd_hide_cb, 1500, NULL);
        lv_timer_set_repeat_count(osd_timer, 1);
    }
}

// ─── Overlay close ──────────────────────────────────────────────

static void settings_show_current_page(void);

static void overlay_close_cb(lv_event_t *e)
{
    if (overlay_container) {
        lv_obj_add_flag(overlay_container, LV_OBJ_FLAG_HIDDEN);
    }
    overlay_action = SETTINGS_ACTION_NONE;
    settings_show_current_page();
}

// ─── Slider overlay ─────────────────────────────────────────────

static void slider_changed_cb(lv_event_t *e)
{
    lv_obj_t *slider = lv_event_get_target(e);
    int32_t val = lv_slider_get_value(slider);
    lv_obj_t *val_label = (lv_obj_t *)lv_event_get_user_data(e);

    session_config_t cfg = session_manager_get_config();

    switch (overlay_action) {
    case SETTINGS_ACTION_DISPLAY_ACTIVE_BRIGHTNESS:
        cfg.active_brightness = (uint8_t)val;
        settings_normalize_session_config(&cfg);
        session_manager_set_config(&cfg);
        settings_show_osd("Brightness: %d%%", val);
        break;
    case SETTINGS_ACTION_DISPLAY_DIM_BRIGHTNESS:
        cfg.dim_brightness = (uint8_t)val;
        settings_normalize_session_config(&cfg);
        session_manager_set_config(&cfg);
        settings_show_osd("Dim: %d%%", val);
        break;
    case SETTINGS_ACTION_SOUND_VOLUME: {
        settings_set_pref_u32(SETTINGS_KEY_SOUND_VOLUME, (uint32_t)val);
        const bool silent_mode = settings_get_pref_u32(SETTINGS_KEY_SILENT_MODE,
                                                       SETTINGS_DEFAULT_SILENT_MODE) != 0U;
        (void)audio_service_set_volume(silent_mode ? 0.0f : (float)val);
        settings_show_osd("Volume: %d%%", val);
        break;
    }
    case SETTINGS_ACTION_SOUND_MIC_GAIN:
        settings_set_pref_u32(SETTINGS_KEY_MIC_GAIN_DB, (uint32_t)val);
        audio_service_set_input_gain((float)val);
        settings_show_osd("Mic Gain: %d dB", val);
        break;
    default:
        break;
    }

    if (val_label) {
        char buf[16];
        const char *value_fmt = "%d";
        switch (overlay_action) {
        case SETTINGS_ACTION_DISPLAY_ACTIVE_BRIGHTNESS:
        case SETTINGS_ACTION_DISPLAY_DIM_BRIGHTNESS:
        case SETTINGS_ACTION_SOUND_VOLUME:
            value_fmt = "%d%%";
            break;
        case SETTINGS_ACTION_SOUND_MIC_GAIN:
            value_fmt = "%d dB";
            break;
        default:
            break;
        }
        snprintf(buf, sizeof(buf), value_fmt, (int)val);
        lv_label_set_text(val_label, buf);
    }
}

static void settings_open_slider(const char *title, int32_t min_val, int32_t max_val,
                                  int32_t cur_val, settings_action_t action)
{
    overlay_action = action;

    if (!overlay_container) return;
    lv_obj_clean(overlay_container);
    lv_obj_remove_flag(overlay_container, LV_OBJ_FLAG_HIDDEN);

    // Title
    lv_obj_t *lbl = lv_label_create(overlay_container);
    lv_label_set_text(lbl, title);
    lv_obj_set_style_text_color(lbl, lv_color_hex(0xFFFFFF), 0);
    lv_obj_set_style_text_font(lbl, &ui_font_Title, 0);
    lv_obj_align(lbl, LV_ALIGN_TOP_MID, 0, 40);

    // Value label
    lv_obj_t *val_label = lv_label_create(overlay_container);
    char buf[16];
    const char *value_fmt = "%d";
    switch (action) {
    case SETTINGS_ACTION_DISPLAY_ACTIVE_BRIGHTNESS:
    case SETTINGS_ACTION_DISPLAY_DIM_BRIGHTNESS:
    case SETTINGS_ACTION_SOUND_VOLUME:
        value_fmt = "%d%%";
        break;
    case SETTINGS_ACTION_SOUND_MIC_GAIN:
        value_fmt = "%d dB";
        break;
    default:
        break;
    }
    snprintf(buf, sizeof(buf), value_fmt, (int)cur_val);
    lv_label_set_text(val_label, buf);
    lv_obj_set_style_text_color(val_label, lv_color_hex(0x00C7BE), 0);
    lv_obj_set_style_text_font(val_label, &ui_font_Title, 0);
    lv_obj_align(val_label, LV_ALIGN_CENTER, 0, -30);

    // Slider
    lv_obj_t *slider = lv_slider_create(overlay_container);
    lv_obj_set_width(slider, SETTINGS_CONTAINER_WIDTH - 60);
    lv_obj_set_height(slider, 10);
    lv_obj_align(slider, LV_ALIGN_CENTER, 0, 20);
    lv_slider_set_range(slider, min_val, max_val);
    lv_slider_set_value(slider, cur_val, LV_ANIM_OFF);
    lv_obj_set_style_bg_color(slider, lv_color_hex(0x3A3A3C), LV_PART_MAIN);
    lv_obj_set_style_bg_color(slider, lv_color_hex(0x00C7BE), LV_PART_INDICATOR);
    lv_obj_set_style_bg_color(slider, lv_color_hex(0xFFFFFF), LV_PART_KNOB);
    lv_obj_set_style_pad_all(slider, 8, LV_PART_KNOB);
    lv_obj_add_event_cb(slider, slider_changed_cb, LV_EVENT_VALUE_CHANGED, val_label);

    // Done button
    lv_obj_t *done_btn = lv_button_create(overlay_container);
    lv_obj_set_size(done_btn, 120, 44);
    lv_obj_align(done_btn, LV_ALIGN_BOTTOM_MID, 0, -50);
    lv_obj_set_style_radius(done_btn, 22, 0);
    lv_obj_set_style_bg_color(done_btn, lv_color_hex(0x00C7BE), 0);
    lv_obj_set_style_border_width(done_btn, 0, 0);
    lv_obj_add_event_cb(done_btn, overlay_close_cb, LV_EVENT_CLICKED, NULL);

    lv_obj_t *done_lbl = lv_label_create(done_btn);
    lv_label_set_text(done_lbl, "Done");
    lv_obj_set_style_text_color(done_lbl, lv_color_hex(0xFFFFFF), 0);
    lv_obj_set_style_text_font(done_lbl, &ui_font_Title, 0);
    lv_obj_center(done_lbl);
}

// ─── Roller overlay ─────────────────────────────────────────────

typedef struct {
    const uint32_t *values;
    size_t count;
    uint32_t divisor;
} roller_ctx_t;

static roller_ctx_t active_roller_ctx;

static void roller_changed_cb(lv_event_t *e)
{
    lv_obj_t *roller = lv_event_get_target(e);
    uint32_t idx = lv_roller_get_selected(roller);
    if (idx >= active_roller_ctx.count) return;

    uint32_t val = active_roller_ctx.values[idx];
    session_config_t cfg = session_manager_get_config();

    switch (overlay_action) {
    case SETTINGS_ACTION_DISPLAY_DIM_TIMEOUT:
        cfg.dim_timeout_ms = val;
        settings_normalize_session_config(&cfg);
        session_manager_set_config(&cfg);
        settings_show_osd("Dim After: %lus", (unsigned long)(val / active_roller_ctx.divisor));
        break;
    case SETTINGS_ACTION_DISPLAY_SLEEP_TIMEOUT:
        cfg.sleep_timeout_ms = val;
        settings_normalize_session_config(&cfg);
        session_manager_set_config(&cfg);
        settings_show_osd("Screen Off: %lus", (unsigned long)(val / active_roller_ctx.divisor));
        break;
    case SETTINGS_ACTION_POWER_DEEP_SLEEP_TIMEOUT:
        cfg.deep_sleep_timeout_ms = val;
        settings_normalize_session_config(&cfg);
        session_manager_set_config(&cfg);
        settings_show_osd("Hibernate: %lum", (unsigned long)(val / active_roller_ctx.divisor));
        break;
    case SETTINGS_ACTION_SYSTEM_LANGUAGE:
        settings_set_pref_u32(SETTINGS_KEY_LANGUAGE, val);
        settings_show_osd("Language: %s", settings_language_name(val));
        break;
    case SETTINGS_ACTION_SYSTEM_WEATHER_PROVINCE:
        if (val < weather_province_count) {
            (void)storage_manager_set_str(SETTINGS_KEY_WEATHER_PROVINCE, weather_province_names[val]);
            (void)storage_manager_set_str(SETTINGS_KEY_WEATHER_WARD, "");
            settings_weather_apply_location(weather_province_names[val], "");
            settings_show_osd("Province: %s", weather_province_names[val]);
        }
        break;
    case SETTINGS_ACTION_SYSTEM_WEATHER_WARD:
        if (val < weather_ward_count) {
            const char *province = settings_weather_get_saved_province();
            (void)storage_manager_set_str(SETTINGS_KEY_WEATHER_WARD, weather_ward_names[val]);
            settings_weather_apply_location(province, weather_ward_names[val]);
            settings_show_osd("Ward: %s", weather_ward_names[val]);
        }
        break;
    default:
        break;
    }
}

static void settings_open_roller(const char *title, const char *options,
                                  const uint32_t *values, size_t count,
                                  uint32_t cur_val, settings_action_t action,
                                  uint32_t divisor)
{
    overlay_action = action;
    active_roller_ctx.values = values;
    active_roller_ctx.count = count;
    active_roller_ctx.divisor = divisor;

    if (!overlay_container) return;
    lv_obj_clean(overlay_container);
    lv_obj_remove_flag(overlay_container, LV_OBJ_FLAG_HIDDEN);

    // Title
    lv_obj_t *lbl = lv_label_create(overlay_container);
    lv_label_set_text(lbl, title);
    lv_obj_set_style_text_color(lbl, lv_color_hex(0xFFFFFF), 0);
    lv_obj_set_style_text_font(lbl, &ui_font_Title, 0);
    lv_obj_align(lbl, LV_ALIGN_TOP_MID, 0, 40);

    // Roller
    lv_obj_t *roller = lv_roller_create(overlay_container);
    lv_roller_set_options(roller, options, LV_ROLLER_MODE_NORMAL);
    lv_obj_set_width(roller, SETTINGS_CONTAINER_WIDTH - 60);
    lv_roller_set_visible_row_count(roller, 3);
    lv_obj_align(roller, LV_ALIGN_CENTER, 0, -10);
    lv_obj_set_style_bg_color(roller, lv_color_hex(0x1C1C1E), LV_PART_MAIN);
    lv_obj_set_style_text_color(roller, lv_color_hex(0x9A9A9A), LV_PART_MAIN);
    lv_obj_set_style_text_font(roller, &ui_font_Title, LV_PART_MAIN);
    lv_obj_set_style_bg_color(roller, lv_color_hex(0x00C7BE), LV_PART_SELECTED);
    lv_obj_set_style_text_color(roller, lv_color_hex(0xFFFFFF), LV_PART_SELECTED);
    lv_obj_set_style_text_font(roller, &ui_font_Title, LV_PART_SELECTED);
    lv_obj_set_style_border_width(roller, 0, LV_PART_MAIN);

    // Select current value
    for (size_t i = 0; i < count; i++) {
        if (values[i] == cur_val) {
            lv_roller_set_selected(roller, (uint32_t)i, LV_ANIM_OFF);
            break;
        }
    }

    lv_obj_add_event_cb(roller, roller_changed_cb, LV_EVENT_VALUE_CHANGED, NULL);

    // Done button
    lv_obj_t *done_btn = lv_button_create(overlay_container);
    lv_obj_set_size(done_btn, 120, 44);
    lv_obj_align(done_btn, LV_ALIGN_BOTTOM_MID, 0, -50);
    lv_obj_set_style_radius(done_btn, 22, 0);
    lv_obj_set_style_bg_color(done_btn, lv_color_hex(0x00C7BE), 0);
    lv_obj_set_style_border_width(done_btn, 0, 0);
    lv_obj_add_event_cb(done_btn, overlay_close_cb, LV_EVENT_CLICKED, NULL);

    lv_obj_t *done_lbl = lv_label_create(done_btn);
    lv_label_set_text(done_lbl, "Done");
    lv_obj_set_style_text_color(done_lbl, lv_color_hex(0xFFFFFF), 0);
    lv_obj_set_style_text_font(done_lbl, &ui_font_Title, 0);
    lv_obj_center(done_lbl);
}

static uint8_t settings_days_in_month(uint16_t year, uint8_t month)
{
    static const uint8_t days[] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    if (month < 1 || month > 12) {
        return 31;
    }
    if (month == 2) {
        bool leap = ((year % 4U) == 0U && (year % 100U) != 0U) || ((year % 400U) == 0U);
        return leap ? 29 : 28;
    }
    return days[month - 1U];
}

static uint8_t settings_weekday(uint16_t year, uint8_t month, uint8_t day)
{
    static const uint8_t offsets[] = {0, 3, 2, 5, 0, 3, 5, 1, 4, 6, 2, 4};
    uint16_t y = year;
    if (month < 3) {
        y--;
    }
    return (uint8_t)((y + y / 4U - y / 100U + y / 400U + offsets[month - 1U] + day) % 7U);
}

static void settings_normalize_datetime(platform_datetime_t *datetime)
{
    if (datetime == NULL) {
        return;
    }
    if (datetime->year < 2020U) datetime->year = 2020U;
    if (datetime->year > 2099U) datetime->year = 2099U;
    if (datetime->month < 1U) datetime->month = 1U;
    if (datetime->month > 12U) datetime->month = 12U;
    uint8_t max_day = settings_days_in_month(datetime->year, datetime->month);
    if (datetime->day < 1U) datetime->day = 1U;
    if (datetime->day > max_day) datetime->day = max_day;
    if (datetime->hour > 23U) datetime->hour = 23U;
    if (datetime->minute > 59U) datetime->minute = 59U;
    if (datetime->second > 59U) datetime->second = 59U;
    datetime->weekday = settings_weekday(datetime->year, datetime->month, datetime->day);
}

static void settings_update_date_labels(void)
{
    char buf[16];
    for (size_t i = 0; i < SETTINGS_DATE_FIELD_COUNT; i++) {
        if (date_value_labels[i] == NULL) {
            continue;
        }
        switch ((settings_date_field_t)i) {
        case SETTINGS_DATE_YEAR:
            snprintf(buf, sizeof(buf), "%04u", (unsigned int)edit_datetime.year);
            break;
        case SETTINGS_DATE_MONTH:
            snprintf(buf, sizeof(buf), "%02u", (unsigned int)edit_datetime.month);
            break;
        case SETTINGS_DATE_DAY:
            snprintf(buf, sizeof(buf), "%02u", (unsigned int)edit_datetime.day);
            break;
        case SETTINGS_DATE_HOUR:
            snprintf(buf, sizeof(buf), "%02u", (unsigned int)edit_datetime.hour);
            break;
        case SETTINGS_DATE_MINUTE:
            snprintf(buf, sizeof(buf), "%02u", (unsigned int)edit_datetime.minute);
            break;
        case SETTINGS_DATE_SECOND:
            snprintf(buf, sizeof(buf), "%02u", (unsigned int)edit_datetime.second);
            break;
        default:
            break;
        }
        lv_label_set_text(date_value_labels[i], buf);
    }
}

static void settings_adjust_datetime_field(settings_date_field_t field, int delta)
{
    switch (field) {
    case SETTINGS_DATE_YEAR:
        edit_datetime.year = (uint16_t)((int)edit_datetime.year + delta);
        break;
    case SETTINGS_DATE_MONTH:
        edit_datetime.month = (uint8_t)((int)edit_datetime.month + delta);
        break;
    case SETTINGS_DATE_DAY:
        edit_datetime.day = (uint8_t)((int)edit_datetime.day + delta);
        break;
    case SETTINGS_DATE_HOUR:
        edit_datetime.hour = (uint8_t)((int)edit_datetime.hour + delta);
        break;
    case SETTINGS_DATE_MINUTE:
        edit_datetime.minute = (uint8_t)((int)edit_datetime.minute + delta);
        break;
    case SETTINGS_DATE_SECOND:
        edit_datetime.second = (uint8_t)((int)edit_datetime.second + delta);
        break;
    default:
        break;
    }
    settings_normalize_datetime(&edit_datetime);
    settings_update_date_labels();
}

static void datetime_minus_cb(lv_event_t *e)
{
    settings_adjust_datetime_field((settings_date_field_t)(uintptr_t)lv_event_get_user_data(e), -1);
}

static void datetime_plus_cb(lv_event_t *e)
{
    settings_adjust_datetime_field((settings_date_field_t)(uintptr_t)lv_event_get_user_data(e), 1);
}

static lv_obj_t *settings_create_small_button(lv_obj_t *parent, const char *text, lv_event_cb_t cb, void *user_data)
{
    lv_obj_t *btn = lv_button_create(parent);
    lv_obj_set_size(btn, 42, 34);
    lv_obj_set_style_radius(btn, 17, 0);
    lv_obj_set_style_bg_color(btn, lv_color_hex(0x2C2C2E), 0);
    lv_obj_set_style_border_width(btn, 0, 0);
    lv_obj_add_event_cb(btn, cb, LV_EVENT_CLICKED, user_data);

    lv_obj_t *label = lv_label_create(btn);
    lv_label_set_text(label, text);
    lv_obj_set_style_text_color(label, lv_color_hex(0xFFFFFF), 0);
    lv_obj_set_style_text_font(label, &ui_font_Title, 0);
    lv_obj_center(label);
    return btn;
}

static void datetime_save_cb(lv_event_t *e)
{
    (void)e;
    settings_normalize_datetime(&edit_datetime);
    esp_err_t err = time_service_set(&edit_datetime);
    if (err == ESP_OK) {
        settings_show_osd("Date & Time saved");
        overlay_close_cb(e);
    } else {
        settings_show_osd("RTC save failed");
        ESP_LOGW(TAG, "RTC set failed: %s", esp_err_to_name(err));
    }
}

static void settings_create_datetime_row(lv_obj_t *parent, const char *name, settings_date_field_t field)
{
    lv_obj_t *row = lv_obj_create(parent);
    lv_obj_set_size(row, SETTINGS_CONTAINER_WIDTH - 24, 42);
    lv_obj_set_style_bg_opa(row, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(row, 0, 0);
    lv_obj_set_style_pad_all(row, 0, 0);
    lv_obj_clear_flag(row, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *name_label = lv_label_create(row);
    lv_label_set_text(name_label, name);
    lv_obj_set_style_text_color(name_label, lv_color_hex(0xFFFFFF), 0);
    lv_obj_set_style_text_font(name_label, &ui_font_Subtitle, 0);
    lv_obj_align(name_label, LV_ALIGN_LEFT_MID, 0, 0);

    (void)settings_create_small_button(row, "-", datetime_minus_cb, (void *)(uintptr_t)field);
    lv_obj_align(lv_obj_get_child(row, lv_obj_get_child_cnt(row) - 1), LV_ALIGN_RIGHT_MID, -112, 0);

    date_value_labels[field] = lv_label_create(row);
    lv_obj_set_width(date_value_labels[field], 56);
    lv_obj_set_style_text_align(date_value_labels[field], LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_color(date_value_labels[field], lv_color_hex(0x00C7BE), 0);
    lv_obj_set_style_text_font(date_value_labels[field], &ui_font_Title, 0);
    lv_obj_align(date_value_labels[field], LV_ALIGN_RIGHT_MID, -52, 0);

    (void)settings_create_small_button(row, "+", datetime_plus_cb, (void *)(uintptr_t)field);
    lv_obj_align(lv_obj_get_child(row, lv_obj_get_child_cnt(row) - 1), LV_ALIGN_RIGHT_MID, 0, 0);
}

static void settings_open_datetime_editor(void)
{
    if (!overlay_container) return;
    memset(date_value_labels, 0, sizeof(date_value_labels));
    if (time_service_get(&edit_datetime) != ESP_OK) {
        edit_datetime = (platform_datetime_t) {
            .year = 2026, .month = 1, .day = 1,
            .hour = 0, .minute = 0, .second = 0,
        };
    }
    settings_normalize_datetime(&edit_datetime);

    overlay_action = SETTINGS_ACTION_SYSTEM_DATE_TIME;
    lv_obj_clean(overlay_container);
    lv_obj_remove_flag(overlay_container, LV_OBJ_FLAG_HIDDEN);

    lv_obj_t *title = lv_label_create(overlay_container);
    lv_label_set_text(title, "Date & Time");
    lv_obj_set_style_text_color(title, lv_color_hex(0xFFFFFF), 0);
    lv_obj_set_style_text_font(title, &ui_font_Title, 0);
    lv_obj_align(title, LV_ALIGN_TOP_MID, 0, 28);

    lv_obj_t *rows = lv_obj_create(overlay_container);
    lv_obj_set_size(rows, SETTINGS_CONTAINER_WIDTH, 292);
    lv_obj_align(rows, LV_ALIGN_TOP_MID, 0, 72);
    lv_obj_set_style_bg_opa(rows, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(rows, 0, 0);
    lv_obj_set_style_pad_all(rows, 0, 0);
    lv_obj_set_style_pad_row(rows, 6, 0);
    lv_obj_clear_flag(rows, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_layout(rows, LV_LAYOUT_FLEX);
    lv_obj_set_flex_flow(rows, LV_FLEX_FLOW_COLUMN);

    settings_create_datetime_row(rows, "Year", SETTINGS_DATE_YEAR);
    settings_create_datetime_row(rows, "Month", SETTINGS_DATE_MONTH);
    settings_create_datetime_row(rows, "Day", SETTINGS_DATE_DAY);
    settings_create_datetime_row(rows, "Hour", SETTINGS_DATE_HOUR);
    settings_create_datetime_row(rows, "Minute", SETTINGS_DATE_MINUTE);
    settings_create_datetime_row(rows, "Second", SETTINGS_DATE_SECOND);
    settings_update_date_labels();

    lv_obj_t *save_btn = lv_button_create(overlay_container);
    lv_obj_set_size(save_btn, 120, 44);
    lv_obj_align(save_btn, LV_ALIGN_BOTTOM_LEFT, 62, -34);
    lv_obj_set_style_radius(save_btn, 22, 0);
    lv_obj_set_style_bg_color(save_btn, lv_color_hex(0x00C7BE), 0);
    lv_obj_set_style_border_width(save_btn, 0, 0);
    lv_obj_add_event_cb(save_btn, datetime_save_cb, LV_EVENT_CLICKED, NULL);

    lv_obj_t *save_label = lv_label_create(save_btn);
    lv_label_set_text(save_label, "Save");
    lv_obj_set_style_text_color(save_label, lv_color_hex(0xFFFFFF), 0);
    lv_obj_set_style_text_font(save_label, &ui_font_Title, 0);
    lv_obj_center(save_label);

    lv_obj_t *cancel_btn = lv_button_create(overlay_container);
    lv_obj_set_size(cancel_btn, 120, 44);
    lv_obj_align(cancel_btn, LV_ALIGN_BOTTOM_RIGHT, -62, -34);
    lv_obj_set_style_radius(cancel_btn, 22, 0);
    lv_obj_set_style_bg_color(cancel_btn, lv_color_hex(0x2C2C2E), 0);
    lv_obj_set_style_border_width(cancel_btn, 0, 0);
    lv_obj_add_event_cb(cancel_btn, overlay_close_cb, LV_EVENT_CLICKED, NULL);

    lv_obj_t *cancel_label = lv_label_create(cancel_btn);
    lv_label_set_text(cancel_label, "Cancel");
    lv_obj_set_style_text_color(cancel_label, lv_color_hex(0xFFFFFF), 0);
    lv_obj_set_style_text_font(cancel_label, &ui_font_Title, 0);
    lv_obj_center(cancel_label);
}

static void settings_format_bytes(char *buf, size_t buf_size, uint64_t bytes)
{
    const char *unit = "B";
    uint64_t whole = bytes;
    uint64_t frac = 0;

    if (bytes >= 1024ULL * 1024ULL * 1024ULL) {
        unit = "GB";
        whole = bytes / (1024ULL * 1024ULL * 1024ULL);
        frac = (bytes % (1024ULL * 1024ULL * 1024ULL)) * 10ULL / (1024ULL * 1024ULL * 1024ULL);
    } else if (bytes >= 1024ULL * 1024ULL) {
        unit = "MB";
        whole = bytes / (1024ULL * 1024ULL);
        frac = (bytes % (1024ULL * 1024ULL)) * 10ULL / (1024ULL * 1024ULL);
    } else if (bytes >= 1024ULL) {
        unit = "KB";
        whole = bytes / 1024ULL;
        frac = (bytes % 1024ULL) * 10ULL / 1024ULL;
    }

    if (frac > 0 && bytes >= 1024ULL) {
        snprintf(buf, buf_size, "%"PRIu64".%"PRIu64" %s", whole, frac, unit);
    } else {
        snprintf(buf, buf_size, "%"PRIu64" %s", whole, unit);
    }
}

static void settings_create_storage_row(lv_obj_t *parent, const char *title, const char *value)
{
    lv_obj_t *row = lv_obj_create(parent);
    lv_obj_set_size(row, SETTINGS_CONTAINER_WIDTH - 24, 54);
    lv_obj_set_style_radius(row, 12, 0);
    lv_obj_set_style_bg_color(row, lv_color_hex(0x1C1C1E), 0);
    lv_obj_set_style_bg_opa(row, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(row, 0, 0);
    lv_obj_set_style_pad_left(row, 14, 0);
    lv_obj_set_style_pad_right(row, 14, 0);
    lv_obj_clear_flag(row, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *title_label = lv_label_create(row);
    lv_label_set_text(title_label, title);
    lv_obj_set_style_text_color(title_label, lv_color_hex(0xFFFFFF), 0);
    lv_obj_set_style_text_font(title_label, &ui_font_Subtitle, 0);
    lv_obj_align(title_label, LV_ALIGN_LEFT_MID, 0, -10);

    lv_obj_t *value_label = lv_label_create(row);
    lv_label_set_text(value_label, value);
    lv_obj_set_width(value_label, SETTINGS_CONTAINER_WIDTH - 52);
    lv_label_set_long_mode(value_label, LV_LABEL_LONG_DOT);
    lv_obj_set_style_text_color(value_label, lv_color_hex(0x9A9A9A), 0);
    lv_obj_set_style_text_font(value_label, &lv_font_montserrat_14, 0);
    lv_obj_align(value_label, LV_ALIGN_LEFT_MID, 0, 12);
}

static void settings_populate_storage_metrics(lv_obj_t *parent)
{
    char used[24];
    char total[24];
    char line[72];

    uint64_t internal_total = heap_caps_get_total_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    uint64_t internal_free = heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    settings_format_bytes(used, sizeof(used), internal_total - internal_free);
    settings_format_bytes(total, sizeof(total), internal_total);
    snprintf(line, sizeof(line), "%s used / %s total", used, total);
    settings_create_storage_row(parent, "RAM", line);

    uint64_t psram_total = heap_caps_get_total_size(MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    uint64_t psram_free = heap_caps_get_free_size(MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    settings_format_bytes(used, sizeof(used), psram_total > psram_free ? psram_total - psram_free : 0);
    settings_format_bytes(total, sizeof(total), psram_total);
    snprintf(line, sizeof(line), "%s used / %s total", used, total);
    settings_create_storage_row(parent, "PSRAM", line);

    uint32_t flash_size = 0;
    if (esp_flash_get_size(NULL, &flash_size) == ESP_OK) {
        settings_format_bytes(total, sizeof(total), flash_size);
        const esp_partition_t *running = esp_ota_get_running_partition();
        if (running != NULL) {
            settings_format_bytes(used, sizeof(used), running->size);
            snprintf(line, sizeof(line), "%s app slot / %s flash", used, total);
        } else {
            snprintf(line, sizeof(line), "%s flash", total);
        }
    } else {
        snprintf(line, sizeof(line), "Unavailable");
    }
    settings_create_storage_row(parent, "ROM", line);

    size_t assets_total = 0;
    size_t assets_used = 0;
    if (esp_spiffs_info("assets", &assets_total, &assets_used) == ESP_OK) {
        settings_format_bytes(used, sizeof(used), assets_used);
        settings_format_bytes(total, sizeof(total), assets_total);
        snprintf(line, sizeof(line), "%s used / %s total", used, total);
    } else {
        snprintf(line, sizeof(line), "Assets unavailable");
    }
    settings_create_storage_row(parent, "Assets", line);

    if (storage_service_mount_sd() == ESP_OK) {
        struct statvfs sd_stat = {0};
        if (statvfs("/sdcard", &sd_stat) == 0) {
            uint64_t sd_total = (uint64_t)sd_stat.f_blocks * sd_stat.f_frsize;
            uint64_t sd_free = (uint64_t)sd_stat.f_bfree * sd_stat.f_frsize;
            settings_format_bytes(used, sizeof(used), sd_total > sd_free ? sd_total - sd_free : 0);
            settings_format_bytes(total, sizeof(total), sd_total);
            snprintf(line, sizeof(line), "%s used / %s total", used, total);
        } else {
            snprintf(line, sizeof(line), "SD mounted, stats unavailable");
        }
    } else {
        snprintf(line, sizeof(line), "SD card unavailable");
    }
    settings_create_storage_row(parent, "SD Card", line);
}

static void settings_open_storage_view(void)
{
    if (!overlay_container) return;

    overlay_action = SETTINGS_ACTION_SYSTEM_STORAGE;
    lv_obj_clean(overlay_container);
    lv_obj_remove_flag(overlay_container, LV_OBJ_FLAG_HIDDEN);

    lv_obj_t *title = lv_label_create(overlay_container);
    lv_label_set_text(title, "Storage");
    lv_obj_set_style_text_color(title, lv_color_hex(0xFFFFFF), 0);
    lv_obj_set_style_text_font(title, &ui_font_Title, 0);
    lv_obj_align(title, LV_ALIGN_TOP_MID, 0, 28);

    lv_obj_t *metrics = lv_obj_create(overlay_container);
    lv_obj_set_size(metrics, SETTINGS_CONTAINER_WIDTH, 330);
    lv_obj_align(metrics, LV_ALIGN_TOP_MID, 0, 72);
    lv_obj_set_style_bg_opa(metrics, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(metrics, 0, 0);
    lv_obj_set_style_pad_all(metrics, 0, 0);
    lv_obj_set_style_pad_row(metrics, 8, 0);
    lv_obj_set_scroll_dir(metrics, LV_DIR_VER);
    lv_obj_set_scrollbar_mode(metrics, LV_SCROLLBAR_MODE_OFF);
    lv_obj_set_layout(metrics, LV_LAYOUT_FLEX);
    lv_obj_set_flex_flow(metrics, LV_FLEX_FLOW_COLUMN);
    settings_populate_storage_metrics(metrics);

    lv_obj_t *refresh_btn = lv_button_create(overlay_container);
    lv_obj_set_size(refresh_btn, 120, 44);
    lv_obj_align(refresh_btn, LV_ALIGN_BOTTOM_LEFT, 62, -34);
    lv_obj_set_style_radius(refresh_btn, 22, 0);
    lv_obj_set_style_bg_color(refresh_btn, lv_color_hex(0x00C7BE), 0);
    lv_obj_set_style_border_width(refresh_btn, 0, 0);
    lv_obj_add_event_cb(refresh_btn, storage_refresh_cb, LV_EVENT_CLICKED, NULL);

    lv_obj_t *refresh_label = lv_label_create(refresh_btn);
    lv_label_set_text(refresh_label, "Refresh");
    lv_obj_set_style_text_color(refresh_label, lv_color_hex(0xFFFFFF), 0);
    lv_obj_set_style_text_font(refresh_label, &ui_font_Title, 0);
    lv_obj_center(refresh_label);

    lv_obj_t *done_btn = lv_button_create(overlay_container);
    lv_obj_set_size(done_btn, 120, 44);
    lv_obj_align(done_btn, LV_ALIGN_BOTTOM_RIGHT, -62, -34);
    lv_obj_set_style_radius(done_btn, 22, 0);
    lv_obj_set_style_bg_color(done_btn, lv_color_hex(0x2C2C2E), 0);
    lv_obj_set_style_border_width(done_btn, 0, 0);
    lv_obj_add_event_cb(done_btn, overlay_close_cb, LV_EVENT_CLICKED, NULL);

    lv_obj_t *done_label = lv_label_create(done_btn);
    lv_label_set_text(done_label, "Done");
    lv_obj_set_style_text_color(done_label, lv_color_hex(0xFFFFFF), 0);
    lv_obj_set_style_text_font(done_label, &ui_font_Title, 0);
    lv_obj_center(done_label);
}

static void storage_refresh_cb(lv_event_t *e)
{
    (void)e;
    settings_show_osd("Storage refreshed");
    settings_handle_action(SETTINGS_ACTION_SYSTEM_STORAGE);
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
    lv_obj_set_style_pad_row(settings_container, SETTINGS_ITEM_GAP, 0);
}

static void settings_bitmap_render_event_cb(lv_event_t *event)
{
    if (lv_screen_active() != screen) {
        return;
    }
    if (lv_event_get_code(event) == LV_EVENT_RENDER_READY) {
        ui_manager_end_cached_frame();
        settings_scroll_pending = false;
        return;
    }
    if (settings_list_image == NULL ||
        (!settings_scroll_pending && !lv_obj_is_scrolling(settings_container)) ||
        lv_obj_get_style_translate_x(settings_container, LV_PART_MAIN) != 0 ||
        !lv_obj_has_flag(overlay_container, LV_OBJ_FLAG_HIDDEN) || !lv_obj_has_flag(osd_bg, LV_OBJ_FLAG_HIDDEN)) {
        return;
    }
    const uint32_t count = lv_obj_get_child_count(settings_cached_list);
    for (uint32_t i = 0; i < count; ++i) {
        if (lv_obj_has_state(lv_obj_get_child(settings_cached_list, (int32_t)i), LV_STATE_PRESSED)) {
            return;
        }
    }
    ui_manager_begin_cached_frame(settings_list_image, &settings_list_bitmap, settings_container);
}

static void settings_cache_main_list(lv_obj_t *list, size_t count, uint32_t height)
{
    const uint32_t width = SETTINGS_CONTAINER_WIDTH;
    const uint32_t stride = lv_draw_buf_width_to_stride(width, LV_COLOR_FORMAT_RGB565);
    const uint32_t bytes = stride * height;
    const int64_t start_us = esp_timer_get_time();
    void *pixels = heap_caps_aligned_alloc(LV_DRAW_BUF_ALIGN, bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (pixels == NULL ||
        lv_draw_buf_init(&settings_list_bitmap, width, height, LV_COLOR_FORMAT_RGB565,
                         stride, pixels, bytes) != LV_RESULT_OK ||
        lv_snapshot_take_to_draw_buf(list, LV_COLOR_FORMAT_RGB565, &settings_list_bitmap) != LV_RESULT_OK) {
        heap_caps_free(pixels);
        settings_list_bitmap = (lv_draw_buf_t){0};
        return;
    }

    lv_obj_t *image = lv_image_create(settings_container);
    lv_obj_add_flag(image, LV_OBJ_FLAG_IGNORE_LAYOUT);
    lv_obj_remove_flag(image, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);
    lv_image_set_src(image, &settings_list_bitmap);
    if (lv_image_get_src(image) != &settings_list_bitmap) {
        lv_obj_delete(image);
        lv_image_cache_drop(&settings_list_bitmap);
        heap_caps_free(pixels);
        settings_list_bitmap = (lv_draw_buf_t){0};
        return;
    }
    lv_obj_align(image, LV_ALIGN_TOP_MID, 0, 0);
    lv_obj_move_to_index(image, 0);
    lv_obj_add_event_cb(image, ui_manager_skip_cached_strip, LV_EVENT_DRAW_MAIN | LV_EVENT_PREPROCESS, NULL);
    settings_list_image = image;
    settings_cached_list = list;
    lv_obj_set_style_bg_opa(list, LV_OPA_TRANSP, LV_PART_MAIN);
    for (size_t i = 0; i < count; ++i) {
        lv_obj_t *button = lv_obj_get_child(list, (int32_t)i);
        lv_obj_set_style_opa_layered(button, LV_OPA_TRANSP, LV_PART_MAIN);
        lv_obj_set_style_opa_layered(button, LV_OPA_COVER, LV_STATE_PRESSED);
    }
    ESP_LOGI("display_perf", "Settings list cache: rows=%u psram_bytes=%lu build_us=%lu",
             (unsigned int)count, (unsigned long)bytes, (unsigned long)(esp_timer_get_time() - start_us));
}

static void settings_cache_idle_cb(lv_timer_t *timer)
{
    if (lv_screen_active() != screen || lv_obj_is_scrolling(settings_container)) {
        return;
    }
    lv_obj_t *list = lv_timer_get_user_data(timer);
    lv_timer_delete(timer);
    settings_cache_timer = NULL;
    lv_obj_update_layout(list);
    settings_cache_main_list(list, lv_obj_get_child_count(list), (uint32_t)lv_obj_get_height(list));
}

static void settings_cache_scroll_cb(lv_event_t *event)
{
    (void)event;
    settings_scroll_pending = true;
    if (settings_cache_timer != NULL) {
        lv_timer_reset(settings_cache_timer);
    }
}

static void settings_show_items(settings_page_t page, const settings_item_t *items, size_t count)
{
    settings_begin_page(page);
    lv_obj_t *parent = settings_container;
    uint32_t list_height = 0;
    if (page == SETTINGS_MAIN && settings_active && count > 0) {
        list_height = count * SETTINGS_ITEM_HEIGHT + (count - 1) * SETTINGS_ITEM_GAP;
        parent = lv_obj_create(settings_container);
        lv_obj_remove_style_all(parent);
        lv_obj_set_size(parent, SETTINGS_CONTAINER_WIDTH, list_height);
        lv_obj_remove_flag(parent, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_set_style_bg_color(parent, lv_color_black(), LV_PART_MAIN);
        lv_obj_set_style_bg_opa(parent, LV_OPA_COVER, LV_PART_MAIN);
        lv_obj_set_flex_flow(parent, LV_FLEX_FLOW_COLUMN);
        lv_obj_set_style_pad_row(parent, SETTINGS_ITEM_GAP, 0);
    }
    for (size_t i = 0; i < count; ++i) {
        (void)settings_create_item(parent, &items[i]);
    }
    settings_animate_container();
    if (list_height > 0) {
        // Show live rows first. Generate the bitmap after navigation/scroll settles.
        settings_cache_timer = lv_timer_create(settings_cache_idle_cb, SETTINGS_CACHE_IDLE_MS, parent);
    }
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
    case SETTINGS_WIFI: settings_show_wifi(); break;
    case SETTINGS_BLUETOOTH: settings_show_bluetooth(); break;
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
    if (config->deep_sleep_timeout_ms < 1800000U) {
        config->deep_sleep_timeout_ms = 3600000U;
    }
}

static esp_err_t settings_apply_session_config(session_config_t *config)
{
    settings_normalize_session_config(config);
    return session_manager_set_config(config);
}

static void settings_apply_audio_preferences(void)
{
    audio_service_apply_saved_preferences();
}

static void settings_update_toggle_row(lv_obj_t *button, bool is_on, const char *subtitle)
{
    if (button == NULL) {
        return;
    }

    lv_obj_t *text_container = lv_obj_get_child(button, 1);
    if (text_container != NULL && subtitle != NULL) {
        lv_obj_t *subtitle_label = lv_obj_get_child(text_container, 1);
        if (subtitle_label != NULL) {
            lv_label_set_text(subtitle_label, subtitle);
        }
    }

    lv_obj_t *sw = lv_obj_get_child(button, 2);
    if (sw != NULL) {
        if (is_on) {
            lv_obj_add_state(sw, LV_STATE_CHECKED);
        } else {
            lv_obj_remove_state(sw, LV_STATE_CHECKED);
        }
    }
}

static void settings_show_current_page(void)
{
    switch (current_page) {
    case SETTINGS_DISPLAY: settings_show_display(); break;
    case SETTINGS_SOUND: settings_show_sound(); break;
    case SETTINGS_WIFI: settings_show_wifi(); break;
    case SETTINGS_BLUETOOTH: settings_show_bluetooth(); break;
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
    config.deep_sleep_timeout_ms = 3600000U;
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
    (void)wifi_service_set_enabled(true);
    (void)ble_service_set_enabled(true);
    (void)weather_service_set_enabled(false);
    (void)storage_manager_set_str(SETTINGS_KEY_WEATHER_PROVINCE, "");
    (void)storage_manager_set_str(SETTINGS_KEY_WEATHER_WARD, "");
    (void)weather_service_set_location("");
    settings_apply_audio_preferences();
}

static void settings_handle_action(settings_action_t action)
{
    session_config_t session_config = session_manager_get_config();
    bool refresh_page = true;

    switch (action) {
    // ── Sliders ──
    case SETTINGS_ACTION_DISPLAY_ACTIVE_BRIGHTNESS:
        settings_open_slider("Brightness", 10, 100,
                             session_config.active_brightness, action);
        return;
    case SETTINGS_ACTION_DISPLAY_DIM_BRIGHTNESS:
        settings_open_slider("Dim Brightness", 1, 30,
                             session_config.dim_brightness, action);
        return;
    case SETTINGS_ACTION_SOUND_VOLUME:
        settings_open_slider("Volume", 0, 100,
                             (int32_t)settings_get_pref_u32(SETTINGS_KEY_SOUND_VOLUME,
                                                            SETTINGS_DEFAULT_SOUND_VOLUME), action);
        return;
    case SETTINGS_ACTION_SOUND_MIC_GAIN:
        settings_open_slider("Mic Gain (dB)", 0, 36,
                             (int32_t)settings_get_pref_u32(SETTINGS_KEY_MIC_GAIN_DB,
                                                            SETTINGS_DEFAULT_MIC_GAIN_DB), action);
        return;

    // ── Rollers ──
    case SETTINGS_ACTION_DISPLAY_DIM_TIMEOUT: {
        static const uint32_t opts[] = {20000U, 30000U, 45000U, 60000U};
        settings_open_roller("Dim After", "20s\n30s\n45s\n60s",
                             opts, 4, session_config.dim_timeout_ms, action, 1000);
        return;
    }
    case SETTINGS_ACTION_DISPLAY_SLEEP_TIMEOUT: {
        static const uint32_t opts[] = {30000U, 45000U, 60000U, 90000U};
        settings_open_roller("Screen Off After", "30s\n45s\n60s\n90s",
                             opts, 4, session_config.sleep_timeout_ms, action, 1000);
        return;
    }
    case SETTINGS_ACTION_POWER_DEEP_SLEEP_TIMEOUT: {
        static const uint32_t opts[] = {1800000U, 3600000U, 5400000U, 7200000U, 14400000U};
        settings_open_roller("Hibernate After", "30 min\n60 min\n90 min\n120 min\n240 min",
                             opts, 5, session_config.deep_sleep_timeout_ms, action, 60000);
        return;
    }
    case SETTINGS_ACTION_SYSTEM_LANGUAGE: {
        static const uint32_t opts[] = {0U, 1U};
        settings_open_roller("Language", "English\nVietnamese",
                             opts, 2, settings_get_pref_u32(SETTINGS_KEY_LANGUAGE,
                                                            SETTINGS_DEFAULT_LANGUAGE),
                             action, 1);
        return;
    }

    // ── Toggles (with OSD) ──
    case SETTINGS_ACTION_SYSTEM_WEATHER_PROVINCE:
        settings_weather_load_provinces();
        settings_open_roller("Weather Province", weather_province_options,
                             weather_province_values, weather_province_count,
                             settings_weather_province_index(), action, 1);
        return;
    case SETTINGS_ACTION_SYSTEM_WEATHER_WARD: {
        const char *province = settings_weather_get_saved_province();
        if (!settings_weather_load_wards_for_province(province)) {
            settings_show_osd("Ward list unavailable");
            return;
        }
        settings_open_roller("Weather Ward", weather_ward_options,
                             weather_ward_values, weather_ward_count,
                             settings_weather_ward_index(), action, 1);
        return;
    }
    case SETTINGS_ACTION_SYSTEM_DATE_TIME:
        settings_open_datetime_editor();
        return;
    case SETTINGS_ACTION_SYSTEM_STORAGE:
        settings_open_storage_view();
        return;
    case SETTINGS_ACTION_SOUND_BOOT: {
        uint32_t next = !settings_get_pref_u32(SETTINGS_KEY_BOOT_SOUND, SETTINGS_DEFAULT_BOOT_SOUND);
        settings_set_pref_u32(SETTINGS_KEY_BOOT_SOUND, next);
        settings_show_osd("Boot Sound: %s", next ? "On" : "Off");
        refresh_page = false;
        break;
    }
    case SETTINGS_ACTION_SOUND_TOUCH: {
        uint32_t next = !settings_get_pref_u32(SETTINGS_KEY_TOUCH_SOUND, SETTINGS_DEFAULT_TOUCH_SOUND);
        settings_set_pref_u32(SETTINGS_KEY_TOUCH_SOUND, next);
        settings_show_osd("Touch Sound: %s", next ? "On" : "Off");
        refresh_page = false;
        break;
    }
    case SETTINGS_ACTION_SOUND_SILENT: {
        const uint32_t enabled = !settings_get_pref_u32(SETTINGS_KEY_SILENT_MODE,
                                                        SETTINGS_DEFAULT_SILENT_MODE);
        settings_set_pref_u32(SETTINGS_KEY_SILENT_MODE, enabled);
        (void)audio_service_set_volume(enabled ? 0.0f :
                                       (float)settings_get_pref_u32(SETTINGS_KEY_SOUND_VOLUME,
                                                                    SETTINGS_DEFAULT_SOUND_VOLUME));
        settings_show_osd("Silent Mode: %s", enabled ? "On" : "Off");
        refresh_page = false;
        break;
    }
    case SETTINGS_ACTION_SYSTEM_DEVELOPER_MODE: {
        uint32_t next = !settings_get_pref_u32(SETTINGS_KEY_DEVELOPER_MODE, SETTINGS_DEFAULT_DEVELOPER_MODE);
        settings_set_pref_u32(SETTINGS_KEY_DEVELOPER_MODE, next);
        settings_show_osd("Developer: %s", next ? "On" : "Off");
        refresh_page = false;
        break;
    }

    // ── Buttons ──
    case SETTINGS_ACTION_SYSTEM_WEATHER_ENABLED: {
        const bool next = !weather_service_is_enabled();
        if (next && !wifi_service_is_enabled()) {
            (void)weather_service_set_enabled(false);
            settings_show_osd("Enable Wi-Fi first");
        } else {
            esp_err_t err = weather_service_set_enabled(next);
            if (err == ESP_OK) {
                if (next) {
                    (void)service_manager_start("weather");
                    (void)weather_service_refresh_async();
                } else {
                    (void)service_manager_stop("weather");
                }
                settings_show_osd("Weather: %s", next ? "On" : "Off");
            } else {
                settings_show_osd("Weather change failed");
            }
        }
        refresh_page = false;
        break;
    }
    case SETTINGS_ACTION_POWER_RESTART:
        esp_restart();
        break;
    case SETTINGS_ACTION_POWER_SHUTDOWN:
        (void)session_manager_request_power_off();
        break;
    case SETTINGS_ACTION_SYSTEM_FACTORY_RESET:
        settings_restore_defaults();
        settings_show_osd("Defaults restored");
        break;
    case SETTINGS_ACTION_SYSTEM_OPEN_WATCHFACE:
        (void)app_manager_open(APP_ID_WATCHFACE, NULL);
        return;
    case SETTINGS_ACTION_SYSTEM_UPDATE:
        (void)app_manager_open(APP_ID_OTA, NULL);
        return;
    case SETTINGS_ACTION_NONE:
    default:
        break;
    }

    if (refresh_page) {
        settings_show_current_page();
    }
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

    if (item->interact != SETTINGS_INTERACT_TOGGLE) {
        return;
    }

    lv_obj_t *button = lv_event_get_target(event);
    switch (item->action) {
    case SETTINGS_ACTION_SOUND_BOOT:
        settings_update_toggle_row(
            button,
            settings_get_pref_u32(SETTINGS_KEY_BOOT_SOUND, SETTINGS_DEFAULT_BOOT_SOUND) != 0U,
            settings_get_pref_u32(SETTINGS_KEY_BOOT_SOUND, SETTINGS_DEFAULT_BOOT_SOUND) != 0U ? "On" : "Off");
        break;
    case SETTINGS_ACTION_SOUND_TOUCH:
        settings_update_toggle_row(
            button,
            settings_get_pref_u32(SETTINGS_KEY_TOUCH_SOUND, SETTINGS_DEFAULT_TOUCH_SOUND) != 0U,
            settings_get_pref_u32(SETTINGS_KEY_TOUCH_SOUND, SETTINGS_DEFAULT_TOUCH_SOUND) != 0U ? "On" : "Off");
        break;
    case SETTINGS_ACTION_SOUND_SILENT:
        settings_update_toggle_row(
            button,
            settings_get_pref_u32(SETTINGS_KEY_SILENT_MODE, SETTINGS_DEFAULT_SILENT_MODE) != 0U,
            settings_get_pref_u32(SETTINGS_KEY_SILENT_MODE, SETTINGS_DEFAULT_SILENT_MODE) != 0U ? "On" : "Off");
        break;
    case SETTINGS_ACTION_SYSTEM_DEVELOPER_MODE:
        settings_update_toggle_row(
            button,
            settings_get_pref_u32(SETTINGS_KEY_DEVELOPER_MODE, SETTINGS_DEFAULT_DEVELOPER_MODE) != 0U,
            settings_get_pref_u32(SETTINGS_KEY_DEVELOPER_MODE,
                                  SETTINGS_DEFAULT_DEVELOPER_MODE) != 0U ? "On" : "Off");
        break;
    case SETTINGS_ACTION_SYSTEM_WEATHER_ENABLED:
        settings_update_toggle_row(
            button,
            weather_service_is_enabled(),
            weather_service_is_enabled() ? "On" : "Off");
        break;
    default:
        break;
    }
}

static void settings_append_option(char *buffer, size_t buffer_size, const char *option)
{
    size_t used = strlen(buffer);
    if (used > 0 && used + 1 < buffer_size) {
        buffer[used++] = '\n';
        buffer[used] = '\0';
    }
    if (used + 1 < buffer_size) {
        snprintf(buffer + used, buffer_size - used, "%s", option);
    }
}

static bool settings_parse_location_csv_line(const char *line, char *province_code,
                                             size_t province_code_size, char *province,
                                             size_t province_size, char *ward_code,
                                             size_t ward_code_size, char *ward,
                                             size_t ward_size)
{
    if (line == NULL || province_code == NULL || province == NULL ||
        ward_code == NULL || ward == NULL) {
        return false;
    }

    char copy[160];
    snprintf(copy, sizeof(copy), "%s", line);
    char *nl = strpbrk(copy, "\r\n");
    if (nl != NULL) {
        *nl = '\0';
    }

    char *p1 = strchr(copy, ',');
    if (p1 == NULL) return false;
    *p1++ = '\0';
    char *p2 = strchr(p1, ',');
    if (p2 == NULL) return false;
    *p2++ = '\0';
    char *p3 = strchr(p2, ',');
    if (p3 == NULL) return false;
    *p3++ = '\0';

    snprintf(province_code, province_code_size, "%s", copy);
    snprintf(province, province_size, "%s", p1);
    snprintf(ward_code, ward_code_size, "%s", p2);
    snprintf(ward, ward_size, "%s", p3);
    return province_code[0] != '\0' && province[0] != '\0' &&
           ward_code[0] != '\0' && ward[0] != '\0';
}

static void settings_weather_load_fallback_provinces(void)
{
    const size_t count = sizeof(weather_vn_fallback_provinces) / sizeof(weather_vn_fallback_provinces[0]);
    weather_province_count = count > SETTINGS_WEATHER_MAX_PROVINCES
                                 ? SETTINGS_WEATHER_MAX_PROVINCES
                                 : count;
    weather_province_options[0] = '\0';
    for (size_t i = 0; i < weather_province_count; ++i) {
        snprintf(weather_province_codes[i], sizeof(weather_province_codes[i]), "%02u", (unsigned)i);
        snprintf(weather_province_names[i], sizeof(weather_province_names[i]), "%s",
                 weather_vn_fallback_provinces[i]);
        weather_province_values[i] = (uint32_t)i;
        settings_append_option(weather_province_options, sizeof(weather_province_options),
                               weather_province_names[i]);
    }
    weather_provinces_loaded = true;
}

static void settings_weather_load_provinces(void)
{
    if (weather_provinces_loaded) {
        return;
    }

    FILE *file = fopen(SETTINGS_WEATHER_LOCATION_FILE, "r");
    if (file == NULL) {
        settings_weather_load_fallback_provinces();
        return;
    }

    weather_province_count = 0;
    weather_province_options[0] = '\0';

    char line[160];
    bool first = true;
    while (fgets(line, sizeof(line), file) != NULL) {
        if (first) {
            first = false;
            continue;
        }

        char province_code[3] = {0};
        char province[SETTINGS_WEATHER_PROVINCE_LEN] = {0};
        char ward_code[6] = {0};
        char ward[SETTINGS_WEATHER_WARD_LEN] = {0};
        if (!settings_parse_location_csv_line(line, province_code, sizeof(province_code),
                                              province, sizeof(province), ward_code,
                                              sizeof(ward_code), ward, sizeof(ward))) {
            continue;
        }

        bool exists = false;
        for (size_t i = 0; i < weather_province_count; ++i) {
            if (strcmp(weather_province_codes[i], province_code) == 0) {
                exists = true;
                break;
            }
        }
        if (exists || weather_province_count >= SETTINGS_WEATHER_MAX_PROVINCES) {
            continue;
        }

        snprintf(weather_province_codes[weather_province_count],
                 sizeof(weather_province_codes[weather_province_count]), "%s", province_code);
        snprintf(weather_province_names[weather_province_count],
                 sizeof(weather_province_names[weather_province_count]), "%s", province);
        weather_province_values[weather_province_count] = (uint32_t)weather_province_count;
        settings_append_option(weather_province_options, sizeof(weather_province_options), province);
        weather_province_count++;
    }
    fclose(file);

    if (weather_province_count == 0) {
        settings_weather_load_fallback_provinces();
    } else {
        weather_provinces_loaded = true;
    }
}

static const char *settings_weather_get_saved_province(void)
{
    settings_weather_load_provinces();
    if (storage_manager_get_str(SETTINGS_KEY_WEATHER_PROVINCE, weather_selected_province,
                                sizeof(weather_selected_province)) != ESP_OK ||
        weather_selected_province[0] == '\0') {
        snprintf(weather_selected_province, sizeof(weather_selected_province), "%s",
                 weather_province_count > 0 ? weather_province_names[0] : "Ha Noi");
    }
    return weather_selected_province;
}

static const char *settings_weather_get_saved_ward(void)
{
    if (storage_manager_get_str(SETTINGS_KEY_WEATHER_WARD, weather_selected_ward,
                                sizeof(weather_selected_ward)) != ESP_OK) {
        weather_selected_ward[0] = '\0';
    }
    return weather_selected_ward;
}

static uint32_t settings_weather_province_index(void)
{
    const char *province = settings_weather_get_saved_province();
    for (size_t i = 0; i < weather_province_count; ++i) {
        if (strcmp(weather_province_names[i], province) == 0) {
            return (uint32_t)i;
        }
    }
    return 0U;
}

static bool settings_weather_load_wards_for_province(const char *province)
{
    settings_weather_load_provinces();
    weather_ward_count = 0;
    weather_ward_options[0] = '\0';

    FILE *file = fopen(SETTINGS_WEATHER_LOCATION_FILE, "r");
    if (file == NULL || province == NULL || province[0] == '\0') {
        if (file != NULL) fclose(file);
        return false;
    }

    char line[160];
    bool first = true;
    while (fgets(line, sizeof(line), file) != NULL) {
        if (first) {
            first = false;
            continue;
        }

        char province_code[3] = {0};
        char csv_province[SETTINGS_WEATHER_PROVINCE_LEN] = {0};
        char ward_code[6] = {0};
        char ward[SETTINGS_WEATHER_WARD_LEN] = {0};
        if (!settings_parse_location_csv_line(line, province_code, sizeof(province_code),
                                              csv_province, sizeof(csv_province),
                                              ward_code, sizeof(ward_code), ward, sizeof(ward))) {
            continue;
        }
        if (strcmp(csv_province, province) != 0) {
            continue;
        }
        if (weather_ward_count >= SETTINGS_WEATHER_MAX_WARDS) {
            break;
        }

        snprintf(weather_ward_names[weather_ward_count],
                 sizeof(weather_ward_names[weather_ward_count]), "%s", ward);
        weather_ward_values[weather_ward_count] = (uint32_t)weather_ward_count;
        settings_append_option(weather_ward_options, sizeof(weather_ward_options), ward);
        weather_ward_count++;
    }
    fclose(file);
    return weather_ward_count > 0;
}

static uint32_t settings_weather_ward_index(void)
{
    const char *ward = settings_weather_get_saved_ward();
    for (size_t i = 0; i < weather_ward_count; ++i) {
        if (strcmp(weather_ward_names[i], ward) == 0) {
            return (uint32_t)i;
        }
    }
    return 0U;
}

static void settings_weather_apply_location(const char *province, const char *ward)
{
    char location[128];
    if (ward != NULL && ward[0] != '\0') {
        snprintf(location, sizeof(location), "%s, %s, Vietnam", ward, province);
    } else {
        snprintf(location, sizeof(location), "%s, Vietnam", province);
    }
    (void)weather_service_set_location(location);
    (void)weather_service_refresh_async();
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
    const bool weather_enabled = weather_service_is_enabled();
    const bool wifi_enabled = wifi_service_is_enabled();
    platform_datetime_t datetime = {0};
    if (time_service_get(&datetime) == ESP_OK) {
        snprintf(system_time_value, sizeof(system_time_value), "%02u/%02u/%04u %02u:%02u",
                 datetime.day, datetime.month, (unsigned)datetime.year,
                 datetime.hour, datetime.minute);
    } else {
        snprintf(system_time_value, sizeof(system_time_value), "RTC unavailable");
    }

    weather_snapshot_t weather = {0};
    if (weather_service_get_snapshot(&weather) == ESP_OK) {
        if (weather.location[0] != '\0') {
            settings_format_weather_value(system_weather_value, sizeof(system_weather_value),
                                          &weather);
        } else {
            snprintf(system_weather_value, sizeof(system_weather_value), "Set location");
        }
    } else {
        snprintf(system_weather_value, sizeof(system_weather_value), "Weather unavailable");
    }

    if (!weather_enabled) {
        snprintf(system_weather_status, sizeof(system_weather_status), "Off");
        if (weather_service_get_location()[0] != '\0') {
            snprintf(system_weather_value, sizeof(system_weather_value), "%.48s",
                     weather_service_get_location());
        }
    } else if (!wifi_enabled) {
        snprintf(system_weather_status, sizeof(system_weather_status), "Wi-Fi required");
    } else if (!wifi_service_is_connected()) {
        snprintf(system_weather_status, sizeof(system_weather_status), "Wi-Fi connecting");
    } else if (weather.state == WEATHER_STATE_READY) {
        char temperature[16];
        settings_format_temperature(temperature, sizeof(temperature), weather.temperature_c);
        snprintf(system_weather_status, sizeof(system_weather_status), "%s %.24s",
                 temperature, weather.condition);
    } else if (weather.state == WEATHER_STATE_LOADING) {
        snprintf(system_weather_status, sizeof(system_weather_status), "Updating...");
    } else if (weather.state == WEATHER_STATE_ERROR) {
        snprintf(system_weather_status, sizeof(system_weather_status), "%.24s",
                 weather.condition[0] != '\0' ? weather.condition : "Weather error");
    } else if (strcmp(weather.condition, "Off") == 0) {
        snprintf(system_weather_status, sizeof(system_weather_status), "On");
    } else {
        snprintf(system_weather_status, sizeof(system_weather_status), "%.24s",
                 weather.condition[0] != '\0' ? weather.condition : "On");
    }

    snprintf(system_weather_province_value, sizeof(system_weather_province_value), "%s",
             settings_weather_get_saved_province());
    const char *saved_ward = settings_weather_get_saved_ward();
    snprintf(system_weather_ward_value, sizeof(system_weather_ward_value), "%s",
             saved_ward[0] != '\0' ? saved_ward : "Select ward");

    snprintf(system_language_value, sizeof(system_language_value), "%s",
             settings_language_name(settings_get_pref_u32(SETTINGS_KEY_LANGUAGE,
                                                          SETTINGS_DEFAULT_LANGUAGE)));

    const storage_manager_status_t *storage = storage_manager_status();
    snprintf(system_storage_value, sizeof(system_storage_value), "%s / %s",
             storage->nvs_ready ? "Ready" : "NVS off",
             storage->assets_ready ? "Tap for details" : "Assets off");

    snprintf(system_dev_value, sizeof(system_dev_value), "%s",
             settings_get_pref_u32(SETTINGS_KEY_DEVELOPER_MODE,
                                   SETTINGS_DEFAULT_DEVELOPER_MODE) ? "On" : "Off");
}

static void settings_format_temperature(char *buf, size_t buf_size, float temperature_c)
{
    int temp_x10 = (int)(temperature_c * 10.0f +
                         (temperature_c >= 0.0f ? 0.5f : -0.5f));
    int abs_x10 = temp_x10 < 0 ? -temp_x10 : temp_x10;
    int whole = abs_x10 / 10;
    int frac = abs_x10 % 10;
    snprintf(buf, buf_size, "%s%d.%dC", temp_x10 < 0 ? "-" : "", whole, frac);
}

static void settings_format_weather_value(char *buf, size_t buf_size,
                                          const weather_snapshot_t *weather)
{
    char temperature[16];
    settings_format_temperature(temperature, sizeof(temperature), weather->temperature_c);

    if (weather->state == WEATHER_STATE_READY) {
        snprintf(buf, buf_size, "%.48s %s", weather->location, temperature);
    } else if (weather->state == WEATHER_STATE_LOADING) {
        snprintf(buf, buf_size, "%.48s updating...", weather->location);
    } else {
        snprintf(buf, buf_size, "%.48s %.24s", weather->location,
                 weather->condition[0] != '\0' ? weather->condition : "On");
    }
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

static bool settings_wifi_events_subscribed = false;
static bool settings_weather_events_subscribed = false;
static bool text_input_is_ble_name = false;
static bool text_input_is_weather_location = false;
static lv_obj_t *input_textarea = NULL;
static char pending_wifi_ssid[33] = {0};
static wifi_scan_result_t wifi_scan_results[WIFI_SERVICE_MAX_SCAN_RESULTS];
static size_t wifi_scan_count = 0;
static bool wifi_scan_in_progress = false;

static void text_input_event_cb(lv_event_t *e)
{
    lv_event_code_t code = lv_event_get_code(e);
    lv_obj_t *ta = (lv_obj_t *)lv_event_get_user_data(e);
    if (code == LV_EVENT_READY) {
        const char *txt = lv_textarea_get_text(ta);
        if (text_input_is_ble_name) {
            ble_service_set_device_name(txt);
            settings_show_osd("BLE Name Saved");
        } else if (text_input_is_weather_location) {
            weather_service_set_location(txt);
            weather_service_refresh_async();
            settings_show_osd("Weather Location Saved");
        } else {
            wifi_service_connect(pending_wifi_ssid, txt);
            settings_show_osd("Connecting...");
        }
        lv_obj_add_flag(overlay_container, LV_OBJ_FLAG_HIDDEN);
        settings_show_current_page();
    } else if (code == LV_EVENT_CANCEL) {
        lv_obj_add_flag(overlay_container, LV_OBJ_FLAG_HIDDEN);
        settings_show_current_page();
    }
}

static void settings_open_text_input(const char *title, const char *default_text, bool password,
                                     bool is_ble, bool is_weather)
{
    if (!overlay_container) return;
    lv_obj_clean(overlay_container);
    lv_obj_remove_flag(overlay_container, LV_OBJ_FLAG_HIDDEN);

    text_input_is_ble_name = is_ble;
    text_input_is_weather_location = is_weather;

    // Title
    lv_obj_t *lbl = lv_label_create(overlay_container);
    lv_label_set_text(lbl, title);
    lv_obj_set_style_text_color(lbl, lv_color_hex(0xFFFFFF), 0);
    lv_obj_set_style_text_font(lbl, &ui_font_Title, 0);
    lv_obj_align(lbl, LV_ALIGN_TOP_MID, 0, 15);

    // Text Area
    input_textarea = lv_textarea_create(overlay_container);
    lv_textarea_set_text(input_textarea, default_text ? default_text : "");
    lv_textarea_set_password_mode(input_textarea, password);
    lv_textarea_set_one_line(input_textarea, true);
    lv_obj_set_width(input_textarea, SETTINGS_CONTAINER_WIDTH - 20);
    lv_obj_align(input_textarea, LV_ALIGN_TOP_MID, 0, 50);

    // Keyboard
    lv_obj_t *kb = lv_keyboard_create(overlay_container);
    lv_obj_set_size(kb, SETTINGS_CONTAINER_WIDTH, 200);
    lv_obj_align(kb, LV_ALIGN_BOTTOM_MID, 0, -10);
    lv_keyboard_set_textarea(kb, input_textarea);
    lv_obj_add_event_cb(kb, text_input_event_cb, LV_EVENT_ALL, input_textarea);
}

static void wifi_toggle_event_cb(lv_event_t *e)
{
    lv_obj_t *obj = lv_event_get_target(e);
    bool state = lv_obj_has_state(obj, LV_STATE_CHECKED);
    ui_sound_try_play_tap();
    if (state) {
        wifi_service_set_enabled(true);
        service_manager_start("wifi");
        settings_show_osd("Wi-Fi Switched On");
    } else {
        (void)weather_service_set_enabled(false);
        (void)service_manager_stop("weather");
        wifi_service_set_enabled(false);
        service_manager_stop("wifi");
        settings_show_osd("Wi-Fi Switched Off");
    }
    settings_show_wifi();
}

static void wifi_connect_row_cb(lv_event_t *e)
{
    const char *ssid = (const char *)lv_event_get_user_data(e);
    if (ssid == NULL) return;
    ui_sound_try_play_tap();
    strncpy(pending_wifi_ssid, ssid, sizeof(pending_wifi_ssid) - 1);
    pending_wifi_ssid[sizeof(pending_wifi_ssid) - 1] = '\0';
        settings_open_text_input("Enter Password", "", true, false, false);
}

static void wifi_disconnect_cb(lv_event_t *e)
{
    (void)e;
    ui_sound_try_play_tap();
    wifi_service_forget_saved_network();
    settings_show_osd("Disconnecting...");
    settings_show_wifi();
}

static void wifi_scan_cb(lv_event_t *e)
{
    (void)e;
    ui_sound_try_play_tap();
    wifi_service_scan_async();
    settings_show_osd("Scanning...");
}

static void settings_show_wifi(void)
{
    settings_begin_page(SETTINGS_WIFI);

    bool wifi_enabled = wifi_service_is_enabled();

    lv_obj_t *toggle_row = lv_obj_create(settings_container);
    lv_obj_set_size(toggle_row, SETTINGS_CONTAINER_WIDTH, SETTINGS_ITEM_HEIGHT);
    lv_obj_set_style_radius(toggle_row, SETTINGS_ITEM_RADIUS, 0);
    lv_obj_set_style_bg_color(toggle_row, lv_color_hex(0x1C1C1E), 0);
    lv_obj_set_style_border_width(toggle_row, 0, 0);
    lv_obj_clear_flag(toggle_row, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *lbl = lv_label_create(toggle_row);
    lv_label_set_text(lbl, "Wi-Fi");
    lv_obj_set_style_text_color(lbl, lv_color_hex(0xFFFFFF), 0);
    lv_obj_set_style_text_font(lbl, &ui_font_Title, 0);
    lv_obj_align(lbl, LV_ALIGN_LEFT_MID, 16, 0);

    lv_obj_t *sw = lv_switch_create(toggle_row);
    lv_obj_align(sw, LV_ALIGN_RIGHT_MID, -16, 0);
    lv_obj_set_style_bg_color(sw, lv_color_hex(0x007AFF), LV_PART_INDICATOR);
    if (wifi_enabled) {
        lv_obj_add_state(sw, LV_STATE_CHECKED);
    } else {
        lv_obj_remove_state(sw, LV_STATE_CHECKED);
    }
    lv_obj_add_event_cb(sw, wifi_toggle_event_cb, LV_EVENT_VALUE_CHANGED, NULL);

    if (wifi_enabled) {
        if (wifi_service_is_connected()) {
            const char *connected_ssid = wifi_service_get_connected_ssid();
            char conn_lbl_text[64];
            snprintf(conn_lbl_text, sizeof(conn_lbl_text), "%s", connected_ssid ? connected_ssid : "Connected");

            lv_obj_t *conn_row = lv_obj_create(settings_container);
            lv_obj_set_size(conn_row, SETTINGS_CONTAINER_WIDTH, SETTINGS_ITEM_HEIGHT);
            lv_obj_set_style_radius(conn_row, SETTINGS_ITEM_RADIUS, 0);
            lv_obj_set_style_bg_color(conn_row, lv_color_hex(0x1C1C1E), 0);
            lv_obj_set_style_border_width(conn_row, 0, 0);
            lv_obj_clear_flag(conn_row, LV_OBJ_FLAG_SCROLLABLE);

            lv_obj_t *lbl_conn = lv_label_create(conn_row);
            lv_label_set_text(lbl_conn, conn_lbl_text);
            lv_obj_set_style_text_color(lbl_conn, lv_color_hex(0x30D158), 0);
            lv_obj_set_style_text_font(lbl_conn, &ui_font_Subtitle, 0);
            lv_obj_align(lbl_conn, LV_ALIGN_LEFT_MID, 16, 0);

            lv_obj_t *disc_btn = lv_button_create(conn_row);
            lv_obj_set_size(disc_btn, 80, 36);
            lv_obj_align(disc_btn, LV_ALIGN_RIGHT_MID, -16, 0);
            lv_obj_set_style_bg_color(disc_btn, lv_color_hex(0xFF3B30), 0);
            lv_obj_add_event_cb(disc_btn, wifi_disconnect_cb, LV_EVENT_CLICKED, NULL);

            lv_obj_t *disc_lbl = lv_label_create(disc_btn);
            lv_label_set_text(disc_lbl, "Forget");
            lv_obj_center(disc_lbl);
        }

        lv_obj_t *scan_row = lv_obj_create(settings_container);
        lv_obj_set_size(scan_row, SETTINGS_CONTAINER_WIDTH, SETTINGS_ITEM_HEIGHT);
        lv_obj_set_style_radius(scan_row, SETTINGS_ITEM_RADIUS, 0);
        lv_obj_set_style_bg_color(scan_row, lv_color_hex(0x1C1C1E), 0);
        lv_obj_set_style_border_width(scan_row, 0, 0);
        lv_obj_clear_flag(scan_row, LV_OBJ_FLAG_SCROLLABLE);

        lv_obj_t *scan_btn = lv_button_create(scan_row);
        lv_obj_set_size(scan_btn, SETTINGS_CONTAINER_WIDTH - 32, 40);
        lv_obj_center(scan_btn);
        lv_obj_set_style_bg_color(scan_btn, lv_color_hex(0x007AFF), 0);
        lv_obj_add_event_cb(scan_btn, wifi_scan_cb, LV_EVENT_CLICKED, NULL);

        lv_obj_t *scan_lbl = lv_label_create(scan_btn);
        lv_label_set_text(scan_lbl, "Scan Networks");
        lv_obj_center(scan_lbl);

        for (size_t i = 0; i < wifi_scan_count; ++i) {
            lv_obj_t *net_row = lv_obj_create(settings_container);
            lv_obj_set_size(net_row, SETTINGS_CONTAINER_WIDTH, SETTINGS_ITEM_HEIGHT);
            lv_obj_set_style_radius(net_row, SETTINGS_ITEM_RADIUS, 0);
            lv_obj_set_style_bg_color(net_row, lv_color_hex(0x1C1C1E), 0);
            lv_obj_set_style_border_width(net_row, 0, 0);
            lv_obj_clear_flag(net_row, LV_OBJ_FLAG_SCROLLABLE);
            lv_obj_add_flag(net_row, LV_OBJ_FLAG_CLICKABLE);

            static char net_ssids[WIFI_SERVICE_MAX_SCAN_RESULTS][33];
            strncpy(net_ssids[i], wifi_scan_results[i].ssid, 32);
            net_ssids[i][32] = '\0';
            lv_obj_add_event_cb(net_row, wifi_connect_row_cb, LV_EVENT_CLICKED, net_ssids[i]);

            lv_obj_t *net_lbl = lv_label_create(net_row);
            lv_label_set_text(net_lbl, wifi_scan_results[i].ssid);
            lv_obj_set_style_text_color(net_lbl, lv_color_hex(0xFFFFFF), 0);
            lv_obj_set_style_text_font(net_lbl, &ui_font_Title, 0);
            lv_obj_align(net_lbl, LV_ALIGN_LEFT_MID, 16, 0);

            lv_obj_t *rssi_lbl = lv_label_create(net_row);
            char rssi_str[32];
            snprintf(rssi_str, sizeof(rssi_str), "%d dBm %s", wifi_scan_results[i].rssi,
                     wifi_scan_results[i].secure ? " (Secure)" : "");
            lv_label_set_text(rssi_lbl, rssi_str);
            lv_obj_set_style_text_color(rssi_lbl, lv_color_hex(0x8E8E93), 0);
            lv_obj_set_style_text_font(rssi_lbl, &ui_font_Subtitle, 0);
            lv_obj_align(rssi_lbl, LV_ALIGN_RIGHT_MID, -16, 0);
        }
    }

    settings_animate_container();
}

static void ble_toggle_event_cb(lv_event_t *e)
{
    lv_obj_t *obj = lv_event_get_target(e);
    bool state = lv_obj_has_state(obj, LV_STATE_CHECKED);
    ui_sound_try_play_tap();
    if (state) {
        ble_service_set_enabled(true);
        settings_show_osd("Bluetooth Enabled");
    } else {
        ble_service_set_enabled(false);
        settings_show_osd("Bluetooth Disabled");
    }
    settings_show_bluetooth();
}

static void ble_rename_cb(lv_event_t *e)
{
    (void)e;
    ui_sound_try_play_tap();
    settings_open_text_input("Device Name", ble_service_get_device_name(), false, true, false);
}

static void settings_show_bluetooth(void)
{
    settings_begin_page(SETTINGS_BLUETOOTH);

    bool ble_enabled = ble_service_is_enabled();

    lv_obj_t *toggle_row = lv_obj_create(settings_container);
    lv_obj_set_size(toggle_row, SETTINGS_CONTAINER_WIDTH, SETTINGS_ITEM_HEIGHT);
    lv_obj_set_style_radius(toggle_row, SETTINGS_ITEM_RADIUS, 0);
    lv_obj_set_style_bg_color(toggle_row, lv_color_hex(0x1C1C1E), 0);
    lv_obj_set_style_border_width(toggle_row, 0, 0);
    lv_obj_clear_flag(toggle_row, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *lbl = lv_label_create(toggle_row);
    lv_label_set_text(lbl, "Bluetooth");
    lv_obj_set_style_text_color(lbl, lv_color_hex(0xFFFFFF), 0);
    lv_obj_set_style_text_font(lbl, &ui_font_Title, 0);
    lv_obj_align(lbl, LV_ALIGN_LEFT_MID, 16, 0);

    lv_obj_t *sw = lv_switch_create(toggle_row);
    lv_obj_align(sw, LV_ALIGN_RIGHT_MID, -16, 0);
    lv_obj_set_style_bg_color(sw, lv_color_hex(0x5856D6), LV_PART_INDICATOR);
    if (ble_enabled) {
        lv_obj_add_state(sw, LV_STATE_CHECKED);
    } else {
        lv_obj_remove_state(sw, LV_STATE_CHECKED);
    }
    lv_obj_add_event_cb(sw, ble_toggle_event_cb, LV_EVENT_VALUE_CHANGED, NULL);

    if (ble_enabled) {
        lv_obj_t *name_row = lv_obj_create(settings_container);
        lv_obj_set_size(name_row, SETTINGS_CONTAINER_WIDTH, SETTINGS_ITEM_HEIGHT);
        lv_obj_set_style_radius(name_row, SETTINGS_ITEM_RADIUS, 0);
        lv_obj_set_style_bg_color(name_row, lv_color_hex(0x1C1C1E), 0);
        lv_obj_set_style_border_width(name_row, 0, 0);
        lv_obj_clear_flag(name_row, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_add_flag(name_row, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_add_event_cb(name_row, ble_rename_cb, LV_EVENT_CLICKED, NULL);

        lv_obj_t *name_title = lv_label_create(name_row);
        lv_label_set_text(name_title, "Device Name");
        lv_obj_set_style_text_color(name_title, lv_color_hex(0xFFFFFF), 0);
        lv_obj_set_style_text_font(name_title, &ui_font_Title, 0);
        lv_obj_align(name_title, LV_ALIGN_LEFT_MID, 16, -10);

        lv_obj_t *name_val = lv_label_create(name_row);
        lv_label_set_text(name_val, ble_service_get_device_name());
        lv_obj_set_style_text_color(name_val, lv_color_hex(0x8E8E93), 0);
        lv_obj_set_style_text_font(name_val, &ui_font_Subtitle, 0);
        lv_obj_align(name_val, LV_ALIGN_LEFT_MID, 16, 12);

        lv_obj_t *status_row = lv_obj_create(settings_container);
        lv_obj_set_size(status_row, SETTINGS_CONTAINER_WIDTH, SETTINGS_ITEM_HEIGHT);
        lv_obj_set_style_radius(status_row, SETTINGS_ITEM_RADIUS, 0);
        lv_obj_set_style_bg_color(status_row, lv_color_hex(0x1C1C1E), 0);
        lv_obj_set_style_border_width(status_row, 0, 0);
        lv_obj_clear_flag(status_row, LV_OBJ_FLAG_SCROLLABLE);

        lv_obj_t *status_title = lv_label_create(status_row);
        lv_label_set_text(status_title, "Status");
        lv_obj_set_style_text_color(status_title, lv_color_hex(0xFFFFFF), 0);
        lv_obj_set_style_text_font(status_title, &ui_font_Title, 0);
        lv_obj_align(status_title, LV_ALIGN_LEFT_MID, 16, 0);

        lv_obj_t *status_val = lv_label_create(status_row);
        ble_state_t state = ble_service_get_state();
        const char *status_str = "Disconnected";
        if (state == BLE_STATE_CONNECTED) {
            status_str = "Connected";
        } else if (state == BLE_STATE_ADVERTISING) {
            status_str = "Advertising...";
        }
        lv_label_set_text(status_val, status_str);
        lv_obj_set_style_text_color(status_val, lv_color_hex(0x8E8E93), 0);
        lv_obj_set_style_text_font(status_val, &ui_font_Subtitle, 0);
        lv_obj_align(status_val, LV_ALIGN_RIGHT_MID, -16, 0);
    }

    settings_animate_container();
}

static void settings_wifi_event_handler(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    const event_wifi_t *event = (const event_wifi_t *)data;
    if (event == NULL) return;

    if (event->type == WIFI_SERVICE_EVENT_SCAN_STARTED) {
        wifi_scan_in_progress = true;
    } else if (event->type == WIFI_SERVICE_EVENT_SCAN_DONE) {
        wifi_scan_in_progress = false;
        wifi_scan_count = event->scan_count > WIFI_SERVICE_MAX_SCAN_RESULTS
                              ? WIFI_SERVICE_MAX_SCAN_RESULTS
                              : event->scan_count;
        if (wifi_scan_count > 0) {
            memcpy(wifi_scan_results, event->scan_results,
                   wifi_scan_count * sizeof(wifi_scan_results[0]));
        }
    }

    if (settings_active && current_page == SETTINGS_WIFI && ui_manager_lock(100)) {
        settings_show_wifi();
        ui_manager_unlock();
    }
}

static void settings_weather_event_handler(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    (void)arg;
    (void)base;
    (void)id;
    (void)data;

    if (settings_active && current_page == SETTINGS_SYSTEM && ui_manager_lock(100)) {
        settings_show_system();
        ui_manager_unlock();
    }
}

static void settings_subscribe_wifi_events(void)
{
    if (!settings_wifi_events_subscribed) {
        if (event_bus_subscribe(EVENT_WIFI, settings_wifi_event_handler, NULL) == ESP_OK) {
            settings_wifi_events_subscribed = true;
        }
    }
}

static void settings_unsubscribe_wifi_events(void)
{
    if (settings_wifi_events_subscribed) {
        if (event_bus_unsubscribe(EVENT_WIFI, settings_wifi_event_handler) == ESP_OK) {
            settings_wifi_events_subscribed = false;
        }
    }
}

static void settings_subscribe_weather_events(void)
{
    if (!settings_weather_events_subscribed) {
        if (event_bus_subscribe(EVENT_WEATHER, settings_weather_event_handler, NULL) == ESP_OK) {
            settings_weather_events_subscribed = true;
        }
    }
}

static void settings_unsubscribe_weather_events(void)
{
    if (settings_weather_events_subscribed) {
        if (event_bus_unsubscribe(EVENT_WEATHER, settings_weather_event_handler) == ESP_OK) {
            settings_weather_events_subscribed = false;
        }
    }
}

static void settings_show_main(void)
{
    // Retrieve dynamic values for subtitles using static buffers to prevent static analyzer lifetime warnings
    static char wifi_sub[48];
    if (!wifi_service_is_enabled()) {
        snprintf(wifi_sub, sizeof(wifi_sub), "Off");
    } else if (wifi_service_is_connected()) {
        const char *ssid = wifi_service_get_connected_ssid();
        if (ssid != NULL && ssid[0] != '\0') {
            snprintf(wifi_sub, sizeof(wifi_sub), "%s", ssid);
        } else {
            snprintf(wifi_sub, sizeof(wifi_sub), "Connected");
        }
    } else if (wifi_service_get_state() == WIFI_STATE_CONNECTING) {
        snprintf(wifi_sub, sizeof(wifi_sub), "Connecting...");
    } else {
        snprintf(wifi_sub, sizeof(wifi_sub), "Disconnected");
    }

    static char ble_sub[48];
    if (!ble_service_is_enabled()) {
        snprintf(ble_sub, sizeof(ble_sub), "Off");
    } else {
        ble_state_t state = ble_service_get_state();
        if (state == BLE_STATE_CONNECTED) {
            snprintf(ble_sub, sizeof(ble_sub), "Audio and phone");
        } else if (state == BLE_STATE_ADVERTISING) {
            snprintf(ble_sub, sizeof(ble_sub), "Advertising...");
        } else {
            snprintf(ble_sub, sizeof(ble_sub), "Disconnected");
        }
    }

    static char display_sub[48];
    const session_config_t session_cfg = session_manager_get_config();
    snprintf(display_sub, sizeof(display_sub), "Brightness %u%%", session_cfg.active_brightness);

    static char power_sub[48];
    platform_power_status_t power = {0};
    if (battery_service_get(&power) == ESP_OK) {
        snprintf(power_sub, sizeof(power_sub), "Battery %d%%%s",
                 power.battery_percent, power.charging ? " (Charging)" : "");
    } else {
        snprintf(power_sub, sizeof(power_sub), "Battery and sleep");
    }

    // Smartphone-inspired items list
    static settings_item_t items[] = {
        {.icon = LV_SYMBOL_WIFI, .title = "Wi-Fi", .subtitle = wifi_sub,
         .callback = settings_open_page, .target_page = SETTINGS_WIFI, .icon_bg_color = 0x007AFF}, // Blue
        {.icon = LV_SYMBOL_BLUETOOTH, .title = "Bluetooth", .subtitle = ble_sub,
         .callback = settings_open_page, .target_page = SETTINGS_BLUETOOTH, .icon_bg_color = 0x5856D6}, // Indigo/Purple
        {.icon = LV_SYMBOL_VOLUME_MAX, .title = "Audio", .subtitle = "Speaker, mic, volume",
         .callback = settings_open_page, .target_page = SETTINGS_SOUND, .icon_bg_color = 0xFF9500}, // Orange
        {.icon = NULL, .title = "Display", .subtitle = display_sub,
         .callback = settings_open_page, .target_page = SETTINGS_DISPLAY, .icon_bg_color = 0x34C759}, // Green
        {.icon = LV_SYMBOL_BATTERY_FULL, .title = "Power", .subtitle = power_sub,
         .callback = settings_open_page, .target_page = SETTINGS_POWER, .icon_bg_color = 0x00C7BE}, // Teal
        {.icon = NULL, .title = "System", .subtitle = "Storage, OTA, reset",
         .callback = settings_open_page, .target_page = SETTINGS_SYSTEM, .icon_bg_color = 0xFF3B30}, // Red
        {.icon = "i", .title = "About", .subtitle = "Device and firmware",
         .callback = settings_open_page, .target_page = SETTINGS_ABOUT, .icon_bg_color = 0x8E8E93}, // Grey
    };

    settings_show_items(SETTINGS_MAIN, items, sizeof(items) / sizeof(items[0]));
}

static void settings_show_display(void)
{
    settings_update_display_values();

    static settings_item_t items[] = {
        {.icon = "B", .title = "Active Brightness", .subtitle = display_brightness_value,
         .callback = settings_action_event, .target_page = SETTINGS_DISPLAY,
         .action = SETTINGS_ACTION_DISPLAY_ACTIVE_BRIGHTNESS, .icon_bg_color = 0xFFD60A, .interact = SETTINGS_INTERACT_SLIDER},
        {.icon = "D", .title = "Dim Brightness", .subtitle = display_dim_value,
         .callback = settings_action_event, .target_page = SETTINGS_DISPLAY,
         .action = SETTINGS_ACTION_DISPLAY_DIM_BRIGHTNESS, .icon_bg_color = 0x64D2FF, .interact = SETTINGS_INTERACT_SLIDER},
        {.icon = "I", .title = "Dim After", .subtitle = display_dim_timeout_value,
         .callback = settings_action_event, .target_page = SETTINGS_DISPLAY,
         .action = SETTINGS_ACTION_DISPLAY_DIM_TIMEOUT, .icon_bg_color = 0xBF5AF2, .interact = SETTINGS_INTERACT_ROLLER},
        {.icon = "T", .title = "Screen Off After", .subtitle = display_timeout_value,
         .callback = settings_action_event, .target_page = SETTINGS_DISPLAY,
         .action = SETTINGS_ACTION_DISPLAY_SLEEP_TIMEOUT, .icon_bg_color = 0x5E5CE6, .interact = SETTINGS_INTERACT_ROLLER},
        {.icon = "W", .title = "Open Watch Face", .subtitle = "Return to the main watch screen",
         .callback = settings_action_event, .target_page = SETTINGS_DISPLAY,
         .action = SETTINGS_ACTION_SYSTEM_OPEN_WATCHFACE, .icon_bg_color = 0x30D158, .interact = SETTINGS_INTERACT_BUTTON},
    };

    settings_show_items(SETTINGS_DISPLAY, items, sizeof(items) / sizeof(items[0]));
}

static void settings_show_sound(void)
{
    settings_update_sound_values();

    static settings_item_t items[] = {
        {.icon = "V", .title = "Volume", .subtitle = sound_volume_value,
         .callback = settings_action_event, .target_page = SETTINGS_SOUND,
         .action = SETTINGS_ACTION_SOUND_VOLUME, .icon_bg_color = 0xFF9F0A, .interact = SETTINGS_INTERACT_SLIDER},
        {.icon = "B", .title = "Boot Sound", .subtitle = sound_boot_value,
         .callback = settings_action_event, .target_page = SETTINGS_SOUND,
         .action = SETTINGS_ACTION_SOUND_BOOT, .icon_bg_color = 0x0A84FF, .interact = SETTINGS_INTERACT_TOGGLE},
        {.icon = "T", .title = "Touch Sound", .subtitle = sound_touch_value,
         .callback = settings_action_event, .target_page = SETTINGS_SOUND,
         .action = SETTINGS_ACTION_SOUND_TOUCH, .icon_bg_color = 0x30D158, .interact = SETTINGS_INTERACT_TOGGLE},
        {.icon = "M", .title = "Mic Gain", .subtitle = sound_mic_gain_value,
         .callback = settings_action_event, .target_page = SETTINGS_SOUND,
         .action = SETTINGS_ACTION_SOUND_MIC_GAIN, .icon_bg_color = 0xBF5AF2, .interact = SETTINGS_INTERACT_SLIDER},
        {.icon = "S", .title = "Silent Mode", .subtitle = sound_silent_value,
         .callback = settings_action_event, .target_page = SETTINGS_SOUND,
         .action = SETTINGS_ACTION_SOUND_SILENT, .icon_bg_color = 0xFF453A, .interact = SETTINGS_INTERACT_TOGGLE},
    };

    settings_show_items(SETTINGS_SOUND, items, sizeof(items) / sizeof(items[0]));
}

static void settings_show_power(void)
{
    settings_update_power_values();

    static settings_item_t items[] = {
        {.icon = "%", .title = "Battery", .subtitle = power_battery_value,
         .callback = NULL, .target_page = SETTINGS_POWER, .action = SETTINGS_ACTION_NONE, .icon_bg_color = 0x30D158, .interact = SETTINGS_INTERACT_INFO},
        {.icon = "C", .title = "Charging Policy", .subtitle = power_policy_value,
         .callback = NULL, .target_page = SETTINGS_POWER, .action = SETTINGS_ACTION_NONE, .icon_bg_color = 0x0A84FF, .interact = SETTINGS_INTERACT_INFO},
        {.icon = "Z", .title = "Hibernate After", .subtitle = power_sleep_value,
         .callback = settings_action_event, .target_page = SETTINGS_POWER,
         .action = SETTINGS_ACTION_POWER_DEEP_SLEEP_TIMEOUT, .icon_bg_color = 0xBF5AF2, .interact = SETTINGS_INTERACT_ROLLER},
        {.icon = "R", .title = "Restart", .subtitle = "Software restart",
         .callback = settings_action_event, .target_page = SETTINGS_POWER,
         .action = SETTINGS_ACTION_POWER_RESTART, .icon_bg_color = 0xFF9F0A, .interact = SETTINGS_INTERACT_BUTTON},
        {.icon = "X", .title = "Shutdown", .subtitle = "Power off sequence",
         .callback = settings_action_event, .target_page = SETTINGS_POWER,
         .action = SETTINGS_ACTION_POWER_SHUTDOWN, .icon_bg_color = 0xFF453A, .interact = SETTINGS_INTERACT_BUTTON},
    };

    settings_show_items(SETTINGS_POWER, items, sizeof(items) / sizeof(items[0]));
}

static void settings_show_system(void)
{
    settings_update_system_values();

    static settings_item_t items[] = {
        {.icon = "L", .title = "Language", .subtitle = system_language_value,
         .callback = settings_action_event, .target_page = SETTINGS_SYSTEM,
         .action = SETTINGS_ACTION_SYSTEM_LANGUAGE, .icon_bg_color = 0x64D2FF, .interact = SETTINGS_INTERACT_ROLLER},
        {.icon = "W", .title = "Weather", .subtitle = system_weather_status,
         .callback = settings_action_event, .target_page = SETTINGS_SYSTEM,
         .action = SETTINGS_ACTION_SYSTEM_WEATHER_ENABLED, .icon_bg_color = 0x30D158, .interact = SETTINGS_INTERACT_TOGGLE},
        {.icon = "P", .title = "Weather Province", .subtitle = system_weather_province_value,
         .callback = settings_action_event, .target_page = SETTINGS_SYSTEM,
         .action = SETTINGS_ACTION_SYSTEM_WEATHER_PROVINCE, .icon_bg_color = 0x30D158, .interact = SETTINGS_INTERACT_ROLLER},
        {.icon = "W", .title = "Weather Ward", .subtitle = system_weather_ward_value,
         .callback = settings_action_event, .target_page = SETTINGS_SYSTEM,
         .action = SETTINGS_ACTION_SYSTEM_WEATHER_WARD, .icon_bg_color = 0x30D158, .interact = SETTINGS_INTERACT_ROLLER},
        {.icon = "D", .title = "Date & Time", .subtitle = system_time_value,
         .callback = settings_action_event, .target_page = SETTINGS_SYSTEM, .action = SETTINGS_ACTION_SYSTEM_DATE_TIME, .icon_bg_color = 0x0A84FF, .interact = SETTINGS_INTERACT_BUTTON},
        {.icon = "S", .title = "Storage", .subtitle = system_storage_value,
         .callback = settings_action_event, .target_page = SETTINGS_SYSTEM, .action = SETTINGS_ACTION_SYSTEM_STORAGE, .icon_bg_color = 0x8E8E93, .interact = SETTINGS_INTERACT_BUTTON},
        {.icon = ">", .title = "Developer Mode", .subtitle = system_dev_value,
         .callback = settings_action_event, .target_page = SETTINGS_SYSTEM,
         .action = SETTINGS_ACTION_SYSTEM_DEVELOPER_MODE, .icon_bg_color = 0xFF9F0A, .interact = SETTINGS_INTERACT_TOGGLE},
        {.icon = "F", .title = "Factory Reset", .subtitle = "Restore local defaults",
         .callback = settings_action_event, .target_page = SETTINGS_SYSTEM,
         .action = SETTINGS_ACTION_SYSTEM_FACTORY_RESET, .icon_bg_color = 0xFF453A, .interact = SETTINGS_INTERACT_BUTTON},
        {.icon = "U", .title = "System Update", .subtitle = "Check OTA updates",
         .callback = settings_action_event, .target_page = SETTINGS_SYSTEM,
         .action = SETTINGS_ACTION_SYSTEM_UPDATE, .icon_bg_color = 0x30D158, .interact = SETTINGS_INTERACT_BUTTON},
    };

    settings_show_items(SETTINGS_SYSTEM, items, sizeof(items) / sizeof(items[0]));
}

static void settings_show_about(void)
{
    settings_update_about_values();

    static settings_item_t items[] = {
        {.icon = "N", .title = "Device Name", .subtitle = SETTINGS_DEVICE_NAME,
         .callback = NULL, .target_page = SETTINGS_ABOUT, .action = SETTINGS_ACTION_NONE, .icon_bg_color = 0x0A84FF},
        {.icon = "F", .title = "Firmware Version", .subtitle = about_fw_value,
         .callback = NULL, .target_page = SETTINGS_ABOUT, .action = SETTINGS_ACTION_NONE, .icon_bg_color = 0x8E8E93},
        {.icon = "H", .title = "Hardware Version", .subtitle = SETTINGS_HARDWARE_VERSION,
         .callback = NULL, .target_page = SETTINGS_ABOUT, .action = SETTINGS_ACTION_NONE, .icon_bg_color = 0x8E8E93},
        {.icon = "M", .title = "MAC Address", .subtitle = about_mac_value,
         .callback = NULL, .target_page = SETTINGS_ABOUT, .action = SETTINGS_ACTION_NONE, .icon_bg_color = 0x8E8E93},
        {.icon = "S", .title = "Serial Number", .subtitle = about_serial_value,
         .callback = NULL, .target_page = SETTINGS_ABOUT, .action = SETTINGS_ACTION_NONE, .icon_bg_color = 0x8E8E93},
        {.icon = "L", .title = "License", .subtitle = "See repository license",
         .callback = NULL, .target_page = SETTINGS_ABOUT, .action = SETTINGS_ACTION_NONE, .icon_bg_color = 0xFF9F0A},
    };

    settings_show_items(SETTINGS_ABOUT, items, sizeof(items) / sizeof(items[0]));
}

static bool settings_back_with_lock(void)
{
    if (!lv_obj_has_flag(overlay_container, LV_OBJ_FLAG_HIDDEN)) {
        overlay_close_cb(NULL);
    } else if (current_page != SETTINGS_MAIN) {
        settings_show_main();
    } else {
        return false;
    }

    lv_anim_delete(settings_container, settings_page_anim_exec_cb);
    lv_obj_set_style_translate_x(settings_container, 0, LV_PART_MAIN);
    return true;
}

static void settings_back_event(lv_event_t *event)
{
    (void)event;
    ui_sound_try_play_tap();
    if (!settings_back_with_lock()) {
        esp_err_t err = app_manager_back();
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "Back stack empty");
        }
    }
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
    lv_obj_add_event_cb(settings_container, ui_manager_clamp_vertical_scroll, LV_EVENT_SCROLL | LV_EVENT_PREPROCESS, NULL);
    lv_display_t *display = lv_obj_get_display(screen);
    lv_display_add_event_cb(display, settings_bitmap_render_event_cb, LV_EVENT_RENDER_START, NULL);
    lv_display_add_event_cb(display, settings_bitmap_render_event_cb, LV_EVENT_RENDER_READY, NULL);
    lv_obj_add_event_cb(settings_container, settings_cache_scroll_cb, LV_EVENT_SCROLL, NULL);
    lv_obj_add_event_cb(settings_container, ui_manager_skip_cached_strip, LV_EVENT_DRAW_MAIN | LV_EVENT_PREPROCESS, NULL);
    lv_obj_add_event_cb(screen, settings_screen_unloaded_cb, LV_EVENT_SCREEN_UNLOADED, NULL);
    lv_obj_add_event_cb(back_button, settings_back_event, LV_EVENT_CLICKED, NULL);

    // Overlay container for slider/roller (full screen, hidden by default)
    overlay_container = lv_obj_create(screen);
    lv_obj_set_size(overlay_container, SETTINGS_SCREEN_WIDTH, SETTINGS_SCREEN_HEIGHT);
    lv_obj_align(overlay_container, LV_ALIGN_CENTER, 0, 0);
    lv_obj_set_style_bg_color(overlay_container, lv_color_hex(0x0A0A0A), 0);
    lv_obj_set_style_bg_opa(overlay_container, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(overlay_container, 0, 0);
    lv_obj_set_style_radius(overlay_container, 0, 0);
    lv_obj_clear_flag(overlay_container, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(overlay_container, LV_OBJ_FLAG_HIDDEN);

    // OSD notification pill (on top, hidden by default)
    osd_bg = lv_obj_create(screen);
    lv_obj_align(osd_bg, LV_ALIGN_TOP_MID, 0, 8);
    lv_obj_set_style_radius(osd_bg, 20, 0);
    lv_obj_set_style_bg_color(osd_bg, lv_color_hex(0x2C2C2E), 0);
    lv_obj_set_style_bg_opa(osd_bg, LV_OPA_90, 0);
    lv_obj_set_style_border_width(osd_bg, 0, 0);
    lv_obj_set_style_pad_left(osd_bg, 16, 0);
    lv_obj_set_style_pad_right(osd_bg, 16, 0);
    lv_obj_set_style_pad_top(osd_bg, 8, 0);
    lv_obj_set_style_pad_bottom(osd_bg, 8, 0);
    lv_obj_set_width(osd_bg, LV_SIZE_CONTENT);
    lv_obj_set_height(osd_bg, LV_SIZE_CONTENT);
    lv_obj_clear_flag(osd_bg, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_flag(osd_bg, LV_OBJ_FLAG_HIDDEN);

    osd_label = lv_label_create(osd_bg);
    lv_label_set_text(osd_label, "");
    lv_obj_set_style_text_color(osd_label, lv_color_hex(0xFFFFFF), 0);
    lv_obj_set_style_text_font(osd_label, &ui_font_Title, 0);
    lv_obj_center(osd_label);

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
    settings_active = true;
    settings_subscribe_wifi_events();
    settings_subscribe_weather_events();
    settings_show_main();
    ui_manager_unlock();
    return screen_manager_show(screen);
}

static esp_err_t settings_exit(void)
{
    settings_active = false;
    settings_unsubscribe_wifi_events();
    settings_unsubscribe_weather_events();
    return ESP_OK;
}

const app_t *settings_app_descriptor(void)
{
    static const app_t app = {
        .id = APP_ID_SETTINGS,
        .name = "Settings",
        .init = settings_init,
        .enter = settings_enter,
        .exit = settings_exit,
    };
    return &app;
}

bool settings_app_handle_back(void)
{
    if (!ui_manager_lock(500)) {
        ESP_LOGW(TAG, "BOOT Back could not acquire the display lock");
        return true;
    }
    const bool handled = lv_screen_active() == screen && settings_back_with_lock();
    ui_manager_unlock();
    return handled;
}
