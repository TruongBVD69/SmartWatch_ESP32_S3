#include "app_manager.h"
#include "apps.h"
#include "ui_sound.h"
#include "esp_log.h"
#include "esp_system.h"
#include "esp_task_wdt.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "kernel.h"
#include "platform.h"
#include "platform_power.h"
#include "services.h"
#include "ui_manager.h"

static const char *TAG = "app_main";
static const char *BOOT_TEXT = "SmartWatch OS\nPowered by TruongBVD";

void app_main(void)
{
    bool task_wdt_removed = false;
    if (esp_task_wdt_status(NULL) == ESP_OK) {
        if (esp_task_wdt_delete(NULL) == ESP_OK) {
            task_wdt_removed = true;
            ESP_LOGI(TAG, "Temporarily removed main task from WDT during startup");
        }
    }

    esp_log_level_set("co5300_spi", ESP_LOG_NONE);
    esp_err_t err = platform_init();
    const platform_wakeup_cause_t wakeup = platform_power_get_wakeup_cause();
    const bool fast_resume = wakeup.from_sleep;
    if (err == ESP_OK) err = kernel_init();
    if (err == ESP_OK) err = ui_init();
    if (err == ESP_OK && !fast_resume) err = ui_manager_show_boot_screen(BOOT_TEXT, 600);
    if (err == ESP_OK && !fast_resume) {
        ui_sound_play_boot();
        vTaskDelay(pdMS_TO_TICKS(900));
    }
    if (err == ESP_OK) err = apps_init();
    if (err == ESP_OK) err = services_register_all();
    if (err == ESP_OK) err = services_start_background();
    if (err == ESP_OK) err = app_manager_start(APP_ID_WATCHFACE);
    if (err == ESP_OK && fast_resume) {
        ESP_LOGI(TAG, "Fast resume from sleep wake cause=%d", wakeup.reason);
    }
    if (task_wdt_removed) {
        esp_err_t wdt_err = esp_task_wdt_add(NULL);
        if (wdt_err != ESP_OK) {
            ESP_LOGW(TAG, "Failed to re-add main task to WDT: %s", esp_err_to_name(wdt_err));
        }
    }
    if (err == ESP_OK) {
        ESP_LOGI(TAG, "Startup complete. Keeping display performance logs, warnings and errors.");
        esp_log_level_set("*", ESP_LOG_WARN);
        esp_log_level_set("display_perf", ESP_LOG_INFO);
        return;
    }

    ESP_LOGE(TAG, "Startup failed: %s; restarting in 5 seconds", esp_err_to_name(err));
    vTaskDelay(pdMS_TO_TICKS(5000));
    esp_restart();
}
