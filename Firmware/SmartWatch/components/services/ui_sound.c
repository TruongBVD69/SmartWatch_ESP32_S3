#include "ui_sound.h"

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "audio_service.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "platform_audio.h"
#include "storage_manager.h"
#include "storage_service.h"

static const char *TAG = "ui_sound";
static const char *TOUCH_SOUND_KEY = "set_touch_snd";
static const char *SOUND_VOLUME_KEY = "set_snd_vol";
static const char *SILENT_MODE_KEY = "set_silent";
static const char *TOUCH_SOUND_PATHS[] = {
    "/sdcard/audio/ui/tap.wav",
    "/sdcard/audio/ui/touch.wav",
    "/sdcard/audio/ui/click.wav",
};
static const int64_t TOUCH_SOUND_MAX_US = 300 * 1000;
static const int64_t TOUCH_SOUND_MIN_GAP_US = 80 * 1000;
static const int64_t TOUCH_SOUND_MOUNT_RETRY_US = 5 * 1000 * 1000;

enum {
    SMARTWATCH_CORE_WORKER = 1,
};

typedef struct {
    uint16_t audio_format;
    uint16_t channels;
    uint32_t sample_rate_hz;
    uint16_t bits_per_sample;
    uint32_t data_size;
} wav_info_t;

static TaskHandle_t touch_sound_task_handle;
static int64_t last_touch_sound_us;
static int64_t last_mount_failure_us;

static uint16_t read_le16(const uint8_t *data)
{
    return (uint16_t)data[0] | ((uint16_t)data[1] << 8);
}

static uint32_t read_le32(const uint8_t *data)
{
    return (uint32_t)data[0] | ((uint32_t)data[1] << 8) | ((uint32_t)data[2] << 16) |
           ((uint32_t)data[3] << 24);
}

static bool touch_sound_enabled(void)
{
    uint32_t enabled = 0;
    if (storage_manager_get_u32(TOUCH_SOUND_KEY, &enabled) != ESP_OK) {
        return false;
    }
    return enabled != 0;
}

static float touch_sound_volume_percent(void)
{
    uint32_t silent_mode = 0;
    if (storage_manager_get_u32(SILENT_MODE_KEY, &silent_mode) == ESP_OK && silent_mode != 0) {
        return 0.0f;
    }

    uint32_t volume = 75;
    if (storage_manager_get_u32(SOUND_VOLUME_KEY, &volume) != ESP_OK) {
        volume = 75;
    }
    if (volume > 100U) {
        volume = 100U;
    }
    return (float)volume;
}

static esp_err_t parse_wav(FILE *file, wav_info_t *info)
{
    uint8_t riff_header[12];
    if (fread(riff_header, 1, sizeof(riff_header), file) != sizeof(riff_header)) {
        return ESP_ERR_INVALID_SIZE;
    }
    if (memcmp(riff_header, "RIFF", 4) != 0 || memcmp(riff_header + 8, "WAVE", 4) != 0) {
        return ESP_ERR_INVALID_RESPONSE;
    }

    bool found_fmt = false;
    bool found_data = false;
    while (!found_data) {
        uint8_t chunk_header[8];
        if (fread(chunk_header, 1, sizeof(chunk_header), file) != sizeof(chunk_header)) {
            return ESP_ERR_NOT_FOUND;
        }

        uint32_t chunk_size = read_le32(chunk_header + 4);
        long next_chunk = ftell(file);
        if (next_chunk < 0) {
            return ESP_FAIL;
        }
        next_chunk += (long)chunk_size + (chunk_size & 1U);

        if (memcmp(chunk_header, "fmt ", 4) == 0) {
            uint8_t fmt_chunk[16];
            if (chunk_size < sizeof(fmt_chunk) ||
                fread(fmt_chunk, 1, sizeof(fmt_chunk), file) != sizeof(fmt_chunk)) {
                return ESP_ERR_INVALID_SIZE;
            }
            info->audio_format = read_le16(fmt_chunk + 0);
            info->channels = read_le16(fmt_chunk + 2);
            info->sample_rate_hz = read_le32(fmt_chunk + 4);
            info->bits_per_sample = read_le16(fmt_chunk + 14);
            found_fmt = true;
        } else if (memcmp(chunk_header, "data", 4) == 0) {
            info->data_size = chunk_size;
            found_data = true;
            break;
        }

        if (fseek(file, next_chunk, SEEK_SET) != 0) {
            return ESP_FAIL;
        }
    }

    if (!found_fmt || !found_data) {
        return ESP_ERR_NOT_FOUND;
    }
    if (info->audio_format != 1) {
        return ESP_ERR_NOT_SUPPORTED;
    }
    if (info->channels != 1 || info->sample_rate_hz != 16000 || info->bits_per_sample != 16) {
        return ESP_ERR_INVALID_ARG;
    }
    return ESP_OK;
}

