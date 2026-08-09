#include "music_app.h"

#include <dirent.h>
#include <inttypes.h>
#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "app_manager.h"
#include "audio_service.h"
#include "media_sync_service.h"
#include "esp_attr.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "screen_manager.h"
#include "session_manager.h"
#include "storage_manager.h"
#include "storage_service.h"
#include "ui_manager.h"
#include "ui_sound.h"
#include "ui_theme.h"

LV_FONT_DECLARE(ui_font_Title);
LV_FONT_DECLARE(ui_font_Subtitle);
LV_FONT_DECLARE(ui_font_vietnamese_18);
LV_FONT_DECLARE(lv_font_montserrat_14);
LV_FONT_DECLARE(lv_font_montserrat_32);

#define MUSIC_MAX_FILES 32
#define MUSIC_PATH_LEN 256
#define MUSIC_TITLE_LEN 192
#define MUSIC_TITLES_PATH "/sdcard/music/.titles.tsv"
#define MUSIC_PCM_BUFFER_SIZE 4096
#define MUSIC_VISUALIZER_BARS 15
#define MUSIC_VISUALIZER_HEIGHT 174
#define MUSIC_VISUALIZER_MIN_BAR_HEIGHT 8
#define MUSIC_VISUALIZER_MAX_BAR_HEIGHT 142
#define MUSIC_VISUALIZER_ANALYSIS_MS 30
#define MUSIC_WORKER_STACK 8192
#define MUSIC_WORKER_CORE 0
#define MUSIC_WORKER_PRIORITY 4
#define MUSIC_VOLUME_STEP 10U
#define MUSIC_DEFAULT_VOLUME 75U
#define MUSIC_PREF_VOLUME "set_snd_vol"
#define MUSIC_PREF_SILENT "set_silent"
#define MUSIC_PREF_REPEAT "music_repeat"

typedef enum {
    MUSIC_REPEAT_ONCE = 1,
    MUSIC_REPEAT_TWICE = 2,
    MUSIC_REPEAT_FOREVER = 3,
} music_repeat_mode_t;

typedef struct {
    uint16_t audio_format;
    uint16_t channels;
    uint32_t sample_rate_hz;
    uint32_t byte_rate;
    uint16_t block_align;
    uint16_t bits_per_sample;
    uint32_t data_size;
} music_wav_info_t;

static const char *TAG = "music_player";

static lv_obj_t *screen;
static lv_obj_t *status_label;
static lv_obj_t *title_label;
static lv_obj_t *detail_label;
static lv_obj_t *play_label;
static lv_obj_t *progress_bar;
static lv_obj_t *time_label;
static lv_obj_t *visualizer;
static lv_obj_t *visualizer_bars[MUSIC_VISUALIZER_BARS];
static lv_obj_t *library_panel;
static lv_obj_t *library_list;
static lv_obj_t *volume_label;
static lv_obj_t *repeat_label;
static lv_timer_t *visualizer_timer;

EXT_RAM_BSS_ATTR static char music_files[MUSIC_MAX_FILES][MUSIC_PATH_LEN];
EXT_RAM_BSS_ATTR static char music_titles[MUSIC_MAX_FILES][MUSIC_TITLE_LEN];
static volatile int music_file_count;
static volatile int current_track_index;
static volatile int requested_track_index = -1;
static volatile bool app_active;
static volatile bool worker_stop;
static volatile bool playback_running;
static volatile bool playback_paused;
static volatile music_repeat_mode_t repeat_mode = MUSIC_REPEAT_ONCE;
static uint32_t current_volume_percent = MUSIC_DEFAULT_VOLUME;
static volatile uint32_t playback_bytes;
static volatile uint32_t playback_data_size;
static volatile uint32_t playback_byte_rate;
static volatile uint8_t visualizer_target[MUSIC_VISUALIZER_BARS];
static uint8_t visualizer_level[MUSIC_VISUALIZER_BARS];
static TaskHandle_t playback_task_handle;
static TaskHandle_t scan_task_handle;
static volatile bool scan_again_requested;
static bool last_play_icon_is_pause;
static int last_progress_value = -1;
static uint32_t last_elapsed_second = UINT32_MAX;
static uint32_t last_duration_second = UINT32_MAX;

static uint16_t read_le16(const uint8_t *data)
{
    return (uint16_t)data[0] | ((uint16_t)data[1] << 8);
}

static uint32_t read_le32(const uint8_t *data)
{
    return (uint32_t)data[0] | ((uint32_t)data[1] << 8) | ((uint32_t)data[2] << 16) |
           ((uint32_t)data[3] << 24);
}

static bool has_wav_extension(const char *name)
{
    size_t len = name != NULL ? strlen(name) : 0;
    if (len < 4) return false;
    const char *ext = name + len - 4;
    return (ext[0] == '.') && (ext[1] == 'w' || ext[1] == 'W') &&
           (ext[2] == 'a' || ext[2] == 'A') && (ext[3] == 'v' || ext[3] == 'V');
}

static const char *path_basename(const char *path)
{
    const char *slash = path != NULL ? strrchr(path, '/') : NULL;
    return slash != NULL ? slash + 1 : (path != NULL ? path : "Unknown");
}

static void format_track_title(char *out, size_t out_size, int index)
{
    if (index >= 0 && index < MUSIC_MAX_FILES && music_titles[index][0] != '\0') {
        snprintf(out, out_size, "%s", music_titles[index]);
        return;
    }
    const char *path = index >= 0 && index < MUSIC_MAX_FILES ? music_files[index] : NULL;
    snprintf(out, out_size, "%s", path_basename(path));
    size_t len = strlen(out);
    if (len > 4 && out[len - 4] == '.') {
        out[len - 4] = '\0';
    }
}

static void format_time(char *out, size_t out_size, uint32_t seconds)
{
    snprintf(out, out_size, "%02u:%02u", (unsigned)(seconds / 60U),
             (unsigned)(seconds % 60U));
}

static void clear_visualizer_targets(void)
{
    for (size_t i = 0; i < MUSIC_VISUALIZER_BARS; ++i) {
        visualizer_target[i] = 0;
    }
}

