#include "recorder_app.h"

#include <dirent.h>
#include <errno.h>
#include <inttypes.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>

#include "audio_service.h"
#include "esp_attr.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "screen_manager.h"
#include "session_manager.h"
#include "storage_service.h"
#include "time_service.h"
#include "ui_manager.h"
#include "ui_sound.h"
#include "ui_theme.h"

LV_FONT_DECLARE(ui_font_Title);
LV_FONT_DECLARE(ui_font_Subtitle);
LV_FONT_DECLARE(ui_font_vietnamese_18);
LV_FONT_DECLARE(lv_font_montserrat_14);

#define RECORDER_DIRECTORY "/sdcard/recordings"
#define RECORDER_SAMPLE_RATE_HZ 16000U
#define RECORDER_CHANNELS 1U
#define RECORDER_BITS_PER_SAMPLE 16U
#define RECORDER_BYTES_PER_SECOND \
    (RECORDER_SAMPLE_RATE_HZ * RECORDER_CHANNELS * (RECORDER_BITS_PER_SAMPLE / 8U))
#define RECORDER_BUFFER_SIZE 4096U
#define RECORDER_PATH_SIZE 192U
#define RECORDER_TASK_STACK 6144U
#define RECORDER_TASK_PRIORITY 4U
#define RECORDER_TASK_CORE 0
#define RECORDER_UI_PERIOD_MS 50U
#define RECORDER_STOP_TIMEOUT_MS 5000U
#define RECORDER_VISUALIZER_BARS 15U
#define RECORDER_VISUALIZER_HEIGHT 150
#define RECORDER_MAX_FILES 32
#define RECORDER_SCAN_STACK 5120U

typedef enum {
    RECORDER_STATE_IDLE = 0,
    RECORDER_STATE_STARTING,
    RECORDER_STATE_RECORDING,
    RECORDER_STATE_STOPPING,
    RECORDER_STATE_PLAYBACK_STARTING,
    RECORDER_STATE_PLAYING,
    RECORDER_STATE_PAUSED,
    RECORDER_STATE_PLAYBACK_STOPPING,
    RECORDER_STATE_FINISHED,
    RECORDER_STATE_ERROR,
} recorder_state_t;

typedef enum {
    RECORDER_FAILURE_NONE = 0,
    RECORDER_FAILURE_MEMORY,
    RECORDER_FAILURE_SD,
    RECORDER_FAILURE_DIRECTORY,
    RECORDER_FAILURE_FILE,
    RECORDER_FAILURE_AUDIO,
    RECORDER_FAILURE_WRITE,
    RECORDER_FAILURE_PLAYBACK,
} recorder_failure_t;

typedef struct {
    recorder_state_t state;
    recorder_failure_t failure;
    esp_err_t error;
    uint32_t data_bytes;
    uint32_t total_bytes;
    uint32_t byte_rate;
    uint8_t peak_percent;
    char path[RECORDER_PATH_SIZE];
} recorder_snapshot_t;

typedef struct {
    uint16_t channels;
    uint32_t sample_rate_hz;
    uint32_t byte_rate;
    uint16_t block_align;
    uint16_t bits_per_sample;
    uint32_t data_size;
} recorder_wav_info_t;

static const char *TAG = "recorder_app";

static lv_obj_t *screen;
static lv_obj_t *status_label;
static lv_obj_t *duration_label;
static lv_obj_t *file_label;
static lv_obj_t *record_button;
static lv_obj_t *record_button_label;
static lv_obj_t *play_button;
static lv_obj_t *play_button_label;
static lv_obj_t *library_button;
static lv_obj_t *previous_button;
static lv_obj_t *next_button;
static lv_obj_t *library_panel;
static lv_obj_t *library_list;
static lv_obj_t *visualizer_bars[RECORDER_VISUALIZER_BARS];
static lv_timer_t *recorder_timer;

static portMUX_TYPE snapshot_lock = portMUX_INITIALIZER_UNLOCKED;
static recorder_snapshot_t recorder_snapshot = {
    .state = RECORDER_STATE_IDLE,
    .error = ESP_OK,
};
static TaskHandle_t recorder_task_handle;
static TaskHandle_t playback_task_handle;
static TaskHandle_t scan_task_handle;
static volatile bool recorder_stop_requested;
static volatile bool playback_stop_requested;
static volatile bool playback_paused;
static volatile bool rescan_requested;
static volatile bool app_active;
static bool back_requested;
static bool back_dispatch_pending;
static bool pending_record_start;
static int pending_playback_index = -1;
static recorder_state_t last_ui_state = (recorder_state_t)-1;
static uint32_t last_ui_second = UINT32_MAX;
static uint8_t level_history[RECORDER_VISUALIZER_BARS];

EXT_RAM_BSS_ATTR static char recording_files[RECORDER_MAX_FILES][RECORDER_PATH_SIZE];
EXT_RAM_BSS_ATTR static uint32_t recording_data_sizes[RECORDER_MAX_FILES];
static int recording_file_count;
static int selected_recording_index;
static SemaphoreHandle_t recordings_mutex;
static char playback_requested_path[RECORDER_PATH_SIZE];
static char pending_delete_path[RECORDER_PATH_SIZE];
static volatile bool library_refresh_pending;
static volatile bool last_operation_was_recording = true;

static void put_le16(uint8_t *target, uint16_t value)
{
    target[0] = (uint8_t)value;
    target[1] = (uint8_t)(value >> 8);
}

static void put_le32(uint8_t *target, uint32_t value)
{
    target[0] = (uint8_t)value;
    target[1] = (uint8_t)(value >> 8);
    target[2] = (uint8_t)(value >> 16);
    target[3] = (uint8_t)(value >> 24);
}

static uint16_t get_le16(const uint8_t *source)
{
    return (uint16_t)source[0] | ((uint16_t)source[1] << 8);
}

static uint32_t get_le32(const uint8_t *source)
{
    return (uint32_t)source[0] | ((uint32_t)source[1] << 8) |
           ((uint32_t)source[2] << 16) | ((uint32_t)source[3] << 24);
}

static esp_err_t write_wav_header(FILE *file, uint32_t data_bytes)
{
    if (file == NULL) return ESP_ERR_INVALID_ARG;

    uint8_t header[44] = {0};
    memcpy(header + 0, "RIFF", 4);
    put_le32(header + 4, data_bytes + 36U);
    memcpy(header + 8, "WAVE", 4);
    memcpy(header + 12, "fmt ", 4);
    put_le32(header + 16, 16U);
    put_le16(header + 20, 1U);
    put_le16(header + 22, RECORDER_CHANNELS);
    put_le32(header + 24, RECORDER_SAMPLE_RATE_HZ);
    put_le32(header + 28, RECORDER_BYTES_PER_SECOND);
    put_le16(header + 32, RECORDER_CHANNELS * (RECORDER_BITS_PER_SAMPLE / 8U));
    put_le16(header + 34, RECORDER_BITS_PER_SAMPLE);
    memcpy(header + 36, "data", 4);
    put_le32(header + 40, data_bytes);

    return fwrite(header, 1, sizeof(header), file) == sizeof(header) ? ESP_OK : ESP_FAIL;
}

static void snapshot_set_state(recorder_state_t state, recorder_failure_t failure,
                               esp_err_t error)
{
    taskENTER_CRITICAL(&snapshot_lock);
    recorder_snapshot.state = state;
    recorder_snapshot.failure = failure;
    recorder_snapshot.error = error;
    if (state != RECORDER_STATE_RECORDING && state != RECORDER_STATE_PLAYING) {
        recorder_snapshot.peak_percent = 0;
    }
    taskEXIT_CRITICAL(&snapshot_lock);
}

static void snapshot_reset_for_recording(void)
{
    taskENTER_CRITICAL(&snapshot_lock);
    recorder_snapshot = (recorder_snapshot_t) {
        .state = RECORDER_STATE_STARTING,
        .failure = RECORDER_FAILURE_NONE,
        .error = ESP_OK,
        .byte_rate = RECORDER_BYTES_PER_SECOND,
    };
    taskEXIT_CRITICAL(&snapshot_lock);
}

static void snapshot_set_path(const char *path)
{
    taskENTER_CRITICAL(&snapshot_lock);
    snprintf(recorder_snapshot.path, sizeof(recorder_snapshot.path), "%s",
             path != NULL ? path : "");
    taskEXIT_CRITICAL(&snapshot_lock);
}

