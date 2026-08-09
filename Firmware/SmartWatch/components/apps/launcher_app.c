#include "launcher_app.h"
#include "logger.h"

#include "app_manager.h"
#include "battery_service.h"
#include "esp_log.h"
#include "screen_manager.h"
#include "service_manager.h"
#include "steps_app.h"
#include "session_manager.h"
#include "ui_manager.h"
#include "ui_sound.h"

#define LAUNCHER_SCREEN_WIDTH 410
#define LAUNCHER_SCREEN_HEIGHT 502
#define LAUNCHER_SIDE_PADDING 14
#define LAUNCHER_TOP_PADDING 62
#define LAUNCHER_BOTTOM_PADDING 16
#define LAUNCHER_CONTAINER_WIDTH (LAUNCHER_SCREEN_WIDTH - (LAUNCHER_SIDE_PADDING * 2))
#define LAUNCHER_CONTAINER_HEIGHT \
    (LAUNCHER_SCREEN_HEIGHT - LAUNCHER_TOP_PADDING - LAUNCHER_BOTTOM_PADDING)
#define LAUNCHER_ITEM_HEIGHT 125
#define LAUNCHER_ITEM_RADIUS 20
#define LAUNCHER_ICON_SIZE 68
#define LAUNCHER_TEXT_WIDTH 238

typedef struct {
    const char *icon;
    const char *title;
    uint32_t icon_bg_color;
    app_id_t app_id;
    bool enabled;
} launcher_item_t;

LV_FONT_DECLARE(ui_font_Title);
LV_FONT_DECLARE(ui_font_Subtitle);
LV_FONT_DECLARE(lv_font_montserrat_32);

static lv_obj_t *screen;
static lv_obj_t *launcher_container;
static const char *TAG = "launcher_app";
static volatile bool launcher_open_in_progress;


static const launcher_item_t LAUNCHER_ITEMS[] = {
    {.icon = NULL, .title = "Watch Face", .icon_bg_color = 0x007AFF, .app_id = APP_ID_WATCHFACE, .enabled = true},
    {.icon = LV_SYMBOL_SETTINGS, .title = "Settings", .icon_bg_color = 0x5856D6, .app_id = APP_ID_SETTINGS, .enabled = true},
    {.icon = LV_SYMBOL_POWER, .title = "Diagnostics", .icon_bg_color = 0xFF453A, .app_id = APP_ID_DIAGNOSTICS, .enabled = true},
    {.icon = LV_SYMBOL_VIDEO, .title = "Video Player", .icon_bg_color = 0x00C7BE, .app_id = APP_ID_VIDEOPLAYER, .enabled = true},
    {.icon = "AI", .title = "XiaoZhi AI", .icon_bg_color = 0xFF2D55, .app_id = APP_ID_XIAOZHI, .enabled = false},
    {.icon = LV_SYMBOL_AUDIO, .title = "Music", .icon_bg_color = 0xFF2D55, .app_id = APP_ID_MUSIC, .enabled = true},
    {.icon = NULL, .title = "Recorder", .icon_bg_color = 0xFF375F, .app_id = APP_ID_RECORDER, .enabled = true},
    {.icon = NULL, .title = "Camera Ctrl", .icon_bg_color = 0x34C759, .app_id = APP_ID_CAMERA, .enabled = true},
    {.icon = NULL, .title = "Steps", .icon_bg_color = 0x30D158, .app_id = APP_ID_STEPS, .enabled = true},
};

static void launcher_open_async_cb(void *arg)
{
    const app_id_t app_id = (app_id_t)(uintptr_t)arg;
    ESP_LOGI(TAG, "Opening app id=%d", (int)app_id);
    esp_err_t err = app_manager_open(app_id, NULL);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "Open app id=%d failed: %s", (int)app_id, esp_err_to_name(err));
    }
    launcher_open_in_progress = false;
}