static void set_status_locked(const char *text, lv_color_t color)
{
    if (status_label == NULL) return;
    lv_label_set_text(status_label, text);
    lv_obj_set_style_text_color(status_label, color, 0);
}

static void music_set_status(const char *text, lv_color_t color)
{
    if (!app_active || !ui_manager_lock(250)) return;
    set_status_locked(text, color);
    ui_manager_unlock();
}

static const char *repeat_mode_text(music_repeat_mode_t mode)
{
    if (mode == MUSIC_REPEAT_TWICE) return "2x";
    if (mode == MUSIC_REPEAT_FOREVER) return "Forever";
    return "1x";
}

static void update_control_labels_locked(void)
{
    char text[32];
    if (volume_label != NULL) {
        snprintf(text, sizeof(text), "%"PRIu32"%%", current_volume_percent);
        lv_label_set_text(volume_label, text);
    }
    if (repeat_label != NULL) {
        snprintf(text, sizeof(text), LV_SYMBOL_LOOP " %s", repeat_mode_text(repeat_mode));
        lv_label_set_text(repeat_label, text);
    }
}

static void track_click_cb(lv_event_t *event);

static void refresh_library_locked(void)
{
    if (library_list == NULL) return;
    lv_obj_clean(library_list);

    int count = music_file_count;
    if (count <= 0) {
        lv_obj_t *empty = lv_label_create(library_list);
        lv_label_set_text(empty, "No WAV files on SD card");
        lv_obj_set_style_text_color(empty, ui_theme_text_secondary(), 0);
        lv_obj_set_style_text_font(empty, &lv_font_montserrat_14, 0);
        lv_obj_set_width(empty, 340);
        lv_obj_set_style_text_align(empty, LV_TEXT_ALIGN_CENTER, 0);
        return;
    }

    for (int i = 0; i < count; ++i) {
        lv_obj_t *row = lv_button_create(library_list);
        lv_obj_set_size(row, 348, 52);
        lv_obj_set_style_radius(row, 14, 0);
        lv_obj_set_style_border_width(row, i == current_track_index ? 1 : 0, 0);
        lv_obj_set_style_border_color(row, lv_color_hex(0xFF2D55), 0);
        lv_obj_set_style_bg_color(row, i == current_track_index
                                          ? lv_color_hex(0x30202C)
                                          : lv_color_hex(0x20202A), 0);
        lv_obj_set_style_pad_hor(row, 12, 0);
        lv_obj_set_style_pad_ver(row, 6, 0);
        lv_obj_add_event_cb(row, track_click_cb, LV_EVENT_CLICKED,
                            (void *)(intptr_t)i);

        char number[12];
        snprintf(number, sizeof(number), "%02u", (unsigned)(i + 1));
        lv_obj_t *index_label = lv_label_create(row);
        lv_label_set_text(index_label, number);
        lv_obj_set_style_text_color(index_label, lv_color_hex(0xFF2D55), 0);
        lv_obj_set_style_text_font(index_label, &lv_font_montserrat_14, 0);
        lv_obj_align(index_label, LV_ALIGN_LEFT_MID, 0, 0);

        char title[MUSIC_TITLE_LEN];
        format_track_title(title, sizeof(title), i);
        lv_obj_t *track_label = lv_label_create(row);
        lv_label_set_text(track_label, title);
        lv_obj_set_width(track_label, 280);
        lv_label_set_long_mode(track_label, LV_LABEL_LONG_DOT);
        lv_obj_set_style_text_color(track_label, ui_theme_text_primary(), 0);
        lv_obj_set_style_text_font(track_label, &ui_font_vietnamese_18, 0);
        lv_obj_align(track_label, LV_ALIGN_LEFT_MID, 38, 0);
    }
}

static esp_err_t parse_wav(FILE *file, music_wav_info_t *info)
{
    if (file == NULL || info == NULL) return ESP_ERR_INVALID_ARG;

    uint8_t riff[12];
    if (fread(riff, 1, sizeof(riff), file) != sizeof(riff) ||
        memcmp(riff, "RIFF", 4) != 0 || memcmp(riff + 8, "WAVE", 4) != 0) {
        return ESP_ERR_INVALID_RESPONSE;
    }

    bool found_fmt = false;
    while (true) {
        uint8_t header[8];
        if (fread(header, 1, sizeof(header), file) != sizeof(header)) {
            return ESP_ERR_NOT_FOUND;
        }
        uint32_t chunk_size = read_le32(header + 4);

        if (memcmp(header, "fmt ", 4) == 0) {
            uint8_t fmt[16];
            if (chunk_size < sizeof(fmt) || fread(fmt, 1, sizeof(fmt), file) != sizeof(fmt)) {
                return ESP_ERR_INVALID_SIZE;
            }
            info->audio_format = read_le16(fmt + 0);
            info->channels = read_le16(fmt + 2);
            info->sample_rate_hz = read_le32(fmt + 4);
            info->byte_rate = read_le32(fmt + 8);
            info->block_align = read_le16(fmt + 12);
            info->bits_per_sample = read_le16(fmt + 14);
            long remaining = (long)chunk_size - (long)sizeof(fmt) + (long)(chunk_size & 1U);
            if (remaining > 0 && fseek(file, remaining, SEEK_CUR) != 0) return ESP_FAIL;
            found_fmt = true;
            continue;
        }

        if (memcmp(header, "data", 4) == 0) {
            if (!found_fmt) return ESP_ERR_INVALID_RESPONSE;
            info->data_size = chunk_size;
            break;
        }

        if (fseek(file, (long)chunk_size + (long)(chunk_size & 1U), SEEK_CUR) != 0) {
            return ESP_FAIL;
        }
    }

    if (info->audio_format != 1 || info->bits_per_sample != 16 ||
        (info->channels != 1 && info->channels != 2) ||
        info->sample_rate_hz < 8000 || info->sample_rate_hz > 48000 ||
        info->block_align != info->channels * sizeof(int16_t) || info->byte_rate == 0) {
        return ESP_ERR_NOT_SUPPORTED;
    }
    return ESP_OK;
}

