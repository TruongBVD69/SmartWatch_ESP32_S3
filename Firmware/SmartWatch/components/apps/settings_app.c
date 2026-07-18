#include "settings_app.h"

#include <inttypes.h>
#include <stdarg.h>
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
#include "wifi_service.h"
#include "ble_service.h"
#include "esp_event.h"
#include "event_bus.h"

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

// OSD notification
static lv_obj_t *osd_bg = NULL;
static lv_obj_t *osd_label = NULL;
static lv_timer_t *osd_timer = NULL;

// Overlay for slider/roller
static lv_obj_t *overlay_container = NULL;
static settings_action_t overlay_action = SETTINGS_ACTION_NONE;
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
    lv_label_set_text(back_label, "< Back");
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

static void settings_style_back_button(void)
{
    lv_obj_set_size(back_button, 72, 34);
    lv_obj_align(back_button, LV_ALIGN_TOP_LEFT, SETTINGS_SIDE_PADDING + 22, 14);
    lv_obj_remove_flag(back_button, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_radius(back_button, 17, 0);
    lv_obj_set_style_bg_color(back_button, lv_color_hex(0x1C1C1E), 0);
    lv_obj_set_style_bg_opa(back_button, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(back_button, 0, 0);
    lv_obj_set_style_shadow_width(back_button, 0, 0);

    lv_obj_set_style_text_color(back_label, lv_color_hex(0xFFFFFFFF), 0);
    lv_obj_set_style_text_font(back_label, &ui_font_Subtitle, 0);
    lv_obj_center(back_label);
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

    lv_obj_t *icon_label = lv_label_create(icon_badge);
    lv_label_set_text(icon_label, item->icon != NULL ? item->icon : "?");
    lv_obj_set_style_text_color(icon_label, lv_color_hex(0xFFFFFFFF), 0);
    lv_obj_set_style_text_font(icon_label, &lv_font_montserrat_14, 0);
    lv_obj_center(icon_label);
    lv_obj_remove_flag(icon_label, LV_OBJ_FLAG_CLICKABLE);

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
        settings_show_osd("Deep Sleep: %lum", (unsigned long)(val / active_roller_ctx.divisor));
        break;
    case SETTINGS_ACTION_SYSTEM_LANGUAGE:
        settings_set_pref_u32(SETTINGS_KEY_LANGUAGE, val);
        settings_show_osd("Language: %s", settings_language_name(val));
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
}

static esp_err_t settings_apply_session_config(session_config_t *config)
{
    settings_normalize_session_config(config);
    return session_manager_set_config(config);
}

static void settings_apply_audio_preferences(void)
{
    const bool silent_mode = settings_get_pref_u32(SETTINGS_KEY_SILENT_MODE,
                                                   SETTINGS_DEFAULT_SILENT_MODE) != 0U;
    const float volume = silent_mode ? 0.0f :
        (float)settings_get_pref_u32(SETTINGS_KEY_SOUND_VOLUME, SETTINGS_DEFAULT_SOUND_VOLUME);
    const float mic_gain = (float)settings_get_pref_u32(SETTINGS_KEY_MIC_GAIN_DB,
                                                        SETTINGS_DEFAULT_MIC_GAIN_DB);

    (void)audio_service_set_volume(volume);
    (void)audio_service_set_input_gain(mic_gain);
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
        static const uint32_t opts[] = {120000U, 180000U, 300000U, 600000U, 900000U};
        settings_open_roller("Deep Sleep After", "2 min\n3 min\n5 min\n10 min\n15 min",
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
    default:
        break;
    }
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

static bool settings_active = false;
static bool settings_wifi_events_subscribed = false;
static bool text_input_is_ble_name = false;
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

static void settings_open_text_input(const char *title, const char *default_text, bool password, bool is_ble)
{
    if (!overlay_container) return;
    lv_obj_clean(overlay_container);
    lv_obj_remove_flag(overlay_container, LV_OBJ_FLAG_HIDDEN);

    text_input_is_ble_name = is_ble;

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
        service_manager_start("Wi-Fi Service");
        settings_show_osd("Wi-Fi Switched On");
    } else {
        service_manager_stop("Wi-Fi Service");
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
    settings_open_text_input("Enter Password", "", true, false);
}

static void wifi_disconnect_cb(lv_event_t *e)
{
    (void)e;
    ui_sound_try_play_tap();
    wifi_service_disconnect();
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
        service_manager_start("ble");
        settings_show_osd("Bluetooth Enabled");
    } else {
        service_manager_stop("ble");
        settings_show_osd("Bluetooth Disabled");
    }
    settings_show_bluetooth();
}

static void ble_rename_cb(lv_event_t *e)
{
    (void)e;
    ui_sound_try_play_tap();
    settings_open_text_input("Device Name", ble_service_get_device_name(), false, true);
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
        {.icon = LV_SYMBOL_AUDIO, .title = "Audio", .subtitle = "Speaker, mic, volume",
         .callback = settings_open_page, .target_page = SETTINGS_SOUND, .icon_bg_color = 0xFF9500}, // Orange
        {.icon = LV_SYMBOL_IMAGE, .title = "Display", .subtitle = display_sub,
         .callback = settings_open_page, .target_page = SETTINGS_DISPLAY, .icon_bg_color = 0x34C759}, // Green
        {.icon = LV_SYMBOL_POWER, .title = "Power", .subtitle = power_sub,
         .callback = settings_open_page, .target_page = SETTINGS_POWER, .icon_bg_color = 0x00C7BE}, // Teal
        {.icon = LV_SYMBOL_SETTINGS, .title = "System", .subtitle = "Storage, OTA, reset",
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
        {.icon = "Z", .title = "Deep Sleep After", .subtitle = power_sleep_value,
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
        {.icon = "D", .title = "Date & Time", .subtitle = system_time_value,
         .callback = NULL, .target_page = SETTINGS_SYSTEM, .action = SETTINGS_ACTION_NONE, .icon_bg_color = 0x0A84FF, .interact = SETTINGS_INTERACT_INFO},
        {.icon = "S", .title = "Storage", .subtitle = system_storage_value,
         .callback = NULL, .target_page = SETTINGS_SYSTEM, .action = SETTINGS_ACTION_NONE, .icon_bg_color = 0x8E8E93, .interact = SETTINGS_INTERACT_INFO},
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
    settings_show_main();
    ui_manager_unlock();
    return screen_manager_show(screen);
}

static esp_err_t settings_pause(void)
{
    settings_active = false;
    settings_unsubscribe_wifi_events();
    return ESP_OK;
}

static esp_err_t settings_resume(void)
{
    if (!ui_manager_lock(500)) {
        return ESP_ERR_TIMEOUT;
    }
    settings_active = true;
    settings_subscribe_wifi_events();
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

bool settings_app_handle_back(void)
{
    if (current_page != SETTINGS_MAIN) {
        if (ui_manager_lock(500)) {
            settings_show_main();
            ui_manager_unlock();
        }
        return true;
    }
    settings_active = false;
    settings_unsubscribe_wifi_events();
    return false;
}
