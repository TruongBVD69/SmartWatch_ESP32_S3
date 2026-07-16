#include "videoplayer_app.h"

#include <dirent.h>
#include <stdlib.h>
#include <string.h>

#include "app_manager.h"
#include "esp_log.h"
#include "esp_err.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "lvgl.h"
#include "screen_manager.h"
#include "ui_manager.h"
#include "ui_sound.h"
#include "audio_service.h"
#include "storage_service.h"

#include "storage_manager.h"
#include "esp_jpeg_dec.h"
#include "avi_player.h"
#include "avi_def.h"

#define MAX_VIDEO_FILES 10
#define DISP_WIDTH 320
#define DISP_HEIGHT 200

#define VIDEOPLAYER_SCREEN_WIDTH 410
#define VIDEOPLAYER_SCREEN_HEIGHT 502
#define VIDEOPLAYER_SIDE_PADDING 14
#define VIDEOPLAYER_TOP_PADDING 62
#define VIDEOPLAYER_BOTTOM_PADDING 16
#define VIDEOPLAYER_CONTAINER_WIDTH (VIDEOPLAYER_SCREEN_WIDTH - (VIDEOPLAYER_SIDE_PADDING * 2))
#define VIDEOPLAYER_CONTAINER_HEIGHT \
    (VIDEOPLAYER_SCREEN_HEIGHT - VIDEOPLAYER_TOP_PADDING - VIDEOPLAYER_BOTTOM_PADDING)

LV_FONT_DECLARE(ui_font_Title);
LV_FONT_DECLARE(ui_font_Subtitle);
LV_FONT_DECLARE(lv_font_montserrat_14);
LV_FONT_DECLARE(lv_font_montserrat_32);

static lv_obj_t *screen;
static lv_obj_t *list_container;
static lv_obj_t *scroll_container;
static lv_obj_t *playback_container;
static lv_obj_t *canvas;
static lv_obj_t *playback_title_label;

static lv_color_t *canvas_buf[2] = {NULL};
static int current_buf_idx = 0;
static jpeg_dec_handle_t jpeg_handle = NULL;

static char video_files[MAX_VIDEO_FILES][512];
static int video_file_count = 0;

static volatile bool is_playing = false;
static volatile bool loop_playback = false;
static TaskHandle_t play_task_handle = NULL;
static char playing_file_path[512];

static volatile bool is_paused = false;
static volatile bool restart_requested = false;
static volatile int skip_frames = 0;
static lv_obj_t *play_pause_btn_label = NULL;
static float current_volume_percent = 75.0f;
static lv_obj_t *volume_osd_label = NULL;
static lv_timer_t *volume_osd_timer = NULL;

static lv_obj_t *video_progress_bar = NULL;
static lv_obj_t *time_elapsed_label = NULL;
static lv_obj_t *time_total_label = NULL;
static uint32_t video_total_frames = 0;
static uint32_t video_fps = 30;
static volatile uint32_t current_frame = 0;

static bool get_avi_duration_info(const char *path, uint32_t *total_frames, uint32_t *fps)
{
    FILE *f = fopen(path, "rb");
    if (!f) {
        return false;
    }
    
    uint8_t buffer[512];
    size_t bytes_read = fread(buffer, 1, sizeof(buffer), f);
    fclose(f);
    
    if (bytes_read < sizeof(AVI_LIST_HEAD) * 2 + sizeof(AVI_AVIH_CHUNK)) {
        return false;
    }
    
    const uint8_t *pdata = buffer;
    AVI_LIST_HEAD *riff = (AVI_LIST_HEAD*)pdata;
    if (riff->List != 0x46464952 || riff->FourCC != 0x20495641) { // "RIFF", "AVI "
        return false;
    }
    pdata += sizeof(AVI_LIST_HEAD);
    
    AVI_LIST_HEAD *list = (AVI_LIST_HEAD*)pdata;
    if (list->List != 0x5453494c || list->FourCC != 0x6c726468) { // "LIST", "hdrl"
        return false;
    }
    pdata += sizeof(AVI_LIST_HEAD);
    
    AVI_AVIH_CHUNK *avih = (AVI_AVIH_CHUNK*)pdata;
    if (avih->FourCC != 0x68697661) { // "avih"
        return false;
    }
    
    *total_frames = avih->total_frames;
    if (avih->us_per_frame > 0) {
        *fps = 1000000 / avih->us_per_frame;
    } else {
        *fps = 30;
    }
    
    return true;
}

static void volume_osd_hide_cb(lv_timer_t *timer)
{
    if (volume_osd_label) {
        lv_obj_add_flag(lv_obj_get_parent(volume_osd_label), LV_OBJ_FLAG_HIDDEN);
    }
    volume_osd_timer = NULL;
}