static const char *find_touch_sound_path(void)
{
    for (size_t i = 0; i < sizeof(TOUCH_SOUND_PATHS) / sizeof(TOUCH_SOUND_PATHS[0]); ++i) {
        FILE *file = fopen(TOUCH_SOUND_PATHS[i], "rb");
        if (file != NULL) {
            fclose(file);
            return TOUCH_SOUND_PATHS[i];
        }
    }
    return NULL;
}

static void touch_sound_task(void *arg)
{
    (void)arg;
    if (!touch_sound_enabled()) {
        goto done;
    }

    bool mounted_here = false;
    if (!storage_service_sd_is_mounted()) {
        const int64_t now_us = esp_timer_get_time();
        if ((now_us - last_mount_failure_us) < TOUCH_SOUND_MOUNT_RETRY_US) {
            goto done;
        }

        esp_err_t err = storage_service_mount_sd();
        if (err != ESP_OK) {
            last_mount_failure_us = now_us;
            ESP_LOGW(TAG, "SD mount failed: %s", esp_err_to_name(err));
            goto done;
        }
        mounted_here = true;
        last_mount_failure_us = 0;
    }

    const char *path = find_touch_sound_path();
    if (path == NULL) {
        ESP_LOGW(TAG, "Touch sound not found in /sdcard/audio/ui");
        goto cleanup_mount;
    }

    FILE *file = fopen(path, "rb");
    if (file == NULL) {
        ESP_LOGW(TAG, "Touch sound open failed: %s", path);
        goto cleanup_mount;
    }

    wav_info_t info = {0};
    esp_err_t err = parse_wav(file, &info);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "Unsupported WAV %s (%s). Expected PCM 16-bit mono 16kHz",
                 path, esp_err_to_name(err));
        goto cleanup_file;
    }

    const platform_audio_config_t config = PLATFORM_AUDIO_CONFIG_DEFAULT();
    err = audio_service_start(&config, true, false);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "Audio start failed: %s", esp_err_to_name(err));
        goto cleanup_file;
    }

    const float volume_percent = touch_sound_volume_percent();
    (void)audio_service_set_volume(volume_percent);
    ESP_LOGI(TAG, "Playing %s at %.0f%%", path, (double)volume_percent);

    uint8_t buffer[512];
    uint32_t remaining = info.data_size;
    int64_t deadline_us = esp_timer_get_time() + TOUCH_SOUND_MAX_US;
    while (remaining > 0) {
        if (esp_timer_get_time() >= deadline_us) {
            break;
        }
        size_t chunk = remaining < sizeof(buffer) ? remaining : sizeof(buffer);
        size_t read_len = fread(buffer, 1, chunk, file);
        if (read_len == 0) {
            break;
        }
        err = audio_service_write(buffer, read_len);
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "Audio write failed: %s", esp_err_to_name(err));
            break;
        }
        remaining -= (uint32_t)read_len;
    }

    err = audio_service_stop();
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "Audio stop failed: %s", esp_err_to_name(err));
    }

cleanup_file:
    fclose(file);

cleanup_mount:
    if (mounted_here) {
        err = storage_service_unmount_sd();
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "SD unmount failed: %s", esp_err_to_name(err));
        }
    }

done:
    touch_sound_task_handle = NULL;
    vTaskDelete(NULL);
}

void ui_sound_try_play_tap(void)
{
    if (!touch_sound_enabled()) {
        return;
    }

    const int64_t now_us = esp_timer_get_time();
    if (touch_sound_task_handle != NULL || (now_us - last_touch_sound_us) < TOUCH_SOUND_MIN_GAP_US) {
        return;
    }

    last_touch_sound_us = now_us;
    BaseType_t ok = xTaskCreatePinnedToCore(touch_sound_task, "ui_sound", 4096, NULL,
                                            tskIDLE_PRIORITY + 1, &touch_sound_task_handle,
                                            SMARTWATCH_CORE_WORKER);
    if (ok != pdPASS) {
        touch_sound_task_handle = NULL;
        ESP_LOGW(TAG, "Failed to create touch sound task");
    }
}
