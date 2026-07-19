#include "music_app.h"

#include "app_manager.h"
#include "ble_service.h"
#include "esp_log.h"
#include "event_bus.h"
#include "screen_manager.h"
#include "ui_manager.h"
#include "ui_sound.h"
#include "ui_theme.h"

LV_FONT_DECLARE(ui_font_Title);
LV_FONT_DECLARE(ui_font_Subtitle);
LV_FONT_DECLARE(lv_font_montserrat_14);
LV_FONT_DECLARE(lv_font_montserrat_32);



static lv_obj_t *screen;
static lv_obj_t *title_label;
static lv_obj_t *artist_label;
static lv_obj_t *status_label;
static lv_obj_t *play_btn;
static lv_obj_t *play_label;
static bool is_playing = false;
static bool is_ble_connected = false;

static void ble_event_handler(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    if (id != EVENT_BLE) return;
    const event_ble_t *event = (const event_ble_t *)data;

    if (!ui_manager_lock(100)) return;

    switch (event->type) {
    case BLE_EVENT_CONNECTED:
        is_ble_connected = true;
        if (status_label) {
            lv_label_set_text(status_label, "Connected");
            lv_obj_set_style_text_color(status_label, ui_theme_success(), 0);
        }
        if (title_label) {
            lv_label_set_text(title_label, "Phone Connected");
        }
        if (artist_label) {
            lv_label_set_text(artist_label, "Waiting for media metadata");
        }
        break;
    case BLE_EVENT_DISCONNECTED:
        is_ble_connected = false;
        if (status_label) {
            lv_label_set_text(status_label, "Disconnected");
            lv_obj_set_style_text_color(status_label, ui_theme_danger(), 0);
        }
        if (title_label) {
            lv_label_set_text(title_label, "No Connection");
        }
        if (artist_label) {
            lv_label_set_text(artist_label, "Pair watch with phone");
        }
        break;
    case BLE_EVENT_TRACK_CHANGED:
        if (title_label) {
            lv_label_set_text(title_label, event->data.track.title);
        }
        if (artist_label) {
            lv_label_set_text(artist_label, event->data.track.artist);
        }
        break;
    default:
        break;
    }

    ui_manager_unlock();
}

static void btn_click_event_cb(lv_event_t *e)
{
    uintptr_t cmd = (uintptr_t)lv_event_get_user_data(e);
    ui_sound_try_play_tap();

    if (cmd == BLE_MEDIA_CMD_PLAY_PAUSE) {
        is_playing = !is_playing;
        if (play_label) {
            lv_label_set_text(play_label, is_playing ? LV_SYMBOL_PAUSE : LV_SYMBOL_PLAY);
        }
    }

    ble_service_send_media_command((uint8_t)cmd);
}

static void music_back_click(lv_event_t *e)
{
    (void)e;
    ui_sound_try_play_tap();
    app_manager_back();
}

