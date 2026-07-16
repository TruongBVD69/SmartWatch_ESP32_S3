#include "logger.h"
#include "storage_manager.h"
#include "esp_system.h"

static bool has_crash = false;
static esp_reset_reason_t last_crash_reason = ESP_RST_UNKNOWN;

void logger_init(void)
{
    esp_log_level_set("wifi", ESP_LOG_WARN);
    esp_log_level_set("wifi_init", ESP_LOG_WARN);
    esp_log_level_set("httpd", ESP_LOG_WARN);
    esp_log_level_set("TRANSPORT_BASE", ESP_LOG_WARN);
    esp_log_level_set("outbox", ESP_LOG_WARN);
    esp_log_level_set("SD_HOST", ESP_LOG_ERROR);

    esp_reset_reason_t reason = esp_reset_reason();
    if (reason == ESP_RST_PANIC || reason == ESP_RST_INT_WDT || reason == ESP_RST_TASK_WDT) {
        has_crash = true;
        last_crash_reason = reason;
        (void)storage_manager_set_u32("sys_crashed", 1);
        (void)storage_manager_set_u32("crash_reason", (uint32_t)reason);
    } else {
        uint32_t val = 0;
        if (storage_manager_get_u32("sys_crashed", &val) == ESP_OK && val != 0) {
            has_crash = true;
            uint32_t r = 0;
            storage_manager_get_u32("crash_reason", &r);
            last_crash_reason = (esp_reset_reason_t)r;
        }
    }
}

bool logger_has_crash_record(void)
{
    return has_crash;
}

esp_reset_reason_t logger_get_last_crash_reason(void)
{
    return last_crash_reason;
}

void logger_clear_crash_record(void)
{
    has_crash = false;
    last_crash_reason = ESP_RST_UNKNOWN;
    (void)storage_manager_set_u32("sys_crashed", 0);
}
