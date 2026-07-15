#include "input_manager.h"

#include "app_manager.h"
#include "esp_task_wdt.h"
#include "esp_timer.h"
#include "event_bus.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "logger.h"
#include "platform_input.h"
#include "session_manager.h"

enum {
    SMARTWATCH_CORE_SYSTEM = 0,
};

static void route_input(const platform_input_event_t *input)
{
    static int64_t last_boot_click_us = 0;

    if (input->action == PLATFORM_INPUT_CLICK) {
        if (input->input == PLATFORM_INPUT_BOOT) {
            int64_t now_us = esp_timer_get_time();
            int64_t diff_ms = (now_us - last_boot_click_us) / 1000;
            last_boot_click_us = now_us;

            if (diff_ms > 0 && diff_ms < 400) {
                // Double click BOOT: Return to launcher immediately
                last_boot_click_us = 0;
                app_manager_open(APP_ID_LAUNCHER, NULL);
                return;
            }

            // Single click BOOT:
            // 1. If in settings app, let it handle subpage back transition
            if (app_manager_current() != NULL && app_manager_current()->id == APP_ID_SETTINGS) {
                extern bool settings_app_handle_back(void);
                if (settings_app_handle_back()) {
                    return; // consumed
                }
            } else if (app_manager_current() != NULL && app_manager_current()->id == APP_ID_VIDEOPLAYER) {
                extern bool videoplayer_app_handle_back(void);
                if (videoplayer_app_handle_back()) {
                    return; // consumed
                }
            }

            // 2. Default back transition to Watchface (not returning to launcher immediately)
            if (app_manager_current() != NULL &&
                app_manager_current()->id == APP_ID_WATCHFACE) {
                app_manager_open(APP_ID_LAUNCHER, NULL);
            } else {
                app_manager_open_root(APP_ID_WATCHFACE, NULL);
            }
        } else if (input->input == PLATFORM_INPUT_POWER) {
            if (app_manager_can_go_back()) {
                app_manager_back();
            } else {
                app_manager_open_root(APP_ID_WATCHFACE, NULL);
            }
        }
    }

    if (input->input == PLATFORM_INPUT_BOOT &&
        input->action == PLATFORM_INPUT_LONG_PRESS) {
        app_manager_open(APP_ID_DIAGNOSTICS, NULL);
    }
}

static void input_task(void *arg)
{
    (void)arg;
    esp_task_wdt_add(NULL);
    while (true) {
        platform_input_event_t input;
        esp_err_t err = platform_input_get_event(&input, 1000);
        if (err == ESP_OK) {
            const event_input_t event = {
                .input = input.input,
                .action = input.action,
                .duration_ms = input.duration_ms,
            };
            event_bus_publish(EVENT_UI_ACTION, &event, sizeof(event), 0);
            bool consumed = session_manager_handle_input(&input);
            if (!consumed) {
                route_input(&input);
            }
        }
        esp_task_wdt_reset();
    }
}

esp_err_t input_manager_init(void)
{
    return xTaskCreatePinnedToCore(input_task, "input_manager", 3072, NULL, 5, NULL,
                                   SMARTWATCH_CORE_SYSTEM) == pdPASS
               ? ESP_OK : ESP_ERR_NO_MEM;
}