static esp_err_t music_init(void)
{
    if (!ui_manager_lock(1000)) return ESP_ERR_TIMEOUT;

    screen = ui_manager_create_screen();
    lv_obj_set_style_bg_color(screen, lv_color_hex(0x000000), 0);
    lv_obj_set_style_bg_opa(screen, LV_OPA_COVER, 0);

    // Screen title
    lv_obj_t *header = lv_label_create(screen);
    lv_label_set_text(header, "Music Player");
    lv_obj_set_style_text_color(header, ui_theme_text_primary(), 0);
    lv_obj_align(header, LV_ALIGN_TOP_MID, 0, 24);

    // BLE status text
    status_label = lv_label_create(screen);
    lv_label_set_text(status_label, is_ble_connected ? "Connected" : "Disconnected");
    lv_obj_set_style_text_color(status_label, is_ble_connected ? ui_theme_success() : ui_theme_danger(), 0);
    lv_obj_align(status_label, LV_ALIGN_TOP_MID, 0, 48);

    // Album Art / Metadata card container
    lv_obj_t *card = lv_obj_create(screen);
    lv_obj_set_size(card, 362, 170);
    lv_obj_align(card, LV_ALIGN_TOP_MID, 0, 84);
    lv_obj_set_style_bg_color(card, lv_color_hex(0x1C1C1E), 0);
    lv_obj_set_style_bg_opa(card, LV_OPA_COVER, 0);
    lv_obj_set_style_border_color(card, lv_color_hex(0x2C2C2E), 0);
    lv_obj_set_style_border_width(card, 1, 0);
    lv_obj_set_style_radius(card, 18, 0);
    lv_obj_set_style_pad_all(card, 16, 0);
    lv_obj_clear_flag(card, LV_OBJ_FLAG_SCROLLABLE);

    // Icon helper inside card
    lv_obj_t *music_sym = lv_label_create(card);
    lv_label_set_text(music_sym, LV_SYMBOL_AUDIO);
    lv_obj_set_style_text_font(music_sym, &lv_font_montserrat_32, 0);
    lv_obj_set_style_text_color(music_sym, lv_color_hex(0xFF9500), 0); // Apple Orange
    lv_obj_align(music_sym, LV_ALIGN_LEFT_MID, 8, 0);

    // Song Title
    title_label = lv_label_create(card);
    lv_label_set_text(title_label, is_ble_connected ? "Phone Connected" : "No Connection");
    lv_obj_set_width(title_label, 230);
    lv_label_set_long_mode(title_label, LV_LABEL_LONG_DOT);
    lv_obj_set_style_text_color(title_label, ui_theme_text_primary(), 0);
    lv_obj_set_style_text_font(title_label, &ui_font_Title, 0);
    lv_obj_align(title_label, LV_ALIGN_TOP_LEFT, 84, 38);

    // Artist Name
    artist_label = lv_label_create(card);
    lv_label_set_text(artist_label, is_ble_connected ? "Waiting for media metadata" : "Pair watch with phone");
    lv_obj_set_width(artist_label, 230);
    lv_label_set_long_mode(artist_label, LV_LABEL_LONG_DOT);
    lv_obj_set_style_text_color(artist_label, ui_theme_text_secondary(), 0);
    lv_obj_align(artist_label, LV_ALIGN_TOP_LEFT, 84, 68);

    // Control buttons container
    lv_obj_t *controls = lv_obj_create(screen);
    lv_obj_set_size(controls, 362, 100);
    lv_obj_align(controls, LV_ALIGN_TOP_MID, 0, 268);
    lv_obj_set_style_bg_opa(controls, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(controls, 0, 0);
    lv_obj_set_style_pad_all(controls, 0, 0);
    lv_obj_clear_flag(controls, LV_OBJ_FLAG_SCROLLABLE);

    // Prev Button
    lv_obj_t *prev_btn = lv_button_create(controls);
    lv_obj_set_size(prev_btn, 68, 68);
    lv_obj_set_style_radius(prev_btn, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(prev_btn, lv_color_hex(0x2C2C2E), 0);
    lv_obj_align(prev_btn, LV_ALIGN_LEFT_MID, 16, 0);
    lv_obj_add_event_cb(prev_btn, btn_click_event_cb, LV_EVENT_CLICKED, (void *)BLE_MEDIA_CMD_PREV);
    lv_obj_t *prev_lbl = lv_label_create(prev_btn);
    lv_label_set_text(prev_lbl, LV_SYMBOL_PREV);
    lv_obj_set_style_text_font(prev_lbl, &lv_font_montserrat_14, 0);
    lv_obj_center(prev_lbl);

    // Play/Pause Button
    play_btn = lv_button_create(controls);
    lv_obj_set_size(play_btn, 84, 84);
    lv_obj_set_style_radius(play_btn, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(play_btn, lv_color_hex(0xFF9500), 0); // Apple Orange
    lv_obj_align(play_btn, LV_ALIGN_CENTER, 0, 0);
    lv_obj_add_event_cb(play_btn, btn_click_event_cb, LV_EVENT_CLICKED, (void *)BLE_MEDIA_CMD_PLAY_PAUSE);
    play_label = lv_label_create(play_btn);
    lv_label_set_text(play_label, is_playing ? LV_SYMBOL_PAUSE : LV_SYMBOL_PLAY);
    lv_obj_set_style_text_font(play_label, &lv_font_montserrat_32, 0);
    lv_obj_center(play_label);

    // Next Button
    lv_obj_t *next_btn = lv_button_create(controls);
    lv_obj_set_size(next_btn, 68, 68);
    lv_obj_set_style_radius(next_btn, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(next_btn, lv_color_hex(0x2C2C2E), 0);
    lv_obj_align(next_btn, LV_ALIGN_RIGHT_MID, -16, 0);
    lv_obj_add_event_cb(next_btn, btn_click_event_cb, LV_EVENT_CLICKED, (void *)BLE_MEDIA_CMD_NEXT);
    lv_obj_t *next_lbl = lv_label_create(next_btn);
    lv_label_set_text(next_lbl, LV_SYMBOL_NEXT);
    lv_obj_set_style_text_font(next_lbl, &lv_font_montserrat_14, 0);
    lv_obj_center(next_lbl);

    // Volume buttons container
    lv_obj_t *vol_container = lv_obj_create(screen);
    lv_obj_set_size(vol_container, 362, 60);
    lv_obj_align(vol_container, LV_ALIGN_TOP_MID, 0, 376);
    lv_obj_set_style_bg_opa(vol_container, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(vol_container, 0, 0);
    lv_obj_set_style_pad_all(vol_container, 0, 0);
    lv_obj_clear_flag(vol_container, LV_OBJ_FLAG_SCROLLABLE);

    // Vol Down
    lv_obj_t *vol_dn_btn = lv_button_create(vol_container);
    lv_obj_set_size(vol_dn_btn, 108, 42);
    lv_obj_set_style_radius(vol_dn_btn, 21, 0);
    lv_obj_set_style_bg_color(vol_dn_btn, lv_color_hex(0x2C2C2E), 0);
    lv_obj_align(vol_dn_btn, LV_ALIGN_LEFT_MID, 42, 0);
    lv_obj_add_event_cb(vol_dn_btn, btn_click_event_cb, LV_EVENT_CLICKED, (void *)BLE_MEDIA_CMD_VOL_DOWN);
    lv_obj_t *vol_dn_lbl = lv_label_create(vol_dn_btn);
    lv_label_set_text(vol_dn_lbl, LV_SYMBOL_VOLUME_MID " -");
    lv_obj_center(vol_dn_lbl);

    // Vol Up
    lv_obj_t *vol_up_btn = lv_button_create(vol_container);
    lv_obj_set_size(vol_up_btn, 108, 42);
    lv_obj_set_style_radius(vol_up_btn, 21, 0);
    lv_obj_set_style_bg_color(vol_up_btn, lv_color_hex(0x2C2C2E), 0);
    lv_obj_align(vol_up_btn, LV_ALIGN_RIGHT_MID, -42, 0);
    lv_obj_add_event_cb(vol_up_btn, btn_click_event_cb, LV_EVENT_CLICKED, (void *)BLE_MEDIA_CMD_VOL_UP);
    lv_obj_t *vol_up_lbl = lv_label_create(vol_up_btn);
    lv_label_set_text(vol_up_lbl, LV_SYMBOL_VOLUME_MAX " +");
    lv_obj_center(vol_up_lbl);

    // Back Button at the bottom
    lv_obj_t *back_btn = lv_button_create(screen);
    lv_obj_set_size(back_btn, 120, 42);
    lv_obj_set_style_radius(back_btn, 21, 0);
    lv_obj_set_style_bg_color(back_btn, lv_color_hex(0xFF453A), 0);
    lv_obj_align(back_btn, LV_ALIGN_BOTTOM_MID, 0, -18);
    lv_obj_add_event_cb(back_btn, music_back_click, LV_EVENT_CLICKED, NULL);
    lv_obj_t *back_lbl = lv_label_create(back_btn);
    lv_label_set_text(back_lbl, LV_SYMBOL_LEFT " Back");
    lv_obj_center(back_lbl);

    ui_manager_unlock();
    return ESP_OK;
}

static esp_err_t music_enter(void *param)
{
    (void)param;
    event_bus_subscribe(EVENT_BLE, ble_event_handler, NULL);
    return screen_manager_show(screen);
}

static esp_err_t music_exit(void)
{
    event_bus_unsubscribe(EVENT_BLE, ble_event_handler);
    return ESP_OK;
}

const app_t *music_app_descriptor(void)
{
    static const app_t app = {
        .id = APP_ID_MUSIC,
        .name = "music",
        .init = music_init,
        .enter = music_enter,
        .exit = music_exit,
        .pause = NULL,
        .resume = NULL,
    };
    return &app;
}