static void show_volume_osd(void)
{
    if (!volume_osd_label) return;

    char buf[32];
    snprintf(buf, sizeof(buf), "Vol: %d%%", (int)current_volume_percent);
    lv_label_set_text(volume_osd_label, buf);
    lv_obj_remove_flag(lv_obj_get_parent(volume_osd_label), LV_OBJ_FLAG_HIDDEN);

    // Reset the auto-hide timer
    if (volume_osd_timer) {
        lv_timer_reset(volume_osd_timer);
    } else {
        volume_osd_timer = lv_timer_create(volume_osd_hide_cb, 1500, NULL);
        lv_timer_set_repeat_count(volume_osd_timer, 1);
    }
}

static void scan_video_files(void)
{
    video_file_count = 0;
    
    if (storage_service_mount_sd() != ESP_OK) {
        ESP_LOGE("videoplayer_app", "Failed to mount SD card");
        return;
    }

    const char *dirs[] = {"/sdcard/video", "/sdcard/avi"};
    for (int d = 0; d < 2; ++d) {
        DIR *dir = opendir(dirs[d]);
        if (!dir) {
            continue;
        }
        struct dirent *entry;
        while ((entry = readdir(dir)) != NULL && video_file_count < MAX_VIDEO_FILES) {
            if (entry->d_type == DT_REG) {
                char *ext = strrchr(entry->d_name, '.');
                if (ext && (strcasecmp(ext, ".avi") == 0)) {
                    snprintf(video_files[video_file_count], sizeof(video_files[video_file_count]),
                             "%s/%s", dirs[d], entry->d_name);
                    video_file_count++;
                }
            }
        }
        closedir(dir);
    }
}

static bool init_canvas_buffers(void)
{
    for (int i = 0; i < 2; i++) {
        if (canvas_buf[i] == NULL) {
            canvas_buf[i] = (lv_color_t *)jpeg_calloc_align(DISP_WIDTH * DISP_HEIGHT * sizeof(lv_color_t), 16);
            if (!canvas_buf[i]) {
                for (int j = 0; j < i; j++) {
                    jpeg_free_align(canvas_buf[j]);
                    canvas_buf[j] = NULL;
                }
                return false;
            }
        }
    }
    return true;
}

static void free_canvas_buffers(void)
{
    for (int i = 0; i < 2; i++) {
        if (canvas_buf[i] != NULL) {
            jpeg_free_align(canvas_buf[i]);
            canvas_buf[i] = NULL;
        }
    }
}

static esp_err_t init_jpeg_decoder(void)
{
    if (jpeg_handle != NULL) {
        return ESP_OK;
    }
    jpeg_dec_config_t config = DEFAULT_JPEG_DEC_CONFIG();
    config.output_type = JPEG_PIXEL_FORMAT_RGB565_LE;
    jpeg_error_t err = jpeg_dec_open(&config, &jpeg_handle);
    if (err != JPEG_ERR_OK) {
        return ESP_FAIL;
    }
    return ESP_OK;
}

static void deinit_jpeg_decoder(void)
{
    if (jpeg_handle != NULL) {
        jpeg_dec_close(jpeg_handle);
        jpeg_handle = NULL;
    }
}