static void analyze_pcm(const int16_t *samples, size_t bytes, const music_wav_info_t *info)
{
    static const uint16_t band_hz[MUSIC_VISUALIZER_BARS] = {
        80, 120, 180, 260, 380, 550, 780, 1050, 1400, 1850, 2400, 3100, 3900, 4800, 6000,
    };
    const size_t frames = bytes / info->block_align;
    const size_t sample_count = frames < 256 ? frames : 256;
    if (sample_count < 32) return;
    const size_t stride = frames / sample_count;
    const float pi = 3.14159265358979323846f;
    float windowed_samples[256];

    for (size_t i = 0; i < sample_count; ++i) {
        size_t frame = i * stride;
        int32_t mono = samples[frame * info->channels];
        if (info->channels == 2) {
            mono = (mono + samples[frame * 2U + 1U]) / 2;
        }
        float window = 0.5f - 0.5f * cosf((2.0f * pi * (float)i) /
                                          (float)(sample_count - 1U));
        windowed_samples[i] = ((float)mono / 32768.0f) * window;
    }

    for (size_t band = 0; band < MUSIC_VISUALIZER_BARS; ++band) {
        if ((uint32_t)band_hz[band] * 2U >= info->sample_rate_hz) {
            visualizer_target[band] = 0;
            continue;
        }

        int bin = (int)((band_hz[band] * sample_count + info->sample_rate_hz / 2U) /
                        info->sample_rate_hz);
        if (bin < 1) bin = 1;
        float coeff = 2.0f * cosf((2.0f * pi * (float)bin) / (float)sample_count);
        float s1 = 0.0f;
        float s2 = 0.0f;
        for (size_t i = 0; i < sample_count; ++i) {
            float value = windowed_samples[i] + coeff * s1 - s2;
            s2 = s1;
            s1 = value;
        }
        float power = s1 * s1 + s2 * s2 - coeff * s1 * s2;
        if (power < 0.0f) power = 0.0f;
        float magnitude = (2.0f * sqrtf(power)) / (float)sample_count;
        float shaped = sqrtf(magnitude * 2.4f) * 100.0f;
        if (band < 4) shaped *= 1.12f;
        if (shaped > 100.0f) shaped = 100.0f;
        visualizer_target[band] = (uint8_t)shaped;
    }
}

static int path_compare(const void *left, const void *right)
{
    return strcasecmp((const char *)left, (const char *)right);
}

static int scan_directory(const char *directory, int count)
{
    DIR *dir = opendir(directory);
    if (dir == NULL) return count;

    struct dirent *entry;
    while (count < MUSIC_MAX_FILES && (entry = readdir(dir)) != NULL) {
        if (entry->d_name[0] == '.' || !has_wav_extension(entry->d_name)) continue;
        size_t directory_len = strlen(directory);
        size_t name_len = strlen(entry->d_name);
        if (directory_len + 1U + name_len + 1U > MUSIC_PATH_LEN) continue;
        memcpy(music_files[count], directory, directory_len);
        music_files[count][directory_len] = '/';
        memcpy(music_files[count] + directory_len + 1U, entry->d_name, name_len + 1U);
        count++;
    }
    closedir(dir);
    return count;
}

static void load_music_titles_locked(int count)
{
    memset(music_titles, 0, sizeof(music_titles));
    FILE *file = fopen(MUSIC_TITLES_PATH, "rb");
    if (file == NULL) return;

    char line[384];
    int loaded = 0;
    while (fgets(line, sizeof(line), file) != NULL) {
        char *tab = strchr(line, '\t');
        if (tab == NULL) continue;
        *tab++ = '\0';
        tab[strcspn(tab, "\r\n")] = '\0';
        if (line[0] == '\0' || tab[0] == '\0') continue;
        for (int i = 0; i < count; ++i) {
            if (strcmp(path_basename(music_files[i]), line) == 0) {
                snprintf(music_titles[i], sizeof(music_titles[i]), "%s", tab);
                loaded++;
                break;
            }
        }
    }
    fclose(file);
    ESP_LOGI(TAG, "Loaded %d UTF-8 music display title%s", loaded,
             loaded == 1 ? "" : "s");
}

static void music_scan_task(void *arg)
{
    (void)arg;
    int count = 0;
    esp_err_t err = storage_service_mount_sd();
    if (err == ESP_OK && storage_service_lock(5000)) {
        count = scan_directory("/sdcard/music", count);
        count = scan_directory("/sdcard/audio/music", count);
        if (count > 1) {
            qsort(music_files, (size_t)count, MUSIC_PATH_LEN, path_compare);
        }
        load_music_titles_locked(count);
        storage_service_unlock();
    } else {
        memset(music_titles, 0, sizeof(music_titles));
    }
    music_file_count = count;
    if (current_track_index >= count) current_track_index = 0;

    event_media_sync_t sync = {0};
    bool show_local_status = media_sync_service_get_snapshot(&sync) != ESP_OK ||
                             sync.kind != MEDIA_SYNC_KIND_MUSIC ||
                             sync.state == MEDIA_SYNC_STATE_IDLE;

    if (app_active && ui_manager_lock(500)) {
        if (count > 0) {
            char title[MUSIC_TITLE_LEN];
            char detail[64];
            format_track_title(title, sizeof(title), current_track_index);
            snprintf(detail, sizeof(detail), "%d WAV track%s on SD card", count,
                     count == 1 ? "" : "s");
            lv_label_set_text(title_label, title);
            lv_label_set_text(detail_label, detail);
            if (show_local_status) set_status_locked("Ready", ui_theme_success());
        } else {
            lv_label_set_text(title_label, "No music found");
            lv_label_set_text(detail_label, "Copy WAV files to /sdcard/music");
            if (show_local_status) {
                set_status_locked("SD music library is empty", ui_theme_warning());
            }
        }
        if (library_panel != NULL &&
            !lv_obj_has_flag(library_panel, LV_OBJ_FLAG_HIDDEN)) {
            refresh_library_locked();
        }
        ui_manager_unlock();
    }

    scan_task_handle = NULL;
    if (scan_again_requested && app_active) {
        scan_again_requested = false;
        if (xTaskCreatePinnedToCore(music_scan_task, "music_scan", 4096, NULL, 3,
                                    &scan_task_handle, MUSIC_WORKER_CORE) != pdPASS) {
            scan_task_handle = NULL;
        }
    }
    vTaskDelete(NULL);
}

