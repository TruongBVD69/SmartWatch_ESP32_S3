#include "boot_sound.h"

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

static const char *TAG = "boot_sound";
static const char *BOOT_SOUND_PATH = "/sdcard/audio/boot/boot.wav";
static const char *BOOT_SOUND_KEY = "set_boot_snd";
static const int64_t BOOT_SOUND_MAX_US = 4 * 1000 * 1000;
enum {
    SMARTWATCH_CORE_WORKER = 1,
};

static TaskHandle_t boot_sound_task_handle;

typedef struct {
    uint16_t audio_format;
    uint16_t channels;
    uint32_t sample_rate_hz;
    uint16_t bits_per_sample;
    uint32_t data_size;
} wav_info_t;

static uint16_t read_le16(const uint8_t *data)
{
    return (uint16_t) data[0] | ((uint16_t) data[1] << 8);
}

static uint32_t read_le32(const uint8_t *data)
{
    return (uint32_t) data[0] | ((uint32_t) data[1] << 8) | ((uint32_t) data[2] << 16) |
           ((uint32_t) data[3] << 24);
}

static bool boot_sound_enabled(void)
{
    uint32_t enabled = 1;
    esp_err_t err = storage_manager_get_u32(BOOT_SOUND_KEY, &enabled);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "Boot sound setting unavailable, using default enabled");
    }
    return enabled != 0;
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
        next_chunk += (long) chunk_size + (chunk_size & 1U);

        if (memcmp(chunk_header, "fmt ", 4) == 0) {
            uint8_t fmt_chunk[16];
            if (chunk_size < sizeof(fmt_chunk) || fread(fmt_chunk, 1, sizeof(fmt_chunk), file) != sizeof(fmt_chunk)) {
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

static void boot_sound_task(void *arg)
{
    if (!boot_sound_enabled()) {
        ESP_LOGI(TAG, "Boot sound disabled");
        goto done;
    }

    bool mounted_here = false;
    if (!storage_service_sd_is_mounted()) {
        esp_err_t err = storage_service_mount_sd();
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "SD mount failed: %s", esp_err_to_name(err));
            goto done;
        }
        mounted_here = true;
    }

    FILE *file = fopen(BOOT_SOUND_PATH, "rb");
    if (file == NULL) {
        ESP_LOGW(TAG, "Boot sound not found: %s", BOOT_SOUND_PATH);
        goto cleanup_mount;
    }

    wav_info_t info = {0};
    esp_err_t err = parse_wav(file, &info);
    if (err != ESP_OK) {
        ESP_LOGW(TAG,
                 "Unsupported WAV %s (%s). Expected PCM 16-bit mono 16kHz",
                 BOOT_SOUND_PATH, esp_err_to_name(err));
        goto cleanup_file;
    }

    const platform_audio_config_t config = PLATFORM_AUDIO_CONFIG_DEFAULT();
    err = audio_service_start(&config, true, false);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "Audio start failed: %s", esp_err_to_name(err));
        goto cleanup_file;
    }

    (void) audio_service_set_volume(75.0f);
    ESP_LOGI(TAG, "Playing %s", BOOT_SOUND_PATH);

    uint8_t buffer[1024];
    uint32_t remaining = info.data_size;
    int64_t deadline_us = esp_timer_get_time() + BOOT_SOUND_MAX_US;
    while (remaining > 0) {
        if (esp_timer_get_time() >= deadline_us) {
            ESP_LOGW(TAG, "Boot sound truncated after %lld ms", BOOT_SOUND_MAX_US / 1000);
            break;
        }
        size_t chunk = remaining < sizeof(buffer) ? remaining : sizeof(buffer);
        size_t read_len = fread(buffer, 1, chunk, file);
        if (read_len == 0) {
            ESP_LOGW(TAG, "Unexpected EOF while playing boot sound");
            break;
        }
        err = audio_service_write(buffer, read_len);
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "Audio write failed: %s", esp_err_to_name(err));
            break;
        }
        remaining -= (uint32_t) read_len;
        vTaskDelay(pdMS_TO_TICKS(1));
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
    boot_sound_task_handle = NULL;
    vTaskDelete(NULL);
}

void boot_sound_try_play(void)
{
    if (boot_sound_task_handle != NULL) {
        ESP_LOGW(TAG, "Boot sound task is already running");
        return;
    }

    BaseType_t ok = xTaskCreatePinnedToCore(boot_sound_task, "boot_sound", 4096, NULL,
                                            tskIDLE_PRIORITY + 1, &boot_sound_task_handle,
                                            SMARTWATCH_CORE_WORKER);
    if (ok != pdPASS) {
        boot_sound_task_handle = NULL;
        ESP_LOGW(TAG, "Failed to create boot sound task");
    }
}