static void snapshot_set_audio_progress(uint32_t data_bytes, uint8_t peak_percent)
{
    taskENTER_CRITICAL(&snapshot_lock);
    recorder_snapshot.data_bytes = data_bytes;
    recorder_snapshot.peak_percent = peak_percent;
    taskEXIT_CRITICAL(&snapshot_lock);
}

static void snapshot_set_audio_details(const char *path, uint32_t data_bytes,
                                       uint32_t total_bytes, uint32_t byte_rate,
                                       uint8_t peak_percent)
{
    taskENTER_CRITICAL(&snapshot_lock);
    if (path != NULL) {
        snprintf(recorder_snapshot.path, sizeof(recorder_snapshot.path), "%s", path);
    }
    recorder_snapshot.data_bytes = data_bytes;
    recorder_snapshot.total_bytes = total_bytes;
    recorder_snapshot.byte_rate = byte_rate;
    recorder_snapshot.peak_percent = peak_percent;
    taskEXIT_CRITICAL(&snapshot_lock);
}

static recorder_snapshot_t snapshot_get(void)
{
    recorder_snapshot_t copy;
    taskENTER_CRITICAL(&snapshot_lock);
    copy = recorder_snapshot;
    taskEXIT_CRITICAL(&snapshot_lock);
    return copy;
}

static uint8_t pcm_peak_percent(const int16_t *samples, size_t sample_count)
{
    uint32_t peak = 0;
    for (size_t i = 0; i < sample_count; ++i) {
        int32_t sample = samples[i];
        uint32_t magnitude = sample < 0 ? (uint32_t)(-sample) : (uint32_t)sample;
        if (magnitude > peak) peak = magnitude;
    }
    uint32_t percent = (peak * 100U) / 32768U;
    return (uint8_t)(percent > 100U ? 100U : percent);
}

static bool path_is_available(const char *path)
{
    return path != NULL && access(path, F_OK) != 0;
}

static esp_err_t build_recording_path(char *path, size_t path_size)
{
    if (path == NULL || path_size == 0) return ESP_ERR_INVALID_ARG;

    platform_datetime_t now = {0};
    if (time_service_get(&now) == ESP_OK && now.year >= 2024 && now.year <= 2099) {
        for (unsigned suffix = 0; suffix < 100; ++suffix) {
            int length;
            if (suffix == 0) {
                length = snprintf(path, path_size,
                                  RECORDER_DIRECTORY "/REC_%04u%02u%02u_%02u%02u%02u.wav",
                                  now.year, now.month, now.day,
                                  now.hour, now.minute, now.second);
            } else {
                length = snprintf(path, path_size,
                                  RECORDER_DIRECTORY "/REC_%04u%02u%02u_%02u%02u%02u_%02u.wav",
                                  now.year, now.month, now.day,
                                  now.hour, now.minute, now.second, suffix);
            }
            if (length > 0 && (size_t)length < path_size && path_is_available(path)) {
                return ESP_OK;
            }
        }
    }

    for (unsigned index = 1; index <= 9999; ++index) {
        int length = snprintf(path, path_size, RECORDER_DIRECTORY "/REC_%04u.wav", index);
        if (length > 0 && (size_t)length < path_size && path_is_available(path)) {
            return ESP_OK;
        }
    }
    return ESP_ERR_NOT_FOUND;
}

static const char *path_basename(const char *path)
{
    const char *slash = path != NULL ? strrchr(path, '/') : NULL;
    return slash != NULL ? slash + 1 : (path != NULL ? path : "");
}

static bool has_wav_extension(const char *name)
{
    size_t length = name != NULL ? strlen(name) : 0;
    return length >= 4 && strcasecmp(name + length - 4, ".wav") == 0;
}

static esp_err_t parse_recording_wav(FILE *file, recorder_wav_info_t *info)
{
    if (file == NULL || info == NULL) return ESP_ERR_INVALID_ARG;
    uint8_t riff[12];
    if (fread(riff, 1, sizeof(riff), file) != sizeof(riff) ||
        memcmp(riff, "RIFF", 4) != 0 || memcmp(riff + 8, "WAVE", 4) != 0) {
        return ESP_ERR_INVALID_RESPONSE;
    }

    bool found_format = false;
    while (true) {
        uint8_t header[8];
        if (fread(header, 1, sizeof(header), file) != sizeof(header)) {
            return ESP_ERR_NOT_FOUND;
        }
        uint32_t chunk_size = get_le32(header + 4);
        if (memcmp(header, "fmt ", 4) == 0) {
            uint8_t format[16];
            if (chunk_size < sizeof(format) ||
                fread(format, 1, sizeof(format), file) != sizeof(format)) {
                return ESP_ERR_INVALID_SIZE;
            }
            if (get_le16(format) != 1U) return ESP_ERR_NOT_SUPPORTED;
            info->channels = get_le16(format + 2);
            info->sample_rate_hz = get_le32(format + 4);
            info->byte_rate = get_le32(format + 8);
            info->block_align = get_le16(format + 12);
            info->bits_per_sample = get_le16(format + 14);
            long remaining = (long)chunk_size - (long)sizeof(format) +
                             (long)(chunk_size & 1U);
            if (remaining > 0 && fseek(file, remaining, SEEK_CUR) != 0) {
                return ESP_FAIL;
            }
            found_format = true;
        } else if (memcmp(header, "data", 4) == 0) {
            if (!found_format) return ESP_ERR_INVALID_RESPONSE;
            info->data_size = chunk_size;
            break;
        } else if (fseek(file, (long)chunk_size + (long)(chunk_size & 1U),
                         SEEK_CUR) != 0) {
            return ESP_FAIL;
        }
    }

    if (info->bits_per_sample != 16U ||
        (info->channels != 1U && info->channels != 2U) ||
        info->sample_rate_hz < 8000U || info->sample_rate_hz > 48000U ||
        info->block_align != info->channels * sizeof(int16_t) ||
        info->byte_rate == 0U) {
        return ESP_ERR_NOT_SUPPORTED;
    }
    return ESP_OK;
}

static int recording_path_compare_desc(const void *left, const void *right)
{
    return -strcasecmp((const char *)left, (const char *)right);
}

static bool copy_recording_entry(int index, char *path, size_t path_size,
                                 uint32_t *data_size)
{
    if (recordings_mutex == NULL || path == NULL || path_size == 0 ||
        xSemaphoreTake(recordings_mutex, pdMS_TO_TICKS(100)) != pdTRUE) {
        return false;
    }
    bool valid = index >= 0 && index < recording_file_count;
    if (valid) {
        snprintf(path, path_size, "%s", recording_files[index]);
        if (data_size != NULL) *data_size = recording_data_sizes[index];
    }
    xSemaphoreGive(recordings_mutex);
    return valid;
}

static int get_recording_count(void)
{
    if (recordings_mutex == NULL ||
        xSemaphoreTake(recordings_mutex, pdMS_TO_TICKS(100)) != pdTRUE) {
        return 0;
    }
    int count = recording_file_count;
    xSemaphoreGive(recordings_mutex);
    return count;
}