static void music_schedule_scan(void)
{
    if (scan_task_handle != NULL) {
        scan_again_requested = true;
        return;
    }
    scan_again_requested = false;
    if (xTaskCreatePinnedToCore(music_scan_task, "music_scan", 4096, NULL, 3,
                                &scan_task_handle, MUSIC_WORKER_CORE) != pdPASS) {
        scan_task_handle = NULL;
        music_set_status("Cannot scan SD card", ui_theme_danger());
    }
}

static void music_sync_event_handler(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    (void)arg;
    (void)base;
    if (id != EVENT_MEDIA_SYNC || data == NULL || !app_active) return;
    const event_media_sync_t *event = (const event_media_sync_t *)data;
    if (event->kind != MEDIA_SYNC_KIND_MUSIC) return;

    if (event->state == MEDIA_SYNC_STATE_CHECKING) {
        music_set_status("Checking online library...", ui_theme_text_secondary());
    } else if (event->state == MEDIA_SYNC_STATE_DOWNLOADING) {
        char text[64];
        unsigned percent = event->current_size > 0
                               ? (unsigned)((event->current_bytes * 100U) / event->current_size)
                               : 0;
        snprintf(text, sizeof(text), "Downloading %"PRIu32"/%"PRIu32" - %u%%",
                 event->current_item, event->missing_count, percent);
        music_set_status(text, ui_theme_warning());
    } else if (event->state == MEDIA_SYNC_STATE_COMPLETE ||
               event->state == MEDIA_SYNC_STATE_UP_TO_DATE) {
        music_set_status(event->message, ui_theme_success());
        music_schedule_scan();
    } else if (event->state == MEDIA_SYNC_STATE_ERROR) {
        music_set_status(event->message, ui_theme_danger());
        music_schedule_scan();
    }
}

static void update_track_ui(int index, const music_wav_info_t *info)
{
    if (!app_active || !ui_manager_lock(500)) return;
    char title[MUSIC_TITLE_LEN];
    char detail[96];
    format_track_title(title, sizeof(title), index);
    snprintf(detail, sizeof(detail), "%u Hz | %s | PCM 16-bit",
             (unsigned)info->sample_rate_hz, info->channels == 2 ? "Stereo" : "Mono");
    lv_label_set_text(title_label, title);
    lv_label_set_text(detail_label, detail);
    set_status_locked("Playing from SD card", ui_theme_success());
    lv_bar_set_value(progress_bar, 0, LV_ANIM_OFF);
    ui_manager_unlock();
}

static bool play_wav_file(int index)
{
    bool completed = false;
    bool audio_started = false;
    FILE *file = NULL;
    uint8_t *buffer = NULL;

    ui_sound_stop();
    if (!storage_service_lock(5000)) {
        music_set_status("SD card is busy", ui_theme_danger());
        return false;
    }

    file = fopen(music_files[index], "rb");
    if (file == NULL) {
        music_set_status("Cannot open WAV file", ui_theme_danger());
        goto cleanup;
    }

    music_wav_info_t info = {0};
    esp_err_t err = parse_wav(file, &info);
    if (err != ESP_OK) {
        music_set_status("Unsupported WAV (need PCM 16-bit)", ui_theme_danger());
        ESP_LOGW(TAG, "Unsupported WAV %s: %s", music_files[index], esp_err_to_name(err));
        goto cleanup;
    }

    buffer = heap_caps_aligned_alloc(16, MUSIC_PCM_BUFFER_SIZE,
                                     MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (buffer == NULL) {
        music_set_status("Not enough PSRAM for audio", ui_theme_danger());
        goto cleanup;
    }

    const platform_audio_config_t config = {
        .sample_rate_hz = info.sample_rate_hz,
        .channels = (uint8_t)info.channels,
        .bits_per_sample = (uint8_t)info.bits_per_sample,
    };
    err = audio_service_start(&config, true, false);
    if (err != ESP_OK) {
        music_set_status("Speaker is busy", ui_theme_danger());
        ESP_LOGW(TAG, "Audio start failed: %s", esp_err_to_name(err));
        goto cleanup;
    }
    audio_started = true;

    current_track_index = index;
    playback_bytes = 0;
    playback_data_size = info.data_size;
    playback_byte_rate = info.byte_rate;
    playback_running = true;
    playback_paused = false;
    clear_visualizer_targets();
    update_track_ui(index, &info);

    uint32_t remaining = info.data_size;
    uint32_t keepalive_ms = 0;
    TickType_t last_analysis_tick = 0;
    bool analyzed_once = false;
    while (!worker_stop && requested_track_index < 0 && remaining > 0) {
        if (playback_paused) {
            clear_visualizer_targets();
            vTaskDelay(pdMS_TO_TICKS(15));
            continue;
        }

        size_t wanted = remaining < MUSIC_PCM_BUFFER_SIZE ? remaining : MUSIC_PCM_BUFFER_SIZE;
        wanted -= wanted % info.block_align;
        if (wanted == 0) break;
        size_t read_len = fread(buffer, 1, wanted, file);
        if (read_len == 0) break;

        err = audio_service_write(buffer, read_len);
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "Audio write failed: %s", esp_err_to_name(err));
            break;
        }

        /* Queue PCM to I2S first so spectrum analysis cannot leave the DMA
         * ring empty. At high sample rates a 4 KiB stereo chunk is only about
         * 23 ms, so analyzing every chunk also wastes work between 30 FPS UI
         * refreshes. */
        TickType_t now_tick = xTaskGetTickCount();
        if (!analyzed_once ||
            now_tick - last_analysis_tick >= pdMS_TO_TICKS(MUSIC_VISUALIZER_ANALYSIS_MS)) {
            analyze_pcm((const int16_t *)buffer, read_len, &info);
            last_analysis_tick = now_tick;
            analyzed_once = true;
        }

        remaining -= (uint32_t)read_len;
        playback_bytes += (uint32_t)read_len;
        uint32_t now_ms = now_tick * portTICK_PERIOD_MS;
        if (now_ms - keepalive_ms >= 1000U) {
            session_manager_note_activity(SESSION_REASON_POWER_EVENT);
            keepalive_ms = now_ms;
        }
    }
    completed = remaining == 0;

