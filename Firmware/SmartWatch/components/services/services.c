#include "services.h"

#include "audio_service.h"
#include "battery_service.h"
#include "ble_service.h"
#include "sensor_service.h"
#include "service_manager.h"
#include "media_sync_service.h"
#include "storage_service.h"
#include "weather_service.h"
#include "time_service.h"
#include "wifi_service.h"

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_log.h"

static TaskHandle_t services_start_task_handle;
static const char *TAG = "services_init";

static void services_start_task(void *arg)
{
    (void)arg;
    /* Services are system-wide and remain alive across app transitions. Each
     * service still honors its own enabled preference. */
    (void)service_manager_start_all();
    audio_service_apply_saved_preferences();
    services_start_task_handle = NULL;
    vTaskDelete(NULL);
}

esp_err_t services_register_all(void)
{
    static bool registered;
    if (registered) {
        return ESP_OK;
    }

    const service_t *services[] = {
        battery_service_descriptor(), time_service_descriptor(), sensor_service_descriptor(),
        audio_service_descriptor(), storage_service_descriptor(), ble_service_descriptor(),
        wifi_service_descriptor(), weather_service_descriptor(),
        media_sync_service_descriptor(),
    };
    for (size_t i = 0; i < sizeof(services) / sizeof(services[0]); ++i) {
        esp_err_t err = service_manager_register(services[i]);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "Failed to register service[%u] '%s': %s",
                     (unsigned)i,
                     services[i] != NULL && services[i]->name != NULL
                         ? services[i]->name : "<invalid>",
                     esp_err_to_name(err));
            return err;
        }
    }
    registered = true;
    return ESP_OK;
}

esp_err_t services_start_background(void)
{
    if (services_start_task_handle != NULL) {
        return ESP_OK;
    }
    return xTaskCreatePinnedToCore(services_start_task, "svc_start", 4096, NULL, 4,
                                   &services_start_task_handle, 0) == pdPASS
               ? ESP_OK : ESP_ERR_NO_MEM;
}

esp_err_t services_init(void)
{
    esp_err_t reg_err = services_register_all();
    if (reg_err != ESP_OK) {
        return reg_err;
    }
    esp_err_t err = service_manager_start_all();
    audio_service_apply_saved_preferences();
    return err;
}
