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
static const char *SOUND_VOLUME_KEY = "set_snd_vol";
static const char *SILENT_MODE_KEY = "set_silent";

enum {
    SMARTWATCH_CORE_SYSTEM = 0,
};

typedef struct {
    uint16_t audio_format;
    uint16_t channels;
    uint32_t sample_rate_hz;
    uint16_t bits_per_sample;
    uint32_t data_size;
} wav_info_t;

typedef struct {
    const char *nvs_enable_key;
    bool default_enabled;
    const char *const *paths;
    size_t paths_count;
    int64_t max_duration_us;
    bool use_system_volume;
    float fixed_volume;
    int64_t min_gap_us;
} ui_sound_config_t;

static const char *BOOT_SOUND_PATHS[] = {
    "/sdcard/audio/boot/boot.wav",
};

static const char *TOUCH_SOUND_PATHS[] = {
    "/sdcard/audio/ui/tap.wav",
    "/sdcard/audio/ui/touch.wav",
    "/sdcard/audio/ui/click.wav",
};

static const ui_sound_config_t SOUND_CONFIGS[UI_SOUND_MAX] = {
    [UI_SOUND_BOOT] = {
        .nvs_enable_key = "set_boot_snd",
        .default_enabled = true,
        .paths = BOOT_SOUND_PATHS,
        .paths_count = sizeof(BOOT_SOUND_PATHS) / sizeof(BOOT_SOUND_PATHS[0]),
        .max_duration_us = 4000000,
        .use_system_volume = true,
        .fixed_volume = 0.0f,
        .min_gap_us = 0,
    },
    [UI_SOUND_TAP] = {
        .nvs_enable_key = "set_touch_snd",
        .default_enabled = false,
        .paths = TOUCH_SOUND_PATHS,
        .paths_count = sizeof(TOUCH_SOUND_PATHS) / sizeof(TOUCH_SOUND_PATHS[0]),
        .max_duration_us = 300000,
        .use_system_volume = true,
        .fixed_volume = 0.0f,
        .min_gap_us = 250000,
    },
};

static TaskHandle_t ui_sound_task_handle;
static int64_t last_play_us[UI_SOUND_MAX];
static int64_t last_mount_failure_us;
#define MOUNT_RETRY_US (5 * 1000 * 1000)

static uint16_t read_le16(const uint8_t *data)
{
    return (uint16_t)data[0] | ((uint16_t)data[1] << 8);
}

static uint32_t read_le32(const uint8_t *data)
{
    return (uint32_t)data[0] | ((uint32_t)data[1] << 8) | ((uint32_t)data[2] << 16) |
           ((uint32_t)data[3] << 24);
}

static bool ui_sound_enabled(const ui_sound_config_t *cfg)
{
    uint32_t enabled = cfg->default_enabled ? 1 : 0;
    if (storage_manager_get_u32(cfg->nvs_enable_key, &enabled) != ESP_OK) {
        // use default
    }
    return enabled != 0;
}

static float ui_sound_get_volume(const ui_sound_config_t *cfg)
{
    if (!cfg->use_system_volume) {
        return cfg->fixed_volume;
    }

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

static const char *resolved_paths[UI_SOUND_MAX];

static const char *find_sound_path(ui_sound_t sound, const ui_sound_config_t *cfg)
{
    if (resolved_paths[sound] != NULL) {
        return resolved_paths[sound];
    }

    for (size_t i = 0; i < cfg->paths_count; ++i) {
        FILE *file = fopen(cfg->paths[i], "rb");
        if (file != NULL) {
            fclose(file);
            resolved_paths[sound] = cfg->paths[i];
            return cfg->paths[i];
        }
    }
    return NULL;
}

static void ui_sound_task(void *arg)
{
    ui_sound_t sound = (ui_sound_t)(uintptr_t)arg;
    if (sound >= UI_SOUND_MAX) {
        goto done;
    }

    const ui_sound_config_t *cfg = &SOUND_CONFIGS[sound];
    if (!ui_sound_enabled(cfg)) {
        goto done;
    }

    bool mounted_here = false;
    if (!storage_service_sd_is_mounted()) {
        const int64_t now_us = esp_timer_get_time();
        if (last_mount_failure_us != 0 && (now_us - last_mount_failure_us) < MOUNT_RETRY_US) {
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

    const char *path = find_sound_path(sound, cfg);
    if (path == NULL) {
        ESP_LOGW(TAG, "Sound file not found for type %d", (int)sound);
        goto cleanup_mount;
    }

    FILE *file = fopen(path, "rb");
    if (file == NULL) {
        ESP_LOGW(TAG, "Sound open failed: %s", path);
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
        if (err == ESP_ERR_INVALID_STATE) {
            ESP_LOGD(TAG, "Audio start failed (busy): %s", esp_err_to_name(err));
        } else {
            ESP_LOGW(TAG, "Audio start failed: %s", esp_err_to_name(err));
        }
        goto cleanup_file;
    }

    const float volume_percent = ui_sound_get_volume(cfg);
    (void)audio_service_set_volume(volume_percent);
    ESP_LOGI(TAG, "Playing %s at %.0f%%", path, (double)volume_percent);

    uint8_t buffer[512];
    uint32_t remaining = info.data_size;
    int64_t deadline_us = esp_timer_get_time() + cfg->max_duration_us;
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
        vTaskDelay(pdMS_TO_TICKS(1));
    }

    err = audio_service_stop();
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "Audio stop failed: %s", esp_err_to_name(err));
    }

cleanup_file:
    fclose(file);

cleanup_mount:
    // Keep the SD card mounted permanently to avoid mount latency on subsequent playbacks.
    (void)mounted_here;

done:
    ui_sound_task_handle = NULL;
    vTaskDelete(NULL);
}

void ui_sound_play(ui_sound_t sound)
{
    if (sound >= UI_SOUND_MAX) {
        return;
    }

    const ui_sound_config_t *cfg = &SOUND_CONFIGS[sound];
    if (!ui_sound_enabled(cfg)) {
        return;
    }

    const int64_t now_us = esp_timer_get_time();
    if (ui_sound_task_handle != NULL || (now_us - last_play_us[sound]) < cfg->min_gap_us) {
        return;
    }

    last_play_us[sound] = now_us;
    BaseType_t ok = xTaskCreatePinnedToCore(ui_sound_task, "ui_sound", 4096, (void *)(uintptr_t)sound,
                                            tskIDLE_PRIORITY + 1, &ui_sound_task_handle,
                                            SMARTWATCH_CORE_SYSTEM);
    if (ok != pdPASS) {
        ui_sound_task_handle = NULL;
        ESP_LOGW(TAG, "Failed to create ui_sound task");
    }
}

void ui_sound_play_boot(void)
{
    ui_sound_play(UI_SOUND_BOOT);
}

void ui_sound_try_play_tap(void)
{
    ui_sound_play(UI_SOUND_TAP);
}