cleanup:
    playback_running = false;
    playback_paused = false;
    playback_byte_rate = 0;
    clear_visualizer_targets();
    if (audio_started) (void)audio_service_stop();
    if (buffer != NULL) heap_caps_free(buffer);
    if (file != NULL) fclose(file);
    storage_service_unlock();
    return completed;
}

static void music_playback_task(void *arg)
{
    (void)arg;
    int index = current_track_index;
    uint32_t completed_plays = 0;

    while (!worker_stop && music_file_count > 0) {
        int requested = requested_track_index;
        if (requested >= 0 && requested < music_file_count) {
            index = requested;
            completed_plays = 0;
        }
        if (index < 0 || index >= music_file_count) index = 0;
        requested_track_index = -1;

        bool completed = play_wav_file(index);
        if (worker_stop) break;

        requested = requested_track_index;
        if (requested >= 0 && requested < music_file_count) {
            continue;
        }
        if (!completed) break;

        completed_plays++;
        music_repeat_mode_t mode = repeat_mode;
        if (mode == MUSIC_REPEAT_FOREVER ||
            (mode == MUSIC_REPEAT_TWICE && completed_plays < 2U)) {
            continue;
        }

        int count = music_file_count;
        if (count <= 0) break;
        int previous_index = index;
        index = (index + 1) % count;
        completed_plays = 0;
        ESP_LOGI(TAG, "Auto-next after %s: track=%d -> %d",
                 repeat_mode_text(mode), previous_index, index);
    }

    playback_running = false;
    playback_paused = false;
    clear_visualizer_targets();
    if (app_active) {
        music_set_status("Stopped", ui_theme_text_secondary());
    }
    playback_task_handle = NULL;
    vTaskDelete(NULL);
}

static void request_track(int index)
{
    int count = music_file_count;
    if (count <= 0) {
        music_set_status("No WAV music on SD card", ui_theme_warning());
        return;
    }
    while (index < 0) index += count;
    index %= count;
    requested_track_index = index;
    playback_paused = false;

    if (playback_task_handle == NULL) {
        worker_stop = false;
        if (xTaskCreatePinnedToCore(music_playback_task, "music_player", MUSIC_WORKER_STACK,
                                    NULL, MUSIC_WORKER_PRIORITY, &playback_task_handle,
                                    MUSIC_WORKER_CORE) != pdPASS) {
            playback_task_handle = NULL;
            music_set_status("Cannot start music task", ui_theme_danger());
        }
    }
}

static void visualizer_timer_cb(lv_timer_t *timer)
{
    (void)timer;
    uint32_t total_level = 0;
    for (size_t i = 0; i < MUSIC_VISUALIZER_BARS; ++i) {
        uint8_t target = playback_paused || !playback_running ? 0 : visualizer_target[i];
        uint8_t current = visualizer_level[i];
        if (target >= current) {
            current = (uint8_t)((current + target * 2U) / 3U);
        } else {
            current = current > 5U ? (uint8_t)(current - 5U) : 0;
        }
        visualizer_level[i] = current;
        total_level += current;

        int32_t height = MUSIC_VISUALIZER_MIN_BAR_HEIGHT +
                         (current * (MUSIC_VISUALIZER_MAX_BAR_HEIGHT -
                                     MUSIC_VISUALIZER_MIN_BAR_HEIGHT)) / 100;
        lv_obj_set_height(visualizer_bars[i], height);
        lv_obj_set_y(visualizer_bars[i], MUSIC_VISUALIZER_HEIGHT - 12 - height);
    }

    uint32_t average = total_level / MUSIC_VISUALIZER_BARS;
    lv_obj_set_style_border_color(visualizer,
                                  average > 45 ? lv_color_hex(0xFF2D55)
                                               : lv_color_hex(0x5E5CE6),
                                  0);

    bool play_icon_is_pause = playback_task_handle != NULL && !playback_paused;
    if (play_icon_is_pause != last_play_icon_is_pause) {
        lv_label_set_text(play_label, play_icon_is_pause ? LV_SYMBOL_PAUSE : LV_SYMBOL_PLAY);
        last_play_icon_is_pause = play_icon_is_pause;
    }

    uint32_t byte_rate = playback_byte_rate;
    uint32_t data_size = playback_data_size;
    uint32_t bytes = playback_bytes;
    uint32_t elapsed = byte_rate > 0 ? bytes / byte_rate : 0;
    uint32_t duration = byte_rate > 0 ? data_size / byte_rate : 0;
    int progress = data_size > 0 ? (int)(((uint64_t)bytes * 100U) / data_size) : 0;
    if (progress > 100) progress = 100;
    if (progress != last_progress_value) {
        lv_bar_set_value(progress_bar, progress, LV_ANIM_OFF);
        last_progress_value = progress;
    }
    if (elapsed != last_elapsed_second || duration != last_duration_second) {
        char elapsed_text[12];
        char duration_text[12];
        char combined[32];
        format_time(elapsed_text, sizeof(elapsed_text), elapsed);
        format_time(duration_text, sizeof(duration_text), duration);
        snprintf(combined, sizeof(combined), "%s / %s", elapsed_text, duration_text);
        lv_label_set_text(time_label, combined);
        last_elapsed_second = elapsed;
        last_duration_second = duration;
    }
}

static void play_click_cb(lv_event_t *event)
{
    (void)event;
    if (playback_task_handle == NULL) {
        request_track(current_track_index);
        return;
    }
    playback_paused = !playback_paused;
    music_set_status(playback_paused ? "Paused" : "Playing from SD card",
                     playback_paused ? ui_theme_warning() : ui_theme_success());
}

static void previous_click_cb(lv_event_t *event)
{
    (void)event;
    request_track(current_track_index - 1);
}

