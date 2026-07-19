#include "audio_service.h"

#include <stdbool.h>

#include "storage_manager.h"

#define AUDIO_PREF_VOLUME      "set_snd_vol"
#define AUDIO_PREF_SILENT      "set_silent"
#define AUDIO_PREF_MIC_GAIN_DB "set_mic_gain"
#define AUDIO_DEFAULT_VOLUME   75U
#define AUDIO_DEFAULT_MIC_GAIN 24U

static bool active;

static uint32_t audio_pref_u32(const char *key, uint32_t default_value)
{
    uint32_t value = 0;
    return storage_manager_get_u32(key, &value) == ESP_OK ? value : default_value;
}

esp_err_t audio_service_start(const platform_audio_config_t *config, bool speaker, bool microphone)
{
    esp_err_t err = platform_audio_start(config, speaker, microphone);
    if (err == ESP_OK) {
        active = true;
        audio_service_apply_saved_preferences();
    }
    return err;
}

esp_err_t audio_service_stop(void)
{
    esp_err_t err = platform_audio_stop();
    if (err == ESP_OK) {
        active = false;
    }
    return err;
}

esp_err_t audio_service_read(void *data, size_t size) { return platform_audio_read(data, size); }
esp_err_t audio_service_write(const void *data, size_t size) { return platform_audio_write(data, size); }
esp_err_t audio_service_set_volume(float percent) { return platform_audio_set_volume(percent); }
esp_err_t audio_service_set_input_gain(float gain_db) { return platform_audio_set_input_gain(gain_db); }

void audio_service_apply_saved_preferences(void)
{
    const bool silent = audio_pref_u32(AUDIO_PREF_SILENT, 0U) != 0U;
    const uint32_t volume = audio_pref_u32(AUDIO_PREF_VOLUME, AUDIO_DEFAULT_VOLUME);
    const uint32_t mic_gain = audio_pref_u32(AUDIO_PREF_MIC_GAIN_DB, AUDIO_DEFAULT_MIC_GAIN);
    (void)audio_service_set_volume(silent ? 0.0f : (float)volume);
    (void)audio_service_set_input_gain((float)mic_gain);
}

const service_t *audio_service_descriptor(void)
{
    static const service_t service = {
        .name = "audio",
        .stop = audio_service_stop,
        .critical = false,
        .auto_recover = false,
    };
    return &service;
}