static void video_cb(frame_data_t *data, void *arg)
{
    if (!data || !data->data || data->data_bytes == 0 || !loop_playback)
        return;

    while (is_paused && loop_playback) {
        vTaskDelay(pdMS_TO_TICKS(50));
    }

    if (skip_frames > 0) {
        skip_frames--;
        current_frame++;
        
        // Update progress UI during skipping/seeking
        if (ui_manager_lock(10)) {
            if (video_total_frames > 0 && video_fps > 0) {
                uint32_t current_secs = current_frame / video_fps;
                int progress_pct = (current_frame * 100) / video_total_frames;
                if (progress_pct > 100) progress_pct = 100;
                if (video_progress_bar) {
                    lv_bar_set_value(video_progress_bar, progress_pct, LV_ANIM_OFF);
                }
                char time_buf[16];
                snprintf(time_buf, sizeof(time_buf), "%02u:%02u", (unsigned int)(current_secs / 60), (unsigned int)(current_secs % 60));
                if (time_elapsed_label) {
                    lv_label_set_text(time_elapsed_label, time_buf);
                }
            }
            ui_manager_unlock();
        }
        return;
    }

    current_frame++;

    int next_buf_idx = (current_buf_idx + 1) % 2;

    if (init_jpeg_decoder() != ESP_OK) {
        return;
    }

    jpeg_dec_io_t io = {
        .inbuf = data->data,
        .inbuf_len = data->data_bytes,
        .outbuf = (uint8_t *)canvas_buf[next_buf_idx],
    };

    jpeg_dec_header_info_t header_info;
    jpeg_error_t err = jpeg_dec_parse_header(jpeg_handle, &io, &header_info);
    if (err != JPEG_ERR_OK) {
        return;
    }

    int outbuf_len = 0;
    err = jpeg_dec_get_outbuf_len(jpeg_handle, &outbuf_len);
    if (err != JPEG_ERR_OK) {
        return;
    }

    if (outbuf_len > DISP_WIDTH * DISP_HEIGHT * 2) {
        return;
    }

    err = jpeg_dec_process(jpeg_handle, &io);
    if (err != JPEG_ERR_OK) {
        return;
    }

    if (ui_manager_lock(100)) {
        if (canvas != NULL) {
            lv_canvas_set_buffer(canvas, canvas_buf[next_buf_idx], DISP_WIDTH, DISP_HEIGHT, LV_COLOR_FORMAT_RGB565);
            current_buf_idx = next_buf_idx;
            lv_obj_invalidate(canvas);
        }
        
        // Update progress UI
        if (video_total_frames > 0 && video_fps > 0) {
            uint32_t current_secs = current_frame / video_fps;
            int progress_pct = (current_frame * 100) / video_total_frames;
            if (progress_pct > 100) progress_pct = 100;
            if (video_progress_bar) {
                lv_bar_set_value(video_progress_bar, progress_pct, LV_ANIM_OFF);
            }
            char time_buf[16];
            snprintf(time_buf, sizeof(time_buf), "%02u:%02u", (unsigned int)(current_secs / 60), (unsigned int)(current_secs % 60));
            if (time_elapsed_label) {
                lv_label_set_text(time_elapsed_label, time_buf);
            }
        }
        ui_manager_unlock();
    }
}

static void audio_cb(frame_data_t *data, void *arg)
{
    if (!data || !data->data || data->data_bytes == 0 || !loop_playback)
        return;

    while (is_paused && loop_playback) {
        vTaskDelay(pdMS_TO_TICKS(50));
    }

    if (skip_frames > 0) {
        return;
    }

    if (data->type == FRAME_TYPE_AUDIO) {
        audio_service_write(data->data, data->data_bytes);
    }
}

static void audio_set_clock_callback(uint32_t rate, uint32_t bits_cfg, uint32_t ch, void *arg)
{
    if (rate == 0) rate = 16000;
    if (bits_cfg == 0) bits_cfg = 16;
    if (ch == 0) ch = 1;

    audio_service_stop();
    
    platform_audio_config_t config = {
        .sample_rate_hz = rate,
        .channels = ch,
        .bits_per_sample = bits_cfg
    };
    audio_service_start(&config, true, false);

    // Apply system volume setting
    uint32_t silent_mode = 0;
    current_volume_percent = 75.0f;
    if (storage_manager_get_u32("set_silent", &silent_mode) == ESP_OK && silent_mode != 0) {
        current_volume_percent = 0.0f;
    } else {
        uint32_t volume = 75;
        if (storage_manager_get_u32("set_snd_vol", &volume) == ESP_OK) {
            if (volume > 100) volume = 100;
            current_volume_percent = (float)volume;
        }
    }
    audio_service_set_volume(current_volume_percent);
}

static void avi_end_cb(void *arg)
{
    is_playing = false;
}

bool videoplayer_app_handle_back(void)
{
    if (loop_playback) {
        loop_playback = false;
        is_paused = false;
        return true;
    }
    return false;
}

static void back_click_cb(lv_event_t *e)
{
    videoplayer_app_handle_back();
}

static void rewind_click_cb(lv_event_t *e)
{
    restart_requested = true;
}

static void play_pause_click_cb(lv_event_t *e)
{
    is_paused = !is_paused;
    if (play_pause_btn_label) {
        if (is_paused) {
            lv_label_set_text(play_pause_btn_label, LV_SYMBOL_PLAY);
        } else {
            lv_label_set_text(play_pause_btn_label, LV_SYMBOL_PAUSE);
        }
    }
}

static void forward_click_cb(lv_event_t *e)
{
    skip_frames += 60;
}

static void vol_down_click_cb(lv_event_t *e)
{
    current_volume_percent -= 10.0f;
    if (current_volume_percent < 0.0f) {
        current_volume_percent = 0.0f;
    }
    audio_service_set_volume(current_volume_percent);
    storage_manager_set_u32("set_snd_vol", (uint32_t)current_volume_percent);
    show_volume_osd();
}

static void vol_up_click_cb(lv_event_t *e)
{
    current_volume_percent += 10.0f;
    if (current_volume_percent > 100.0f) {
        current_volume_percent = 100.0f;
    }
    audio_service_set_volume(current_volume_percent);
    storage_manager_set_u32("set_snd_vol", (uint32_t)current_volume_percent);

    uint32_t silent_mode = 0;
    if (current_volume_percent > 0.0f && storage_manager_get_u32("set_silent", &silent_mode) == ESP_OK && silent_mode != 0) {
        storage_manager_set_u32("set_silent", 0);
    }
    show_volume_osd();
}

