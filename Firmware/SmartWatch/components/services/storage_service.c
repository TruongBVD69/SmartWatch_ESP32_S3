#include "storage_service.h"

#include "platform_storage.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

static bool mounted;
static SemaphoreHandle_t sd_mutex;

static bool ensure_sd_mutex(void)
{
    if (sd_mutex != NULL) {
        return true;
    }
    sd_mutex = xSemaphoreCreateRecursiveMutex();
    return sd_mutex != NULL;
}

bool storage_service_lock(uint32_t timeout_ms)
{
    if (!ensure_sd_mutex()) {
        return false;
    }
    return xSemaphoreTakeRecursive(sd_mutex, pdMS_TO_TICKS(timeout_ms)) == pdTRUE;
}

void storage_service_unlock(void)
{
    if (sd_mutex != NULL) {
        xSemaphoreGiveRecursive(sd_mutex);
    }
}

esp_err_t storage_service_mount_sd(void)
{
    if (!storage_service_lock(5000)) {
        return ESP_ERR_TIMEOUT;
    }
    if (mounted) {
        storage_service_unlock();
        return ESP_OK;
    }
    esp_err_t err = platform_storage_sd_mount();
    if (err == ESP_OK) mounted = true;
    storage_service_unlock();
    return err;
}

esp_err_t storage_service_unmount_sd(void)
{
    if (!storage_service_lock(5000)) {
        return ESP_ERR_TIMEOUT;
    }
    if (!mounted) {
        storage_service_unlock();
        return ESP_OK;
    }
    esp_err_t err = platform_storage_sd_unmount();
    if (err == ESP_OK) mounted = false;
    storage_service_unlock();
    return err;
}

bool storage_service_sd_is_mounted(void)
{
    bool is_mounted = false;
    if (storage_service_lock(500)) {
        is_mounted = mounted;
        storage_service_unlock();
    }
    return is_mounted;
}

const service_t *storage_service_descriptor(void)
{
    static const service_t service = {
        .name = "storage",
        .critical = false,
        .auto_recover = false,
    };
    return &service;
}
