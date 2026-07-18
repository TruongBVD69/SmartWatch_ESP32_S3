#include "camera_app.h"

#include "app_manager.h"
#include "ble_service.h"
#include "esp_err.h"
#include "esp_log.h"
#include "event_bus.h"
#include "screen_manager.h"
#include "ui_manager.h"
#include "ui_sound.h"
#include "ui_theme.h"

#include <stdint.h>

LV_FONT_DECLARE(ui_font_Title);
LV_FONT_DECLARE(ui_font_Subtitle);
LV_FONT_DECLARE(lv_font_montserrat_14);
LV_FONT_DECLARE(lv_font_montserrat_32);

typedef enum {
    CAMERA_MODE_PHOTO = 0,
    CAMERA_MODE_VIDEO,
} camera_mode_t;

static const char *TAG = "camera_app";

static lv_obj_t *screen;
static lv_obj_t *status_label;
static lv_obj_t *mode_label;
static lv_obj_t *action_label;
static lv_obj_t *hint_label;
static lv_obj_t *photo_btn;
static lv_obj_t *video_btn;
static lv_obj_t *action_btn;
static camera_mode_t camera_mode = CAMERA_MODE_PHOTO;
static bool recording;
static bool is_ble_connected;

static void camera_update_ui(void)
{
    if (status_label) {
        lv_label_set_text(status_label, is_ble_connected ? "Connected" : "Disconnected");
        lv_obj_set_style_text_color(status_label,
                                    is_ble_connected ? ui_theme_success() : ui_theme_danger(),
                                    0);
    }

    if (mode_label) {
        lv_label_set_text(mode_label, camera_mode == CAMERA_MODE_PHOTO ? "Photo" : "Video");
    }

    if (action_label) {
        if (camera_mode == CAMERA_MODE_PHOTO) {
            lv_label_set_text(action_label, "Shutter");
        } else {
            lv_label_set_text(action_label, recording ? "Stop" : "Record");
        }
    }

    if (hint_label) {
        lv_label_set_text(hint_label,
                          camera_mode == CAMERA_MODE_PHOTO
                              ? "Phone camera: Photo"
                              : "Phone camera: Video");
    }

    if (photo_btn) {
        lv_obj_set_style_bg_color(photo_btn,
                                  camera_mode == CAMERA_MODE_PHOTO ? lv_color_hex(0x007AFF)
                                                                   : lv_color_hex(0x2C2C2E),
                                  0);
    }
    if (video_btn) {
        lv_obj_set_style_bg_color(video_btn,
                                  camera_mode == CAMERA_MODE_VIDEO ? lv_color_hex(0xFF2D55)
                                                                   : lv_color_hex(0x2C2C2E),
                                  0);
    }
    if (action_btn) {
        uint32_t color = 0xFFFFFF;
        if (camera_mode == CAMERA_MODE_PHOTO) {
            color = 0xFFFFFF;
        } else {
            color = recording ? 0xFF453A : 0xFF2D55;
        }
        lv_obj_set_style_bg_color(action_btn, lv_color_hex(color), 0);
    }
}

static void ble_event_handler(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    (void)arg;
    (void)base;
    if (id != EVENT_BLE || data == NULL) {
        return;
    }

    const event_ble_t *event = (const event_ble_t *)data;
    if (event->type != BLE_EVENT_CONNECTED && event->type != BLE_EVENT_DISCONNECTED) {
        return;
    }

    is_ble_connected = event->type == BLE_EVENT_CONNECTED;
    if (ui_manager_lock(100)) {
        camera_update_ui();
        ui_manager_unlock();
    }
}

static void mode_click_cb(lv_event_t *e)
{
    camera_mode = (camera_mode_t)(uintptr_t)lv_event_get_user_data(e);
    recording = false;
    ui_sound_try_play_tap();
    camera_update_ui();
}

static void action_click_cb(lv_event_t *e)
{
    (void)e;
    ui_sound_try_play_tap();

    esp_err_t err = ble_service_send_media_command(BLE_MEDIA_CMD_CAMERA_SHUTTER);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "Camera remote command failed: %s", esp_err_to_name(err));
        if (status_label) {
            lv_label_set_text(status_label, "Connect phone first");
            lv_obj_set_style_text_color(status_label, ui_theme_danger(), 0);
        }
        return;
    }

    if (camera_mode == CAMERA_MODE_VIDEO) {
        recording = !recording;
    }
    camera_update_ui();
}

static void back_click_cb(lv_event_t *e)
{
    (void)e;
    ui_sound_try_play_tap();
    app_manager_back();
}

static lv_obj_t *create_mode_button(lv_obj_t *parent, const char *text, camera_mode_t mode)
{
    lv_obj_t *btn = lv_button_create(parent);
    lv_obj_set_size(btn, 150, 52);
    lv_obj_set_style_radius(btn, 10, 0);
    lv_obj_set_style_border_width(btn, 0, 0);
    lv_obj_add_event_cb(btn, mode_click_cb, LV_EVENT_CLICKED, (void *)(uintptr_t)mode);

    lv_obj_t *label = lv_label_create(btn);
    lv_label_set_text(label, text);
    lv_obj_set_style_text_font(label, &ui_font_Title, 0);
    lv_obj_center(label);
    return btn;
}