static void avi_play_task(void *arg)
{
    const char *path = (const char *)arg;

    if (!init_canvas_buffers()) {
        is_playing = false;
        loop_playback = false;
        vTaskDelete(NULL);
        return;
    }

    do {
        restart_requested = false;
        is_paused = false;
        skip_frames = 0;
        current_frame = 0;

        if (play_pause_btn_label && ui_manager_lock(1000)) {
            lv_label_set_text(play_pause_btn_label, LV_SYMBOL_PAUSE);
            ui_manager_unlock();
        }

        avi_player_config_t cfg = {
            .buffer_size = 256 * 1024,
            .video_cb = video_cb,
            .audio_cb = audio_cb,
            .audio_set_clock_cb = audio_set_clock_callback,
            .avi_play_end_cb = avi_end_cb,
            .priority = 7,
            .coreID = 0,
            .user_data = NULL,
        };

        if (avi_player_init(cfg) != ESP_OK) {
            break;
        }

        is_playing = true;
        esp_err_t err = avi_player_play_from_file(path);
        if (err != ESP_OK) {
            ESP_LOGE("videoplayer_app", "Failed to play AVI: %s", esp_err_to_name(err));
            is_playing = false;
            loop_playback = false;
        }

        while (is_playing && loop_playback && !restart_requested) {
            vTaskDelay(pdMS_TO_TICKS(30));
        }

        if (is_playing) {
            avi_player_play_stop();
        }
        avi_player_deinit();
        deinit_jpeg_decoder();
        audio_service_stop();

        is_playing = false;
        vTaskDelay(pdMS_TO_TICKS(100)); // short delay before restart
    } while (restart_requested && loop_playback);

    free_canvas_buffers();
    is_playing = false;
    loop_playback = false;

    if (ui_manager_lock(1000)) {
        lv_obj_add_flag(playback_container, LV_OBJ_FLAG_HIDDEN);
        lv_obj_remove_flag(list_container, LV_OBJ_FLAG_HIDDEN);
        ui_manager_unlock();
    }

    play_task_handle = NULL;
    vTaskDelete(NULL);
}

static void videoplayer_open_file(const char *path)
{
    if (is_playing) {
        return;
    }

    const char *filename = strrchr(path, '/');
    if (filename) filename++;
    else filename = path;
    lv_label_set_text(playback_title_label, filename);

    lv_obj_add_flag(list_container, LV_OBJ_FLAG_HIDDEN);
    lv_obj_remove_flag(playback_container, LV_OBJ_FLAG_HIDDEN);

    is_paused = false;
    restart_requested = false;
    skip_frames = 0;
    if (play_pause_btn_label) {
        lv_label_set_text(play_pause_btn_label, LV_SYMBOL_PAUSE);
    }

    strncpy(playing_file_path, path, sizeof(playing_file_path));
    
    // Read AVI metadata
    video_total_frames = 0;
    video_fps = 30; // default fallback
    get_avi_duration_info(path, &video_total_frames, &video_fps);

    if (ui_manager_lock(100)) {
        if (video_progress_bar) {
            lv_bar_set_value(video_progress_bar, 0, LV_ANIM_OFF);
        }
        if (time_elapsed_label) {
            lv_label_set_text(time_elapsed_label, "00:00");
        }
        if (time_total_label) {
            if (video_total_frames > 0 && video_fps > 0) {
                uint32_t total_secs = video_total_frames / video_fps;
                char time_buf[16];
                snprintf(time_buf, sizeof(time_buf), "%02u:%02u", (unsigned int)(total_secs / 60), (unsigned int)(total_secs % 60));
                lv_label_set_text(time_total_label, time_buf);
            } else {
                lv_label_set_text(time_total_label, "--:--");
            }
        }
        ui_manager_unlock();
    }

    loop_playback = true;
    xTaskCreatePinnedToCore(avi_play_task, "avi_play_task", 12288, playing_file_path, 7, &play_task_handle, 0);
}

static void video_item_click_cb(lv_event_t *e)
{
    const char *path = (const char *)lv_event_get_user_data(e);
    videoplayer_open_file(path);
}