static void launcher_item_event_cb(lv_event_t *e)
{
    const launcher_item_t *item = (const launcher_item_t *)lv_event_get_user_data(e);
    if (item == NULL || !item->enabled) {
        return;
    }
    if (launcher_open_in_progress) {
        ESP_LOGW(TAG, "Open already in progress");
        return;
    }
    ui_sound_try_play_tap();
    ESP_LOGI(TAG, "Selected %s app_id=%d", item->title, (int)item->app_id);
    launcher_open_in_progress = true;
    if (lv_async_call(launcher_open_async_cb, (void *)(uintptr_t)item->app_id) != LV_RESULT_OK) {
        launcher_open_in_progress = false;
        ESP_LOGW(TAG, "Failed to schedule app open");
    }
}

static lv_obj_t *launcher_create_item(lv_obj_t *parent, const launcher_item_t *item)
{
    // Create an item wrapper (non-clickable, layout-only)
    lv_obj_t *wrapper = lv_obj_create(parent);
    lv_obj_set_size(wrapper, 106, LAUNCHER_ITEM_HEIGHT);
    lv_obj_set_style_bg_opa(wrapper, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(wrapper, 0, 0);
    lv_obj_set_style_pad_all(wrapper, 0, 0);
    lv_obj_clear_flag(wrapper, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_remove_flag(wrapper, LV_OBJ_FLAG_CLICKABLE);

    // Set flex column layout for wrapper
    lv_obj_set_layout(wrapper, LV_LAYOUT_FLEX);
    lv_obj_set_flex_flow(wrapper, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(wrapper, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_row(wrapper, 6, 0); // 6px gap between circular button and label

    // Circular Button
    lv_obj_t *btn = lv_button_create(wrapper);
    lv_obj_set_size(btn, LAUNCHER_ICON_SIZE, LAUNCHER_ICON_SIZE);
    lv_obj_set_style_radius(btn, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(btn, lv_color_hex(item->icon_bg_color), 0);
    lv_obj_set_style_bg_opa(btn, item->enabled ? LV_OPA_COVER : LV_OPA_40, 0);
    lv_obj_set_style_border_width(btn, 0, 0);
    lv_obj_set_style_shadow_width(btn, 0, 0);
    lv_obj_clear_flag(btn, LV_OBJ_FLAG_SCROLLABLE);

    if (item->app_id == APP_ID_CAMERA) {
        lv_obj_set_style_pad_all(btn, 0, 0);
        // Camera body (Rounded rectangle)
        lv_obj_t *cam_body = lv_obj_create(btn);
        lv_obj_set_size(cam_body, 36, 24);
        lv_obj_align(cam_body, LV_ALIGN_CENTER, 0, 3);
        lv_obj_set_style_bg_color(cam_body, lv_color_white(), 0);
        lv_obj_set_style_bg_opa(cam_body, LV_OPA_COVER, 0);
        lv_obj_set_style_border_width(cam_body, 0, 0);
        lv_obj_set_style_radius(cam_body, 5, 0);
        lv_obj_set_style_pad_all(cam_body, 0, 0);
        lv_obj_clear_flag(cam_body, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_remove_flag(cam_body, LV_OBJ_FLAG_CLICKABLE);

        // Camera top hump/shutter
        lv_obj_t *cam_top = lv_obj_create(btn);
        lv_obj_set_size(cam_top, 12, 6);
        lv_obj_align_to(cam_top, cam_body, LV_ALIGN_OUT_TOP_LEFT, 6, 1);
        lv_obj_set_style_bg_color(cam_top, lv_color_white(), 0);
        lv_obj_set_style_bg_opa(cam_top, LV_OPA_COVER, 0);
        lv_obj_set_style_border_width(cam_top, 0, 0);
        lv_obj_set_style_radius(cam_top, 2, 0);
        lv_obj_clear_flag(cam_top, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_remove_flag(cam_top, LV_OBJ_FLAG_CLICKABLE);

        // Camera lens (Circles matching background to look like a cutout)
        lv_obj_t *cam_lens = lv_obj_create(cam_body);
        lv_obj_set_size(cam_lens, 16, 16);
        lv_obj_center(cam_lens);
        lv_obj_set_style_bg_color(cam_lens, lv_color_hex(item->icon_bg_color), 0);
        lv_obj_set_style_bg_opa(cam_lens, LV_OPA_COVER, 0);
        lv_obj_set_style_border_width(cam_lens, 0, 0);
        lv_obj_set_style_radius(cam_lens, LV_RADIUS_CIRCLE, 0);
        lv_obj_set_style_pad_all(cam_lens, 0, 0);
        lv_obj_clear_flag(cam_lens, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_remove_flag(cam_lens, LV_OBJ_FLAG_CLICKABLE);

        // Camera inner sensor dot
        lv_obj_t *cam_dot = lv_obj_create(cam_lens);
        lv_obj_set_size(cam_dot, 6, 6);
        lv_obj_center(cam_dot);
        lv_obj_set_style_bg_color(cam_dot, lv_color_white(), 0);
        lv_obj_set_style_bg_opa(cam_dot, LV_OPA_COVER, 0);
        lv_obj_set_style_border_width(cam_dot, 0, 0);
        lv_obj_set_style_radius(cam_dot, LV_RADIUS_CIRCLE, 0);
        lv_obj_clear_flag(cam_dot, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_remove_flag(cam_dot, LV_OBJ_FLAG_CLICKABLE);
    } else if (item->app_id == APP_ID_RECORDER) {
        lv_obj_set_style_pad_all(btn, 0, 0);

        lv_obj_t *record_ring = lv_obj_create(btn);
        lv_obj_set_size(record_ring, 34, 34);
        lv_obj_center(record_ring);
        lv_obj_set_style_bg_opa(record_ring, LV_OPA_TRANSP, 0);
        lv_obj_set_style_border_color(record_ring, lv_color_white(), 0);
        lv_obj_set_style_border_width(record_ring, 3, 0);
        lv_obj_set_style_radius(record_ring, LV_RADIUS_CIRCLE, 0);
        lv_obj_set_style_pad_all(record_ring, 0, 0);
        lv_obj_clear_flag(record_ring, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_remove_flag(record_ring, LV_OBJ_FLAG_CLICKABLE);

        lv_obj_t *record_dot = lv_obj_create(btn);
        lv_obj_set_size(record_dot, 18, 18);
        lv_obj_center(record_dot);
        lv_obj_set_style_bg_color(record_dot, lv_color_white(), 0);
        lv_obj_set_style_bg_opa(record_dot, LV_OPA_COVER, 0);
        lv_obj_set_style_border_width(record_dot, 0, 0);
        lv_obj_set_style_radius(record_dot, LV_RADIUS_CIRCLE, 0);
        lv_obj_set_style_pad_all(record_dot, 0, 0);
        lv_obj_clear_flag(record_dot, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_remove_flag(record_dot, LV_OBJ_FLAG_CLICKABLE);
    } else if (item->app_id == APP_ID_WATCHFACE) {
        lv_obj_set_style_pad_all(btn, 0, 0);
        // Draw custom clock face icon
        // Outer dial circle
        lv_obj_t *dial = lv_obj_create(btn);
        lv_obj_set_size(dial, 28, 28);
        lv_obj_center(dial);
        lv_obj_set_style_bg_opa(dial, LV_OPA_TRANSP, 0);
        lv_obj_set_style_border_color(dial, lv_color_white(), 0);
        lv_obj_set_style_border_width(dial, 2, 0);
        lv_obj_set_style_radius(dial, LV_RADIUS_CIRCLE, 0);
        lv_obj_set_style_pad_all(dial, 0, 0);
        lv_obj_clear_flag(dial, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_remove_flag(dial, LV_OBJ_FLAG_CLICKABLE);

        // Center hub dot
        lv_obj_t *hub = lv_obj_create(btn);
        lv_obj_set_size(hub, 4, 4);
        lv_obj_center(hub);
        lv_obj_set_style_bg_color(hub, lv_color_white(), 0);
        lv_obj_set_style_bg_opa(hub, LV_OPA_COVER, 0);
        lv_obj_set_style_border_width(hub, 0, 0);
        lv_obj_set_style_radius(hub, LV_RADIUS_CIRCLE, 0);
        lv_obj_clear_flag(hub, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_remove_flag(hub, LV_OBJ_FLAG_CLICKABLE);

        // Hour hand pointing up (12 o'clock)
        lv_obj_t *hour_hand = lv_obj_create(btn);
        lv_obj_set_size(hour_hand, 2, 7);
        lv_obj_align(hour_hand, LV_ALIGN_CENTER, 0, -3);
        lv_obj_set_style_bg_color(hour_hand, lv_color_white(), 0);
        lv_obj_set_style_bg_opa(hour_hand, LV_OPA_COVER, 0);
        lv_obj_set_style_border_width(hour_hand, 0, 0);
        lv_obj_set_style_radius(hour_hand, 1, 0);
        lv_obj_clear_flag(hour_hand, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_remove_flag(hour_hand, LV_OBJ_FLAG_CLICKABLE);

        // Minute hand pointing right (3 o'clock)
        lv_obj_t *min_hand = lv_obj_create(btn);
        lv_obj_set_size(min_hand, 9, 2);
        lv_obj_align(min_hand, LV_ALIGN_CENTER, 4, 0);
        lv_obj_set_style_bg_color(min_hand, lv_color_white(), 0);
        lv_obj_set_style_bg_opa(min_hand, LV_OPA_COVER, 0);
        lv_obj_set_style_border_width(min_hand, 0, 0);
        lv_obj_set_style_radius(min_hand, 1, 0);
        lv_obj_clear_flag(min_hand, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_remove_flag(min_hand, LV_OBJ_FLAG_CLICKABLE);
    } else {
        // Icon label inside the button (using Montserrat 32px for large watchOS-like symbols!)
        lv_obj_t *icon_label = lv_label_create(btn);
        lv_label_set_text(icon_label, item->icon != NULL ? item->icon : "?");
        lv_obj_set_style_text_color(icon_label, lv_color_hex(0xFFFFFFFF), 0);
        lv_obj_set_style_text_font(icon_label, &lv_font_montserrat_32, 0);
        lv_obj_center(icon_label);
        lv_obj_remove_flag(icon_label, LV_OBJ_FLAG_CLICKABLE);
    }

    // Title label under the button
    lv_obj_t *title = lv_label_create(wrapper);
    lv_label_set_text(title, item->title);
    lv_obj_set_width(title, 96);
    lv_label_set_long_mode(title, LV_LABEL_LONG_DOT);
    lv_obj_set_style_text_align(title, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_color(title, lv_color_hex(item->enabled ? 0xFFFFFFFF : 0x666666), 0);
    lv_obj_set_style_text_font(title, &ui_font_Subtitle, 0);
    lv_obj_remove_flag(title, LV_OBJ_FLAG_CLICKABLE);

    if (item->enabled) {
        lv_obj_add_event_cb(btn, launcher_item_event_cb, LV_EVENT_CLICKED, (void *)item);
    } else {
        lv_obj_add_state(btn, LV_STATE_DISABLED);
    }

    return wrapper;
}

static void launcher_page_anim_exec_cb(void *obj, int32_t value)
{
    lv_obj_set_style_translate_y((lv_obj_t *)obj, value, 0);
}

static void launcher_animate_container(void)
{
    lv_obj_set_style_opa(launcher_container, LV_OPA_COVER, 0);
    lv_obj_set_style_translate_y(launcher_container, LAUNCHER_SCREEN_HEIGHT, 0);
    lv_anim_delete(launcher_container, launcher_page_anim_exec_cb);

    lv_anim_t anim;
    lv_anim_init(&anim);
    lv_anim_set_var(&anim, launcher_container);
    lv_anim_set_exec_cb(&anim, launcher_page_anim_exec_cb);
    lv_anim_set_values(&anim, LAUNCHER_SCREEN_HEIGHT, 0);
    lv_anim_set_time(&anim, 180);
    lv_anim_set_path_cb(&anim, lv_anim_path_ease_out);
    lv_anim_start(&anim);
}

static esp_err_t launcher_init(void)
{
    if (!ui_manager_lock(1000)) return ESP_ERR_TIMEOUT;

    // Create a custom watchOS styled screen
    screen = ui_manager_create_screen();
    lv_obj_set_style_bg_color(screen, lv_color_hex(0x000000), 0);
    lv_obj_set_style_bg_opa(screen, LV_OPA_COVER, 0);

    // Title
    lv_obj_t *title_label = lv_label_create(screen);
    lv_label_set_text(title_label, "Apps");
    lv_obj_set_style_text_color(title_label, lv_color_hex(0xFFFFFFFF), 0);
    lv_obj_set_style_text_font(title_label, &ui_font_Title, 0);
    lv_obj_align(title_label, LV_ALIGN_TOP_MID, 0, 18);

    // App List Container (Flex Wrap Grid)
    launcher_container = lv_obj_create(screen);
    lv_obj_set_size(launcher_container, LAUNCHER_SCREEN_WIDTH, LAUNCHER_CONTAINER_HEIGHT);
    lv_obj_align(launcher_container, LV_ALIGN_TOP_MID, 0, LAUNCHER_TOP_PADDING);
    lv_obj_set_style_radius(launcher_container, 0, 0);
    lv_obj_set_style_bg_opa(launcher_container, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(launcher_container, 0, 0);
    
    // Stagger layout with side paddings
    lv_obj_set_style_pad_left(launcher_container, 24, 0);
    lv_obj_set_style_pad_right(launcher_container, 24, 0);
    lv_obj_set_style_pad_top(launcher_container, 8, 0);
    lv_obj_set_style_pad_bottom(launcher_container, 20, 0);
    
    lv_obj_set_scroll_dir(launcher_container, LV_DIR_VER);
    lv_obj_set_scrollbar_mode(launcher_container, LV_SCROLLBAR_MODE_OFF);
    lv_obj_add_flag(launcher_container, LV_OBJ_FLAG_SCROLL_MOMENTUM);
    lv_obj_add_flag(launcher_container, LV_OBJ_FLAG_SCROLL_ELASTIC);
    lv_obj_remove_flag(launcher_container, LV_OBJ_FLAG_SCROLL_CHAIN_HOR);

    lv_obj_set_layout(launcher_container, LV_LAYOUT_FLEX);
    lv_obj_set_flex_flow(launcher_container, LV_FLEX_FLOW_ROW_WRAP); // Enable wrap for grid
    lv_obj_set_flex_align(launcher_container, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START);
    lv_obj_set_style_pad_row(launcher_container, 28, 0); // Increased vertical gap between rows
    lv_obj_set_style_pad_column(launcher_container, 20, 0); // Horizontal gap between columns

    // Populate apps in grid
    size_t count = sizeof(LAUNCHER_ITEMS) / sizeof(LAUNCHER_ITEMS[0]);
    for (size_t i = 0; i < count; ++i) {
        (void)launcher_create_item(launcher_container, &LAUNCHER_ITEMS[i]);
    }

    ui_manager_unlock();
    return ESP_OK;
}

static lv_obj_t *crash_modal = NULL;

static void crash_dismiss_click_cb(lv_event_t *e)
{
    (void)e;
    ui_sound_try_play_tap();
    if (crash_modal) {
        if (ui_manager_lock(100)) {
            lv_obj_delete(crash_modal);
            crash_modal = NULL;
            ui_manager_unlock();
        }
    }
    logger_clear_crash_record();
}

static void check_and_show_crash_recovery(void)
{
    if (logger_has_crash_record()) {
        esp_reset_reason_t reason = logger_get_last_crash_reason();
        const char *reason_str = "Software Panic";
        if (reason == ESP_RST_INT_WDT) reason_str = "Interrupt Watchdog";
        else if (reason == ESP_RST_TASK_WDT) reason_str = "Task Watchdog Timeout";
        else if (reason == ESP_RST_PANIC) reason_str = "Core CPU Exception";

        if (!ui_manager_lock(100)) return;

        // Create overlay modal container
        crash_modal = lv_obj_create(screen);
        lv_obj_set_size(crash_modal, 360, 240);
        lv_obj_center(crash_modal);
        lv_obj_set_style_bg_color(crash_modal, lv_color_hex(0x1C1C1E), 0);
        lv_obj_set_style_bg_opa(crash_modal, LV_OPA_COVER, 0);
        lv_obj_set_style_border_color(crash_modal, lv_color_hex(0xFF453A), 0); // Apple Red border
        lv_obj_set_style_border_width(crash_modal, 2, 0);
        lv_obj_set_style_radius(crash_modal, 18, 0);
        lv_obj_set_style_pad_all(crash_modal, 16, 0);
        lv_obj_clear_flag(crash_modal, LV_OBJ_FLAG_SCROLLABLE);

        // Alert title
        lv_obj_t *title = lv_label_create(crash_modal);
        lv_label_set_text(title, "System Recovery");
        lv_obj_set_style_text_color(title, lv_color_hex(0xFF453A), 0);
        lv_obj_set_style_text_font(title, &ui_font_Title, 0);
        lv_obj_align(title, LV_ALIGN_TOP_MID, 0, 8);

        // Alert message
        lv_obj_t *msg = lv_label_create(crash_modal);
        lv_obj_set_width(msg, 320);
        lv_label_set_text_fmt(msg, "Watch restarted after a crash.\n\nReason: %s", reason_str);
        lv_obj_set_style_text_align(msg, LV_TEXT_ALIGN_CENTER, 0);
        lv_obj_set_style_text_color(msg, lv_color_hex(0xFFFFFFFF), 0);
        lv_obj_set_style_text_font(msg, &ui_font_Subtitle, 0);
        lv_obj_align(msg, LV_ALIGN_TOP_MID, 0, 48);

        // Dismiss Button
        lv_obj_t *btn = lv_button_create(crash_modal);
        lv_obj_set_size(btn, 140, 42);
        lv_obj_align(btn, LV_ALIGN_BOTTOM_MID, 0, -8);
        lv_obj_set_style_radius(btn, 21, 0);
        lv_obj_set_style_bg_color(btn, lv_color_hex(0xFF453A), 0);
        lv_obj_add_event_cb(btn, crash_dismiss_click_cb, LV_EVENT_CLICKED, NULL);
        
        lv_obj_t *btn_lbl = lv_label_create(btn);
        lv_label_set_text(btn_lbl, "Dismiss");
        lv_obj_set_style_text_color(btn_lbl, lv_color_hex(0xFFFFFFFF), 0);
        lv_obj_center(btn_lbl);

        ui_manager_unlock();
    }
}

static esp_err_t launcher_enter(void *param)
{
    (void)param;
    esp_err_t err = screen_manager_show(screen);
    if (err != ESP_OK) {
        return err;
    }

    if (ui_manager_lock(200)) {
        launcher_animate_container();
        ui_manager_unlock();
    }

    check_and_show_crash_recovery();
    return ESP_OK;
}

const app_t *launcher_app_descriptor(void)
{
    static const app_t app = {
        .id = APP_ID_LAUNCHER, .name = "Launcher", .init = launcher_init, .enter = launcher_enter,
    };
    return &app;
}