static esp_err_t camera_init(void)
{
    if (!ui_manager_lock(1000)) {
        return ESP_ERR_TIMEOUT;
    }

    screen = ui_manager_create_screen();
    lv_obj_set_style_bg_color(screen, lv_color_hex(0x000000), 0);
    lv_obj_set_style_bg_opa(screen, LV_OPA_COVER, 0);

    lv_obj_t *header = lv_label_create(screen);
    lv_label_set_text(header, "Camera Remote");
    lv_obj_set_style_text_color(header, ui_theme_text_primary(), 0);
    lv_obj_set_style_text_font(header, &ui_font_Title, 0);
    lv_obj_align(header, LV_ALIGN_TOP_MID, 0, 22);

    status_label = lv_label_create(screen);
    lv_obj_set_style_text_font(status_label, &lv_font_montserrat_14, 0);
    lv_obj_align(status_label, LV_ALIGN_TOP_MID, 0, 52);

    lv_obj_t *card = lv_obj_create(screen);
    lv_obj_set_size(card, 362, 240);
    lv_obj_align(card, LV_ALIGN_TOP_MID, 0, 88);
    lv_obj_set_style_bg_color(card, lv_color_hex(0x1C1C1E), 0);
    lv_obj_set_style_bg_opa(card, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(card, 1, 0);
    lv_obj_set_style_border_color(card, lv_color_hex(0x2C2C2E), 0);
    lv_obj_set_style_radius(card, 12, 0);
    lv_obj_set_style_pad_all(card, 16, 0);
    lv_obj_clear_flag(card, LV_OBJ_FLAG_SCROLLABLE);

    mode_label = lv_label_create(card);
    lv_label_set_text(mode_label, "Photo");
    lv_obj_set_style_text_color(mode_label, ui_theme_text_secondary(), 0);
    lv_obj_set_style_text_font(mode_label, &ui_font_Subtitle, 0);
    lv_obj_align(mode_label, LV_ALIGN_TOP_MID, 0, 2);

    action_btn = lv_button_create(card);
    lv_obj_set_size(action_btn, 132, 132);
    lv_obj_align(action_btn, LV_ALIGN_CENTER, 0, 8);
    lv_obj_set_style_radius(action_btn, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_border_width(action_btn, 6, 0);
    lv_obj_set_style_border_color(action_btn, lv_color_hex(0x3A3A3C), 0);
    lv_obj_add_event_cb(action_btn, action_click_cb, LV_EVENT_CLICKED, NULL);

    action_label = lv_label_create(action_btn);
    lv_label_set_text(action_label, "Shutter");
    lv_obj_set_style_text_color(action_label, lv_color_hex(0x000000), 0);
    lv_obj_set_style_text_font(action_label, &ui_font_Title, 0);
    lv_obj_center(action_label);

    hint_label = lv_label_create(card);
    lv_obj_set_width(hint_label, 310);
    lv_label_set_long_mode(hint_label, LV_LABEL_LONG_WRAP);
    lv_obj_set_style_text_align(hint_label, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_color(hint_label, ui_theme_text_secondary(), 0);
    lv_obj_set_style_text_font(hint_label, &lv_font_montserrat_14, 0);
    lv_obj_align(hint_label, LV_ALIGN_BOTTOM_MID, 0, -2);

    photo_btn = create_mode_button(screen, "Photo", CAMERA_MODE_PHOTO);
    lv_obj_align(photo_btn, LV_ALIGN_TOP_LEFT, 40, 350);

    video_btn = create_mode_button(screen, "Video", CAMERA_MODE_VIDEO);
    lv_obj_align(video_btn, LV_ALIGN_TOP_RIGHT, -40, 350);

    lv_obj_t *back_btn = lv_button_create(screen);
    lv_obj_set_size(back_btn, 120, 42);
    lv_obj_align(back_btn, LV_ALIGN_BOTTOM_MID, 0, -18);
    lv_obj_set_style_radius(back_btn, 10, 0);
    lv_obj_set_style_bg_color(back_btn, lv_color_hex(0x2C2C2E), 0);
    lv_obj_add_event_cb(back_btn, back_click_cb, LV_EVENT_CLICKED, NULL);

    lv_obj_t *back_label = lv_label_create(back_btn);
    lv_label_set_text(back_label, LV_SYMBOL_LEFT " Back");
    lv_obj_center(back_label);

    camera_update_ui();
    ui_manager_unlock();
    return ESP_OK;
}

static esp_err_t camera_enter(void *param)
{
    (void)param;
    event_bus_subscribe(EVENT_BLE, ble_event_handler, NULL);
    is_ble_connected = ble_service_get_state() == BLE_STATE_CONNECTED;
    if (ui_manager_lock(100)) {
        camera_update_ui();
        ui_manager_unlock();
    }
    return screen_manager_show(screen);
}

static esp_err_t camera_exit(void)
{
    event_bus_unsubscribe(EVENT_BLE, ble_event_handler);
    return ESP_OK;
}

const app_t *camera_app_descriptor(void)
{
    static const app_t app = {
        .id = APP_ID_CAMERA,
        .name = "Camera",
        .init = camera_init,
        .enter = camera_enter,
        .exit = camera_exit,
    };
    return &app;
}