static void refresh_list(void)
{
    uint32_t child_count = lv_obj_get_child_cnt(scroll_container);
    for (int32_t i = (int32_t)child_count - 1; i >= 0; i--) {
        lv_obj_t *child = lv_obj_get_child(scroll_container, i);
        lv_obj_del(child);
    }

    scan_video_files();

    if (video_file_count == 0) {
        lv_obj_t *err_label = lv_label_create(scroll_container);
        lv_label_set_text(err_label, "No AVI files found\nin /sdcard/video\nor /sdcard/avi");
        lv_obj_set_style_text_color(err_label, lv_color_hex(0xFF453A), 0);
        lv_obj_set_style_text_font(err_label, &ui_font_Subtitle, 0);
        lv_obj_set_style_text_align(err_label, LV_TEXT_ALIGN_CENTER, 0);
        lv_obj_align(err_label, LV_ALIGN_CENTER, 0, 0);
        return;
    }

    for (int i = 0; i < video_file_count; i++) {
        lv_obj_t *button = lv_button_create(scroll_container);
        lv_obj_set_width(button, lv_pct(100));
        lv_obj_set_height(button, 80);
        lv_obj_set_style_radius(button, 20, 0);
        lv_obj_set_style_bg_color(button, lv_color_hex(0x1C1C1E), 0);
        lv_obj_set_style_border_width(button, 0, 0);
        lv_obj_set_style_pad_left(button, 12, 0);
        lv_obj_set_style_pad_right(button, 14, 0);
        lv_obj_clear_flag(button, LV_OBJ_FLAG_SCROLLABLE);

        // Icon
        lv_obj_t *icon_badge = lv_obj_create(button);
        lv_obj_set_size(icon_badge, 42, 42);
        lv_obj_align(icon_badge, LV_ALIGN_LEFT_MID, 0, 0);
        lv_obj_set_style_radius(icon_badge, LV_RADIUS_CIRCLE, 0);
        lv_obj_set_style_bg_color(icon_badge, lv_color_hex(0x00C7BE), 0);
        lv_obj_set_style_border_width(icon_badge, 0, 0);
        lv_obj_clear_flag(icon_badge, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_remove_flag(icon_badge, LV_OBJ_FLAG_CLICKABLE);

        lv_obj_t *icon_label = lv_label_create(icon_badge);
        lv_label_set_text(icon_label, LV_SYMBOL_VIDEO);
        lv_obj_set_style_text_color(icon_label, lv_color_hex(0xFFFFFFFF), 0);
        lv_obj_set_style_text_font(icon_label, &lv_font_montserrat_14, 0);
        lv_obj_center(icon_label);
        lv_obj_remove_flag(icon_label, LV_OBJ_FLAG_CLICKABLE);

        // Text
        const char *filename = strrchr(video_files[i], '/');
        if (filename) filename++;
        else filename = video_files[i];

        lv_obj_t *title = lv_label_create(button);
        lv_label_set_text(title, filename);
        lv_obj_set_width(title, 200);
        lv_label_set_long_mode(title, LV_LABEL_LONG_DOT);
        lv_obj_align(title, LV_ALIGN_LEFT_MID, 52, 0);
        lv_obj_set_style_text_color(title, lv_color_hex(0xFFFFFFFF), 0);
        lv_obj_set_style_text_font(title, &ui_font_Title, 0);
        lv_obj_remove_flag(title, LV_OBJ_FLAG_CLICKABLE);

        // Arrow
        lv_obj_t *arrow = lv_label_create(button);
        lv_label_set_text(arrow, LV_SYMBOL_PLAY);
        lv_obj_align(arrow, LV_ALIGN_RIGHT_MID, 0, 0);
        lv_obj_set_style_text_color(arrow, lv_color_hex(0x55555A), 0);
        lv_obj_set_style_text_font(arrow, &lv_font_montserrat_14, 0);

        lv_obj_add_event_cb(button, video_item_click_cb, LV_EVENT_CLICKED, (void *)video_files[i]);
    }
}

static esp_err_t videoplayer_init(void)
{
    if (!ui_manager_lock(1000)) return ESP_ERR_TIMEOUT;

    screen = ui_manager_create_screen();
    lv_obj_set_style_bg_color(screen, lv_color_hex(0x000000), 0);
    lv_obj_set_style_bg_opa(screen, LV_OPA_COVER, 0);

    // 1. FILE LIST CONTAINER
    list_container = lv_obj_create(screen);
    lv_obj_set_size(list_container, VIDEOPLAYER_SCREEN_WIDTH, VIDEOPLAYER_SCREEN_HEIGHT);
    lv_obj_align(list_container, LV_ALIGN_CENTER, 0, 0);
    lv_obj_set_style_bg_opa(list_container, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(list_container, 0, 0);
    lv_obj_set_style_pad_all(list_container, 0, 0);
    lv_obj_clear_flag(list_container, LV_OBJ_FLAG_SCROLLABLE);

    // Title
    lv_obj_t *title_label = lv_label_create(list_container);
    lv_label_set_text(title_label, "Videos");
    lv_obj_set_style_text_color(title_label, lv_color_hex(0xFFFFFFFF), 0);
    lv_obj_set_style_text_font(title_label, &ui_font_Title, 0);
    lv_obj_align(title_label, LV_ALIGN_TOP_MID, 0, 18);

    // Scroll container
    scroll_container = lv_obj_create(list_container);
    lv_obj_set_size(scroll_container, VIDEOPLAYER_CONTAINER_WIDTH, VIDEOPLAYER_CONTAINER_HEIGHT);
    lv_obj_align(scroll_container, LV_ALIGN_TOP_MID, 0, VIDEOPLAYER_TOP_PADDING);
    lv_obj_set_style_bg_opa(scroll_container, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(scroll_container, 0, 0);
    lv_obj_set_style_pad_left(scroll_container, 0, 0);
    lv_obj_set_style_pad_right(scroll_container, 0, 0);
    lv_obj_set_style_pad_top(scroll_container, 4, 0);
    lv_obj_set_style_pad_bottom(scroll_container, 20, 0);
    lv_obj_set_scroll_dir(scroll_container, LV_DIR_VER);
    lv_obj_set_scrollbar_mode(scroll_container, LV_SCROLLBAR_MODE_OFF);
    lv_obj_set_layout(scroll_container, LV_LAYOUT_FLEX);
    lv_obj_set_flex_flow(scroll_container, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(scroll_container, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_START);
    lv_obj_set_style_pad_row(scroll_container, 10, 0);

    // 2. PLAYBACK CONTAINER
    playback_container = lv_obj_create(screen);
    lv_obj_set_size(playback_container, VIDEOPLAYER_SCREEN_WIDTH, VIDEOPLAYER_SCREEN_HEIGHT);
    lv_obj_align(playback_container, LV_ALIGN_CENTER, 0, 0);
    lv_obj_set_style_bg_color(playback_container, lv_color_hex(0x000000), 0);
    lv_obj_set_style_bg_opa(playback_container, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(playback_container, 0, 0);
    lv_obj_set_style_pad_all(playback_container, 0, 0);
    lv_obj_clear_flag(playback_container, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(playback_container, LV_OBJ_FLAG_HIDDEN);

    // Back Button (Top Left)
    lv_obj_t *back_btn = lv_button_create(playback_container);
    lv_obj_set_size(back_btn, 54, 54);
    lv_obj_align(back_btn, LV_ALIGN_TOP_LEFT, 32, 32);
    lv_obj_set_style_radius(back_btn, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(back_btn, lv_color_hex(0x1C1C1E), 0);
    lv_obj_set_style_border_width(back_btn, 0, 0);
    lv_obj_clear_flag(back_btn, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_event_cb(back_btn, back_click_cb, LV_EVENT_CLICKED, NULL);

    lv_obj_t *back_icon = lv_label_create(back_btn);
    lv_label_set_text(back_icon, LV_SYMBOL_LEFT);
    lv_obj_set_style_text_color(back_icon, lv_color_hex(0xFFFFFFFF), 0);
    lv_obj_set_style_text_font(back_icon, &lv_font_montserrat_32, 0);
    lv_obj_center(back_icon);

    // Canvas object for display
    canvas = lv_canvas_create(playback_container);
    lv_obj_set_size(canvas, DISP_WIDTH, DISP_HEIGHT);
    lv_obj_align(canvas, LV_ALIGN_CENTER, 0, -50);
    lv_obj_remove_flag(canvas, LV_OBJ_FLAG_CLICKABLE);

    // Video name title label below canvas
    playback_title_label = lv_label_create(playback_container);
    lv_label_set_text(playback_title_label, "Playing...");
    lv_obj_set_width(playback_title_label, VIDEOPLAYER_CONTAINER_WIDTH);
    lv_label_set_long_mode(playback_title_label, LV_LABEL_LONG_DOT);
    lv_obj_set_style_text_align(playback_title_label, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_color(playback_title_label, lv_color_hex(0x8E8E93), 0);
    lv_obj_set_style_text_font(playback_title_label, &ui_font_Subtitle, 0);
    lv_obj_align(playback_title_label, LV_ALIGN_CENTER, 0, 75);

    // Progress container
    lv_obj_t *progress_container = lv_obj_create(playback_container);
    lv_obj_set_size(progress_container, VIDEOPLAYER_CONTAINER_WIDTH, 30);
    lv_obj_align(progress_container, LV_ALIGN_CENTER, 0, 115);
    lv_obj_set_style_bg_opa(progress_container, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(progress_container, 0, 0);
    lv_obj_set_style_pad_all(progress_container, 0, 0);
    lv_obj_clear_flag(progress_container, LV_OBJ_FLAG_SCROLLABLE);

    // Left time label (Elapsed time)
    time_elapsed_label = lv_label_create(progress_container);
    lv_label_set_text(time_elapsed_label, "00:00");
    lv_obj_set_style_text_color(time_elapsed_label, lv_color_hex(0x8E8E93), 0);
    lv_obj_set_style_text_font(time_elapsed_label, &lv_font_montserrat_14, 0);
    lv_obj_align(time_elapsed_label, LV_ALIGN_LEFT_MID, 0, 0);

    // Right time label (Total time)
    time_total_label = lv_label_create(progress_container);
    lv_label_set_text(time_total_label, "00:00");
    lv_obj_set_style_text_color(time_total_label, lv_color_hex(0x8E8E93), 0);
    lv_obj_set_style_text_font(time_total_label, &lv_font_montserrat_14, 0);
    lv_obj_align(time_total_label, LV_ALIGN_RIGHT_MID, 0, 0);

    // Progress bar
    video_progress_bar = lv_bar_create(progress_container);
    lv_obj_set_size(video_progress_bar, VIDEOPLAYER_CONTAINER_WIDTH - 110, 6);
    lv_obj_align(video_progress_bar, LV_ALIGN_CENTER, 0, 0);
    lv_obj_set_style_bg_color(video_progress_bar, lv_color_hex(0x2C2C2E), 0);
    lv_obj_set_style_bg_opa(video_progress_bar, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(video_progress_bar, 3, 0);
    lv_obj_set_style_bg_color(video_progress_bar, lv_color_hex(0x00C7BE), LV_PART_INDICATOR);
    lv_bar_set_range(video_progress_bar, 0, 100);
    lv_bar_set_value(video_progress_bar, 0, LV_ANIM_OFF);

    // Control bar container
    lv_obj_t *control_bar = lv_obj_create(playback_container);
    lv_obj_set_size(control_bar, VIDEOPLAYER_CONTAINER_WIDTH, 60);
    lv_obj_align(control_bar, LV_ALIGN_BOTTOM_MID, 0, -25);
    lv_obj_set_style_bg_opa(control_bar, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(control_bar, 0, 0);
    lv_obj_set_style_pad_all(control_bar, 0, 0);
    lv_obj_clear_flag(control_bar, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_layout(control_bar, LV_LAYOUT_FLEX);
    lv_obj_set_flex_flow(control_bar, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(control_bar, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(control_bar, 16, 0); // Spacing reduced to 16px to fit 5 buttons beautifully

    // 1. Volume Down button
    lv_obj_t *vol_down_btn = lv_button_create(control_bar);
    lv_obj_set_size(vol_down_btn, 42, 42);
    lv_obj_set_style_radius(vol_down_btn, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(vol_down_btn, lv_color_hex(0x1C1C1E), 0);
    lv_obj_set_style_border_width(vol_down_btn, 0, 0);
    lv_obj_clear_flag(vol_down_btn, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_event_cb(vol_down_btn, vol_down_click_cb, LV_EVENT_CLICKED, NULL);

    lv_obj_t *vol_down_icon = lv_label_create(vol_down_btn);
    lv_label_set_text(vol_down_icon, LV_SYMBOL_VOLUME_MID);
    lv_obj_set_style_text_color(vol_down_icon, lv_color_hex(0xFFFFFFFF), 0);
    lv_obj_set_style_text_font(vol_down_icon, &lv_font_montserrat_14, 0);
    lv_obj_center(vol_down_icon);

    // 2. Rewind button
    lv_obj_t *rewind_btn = lv_button_create(control_bar);
    lv_obj_set_size(rewind_btn, 42, 42);
    lv_obj_set_style_radius(rewind_btn, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(rewind_btn, lv_color_hex(0x1C1C1E), 0);
    lv_obj_set_style_border_width(rewind_btn, 0, 0);
    lv_obj_clear_flag(rewind_btn, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_event_cb(rewind_btn, rewind_click_cb, LV_EVENT_CLICKED, NULL);

    lv_obj_t *rewind_icon = lv_label_create(rewind_btn);
    lv_label_set_text(rewind_icon, LV_SYMBOL_PREV);
    lv_obj_set_style_text_color(rewind_icon, lv_color_hex(0xFFFFFFFF), 0);
    lv_obj_set_style_text_font(rewind_icon, &lv_font_montserrat_14, 0);
    lv_obj_center(rewind_icon);

    // 3. Play/Pause button
    lv_obj_t *play_pause_btn = lv_button_create(control_bar);
    lv_obj_set_size(play_pause_btn, 50, 50); // Highlighted and slightly larger center button
    lv_obj_set_style_radius(play_pause_btn, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(play_pause_btn, lv_color_hex(0x00C7BE), 0);
    lv_obj_set_style_border_width(play_pause_btn, 0, 0);
    lv_obj_clear_flag(play_pause_btn, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_event_cb(play_pause_btn, play_pause_click_cb, LV_EVENT_CLICKED, NULL);

    play_pause_btn_label = lv_label_create(play_pause_btn);
    lv_label_set_text(play_pause_btn_label, LV_SYMBOL_PAUSE);
    lv_obj_set_style_text_color(play_pause_btn_label, lv_color_hex(0xFFFFFFFF), 0);
    lv_obj_set_style_text_font(play_pause_btn_label, &lv_font_montserrat_14, 0);
    lv_obj_center(play_pause_btn_label);

    // 4. Forward button
    lv_obj_t *forward_btn = lv_button_create(control_bar);
    lv_obj_set_size(forward_btn, 42, 42);
    lv_obj_set_style_radius(forward_btn, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(forward_btn, lv_color_hex(0x1C1C1E), 0);
    lv_obj_set_style_border_width(forward_btn, 0, 0);
    lv_obj_clear_flag(forward_btn, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_event_cb(forward_btn, forward_click_cb, LV_EVENT_CLICKED, NULL);

    lv_obj_t *forward_icon = lv_label_create(forward_btn);
    lv_label_set_text(forward_icon, LV_SYMBOL_NEXT);
    lv_obj_set_style_text_color(forward_icon, lv_color_hex(0xFFFFFFFF), 0);
    lv_obj_set_style_text_font(forward_icon, &lv_font_montserrat_14, 0);
    lv_obj_center(forward_icon);

    // 5. Volume Up button
    lv_obj_t *vol_up_btn = lv_button_create(control_bar);
    lv_obj_set_size(vol_up_btn, 42, 42);
    lv_obj_set_style_radius(vol_up_btn, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(vol_up_btn, lv_color_hex(0x1C1C1E), 0);
    lv_obj_set_style_border_width(vol_up_btn, 0, 0);
    lv_obj_clear_flag(vol_up_btn, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_event_cb(vol_up_btn, vol_up_click_cb, LV_EVENT_CLICKED, NULL);

    lv_obj_t *vol_up_icon = lv_label_create(vol_up_btn);
    lv_label_set_text(vol_up_icon, LV_SYMBOL_VOLUME_MAX);
    lv_obj_set_style_text_color(vol_up_icon, lv_color_hex(0xFFFFFFFF), 0);
    lv_obj_set_style_text_font(vol_up_icon, &lv_font_montserrat_14, 0);
    lv_obj_center(vol_up_icon);

    // Volume OSD popup (hidden by default)
    lv_obj_t *vol_osd_bg = lv_obj_create(playback_container);
    lv_obj_set_size(vol_osd_bg, 140, 40);
    lv_obj_align(vol_osd_bg, LV_ALIGN_TOP_MID, 0, 90);
    lv_obj_set_style_radius(vol_osd_bg, 20, 0);
    lv_obj_set_style_bg_color(vol_osd_bg, lv_color_hex(0x2C2C2E), 0);
    lv_obj_set_style_bg_opa(vol_osd_bg, LV_OPA_80, 0);
    lv_obj_set_style_border_width(vol_osd_bg, 0, 0);
    lv_obj_clear_flag(vol_osd_bg, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_flag(vol_osd_bg, LV_OBJ_FLAG_HIDDEN);

    volume_osd_label = lv_label_create(vol_osd_bg);
    lv_label_set_text(volume_osd_label, "Vol: 75%");
    lv_obj_set_style_text_color(volume_osd_label, lv_color_hex(0xFFFFFFFF), 0);
    lv_obj_set_style_text_font(volume_osd_label, &ui_font_Title, 0);
    lv_obj_center(volume_osd_label);

    ui_manager_unlock();
    return ESP_OK;
}

static esp_err_t videoplayer_enter(void *param)
{
    (void)param;
    if (ui_manager_lock(200)) {
        lv_obj_add_flag(playback_container, LV_OBJ_FLAG_HIDDEN);
        lv_obj_remove_flag(list_container, LV_OBJ_FLAG_HIDDEN);
        
        // Force unmount SD card so that refresh_list remounts it cleanly (detecting newly added files)
        storage_service_unmount_sd();
        
        refresh_list();
        ui_manager_unlock();
    }
    return screen_manager_show(screen);
}

static esp_err_t videoplayer_exit(void)
{
    loop_playback = false;
    is_paused = false;
    while (is_playing) {
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    return ESP_OK;
}

const app_t *videoplayer_app_descriptor(void)
{
    static const app_t app = {
        .id = APP_ID_VIDEOPLAYER,
        .name = "Video Player",
        .init = videoplayer_init,
        .enter = videoplayer_enter,
        .exit = videoplayer_exit,
    };
    return &app;
}