static void next_click_cb(lv_event_t *event)
{
    (void)event;
    request_track(current_track_index + 1);
}

static void set_music_volume(int delta)
{
    int value = (int)current_volume_percent + delta;
    if (value < 0) value = 0;
    if (value > 100) value = 100;
    current_volume_percent = (uint32_t)value;
    (void)storage_manager_set_u32(MUSIC_PREF_VOLUME, current_volume_percent);
    (void)storage_manager_set_u32(MUSIC_PREF_SILENT, 0U);
    (void)audio_service_set_volume((float)current_volume_percent);
    update_control_labels_locked();

    char status[32];
    snprintf(status, sizeof(status), "Volume: %"PRIu32"%%", current_volume_percent);
    set_status_locked(status, current_volume_percent == 0U
                                  ? ui_theme_warning() : ui_theme_success());
}

static void volume_down_click_cb(lv_event_t *event)
{
    (void)event;
    set_music_volume(-(int)MUSIC_VOLUME_STEP);
}

static void volume_up_click_cb(lv_event_t *event)
{
    (void)event;
    set_music_volume((int)MUSIC_VOLUME_STEP);
}

static void repeat_click_cb(lv_event_t *event)
{
    (void)event;
    if (repeat_mode == MUSIC_REPEAT_ONCE) repeat_mode = MUSIC_REPEAT_TWICE;
    else if (repeat_mode == MUSIC_REPEAT_TWICE) repeat_mode = MUSIC_REPEAT_FOREVER;
    else repeat_mode = MUSIC_REPEAT_ONCE;
    (void)storage_manager_set_u32(MUSIC_PREF_REPEAT, (uint32_t)repeat_mode);
    update_control_labels_locked();

    char status[40];
    snprintf(status, sizeof(status), "Replay mode: %s", repeat_mode_text(repeat_mode));
    set_status_locked(status, lv_color_hex(0xBF5AF2));
}

static void library_close_click_cb(lv_event_t *event)
{
    (void)event;
    if (library_panel != NULL) {
        lv_obj_add_flag(library_panel, LV_OBJ_FLAG_HIDDEN);
        lv_obj_clean(library_list);
    }
}

static void library_open_click_cb(lv_event_t *event)
{
    (void)event;
    refresh_library_locked();
    lv_obj_remove_flag(library_panel, LV_OBJ_FLAG_HIDDEN);
    lv_obj_move_foreground(library_panel);
}

static void library_cleanup_async(void *data)
{
    (void)data;
    if (library_list != NULL) lv_obj_clean(library_list);
}

static void track_click_cb(lv_event_t *event)
{
    int index = (int)(intptr_t)lv_event_get_user_data(event);
    if (library_panel != NULL) {
        lv_obj_add_flag(library_panel, LV_OBJ_FLAG_HIDDEN);
        (void)lv_async_call(library_cleanup_async, NULL);
    }
    request_track(index);
}

static void back_click_cb(lv_event_t *event)
{
    (void)event;
    (void)app_manager_back();
}