static void recorder_scan_task(void *arg)
{
    (void)arg;
    char (*files)[RECORDER_PATH_SIZE] = heap_caps_calloc(
        RECORDER_MAX_FILES, RECORDER_PATH_SIZE, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    uint32_t *sizes = heap_caps_calloc(RECORDER_MAX_FILES, sizeof(uint32_t),
                                       MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    int count = 0;
    bool scan_ok = false;
    recorder_failure_t scan_failure = RECORDER_FAILURE_NONE;
    esp_err_t scan_error = ESP_OK;

    if (files == NULL || sizes == NULL) {
        scan_failure = RECORDER_FAILURE_MEMORY;
        scan_error = ESP_ERR_NO_MEM;
    } else if ((scan_error = storage_service_mount_sd()) != ESP_OK) {
        scan_failure = RECORDER_FAILURE_SD;
    } else if (!storage_service_lock(5000)) {
        scan_failure = RECORDER_FAILURE_SD;
        scan_error = ESP_ERR_TIMEOUT;
    } else {
        scan_ok = true;
        (void)mkdir(RECORDER_DIRECTORY, 0775);
        if (pending_delete_path[0] != '\0') {
            ESP_LOGI(TAG, "Deleting recording: %s", pending_delete_path);
            (void)remove(pending_delete_path);
            pending_delete_path[0] = '\0';
        }

        DIR *directory = opendir(RECORDER_DIRECTORY);
        if (directory != NULL) {
            struct dirent *entry;
            while (count < RECORDER_MAX_FILES &&
                   (entry = readdir(directory)) != NULL) {
                if (entry->d_name[0] == '.' || !has_wav_extension(entry->d_name)) continue;
                int length = snprintf(files[count], RECORDER_PATH_SIZE, "%s/%s",
                                      RECORDER_DIRECTORY, entry->d_name);
                if (length > 0 && length < RECORDER_PATH_SIZE) count++;
            }
            closedir(directory);
        }

        if (count > 1) {
            qsort(files, (size_t)count, RECORDER_PATH_SIZE,
                  recording_path_compare_desc);
        }
        for (int i = 0; i < count; ++i) {
            FILE *file = fopen(files[i], "rb");
            recorder_wav_info_t info = {0};
            if (file != NULL && parse_recording_wav(file, &info) == ESP_OK) {
                sizes[i] = info.data_size;
            }
            if (file != NULL) fclose(file);
        }
        storage_service_unlock();
    }

    recorder_snapshot_t current = snapshot_get();
    char selected_path[RECORDER_PATH_SIZE] = {0};
    uint32_t selected_size = 0;
    bool current_found = false;
    if (scan_ok && recordings_mutex != NULL &&
        xSemaphoreTake(recordings_mutex, pdMS_TO_TICKS(500)) == pdTRUE) {
        recording_file_count = count;
        memset(recording_files, 0, sizeof(recording_files));
        memset(recording_data_sizes, 0, sizeof(recording_data_sizes));
        if (count > 0) {
            memcpy(recording_files, files, (size_t)count * RECORDER_PATH_SIZE);
            memcpy(recording_data_sizes, sizes, (size_t)count * sizeof(uint32_t));
        }
        selected_recording_index = count > 0 ? 0 : -1;
        for (int i = 0; i < count; ++i) {
            if (current.path[0] != '\0' && strcmp(recording_files[i], current.path) == 0) {
                selected_recording_index = i;
                current_found = true;
                break;
            }
        }
        if (selected_recording_index >= 0) {
            snprintf(selected_path, sizeof(selected_path), "%s",
                     recording_files[selected_recording_index]);
            selected_size = recording_data_sizes[selected_recording_index];
        }
        xSemaphoreGive(recordings_mutex);
    }
    if (files != NULL) heap_caps_free(files);
    if (sizes != NULL) heap_caps_free(sizes);

    if (scan_ok && !current_found && recorder_task_handle == NULL &&
        playback_task_handle == NULL) {
        snapshot_set_audio_details(selected_path, 0, selected_size,
                                   RECORDER_BYTES_PER_SECOND, 0);
        snapshot_set_state(RECORDER_STATE_IDLE, RECORDER_FAILURE_NONE, ESP_OK);
    } else if (!scan_ok && recorder_task_handle == NULL &&
               playback_task_handle == NULL) {
        snapshot_set_state(RECORDER_STATE_ERROR, scan_failure, scan_error);
    }

    if (scan_ok) library_refresh_pending = true;
    scan_task_handle = NULL;
    vTaskDelete(NULL);
}

static void recorder_schedule_scan(void)
{
    if (recorder_task_handle != NULL || playback_task_handle != NULL) {
        rescan_requested = true;
        return;
    }
    if (scan_task_handle != NULL) {
        rescan_requested = true;
        return;
    }
    rescan_requested = false;
    if (xTaskCreatePinnedToCore(recorder_scan_task, "record_scan", RECORDER_SCAN_STACK,
                                NULL, 3, &scan_task_handle,
                                RECORDER_TASK_CORE) != pdPASS) {
        scan_task_handle = NULL;
        snapshot_set_state(RECORDER_STATE_ERROR, RECORDER_FAILURE_MEMORY,
                           ESP_ERR_NO_MEM);
    }
}

static void recorder_playback_task(void *arg)
{
    (void)arg;
    char path[RECORDER_PATH_SIZE];
    snprintf(path, sizeof(path), "%s", playback_requested_path);
    uint8_t *buffer = NULL;
    FILE *file = NULL;
    bool sd_locked = false;
    bool audio_started = false;
    recorder_failure_t failure = RECORDER_FAILURE_NONE;
    esp_err_t error = ESP_OK;
    uint32_t played_bytes = 0;
    recorder_wav_info_t info = {0};

    ui_sound_stop();
    buffer = heap_caps_aligned_alloc(16, RECORDER_BUFFER_SIZE,
                                     MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (buffer == NULL) {
        failure = RECORDER_FAILURE_MEMORY;
        error = ESP_ERR_NO_MEM;
        goto cleanup;
    }
    error = storage_service_mount_sd();
    if (error != ESP_OK || !storage_service_lock(5000)) {
        failure = RECORDER_FAILURE_SD;
        if (error == ESP_OK) error = ESP_ERR_TIMEOUT;
        goto cleanup;
    }
    sd_locked = true;
    file = fopen(path, "rb");
    if (file == NULL || (error = parse_recording_wav(file, &info)) != ESP_OK) {
        failure = RECORDER_FAILURE_PLAYBACK;
        goto cleanup;
    }

    const platform_audio_config_t config = {
        .sample_rate_hz = info.sample_rate_hz,
        .channels = (uint8_t)info.channels,
        .bits_per_sample = (uint8_t)info.bits_per_sample,
    };
    error = audio_service_start(&config, true, false);
    if (error != ESP_OK) {
        failure = RECORDER_FAILURE_AUDIO;
        goto cleanup;
    }
    audio_started = true;
    snapshot_set_audio_details(path, 0, info.data_size, info.byte_rate, 0);
    snapshot_set_state(RECORDER_STATE_PLAYING, RECORDER_FAILURE_NONE, ESP_OK);
    ESP_LOGI(TAG, "Playback started: %s", path);

    uint32_t remaining = info.data_size;
    uint32_t last_activity_ms = 0;
    while (!playback_stop_requested && remaining > 0) {
        if (playback_paused) {
            vTaskDelay(pdMS_TO_TICKS(15));
            continue;
        }
        size_t wanted = remaining < RECORDER_BUFFER_SIZE ? remaining : RECORDER_BUFFER_SIZE;
        wanted -= wanted % info.block_align;
        if (wanted == 0) break;
        size_t read_length = fread(buffer, 1, wanted, file);
        if (read_length == 0) {
            failure = RECORDER_FAILURE_PLAYBACK;
            error = ESP_FAIL;
            break;
        }
        error = audio_service_write(buffer, read_length);
        if (error != ESP_OK) {
            failure = RECORDER_FAILURE_AUDIO;
            break;
        }
        played_bytes += (uint32_t)read_length;
        remaining -= (uint32_t)read_length;
        snapshot_set_audio_progress(
            played_bytes,
            pcm_peak_percent((const int16_t *)buffer, read_length / sizeof(int16_t)));

        uint32_t now_ms = (uint32_t)(xTaskGetTickCount() * portTICK_PERIOD_MS);
        if (now_ms - last_activity_ms >= 1000U) {
            session_manager_note_activity(SESSION_REASON_POWER_EVENT);
            last_activity_ms = now_ms;
        }
    }

cleanup:
    if (audio_started) (void)audio_service_stop();
    if (file != NULL) fclose(file);
    if (sd_locked) storage_service_unlock();
    if (buffer != NULL) heap_caps_free(buffer);
    snapshot_set_audio_details(path, played_bytes, info.data_size,
                               info.byte_rate != 0 ? info.byte_rate
                                                   : RECORDER_BYTES_PER_SECOND,
                               0);

    if (failure != RECORDER_FAILURE_NONE) {
        snapshot_set_state(RECORDER_STATE_ERROR, failure, error);
        ESP_LOGE(TAG, "Playback failed: %s err=%s", path, esp_err_to_name(error));
    } else if (!playback_stop_requested && info.data_size > 0 &&
               played_bytes >= info.data_size) {
        snapshot_set_state(RECORDER_STATE_FINISHED, RECORDER_FAILURE_NONE, ESP_OK);
        ESP_LOGI(TAG, "Playback complete: %s", path);
    } else {
        snapshot_set_state(RECORDER_STATE_IDLE, RECORDER_FAILURE_NONE, ESP_OK);
    }

    playback_paused = false;
    playback_stop_requested = false;
    playback_task_handle = NULL;
    vTaskDelete(NULL);
}

static void recorder_task(void *arg)
{
    (void)arg;
    uint8_t *buffer = NULL;
    FILE *file = NULL;
    bool sd_locked = false;
    bool audio_started = false;
    bool header_written = false;
    uint32_t data_bytes = 0;
    recorder_failure_t failure = RECORDER_FAILURE_NONE;
    esp_err_t error = ESP_OK;
    char path[RECORDER_PATH_SIZE] = {0};

    ui_sound_stop();

    buffer = heap_caps_aligned_alloc(16, RECORDER_BUFFER_SIZE,
                                     MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (buffer == NULL) {
        failure = RECORDER_FAILURE_MEMORY;
        error = ESP_ERR_NO_MEM;
        goto cleanup;
    }

    error = storage_service_mount_sd();
    if (error != ESP_OK) {
        failure = RECORDER_FAILURE_SD;
        goto cleanup;
    }
    if (!storage_service_lock(5000)) {
        failure = RECORDER_FAILURE_SD;
        error = ESP_ERR_TIMEOUT;
        goto cleanup;
    }
    sd_locked = true;

    if (mkdir(RECORDER_DIRECTORY, 0775) != 0 && errno != EEXIST) {
        failure = RECORDER_FAILURE_DIRECTORY;
        error = ESP_FAIL;
        goto cleanup;
    }
    error = build_recording_path(path, sizeof(path));
    if (error != ESP_OK) {
        failure = RECORDER_FAILURE_FILE;
        goto cleanup;
    }
    snapshot_set_path(path);

    file = fopen(path, "wb+");
    if (file == NULL) {
        failure = RECORDER_FAILURE_FILE;
        error = ESP_FAIL;
        goto cleanup;
    }
    error = write_wav_header(file, 0);
    if (error != ESP_OK) {
        failure = RECORDER_FAILURE_WRITE;
        goto cleanup;
    }
    header_written = true;

    const platform_audio_config_t config = {
        .sample_rate_hz = RECORDER_SAMPLE_RATE_HZ,
        .channels = RECORDER_CHANNELS,
        .bits_per_sample = RECORDER_BITS_PER_SAMPLE,
    };
    error = audio_service_start(&config, false, true);
    if (error != ESP_OK) {
        failure = RECORDER_FAILURE_AUDIO;
        goto cleanup;
    }
    audio_started = true;
    snapshot_set_state(RECORDER_STATE_RECORDING, RECORDER_FAILURE_NONE, ESP_OK);
    ESP_LOGI(TAG, "Recording started: %s", path);

    uint32_t last_activity_ms = 0;
    while (!recorder_stop_requested && data_bytes <= UINT32_MAX - RECORDER_BUFFER_SIZE - 36U) {
        error = audio_service_read(buffer, RECORDER_BUFFER_SIZE);
        if (error != ESP_OK) {
            failure = RECORDER_FAILURE_AUDIO;
            break;
        }

        size_t written = fwrite(buffer, 1, RECORDER_BUFFER_SIZE, file);
        data_bytes += (uint32_t)written;
        uint8_t peak = pcm_peak_percent((const int16_t *)buffer,
                                        written / sizeof(int16_t));
        snapshot_set_audio_progress(data_bytes, peak);
        if (written != RECORDER_BUFFER_SIZE) {
            failure = RECORDER_FAILURE_WRITE;
            error = ESP_FAIL;
            break;
        }

        uint32_t now_ms = (uint32_t)(xTaskGetTickCount() * portTICK_PERIOD_MS);
        if (now_ms - last_activity_ms >= 1000U) {
            session_manager_note_activity(SESSION_REASON_POWER_EVENT);
            last_activity_ms = now_ms;
        }
    }

    if (failure == RECORDER_FAILURE_NONE) {
        snapshot_set_state(RECORDER_STATE_STOPPING, RECORDER_FAILURE_NONE, ESP_OK);
    }

cleanup:
    if (audio_started) {
        esp_err_t stop_error = audio_service_stop();
        if (stop_error != ESP_OK && failure == RECORDER_FAILURE_NONE) {
            failure = RECORDER_FAILURE_AUDIO;
            error = stop_error;
        }
    }

    if (file != NULL) {
        if (header_written) {
            if (fseek(file, 0, SEEK_SET) != 0 || write_wav_header(file, data_bytes) != ESP_OK) {
                if (failure == RECORDER_FAILURE_NONE) {
                    failure = RECORDER_FAILURE_WRITE;
                    error = ESP_FAIL;
                }
            }
            (void)fflush(file);
        }
        fclose(file);
        file = NULL;
    }

    if (failure != RECORDER_FAILURE_NONE && data_bytes == 0 && path[0] != '\0') {
        (void)remove(path);
    }
    if (sd_locked) storage_service_unlock();
    if (buffer != NULL) heap_caps_free(buffer);

    snapshot_set_audio_details(path, data_bytes, data_bytes,
                               RECORDER_BYTES_PER_SECOND, 0);
    if (failure == RECORDER_FAILURE_NONE) {
        snapshot_set_state(RECORDER_STATE_FINISHED, RECORDER_FAILURE_NONE, ESP_OK);
        ESP_LOGI(TAG, "Recording saved: %s bytes=%"PRIu32" duration=%"PRIu32"s",
                 path, data_bytes, data_bytes / RECORDER_BYTES_PER_SECOND);
    } else {
        snapshot_set_state(RECORDER_STATE_ERROR, failure, error);
        ESP_LOGE(TAG, "Recording failed stage=%d err=%s bytes=%"PRIu32,
                 (int)failure, esp_err_to_name(error), data_bytes);
    }

    rescan_requested = true;
    recorder_stop_requested = false;
    recorder_task_handle = NULL;
    vTaskDelete(NULL);
}

static const char *failure_text(recorder_failure_t failure)
{
    switch (failure) {
        case RECORDER_FAILURE_MEMORY: return "Not enough PSRAM";
        case RECORDER_FAILURE_SD: return "SD card is unavailable";
        case RECORDER_FAILURE_DIRECTORY: return "Cannot create recordings folder";
        case RECORDER_FAILURE_FILE: return "Cannot create recording file";
        case RECORDER_FAILURE_AUDIO: return "Microphone is unavailable";
        case RECORDER_FAILURE_WRITE: return "Cannot write to SD card";
        case RECORDER_FAILURE_PLAYBACK: return "Unsupported or damaged WAV";
        default: return "Recording failed";
    }
}

static void format_duration(char *text, size_t text_size, uint32_t seconds)
{
    snprintf(text, text_size, "%02u:%02u:%02u",
             (unsigned)(seconds / 3600U),
             (unsigned)((seconds / 60U) % 60U),
             (unsigned)(seconds % 60U));
}

static void update_visualizer(recorder_state_t state, uint8_t peak)
{
    for (size_t i = 0; i + 1 < RECORDER_VISUALIZER_BARS; ++i) {
        level_history[i] = level_history[i + 1];
    }
    if (state == RECORDER_STATE_RECORDING || state == RECORDER_STATE_PLAYING) {
        level_history[RECORDER_VISUALIZER_BARS - 1] = peak;
    } else {
        level_history[RECORDER_VISUALIZER_BARS - 1] = 0;
        for (size_t i = 0; i < RECORDER_VISUALIZER_BARS; ++i) {
            level_history[i] = level_history[i] > 5U ? level_history[i] - 5U : 0;
        }
    }

    for (size_t i = 0; i < RECORDER_VISUALIZER_BARS; ++i) {
        int32_t height = 8 + (level_history[i] * 104) / 100;
        lv_obj_set_height(visualizer_bars[i], height);
        lv_obj_set_y(visualizer_bars[i], (RECORDER_VISUALIZER_HEIGHT - height) / 2);
        lv_obj_set_style_bg_color(visualizer_bars[i],
                                  level_history[i] > 70U ? lv_color_hex(0xFF9F0A)
                                                        : lv_color_hex(0xFF375F),
                                  0);
    }
}

static void recording_row_click_cb(lv_event_t *event);
static void delete_recording_click_cb(lv_event_t *event);
static void start_recording(void);

static void refresh_recordings_library_locked(void)
{
    if (library_list == NULL) return;
    lv_obj_clean(library_list);
    if (recordings_mutex == NULL ||
        xSemaphoreTake(recordings_mutex, pdMS_TO_TICKS(100)) != pdTRUE) {
        return;
    }

    if (recording_file_count <= 0) {
        lv_obj_t *empty = lv_label_create(library_list);
        lv_label_set_text(empty, "No recordings yet");
        lv_obj_set_width(empty, 340);
        lv_obj_set_style_text_align(empty, LV_TEXT_ALIGN_CENTER, 0);
        lv_obj_set_style_text_font(empty, &ui_font_vietnamese_18, 0);
        lv_obj_set_style_text_color(empty, ui_theme_text_secondary(), 0);
        xSemaphoreGive(recordings_mutex);
        return;
    }

    for (int i = 0; i < recording_file_count; ++i) {
        lv_obj_t *row = lv_button_create(library_list);
        lv_obj_set_size(row, 348, 62);
        lv_obj_set_style_radius(row, 14, 0);
        lv_obj_set_style_bg_color(row, i == selected_recording_index
                                          ? lv_color_hex(0x3B1F2A)
                                          : lv_color_hex(0x20202A),
                                  0);
        lv_obj_set_style_border_width(row, i == selected_recording_index ? 1 : 0, 0);
        lv_obj_set_style_border_color(row, lv_color_hex(0xFF375F), 0);
        lv_obj_set_style_pad_all(row, 8, 0);
        lv_obj_add_event_cb(row, recording_row_click_cb, LV_EVENT_CLICKED,
                            (void *)(intptr_t)i);

        lv_obj_t *title = lv_label_create(row);
        lv_label_set_text(title, path_basename(recording_files[i]));
        lv_obj_set_width(title, 245);
        lv_label_set_long_mode(title, LV_LABEL_LONG_DOT);
        lv_obj_set_style_text_font(title, &ui_font_vietnamese_18, 0);
        lv_obj_set_style_text_color(title, ui_theme_text_primary(), 0);
        lv_obj_align(title, LV_ALIGN_TOP_LEFT, 4, 0);

        char detail[40];
        uint32_t seconds = recording_data_sizes[i] / RECORDER_BYTES_PER_SECOND;
        snprintf(detail, sizeof(detail), "%02u:%02u  |  %"PRIu32" KB",
                 (unsigned)(seconds / 60U), (unsigned)(seconds % 60U),
                 recording_data_sizes[i] / 1024U);
        lv_obj_t *detail_label = lv_label_create(row);
        lv_label_set_text(detail_label, detail);
        lv_obj_set_style_text_font(detail_label, &lv_font_montserrat_14, 0);
        lv_obj_set_style_text_color(detail_label, ui_theme_text_secondary(), 0);
        lv_obj_align(detail_label, LV_ALIGN_BOTTOM_LEFT, 4, 0);

        lv_obj_t *delete_button = lv_button_create(row);
        lv_obj_set_size(delete_button, 44, 42);
        lv_obj_align(delete_button, LV_ALIGN_RIGHT_MID, 0, 0);
        lv_obj_set_style_radius(delete_button, 13, 0);
        lv_obj_set_style_bg_color(delete_button, lv_color_hex(0x57212B), 0);
        lv_obj_set_style_border_width(delete_button, 0, 0);
        lv_obj_add_event_cb(delete_button, delete_recording_click_cb,
                            LV_EVENT_CLICKED, (void *)(intptr_t)i);
        lv_obj_t *delete_label = lv_label_create(delete_button);
        lv_label_set_text(delete_label, LV_SYMBOL_TRASH);
        lv_obj_set_style_text_color(delete_label, lv_color_hex(0xFF6961), 0);
        lv_obj_center(delete_label);
    }
    xSemaphoreGive(recordings_mutex);
}

static void select_recording(int index)
{
    char path[RECORDER_PATH_SIZE];
    uint32_t data_size = 0;
    if (!copy_recording_entry(index, path, sizeof(path), &data_size)) return;
    if (recordings_mutex != NULL &&
        xSemaphoreTake(recordings_mutex, pdMS_TO_TICKS(100)) == pdTRUE) {
        selected_recording_index = index;
        xSemaphoreGive(recordings_mutex);
    }
    snapshot_set_audio_details(path, 0, data_size,
                               RECORDER_BYTES_PER_SECOND, 0);
    last_ui_state = (recorder_state_t)-1;
    library_refresh_pending = true;
}

static void start_playback(int index)
{
    if (recorder_task_handle != NULL || playback_task_handle != NULL) return;
    if (scan_task_handle != NULL) {
        pending_playback_index = index;
        return;
    }
    char path[RECORDER_PATH_SIZE];
    uint32_t data_size = 0;
    if (!copy_recording_entry(index, path, sizeof(path), &data_size)) {
        snapshot_set_state(RECORDER_STATE_ERROR, RECORDER_FAILURE_FILE,
                           ESP_ERR_NOT_FOUND);
        return;
    }
    select_recording(index);
    snprintf(playback_requested_path, sizeof(playback_requested_path), "%s", path);
    playback_stop_requested = false;
    playback_paused = false;
    pending_playback_index = -1;
    last_operation_was_recording = false;
    snapshot_set_audio_details(path, 0, data_size,
                               RECORDER_BYTES_PER_SECOND, 0);
    snapshot_set_state(RECORDER_STATE_PLAYBACK_STARTING,
                       RECORDER_FAILURE_NONE, ESP_OK);
    if (xTaskCreatePinnedToCore(recorder_playback_task, "record_play",
                                RECORDER_TASK_STACK, NULL, RECORDER_TASK_PRIORITY,
                                &playback_task_handle, RECORDER_TASK_CORE) != pdPASS) {
        playback_task_handle = NULL;
        snapshot_set_state(RECORDER_STATE_ERROR, RECORDER_FAILURE_MEMORY,
                           ESP_ERR_NO_MEM);
    }
}

static void request_playback(int index)
{
    int count = get_recording_count();
    if (count <= 0 || recorder_task_handle != NULL) return;
    while (index < 0) index += count;
    index %= count;
    pending_playback_index = index;
    if (playback_task_handle != NULL) {
        playback_stop_requested = true;
        playback_paused = false;
        snapshot_set_state(RECORDER_STATE_PLAYBACK_STOPPING,
                           RECORDER_FAILURE_NONE, ESP_OK);
    } else {
        start_playback(index);
    }
}

static void set_control_disabled(lv_obj_t *object, bool disabled)
{
    if (object == NULL) return;
    if (disabled) lv_obj_add_state(object, LV_STATE_DISABLED);
    else lv_obj_remove_state(object, LV_STATE_DISABLED);
}

static void update_recorder_controls(recorder_state_t state)
{
    bool recording_busy = state == RECORDER_STATE_STARTING ||
                          state == RECORDER_STATE_RECORDING ||
                          state == RECORDER_STATE_STOPPING;
    bool transition_busy = state == RECORDER_STATE_STOPPING ||
                           state == RECORDER_STATE_PLAYBACK_STOPPING;
    bool have_files = get_recording_count() > 0;
    set_control_disabled(record_button, transition_busy);
    set_control_disabled(play_button, recording_busy || !have_files);
    set_control_disabled(previous_button, recording_busy || !have_files);
    set_control_disabled(next_button, recording_busy || !have_files);
    set_control_disabled(library_button, state == RECORDER_STATE_STOPPING);

    if (play_button_label != NULL) {
        if (state == RECORDER_STATE_PLAYING) {
            lv_label_set_text(play_button_label, LV_SYMBOL_PAUSE " Pause");
        } else if (state == RECORDER_STATE_PAUSED) {
            lv_label_set_text(play_button_label, LV_SYMBOL_PLAY " Resume");
        } else {
            lv_label_set_text(play_button_label, LV_SYMBOL_PLAY " Play");
        }
    }
}

static void recorder_back_async_cb(void *arg)
{
    (void)arg;
    back_dispatch_pending = false;
    esp_err_t error = app_manager_back();
    if (error != ESP_OK) {
        ESP_LOGW(TAG, "Back navigation failed: %s", esp_err_to_name(error));
    }
}

static void recorder_ui_timer_cb(lv_timer_t *timer)
{
    (void)timer;
    if (!app_active) return;

    recorder_snapshot_t snapshot = snapshot_get();
    update_visualizer(snapshot.state, snapshot.peak_percent);

    uint32_t byte_rate = snapshot.byte_rate != 0 ? snapshot.byte_rate
                                                  : RECORDER_BYTES_PER_SECOND;
    uint32_t elapsed = snapshot.data_bytes / byte_rate;
    if (elapsed != last_ui_second || snapshot.state != last_ui_state) {
        char elapsed_text[20];
        char duration[48];
        format_duration(elapsed_text, sizeof(elapsed_text), elapsed);
        if ((snapshot.state == RECORDER_STATE_PLAYING ||
             snapshot.state == RECORDER_STATE_PAUSED ||
             snapshot.state == RECORDER_STATE_PLAYBACK_STARTING ||
             snapshot.state == RECORDER_STATE_PLAYBACK_STOPPING) &&
            snapshot.total_bytes > 0) {
            char total_text[20];
            format_duration(total_text, sizeof(total_text),
                            snapshot.total_bytes / byte_rate);
            snprintf(duration, sizeof(duration), "%s / %s", elapsed_text, total_text);
        } else {
            snprintf(duration, sizeof(duration), "%s", elapsed_text);
        }
        lv_label_set_text(duration_label, duration);
        last_ui_second = elapsed;
    }

    if (snapshot.state != last_ui_state) {
        switch (snapshot.state) {
            case RECORDER_STATE_IDLE:
                lv_label_set_text(status_label, "Ready to record");
                lv_obj_set_style_text_color(status_label, ui_theme_text_secondary(), 0);
                lv_label_set_text(record_button_label, "REC");
                lv_obj_remove_state(record_button, LV_STATE_DISABLED);
                break;
            case RECORDER_STATE_STARTING:
                lv_label_set_text(status_label, "Opening microphone...");
                lv_obj_set_style_text_color(status_label, ui_theme_warning(), 0);
                lv_label_set_text(record_button_label, "STOP");
                lv_obj_remove_state(record_button, LV_STATE_DISABLED);
                break;
            case RECORDER_STATE_RECORDING:
                lv_label_set_text(status_label, "Recording");
                lv_obj_set_style_text_color(status_label, lv_color_hex(0xFF375F), 0);
                lv_label_set_text(record_button_label, "STOP");
                lv_obj_remove_state(record_button, LV_STATE_DISABLED);
                break;
            case RECORDER_STATE_STOPPING:
                lv_label_set_text(status_label, "Saving WAV...");
                lv_obj_set_style_text_color(status_label, ui_theme_warning(), 0);
                lv_label_set_text(record_button_label, "SAVE");
                lv_obj_add_state(record_button, LV_STATE_DISABLED);
                break;
            case RECORDER_STATE_PLAYBACK_STARTING:
                lv_label_set_text(status_label, "Opening recording...");
                lv_obj_set_style_text_color(status_label, ui_theme_warning(), 0);
                lv_label_set_text(record_button_label, "REC");
                lv_obj_remove_state(record_button, LV_STATE_DISABLED);
                break;
            case RECORDER_STATE_PLAYING:
                lv_label_set_text(status_label, "Playing recording");
                lv_obj_set_style_text_color(status_label, ui_theme_success(), 0);
                lv_label_set_text(record_button_label, "REC");
                lv_obj_remove_state(record_button, LV_STATE_DISABLED);
                break;
            case RECORDER_STATE_PAUSED:
                lv_label_set_text(status_label, "Playback paused");
                lv_obj_set_style_text_color(status_label, ui_theme_warning(), 0);
                lv_label_set_text(record_button_label, "REC");
                lv_obj_remove_state(record_button, LV_STATE_DISABLED);
                break;
            case RECORDER_STATE_PLAYBACK_STOPPING:
                lv_label_set_text(status_label, "Stopping playback...");
                lv_obj_set_style_text_color(status_label, ui_theme_warning(), 0);
                lv_label_set_text(record_button_label, "WAIT");
                lv_obj_add_state(record_button, LV_STATE_DISABLED);
                break;
            case RECORDER_STATE_FINISHED:
                lv_label_set_text(status_label, last_operation_was_recording
                                                    ? "Saved successfully"
                                                    : "Playback complete");
                lv_obj_set_style_text_color(status_label, ui_theme_success(), 0);
                lv_label_set_text(record_button_label, "REC");
                lv_obj_remove_state(record_button, LV_STATE_DISABLED);
                break;
            case RECORDER_STATE_ERROR:
                lv_label_set_text(status_label, failure_text(snapshot.failure));
                lv_obj_set_style_text_color(status_label, ui_theme_danger(), 0);
                lv_label_set_text(record_button_label, "RETRY");
                lv_obj_remove_state(record_button, LV_STATE_DISABLED);
                break;
        }

        if (snapshot.path[0] != '\0') {
            lv_label_set_text(file_label, path_basename(snapshot.path));
        } else {
            lv_label_set_text(file_label, RECORDER_DIRECTORY);
        }
        last_ui_state = snapshot.state;
    }

    update_recorder_controls(snapshot.state);

    if (library_refresh_pending) {
        library_refresh_pending = false;
        last_ui_state = (recorder_state_t)-1;
        last_ui_second = UINT32_MAX;
        if (library_panel != NULL &&
            !lv_obj_has_flag(library_panel, LV_OBJ_FLAG_HIDDEN)) {
            refresh_recordings_library_locked();
        }
    }

    if (rescan_requested && scan_task_handle == NULL &&
        recorder_task_handle == NULL && playback_task_handle == NULL) {
        recorder_schedule_scan();
    }

    if (!back_requested && pending_record_start && playback_task_handle == NULL) {
        if (scan_task_handle != NULL) return;
        pending_record_start = false;
        start_recording();
    }
    if (!back_requested && pending_playback_index >= 0 &&
        playback_task_handle == NULL && recorder_task_handle == NULL &&
        scan_task_handle == NULL) {
        int requested = pending_playback_index;
        pending_playback_index = -1;
        start_playback(requested);
    }

    if (back_requested && recorder_task_handle == NULL &&
        playback_task_handle == NULL && scan_task_handle == NULL &&
        !back_dispatch_pending) {
        back_requested = false;
        back_dispatch_pending = true;
        if (lv_async_call(recorder_back_async_cb, NULL) != LV_RESULT_OK) {
            back_dispatch_pending = false;
        }
    }
}

static void start_recording(void)
{
    if (recorder_task_handle != NULL || playback_task_handle != NULL) return;
    if (scan_task_handle != NULL) {
        pending_record_start = true;
        return;
    }

    recorder_stop_requested = false;
    pending_record_start = false;
    pending_playback_index = -1;
    last_operation_was_recording = true;
    memset(level_history, 0, sizeof(level_history));
    snapshot_reset_for_recording();
    last_ui_state = (recorder_state_t)-1;
    last_ui_second = UINT32_MAX;

    if (xTaskCreatePinnedToCore(recorder_task, "recorder", RECORDER_TASK_STACK, NULL,
                                RECORDER_TASK_PRIORITY, &recorder_task_handle,
                                RECORDER_TASK_CORE) != pdPASS) {
        recorder_task_handle = NULL;
        snapshot_set_state(RECORDER_STATE_ERROR, RECORDER_FAILURE_MEMORY, ESP_ERR_NO_MEM);
    }
}

static void record_button_click_cb(lv_event_t *event)
{
    (void)event;
    recorder_snapshot_t snapshot = snapshot_get();
    if (snapshot.state == RECORDER_STATE_STARTING ||
        snapshot.state == RECORDER_STATE_RECORDING) {
        recorder_stop_requested = true;
        snapshot_set_state(RECORDER_STATE_STOPPING, RECORDER_FAILURE_NONE, ESP_OK);
        return;
    }
    if (snapshot.state == RECORDER_STATE_PLAYBACK_STARTING ||
        snapshot.state == RECORDER_STATE_PLAYING ||
        snapshot.state == RECORDER_STATE_PAUSED) {
        pending_record_start = true;
        pending_playback_index = -1;
        playback_paused = false;
        playback_stop_requested = true;
        snapshot_set_state(RECORDER_STATE_PLAYBACK_STOPPING,
                           RECORDER_FAILURE_NONE, ESP_OK);
        return;
    }
    if (snapshot.state != RECORDER_STATE_STOPPING) start_recording();
}

static void play_button_click_cb(lv_event_t *event)
{
    (void)event;
    recorder_snapshot_t snapshot = snapshot_get();
    if (snapshot.state == RECORDER_STATE_PLAYING) {
        playback_paused = true;
        snapshot_set_state(RECORDER_STATE_PAUSED, RECORDER_FAILURE_NONE, ESP_OK);
        return;
    }
    if (snapshot.state == RECORDER_STATE_PAUSED) {
        playback_paused = false;
        snapshot_set_state(RECORDER_STATE_PLAYING, RECORDER_FAILURE_NONE, ESP_OK);
        return;
    }
    request_playback(selected_recording_index);
}

static void previous_button_click_cb(lv_event_t *event)
{
    (void)event;
    request_playback(selected_recording_index - 1);
}

static void next_button_click_cb(lv_event_t *event)
{
    (void)event;
    request_playback(selected_recording_index + 1);
}

static void library_open_click_cb(lv_event_t *event)
{
    (void)event;
    refresh_recordings_library_locked();
    lv_obj_remove_flag(library_panel, LV_OBJ_FLAG_HIDDEN);
    lv_obj_move_foreground(library_panel);
    recorder_schedule_scan();
}

static void library_close_click_cb(lv_event_t *event)
{
    (void)event;
    lv_obj_add_flag(library_panel, LV_OBJ_FLAG_HIDDEN);
    lv_obj_clean(library_list);
}

static void recording_row_click_cb(lv_event_t *event)
{
    int index = (int)(intptr_t)lv_event_get_user_data(event);
    lv_obj_add_flag(library_panel, LV_OBJ_FLAG_HIDDEN);
    lv_obj_clean(library_list);
    request_playback(index);
}

static void delete_recording_click_cb(lv_event_t *event)
{
    lv_event_stop_bubbling(event);
    if (recorder_task_handle != NULL || playback_task_handle != NULL) return;
    int index = (int)(intptr_t)lv_event_get_user_data(event);
    char path[RECORDER_PATH_SIZE];
    if (!copy_recording_entry(index, path, sizeof(path), NULL)) return;
    snprintf(pending_delete_path, sizeof(pending_delete_path), "%s", path);
    lv_label_set_text(status_label, "Deleting recording...");
    lv_obj_set_style_text_color(status_label, ui_theme_warning(), 0);
    recorder_schedule_scan();
}

static void back_click_cb(lv_event_t *event)
{
    (void)event;
    if (recorder_task_handle != NULL || playback_task_handle != NULL ||
        scan_task_handle != NULL) {
        back_requested = true;
        pending_record_start = false;
        pending_playback_index = -1;
        recorder_stop_requested = true;
        playback_stop_requested = true;
        playback_paused = false;
        if (recorder_task_handle != NULL) {
            snapshot_set_state(RECORDER_STATE_STOPPING, RECORDER_FAILURE_NONE, ESP_OK);
        } else if (playback_task_handle != NULL) {
            snapshot_set_state(RECORDER_STATE_PLAYBACK_STOPPING,
                               RECORDER_FAILURE_NONE, ESP_OK);
        }
        return;
    }
    if (!back_dispatch_pending) {
        back_dispatch_pending = true;
        if (lv_async_call(recorder_back_async_cb, NULL) != LV_RESULT_OK) {
            back_dispatch_pending = false;
        }
    }
}

static lv_obj_t *create_recorder_action_button(lv_obj_t *parent, int32_t width,
                                               const char *text,
                                               lv_event_cb_t callback,
                                               lv_obj_t **label_out)
{
    lv_obj_t *button = lv_button_create(parent);
    lv_obj_set_size(button, width, 42);
    lv_obj_set_style_radius(button, 15, 0);
    lv_obj_set_style_bg_color(button, lv_color_hex(0x2C2C38), 0);
    lv_obj_set_style_border_width(button, 0, 0);
    lv_obj_set_style_pad_all(button, 0, 0);
    lv_obj_add_event_cb(button, callback, LV_EVENT_CLICKED, NULL);
    lv_obj_t *label = lv_label_create(button);
    lv_label_set_text(label, text);
    lv_obj_set_style_text_font(label, &lv_font_montserrat_14, 0);
    lv_obj_set_style_text_color(label, ui_theme_text_primary(), 0);
    lv_obj_center(label);
    if (label_out != NULL) *label_out = label;
    return button;
}

static esp_err_t recorder_init(void)
{
    if (recordings_mutex == NULL) recordings_mutex = xSemaphoreCreateMutex();
    if (recordings_mutex == NULL) return ESP_ERR_NO_MEM;
    if (!ui_manager_lock(1000)) return ESP_ERR_TIMEOUT;

    screen = ui_manager_create_screen();
    lv_obj_set_style_bg_color(screen, lv_color_hex(0x050509), 0);
    lv_obj_set_style_bg_opa(screen, LV_OPA_COVER, 0);

    lv_obj_t *header = lv_label_create(screen);
    lv_label_set_text(header, "Recorder");
    lv_obj_set_style_text_font(header, &ui_font_Title, 0);
    lv_obj_set_style_text_color(header, ui_theme_text_primary(), 0);
    lv_obj_align(header, LV_ALIGN_TOP_MID, 0, 14);

    (void)ui_manager_create_back_button(screen, back_click_cb, NULL);

    status_label = lv_label_create(screen);
    lv_label_set_text(status_label, "Ready to record");
    lv_obj_set_width(status_label, 350);
    lv_obj_set_style_text_align(status_label, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_font(status_label, &lv_font_montserrat_14, 0);
    lv_obj_set_style_text_color(status_label, ui_theme_text_secondary(), 0);
    lv_obj_align(status_label, LV_ALIGN_TOP_MID, 0, 52);

    lv_obj_t *visualizer = lv_obj_create(screen);
    lv_obj_set_size(visualizer, 366, RECORDER_VISUALIZER_HEIGHT);
    lv_obj_align(visualizer, LV_ALIGN_TOP_MID, 0, 82);
    lv_obj_set_style_bg_color(visualizer, lv_color_hex(0x111118), 0);
    lv_obj_set_style_bg_opa(visualizer, LV_OPA_COVER, 0);
    lv_obj_set_style_border_color(visualizer, lv_color_hex(0x3A3A46), 0);
    lv_obj_set_style_border_width(visualizer, 1, 0);
    lv_obj_set_style_radius(visualizer, 22, 0);
    lv_obj_set_style_pad_all(visualizer, 0, 0);
    lv_obj_clear_flag(visualizer, LV_OBJ_FLAG_SCROLLABLE);

    for (size_t i = 0; i < RECORDER_VISUALIZER_BARS; ++i) {
        lv_obj_t *bar = lv_obj_create(visualizer);
        visualizer_bars[i] = bar;
        lv_obj_set_size(bar, 12, 8);
        lv_obj_set_pos(bar, 17 + (int32_t)i * 22,
                       (RECORDER_VISUALIZER_HEIGHT - 8) / 2);
        lv_obj_set_style_radius(bar, 6, 0);
        lv_obj_set_style_bg_color(bar, lv_color_hex(0xFF375F), 0);
        lv_obj_set_style_bg_opa(bar, LV_OPA_COVER, 0);
        lv_obj_set_style_border_width(bar, 0, 0);
        lv_obj_set_style_pad_all(bar, 0, 0);
        lv_obj_clear_flag(bar, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_remove_flag(bar, LV_OBJ_FLAG_CLICKABLE);
    }

    duration_label = lv_label_create(screen);
    lv_label_set_text(duration_label, "00:00:00");
    lv_obj_set_width(duration_label, 380);
    lv_obj_set_style_text_align(duration_label, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_font(duration_label, &ui_font_Title, 0);
    lv_obj_set_style_text_color(duration_label, ui_theme_text_primary(), 0);
    lv_obj_align(duration_label, LV_ALIGN_TOP_MID, 0, 246);

    file_label = lv_label_create(screen);
    lv_label_set_text(file_label, RECORDER_DIRECTORY);
    lv_obj_set_width(file_label, 350);
    lv_label_set_long_mode(file_label, LV_LABEL_LONG_DOT);
    lv_obj_set_style_text_align(file_label, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_font(file_label, &lv_font_montserrat_14, 0);
    lv_obj_set_style_text_color(file_label, ui_theme_text_secondary(), 0);
    lv_obj_align(file_label, LV_ALIGN_TOP_MID, 0, 286);

    lv_obj_t *format_label = lv_label_create(screen);
    lv_label_set_text(format_label, "WAV  |  Mono  |  16 kHz");
    lv_obj_set_width(format_label, 350);
    lv_obj_set_style_text_align(format_label, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_font(format_label, &lv_font_montserrat_14, 0);
    lv_obj_set_style_text_color(format_label, ui_theme_text_secondary(), 0);
    lv_obj_align(format_label, LV_ALIGN_TOP_MID, 0, 309);

    record_button = lv_button_create(screen);
    lv_obj_set_size(record_button, 104, 104);
    lv_obj_align(record_button, LV_ALIGN_BOTTOM_MID, 0, -65);
    lv_obj_set_style_radius(record_button, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(record_button, lv_color_hex(0xFF375F), 0);
    lv_obj_set_style_border_color(record_button, lv_color_hex(0xFFB3C1), 0);
    lv_obj_set_style_border_width(record_button, 3, 0);
    lv_obj_set_style_shadow_width(record_button, 18, 0);
    lv_obj_set_style_shadow_color(record_button, lv_color_hex(0xFF375F), 0);
    lv_obj_set_style_shadow_opa(record_button, LV_OPA_30, 0);
    lv_obj_add_event_cb(record_button, record_button_click_cb, LV_EVENT_CLICKED, NULL);

    record_button_label = lv_label_create(record_button);
    lv_label_set_text(record_button_label, "REC");
    lv_obj_set_style_text_font(record_button_label, &ui_font_Subtitle, 0);
    lv_obj_set_style_text_color(record_button_label, lv_color_white(), 0);
    lv_obj_center(record_button_label);

    previous_button = lv_button_create(screen);
    lv_obj_set_size(previous_button, 46, 46);
    lv_obj_align(previous_button, LV_ALIGN_BOTTOM_MID, -94, -95);
    lv_obj_set_style_radius(previous_button, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(previous_button, lv_color_hex(0x2C2C38), 0);
    lv_obj_set_style_border_width(previous_button, 0, 0);
    lv_obj_add_event_cb(previous_button, previous_button_click_cb,
                        LV_EVENT_CLICKED, NULL);
    lv_obj_t *previous_label = lv_label_create(previous_button);
    lv_label_set_text(previous_label, LV_SYMBOL_PREV);
    lv_obj_center(previous_label);

    next_button = lv_button_create(screen);
    lv_obj_set_size(next_button, 46, 46);
    lv_obj_align(next_button, LV_ALIGN_BOTTOM_MID, 94, -95);
    lv_obj_set_style_radius(next_button, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(next_button, lv_color_hex(0x2C2C38), 0);
    lv_obj_set_style_border_width(next_button, 0, 0);
    lv_obj_add_event_cb(next_button, next_button_click_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_t *next_label = lv_label_create(next_button);
    lv_label_set_text(next_label, LV_SYMBOL_NEXT);
    lv_obj_center(next_label);

    library_button = create_recorder_action_button(
        screen, 112, LV_SYMBOL_LIST " List", library_open_click_cb, NULL);
    lv_obj_align(library_button, LV_ALIGN_BOTTOM_LEFT, 22, -27);
    play_button = create_recorder_action_button(
        screen, 112, LV_SYMBOL_PLAY " Play", play_button_click_cb,
        &play_button_label);
    lv_obj_align(play_button, LV_ALIGN_BOTTOM_RIGHT, -22, -27);

    library_panel = lv_obj_create(screen);
    lv_obj_set_size(library_panel, 390, 466);
    lv_obj_align(library_panel, LV_ALIGN_CENTER, 0, 0);
    lv_obj_set_style_bg_color(library_panel, lv_color_hex(0x0B0B12), 0);
    lv_obj_set_style_bg_opa(library_panel, LV_OPA_COVER, 0);
    lv_obj_set_style_border_color(library_panel, lv_color_hex(0xFF375F), 0);
    lv_obj_set_style_border_width(library_panel, 1, 0);
    lv_obj_set_style_radius(library_panel, 22, 0);
    lv_obj_set_style_pad_all(library_panel, 10, 0);
    lv_obj_clear_flag(library_panel, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *library_title = lv_label_create(library_panel);
    lv_label_set_text(library_title, LV_SYMBOL_LIST "  Recordings");
    lv_obj_set_style_text_font(library_title, &ui_font_vietnamese_18, 0);
    lv_obj_set_style_text_color(library_title, ui_theme_text_primary(), 0);
    lv_obj_align(library_title, LV_ALIGN_TOP_LEFT, 10, 4);

    lv_obj_t *library_close = lv_button_create(library_panel);
    lv_obj_set_size(library_close, 42, 34);
    lv_obj_align(library_close, LV_ALIGN_TOP_RIGHT, -2, 0);
    lv_obj_set_style_radius(library_close, 14, 0);
    lv_obj_set_style_bg_color(library_close, lv_color_hex(0x2C2C38), 0);
    lv_obj_set_style_border_width(library_close, 0, 0);
    lv_obj_add_event_cb(library_close, library_close_click_cb,
                        LV_EVENT_CLICKED, NULL);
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
    lv_obj_set_flex_align(library_list, LV_FLEX_ALIGN_START,
                          LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_scroll_dir(library_list, LV_DIR_VER);
    lv_obj_add_flag(library_panel, LV_OBJ_FLAG_HIDDEN);

    ui_manager_unlock();
    return ESP_OK;
}

static esp_err_t recorder_enter(void *param)
{
    (void)param;
    app_active = true;
    back_requested = false;
    back_dispatch_pending = false;
    pending_record_start = false;
    pending_playback_index = -1;
    last_ui_state = (recorder_state_t)-1;
    last_ui_second = UINT32_MAX;
    memset(level_history, 0, sizeof(level_history));

    esp_err_t error = screen_manager_show(screen);
    if (error != ESP_OK) {
        app_active = false;
        return error;
    }

    if (ui_manager_lock(500)) {
        if (recorder_timer == NULL) {
            recorder_timer = lv_timer_create(recorder_ui_timer_cb,
                                             RECORDER_UI_PERIOD_MS, NULL);
        }
        if (library_panel != NULL) lv_obj_add_flag(library_panel, LV_OBJ_FLAG_HIDDEN);
        recorder_ui_timer_cb(recorder_timer);
        ui_manager_unlock();
    }
    rescan_requested = true;
    recorder_schedule_scan();
    return ESP_OK;
}

static esp_err_t recorder_exit(void)
{
    app_active = false;
    back_requested = false;
    back_dispatch_pending = false;
    pending_record_start = false;
    pending_playback_index = -1;
    recorder_stop_requested = true;
    playback_stop_requested = true;
    playback_paused = false;

    const int attempts = RECORDER_STOP_TIMEOUT_MS / 10U;
    for (int i = 0; i < attempts &&
                    (recorder_task_handle != NULL || playback_task_handle != NULL ||
                     scan_task_handle != NULL); ++i) {
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    if (recorder_task_handle != NULL || playback_task_handle != NULL ||
        scan_task_handle != NULL) {
        app_active = true;
        ESP_LOGW(TAG, "Recorder worker did not stop before app leave");
        return ESP_ERR_TIMEOUT;
    }

    recorder_stop_requested = false;
    playback_stop_requested = false;
    rescan_requested = false;
    if (ui_manager_lock(500)) {
        if (recorder_timer != NULL) {
            lv_timer_delete(recorder_timer);
            recorder_timer = NULL;
        }
        ui_manager_unlock();
    }
    return ESP_OK;
}

const app_t *recorder_app_descriptor(void)
{
    static const app_t app = {
        .id = APP_ID_RECORDER,
        .name = "Recorder",
        .init = recorder_init,
        .enter = recorder_enter,
        .exit = recorder_exit,
    };
    return &app;
}