static lv_obj_t *create_round_button(lv_obj_t *parent, int32_t size, lv_color_t color,
                                     const char *symbol, lv_event_cb_t callback)
{
    lv_obj_t *button = lv_button_create(parent);
    lv_obj_set_size(button, size, size);
    lv_obj_set_style_radius(button, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(button, color, 0);
    lv_obj_set_style_border_width(button, 0, 0);
    lv_obj_add_event_cb(button, callback, LV_EVENT_CLICKED, NULL);
    lv_obj_t *label = lv_label_create(button);
    lv_label_set_text(label, symbol);
    lv_obj_set_style_text_font(label, size >= 70 ? &lv_font_montserrat_32
                                                 : &lv_font_montserrat_14, 0);
    lv_obj_center(label);
    return button;
}

static lv_obj_t *create_action_button(lv_obj_t *parent, int32_t width, const char *text,
                                      lv_event_cb_t callback)
{
    lv_obj_t *button = lv_button_create(parent);
    lv_obj_set_size(button, width, 42);
    lv_obj_set_style_radius(button, 16, 0);
    lv_obj_set_style_bg_color(button, lv_color_hex(0x2C2C38), 0);
    lv_obj_set_style_border_width(button, 0, 0);
    lv_obj_set_style_pad_all(button, 0, 0);
    lv_obj_add_event_cb(button, callback, LV_EVENT_CLICKED, NULL);
    lv_obj_t *label = lv_label_create(button);
    lv_label_set_text(label, text);
    lv_obj_set_style_text_font(label, &lv_font_montserrat_14, 0);
    lv_obj_set_style_text_color(label, ui_theme_text_primary(), 0);
    lv_obj_center(label);
    return label;
}

static esp_err_t music_init(void)
{
    if (!ui_manager_lock(1000)) return ESP_ERR_TIMEOUT;

    screen = ui_manager_create_screen();
    lv_obj_set_style_bg_color(screen, lv_color_hex(0x050509), 0);
    lv_obj_set_style_bg_opa(screen, LV_OPA_COVER, 0);

    lv_obj_t *header = lv_label_create(screen);
    lv_label_set_text(header, "Music");
    lv_obj_set_style_text_font(header, &ui_font_Title, 0);
    lv_obj_set_style_text_color(header, ui_theme_text_primary(), 0);
    lv_obj_align(header, LV_ALIGN_TOP_MID, 0, 12);

    status_label = lv_label_create(screen);
    lv_label_set_text(status_label, "Scanning SD card...");
    lv_obj_set_style_text_font(status_label, &lv_font_montserrat_14, 0);
    lv_obj_set_style_text_color(status_label, ui_theme_text_secondary(), 0);
    lv_obj_align(status_label, LV_ALIGN_TOP_MID, 0, 38);

    visualizer = lv_obj_create(screen);
    lv_obj_set_size(visualizer, 382, MUSIC_VISUALIZER_HEIGHT);
    lv_obj_align(visualizer, LV_ALIGN_TOP_MID, 0, 66);
    lv_obj_set_style_bg_color(visualizer, lv_color_hex(0x101018), 0);
    lv_obj_set_style_bg_opa(visualizer, LV_OPA_COVER, 0);
    lv_obj_set_style_border_color(visualizer, lv_color_hex(0x5E5CE6), 0);
    lv_obj_set_style_border_width(visualizer, 1, 0);
    lv_obj_set_style_radius(visualizer, 22, 0);
    lv_obj_set_style_pad_all(visualizer, 0, 0);
    lv_obj_clear_flag(visualizer, LV_OBJ_FLAG_SCROLLABLE);

    for (size_t i = 0; i < MUSIC_VISUALIZER_BARS; ++i) {
        lv_obj_t *bar = lv_obj_create(visualizer);
        visualizer_bars[i] = bar;
        lv_obj_set_size(bar, 14, MUSIC_VISUALIZER_MIN_BAR_HEIGHT);
        lv_obj_set_pos(bar, 16 + (int32_t)i * 24,
                       MUSIC_VISUALIZER_HEIGHT - 12 - MUSIC_VISUALIZER_MIN_BAR_HEIGHT);
        lv_obj_set_style_radius(bar, 7, 0);
        uint32_t color = i < 5 ? 0x5E5CE6 : (i < 10 ? 0xBF5AF2 : 0xFF2D55);
        lv_obj_set_style_bg_color(bar, lv_color_hex(color), 0);
        lv_obj_set_style_bg_opa(bar, LV_OPA_COVER, 0);
        lv_obj_set_style_border_width(bar, 0, 0);
        lv_obj_clear_flag(bar, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
    }

    title_label = lv_label_create(screen);
    lv_label_set_text(title_label, "No track selected");
    lv_obj_set_width(title_label, 360);
    lv_label_set_long_mode(title_label, LV_LABEL_LONG_DOT);
    lv_obj_set_style_text_align(title_label, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_font(title_label, &ui_font_vietnamese_18, 0);
    lv_obj_set_style_text_color(title_label, ui_theme_text_primary(), 0);
    lv_obj_align(title_label, LV_ALIGN_TOP_MID, 0, 251);

    detail_label = lv_label_create(screen);
    lv_label_set_text(detail_label, "WAV PCM 16-bit from SD card");
    lv_obj_set_width(detail_label, 360);
    lv_label_set_long_mode(detail_label, LV_LABEL_LONG_DOT);
    lv_obj_set_style_text_align(detail_label, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_font(detail_label, &lv_font_montserrat_14, 0);
    lv_obj_set_style_text_color(detail_label, ui_theme_text_secondary(), 0);
    lv_obj_align(detail_label, LV_ALIGN_TOP_MID, 0, 279);

    progress_bar = lv_bar_create(screen);
    lv_obj_set_size(progress_bar, 300, 6);
    lv_obj_align(progress_bar, LV_ALIGN_TOP_MID, 0, 309);
    lv_obj_set_style_bg_color(progress_bar, lv_color_hex(0x25252F), LV_PART_MAIN);
    lv_obj_set_style_bg_color(progress_bar, lv_color_hex(0xFF2D55), LV_PART_INDICATOR);
    lv_bar_set_range(progress_bar, 0, 100);
    lv_bar_set_value(progress_bar, 0, LV_ANIM_OFF);

    time_label = lv_label_create(screen);
    lv_label_set_text(time_label, "00:00 / 00:00");
    lv_obj_set_style_text_font(time_label, &lv_font_montserrat_14, 0);
    lv_obj_set_style_text_color(time_label, ui_theme_text_secondary(), 0);
    lv_obj_align(time_label, LV_ALIGN_TOP_MID, 0, 320);

    lv_obj_t *previous = create_round_button(screen, 54, lv_color_hex(0x2C2C38),
                                             LV_SYMBOL_PREV, previous_click_cb);
    lv_obj_align(previous, LV_ALIGN_TOP_MID, -92, 350);

    lv_obj_t *play = create_round_button(screen, 74, lv_color_hex(0xFF2D55),
                                         LV_SYMBOL_PLAY, play_click_cb);
    lv_obj_align(play, LV_ALIGN_TOP_MID, 0, 340);
    play_label = lv_obj_get_child(play, 0);

    lv_obj_t *next = create_round_button(screen, 54, lv_color_hex(0x2C2C38),
                                         LV_SYMBOL_NEXT, next_click_cb);
    lv_obj_align(next, LV_ALIGN_TOP_MID, 92, 350);

    (void)ui_manager_create_back_button(screen, back_click_cb, NULL);

    lv_obj_t *controls = lv_obj_create(screen);
    lv_obj_set_size(controls, 390, 46);
    lv_obj_align(controls, LV_ALIGN_BOTTOM_MID, 0, -25);
    lv_obj_set_style_bg_opa(controls, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(controls, 0, 0);
    lv_obj_set_style_pad_all(controls, 2, 0);
    lv_obj_set_style_pad_column(controls, 6, 0);
    lv_obj_set_flex_flow(controls, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(controls, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER,
                          LV_FLEX_ALIGN_CENTER);
    lv_obj_clear_flag(controls, LV_OBJ_FLAG_SCROLLABLE);

    (void)create_action_button(controls, 72, LV_SYMBOL_LIST " List",
                               library_open_click_cb);
    (void)create_action_button(controls, 46, LV_SYMBOL_VOLUME_MID,
                               volume_down_click_cb);

    lv_obj_t *volume_box = lv_obj_create(controls);
    lv_obj_set_size(volume_box, 58, 42);
    lv_obj_set_style_radius(volume_box, 14, 0);
    lv_obj_set_style_bg_color(volume_box, lv_color_hex(0x171720), 0);
    lv_obj_set_style_border_width(volume_box, 0, 0);
    lv_obj_set_style_pad_all(volume_box, 0, 0);
    lv_obj_clear_flag(volume_box, LV_OBJ_FLAG_SCROLLABLE);
    volume_label = lv_label_create(volume_box);
    lv_obj_set_style_text_font(volume_label, &lv_font_montserrat_14, 0);
    lv_obj_set_style_text_color(volume_label, ui_theme_text_primary(), 0);
    lv_obj_center(volume_label);

    (void)create_action_button(controls, 46, LV_SYMBOL_VOLUME_MAX,
                               volume_up_click_cb);
    repeat_label = create_action_button(controls, 108, LV_SYMBOL_LOOP " 1x",
                                        repeat_click_cb);
    update_control_labels_locked();

    library_panel = lv_obj_create(screen);
    lv_obj_set_size(library_panel, 390, 466);
    lv_obj_align(library_panel, LV_ALIGN_CENTER, 0, 0);
    lv_obj_set_style_bg_color(library_panel, lv_color_hex(0x0B0B12), 0);
    lv_obj_set_style_bg_opa(library_panel, LV_OPA_COVER, 0);
    lv_obj_set_style_border_color(library_panel, lv_color_hex(0x5E5CE6), 0);
    lv_obj_set_style_border_width(library_panel, 1, 0);
    lv_obj_set_style_radius(library_panel, 22, 0);
    lv_obj_set_style_pad_all(library_panel, 10, 0);
    lv_obj_clear_flag(library_panel, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *library_title = lv_label_create(library_panel);
    lv_label_set_text(library_title, LV_SYMBOL_LIST "  Music library");
    lv_obj_set_style_text_font(library_title, &ui_font_vietnamese_18, 0);
    lv_obj_set_style_text_color(library_title, ui_theme_text_primary(), 0);
    lv_obj_align(library_title, LV_ALIGN_TOP_LEFT, 10, 4);

    lv_obj_t *library_close = lv_button_create(library_panel);
    lv_obj_set_size(library_close, 42, 34);
    lv_obj_align(library_close, LV_ALIGN_TOP_RIGHT, -2, 0);
    lv_obj_set_style_radius(library_close, 14, 0);
    lv_obj_set_style_bg_color(library_close, lv_color_hex(0x2C2C38), 0);
    lv_obj_add_event_cb(library_close, library_close_click_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_t *close_label = lv_label_create(library_close);
    lv_label_set_text(close_label, LV_SYMBOL_CLOSE);
    lv_obj_center(close_label);

    library_list = lv_obj_create(library_panel);
    lv_obj_set_size(library_list, 366, 402);
    lv_obj_align(library_list, LV_ALIGN_BOTTOM_MID, 0, 0);
    lv_obj_set_style_bg_opa(library_list, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(library_list, 0, 0);
    lv_obj_set_style_pad_all(library_list, 4, 0);
    lv_obj_set_style_pad_row(library_list, 8, 0);
    lv_obj_set_flex_flow(library_list, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(library_list, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER,
                          LV_FLEX_ALIGN_CENTER);
    lv_obj_set_scroll_dir(library_list, LV_DIR_VER);
    lv_obj_add_flag(library_panel, LV_OBJ_FLAG_HIDDEN);

    ui_manager_unlock();
    return event_bus_subscribe(EVENT_MEDIA_SYNC, music_sync_event_handler, NULL);
}

static esp_err_t music_enter(void *param)
{
    (void)param;
    uint32_t volume = MUSIC_DEFAULT_VOLUME;
    uint32_t silent = 0;
    uint32_t saved_repeat = MUSIC_REPEAT_ONCE;
    (void)storage_manager_get_u32(MUSIC_PREF_VOLUME, &volume);
    (void)storage_manager_get_u32(MUSIC_PREF_SILENT, &silent);
    (void)storage_manager_get_u32(MUSIC_PREF_REPEAT, &saved_repeat);
    if (volume > 100U) volume = 100U;
    current_volume_percent = silent != 0U ? 0U : volume;
    repeat_mode = saved_repeat >= MUSIC_REPEAT_ONCE && saved_repeat <= MUSIC_REPEAT_FOREVER
                      ? (music_repeat_mode_t)saved_repeat : MUSIC_REPEAT_ONCE;

    app_active = true;
    worker_stop = false;
    clear_visualizer_targets();
    memset(visualizer_level, 0, sizeof(visualizer_level));
    last_play_icon_is_pause = false;
    last_progress_value = -1;
    last_elapsed_second = UINT32_MAX;
    last_duration_second = UINT32_MAX;

    esp_err_t err = screen_manager_show(screen);
    if (err != ESP_OK) {
        app_active = false;
        return err;
    }

    if (ui_manager_lock(500)) {
        set_status_locked("Scanning SD card...", ui_theme_text_secondary());
        update_control_labels_locked();
        if (library_panel != NULL) lv_obj_add_flag(library_panel, LV_OBJ_FLAG_HIDDEN);
        if (visualizer_timer == NULL) {
            visualizer_timer = lv_timer_create(visualizer_timer_cb, 33, NULL);
        }
        ui_manager_unlock();
    }

    music_schedule_scan();
    esp_err_t sync_err = media_sync_service_request(MEDIA_SYNC_KIND_MUSIC);
    if (sync_err != ESP_OK && sync_err != ESP_ERR_INVALID_STATE) {
        ESP_LOGW(TAG, "Cannot start music sync: %s", esp_err_to_name(sync_err));
    } else if (sync_err == ESP_ERR_INVALID_STATE) {
        event_media_sync_t snapshot = {0};
        if (media_sync_service_get_snapshot(&snapshot) == ESP_OK &&
            snapshot.kind != MEDIA_SYNC_KIND_MUSIC) {
            music_set_status("Media sync busy; using local files", ui_theme_text_secondary());
        }
    }
    return ESP_OK;
}

static esp_err_t music_exit(void)
{
    app_active = false;
    worker_stop = true;
    playback_paused = false;
    requested_track_index = -1;
    clear_visualizer_targets();

    for (int i = 0; i < 300 && playback_task_handle != NULL; ++i) {
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    if (playback_task_handle != NULL) {
        app_active = true;
        ESP_LOGW(TAG, "Music task did not stop before app leave");
        return ESP_ERR_TIMEOUT;
    }

    if (ui_manager_lock(500)) {
        if (visualizer_timer != NULL) {
            lv_timer_delete(visualizer_timer);
            visualizer_timer = NULL;
        }
        ui_manager_unlock();
    }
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
    };
    return &app;
}
