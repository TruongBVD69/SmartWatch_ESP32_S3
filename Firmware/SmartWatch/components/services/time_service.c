#include "time_service.h"

#include <sys/time.h>
#include <time.h>
#include <stdlib.h>

#include "esp_netif_sntp.h"
#include "esp_task_wdt.h"
#include "event_bus.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "logger.h"

static const char *TAG = "time_service";
enum {
    SMARTWATCH_CORE_SYSTEM = 0,
};
static platform_datetime_t latest;
static bool ready;
static bool system_clock_synced;
static bool network_time_synced;
static bool sntp_initialized;
static TaskHandle_t time_task_handle;

static esp_err_t sync_system_clock(const platform_datetime_t *datetime)
{
    if (datetime == NULL || datetime->year < 2024 || datetime->year > 2099 ||
        datetime->month < 1 || datetime->month > 12 || datetime->day < 1 ||
        datetime->day > 31 || datetime->hour > 23 || datetime->minute > 59 ||
        datetime->second > 59) {
        return ESP_ERR_INVALID_ARG;
    }

    struct tm calendar = {
        .tm_sec = datetime->second,
        .tm_min = datetime->minute,
        .tm_hour = datetime->hour,
        .tm_mday = datetime->day,
        .tm_mon = datetime->month - 1,
        .tm_year = datetime->year - 1900,
        .tm_isdst = -1,
    };
    time_t epoch = mktime(&calendar);
    if (epoch == (time_t)-1) return ESP_FAIL;

    const struct timeval value = {.tv_sec = epoch, .tv_usec = 0};
    if (settimeofday(&value, NULL) != 0) return ESP_FAIL;
    system_clock_synced = true;
    LOGI(TAG, "System clock synced from RTC: %04u-%02u-%02u %02u:%02u:%02u",
         datetime->year, datetime->month, datetime->day,
         datetime->hour, datetime->minute, datetime->second);
    return ESP_OK;
}

esp_err_t time_service_get(platform_datetime_t *datetime)
{
    if (datetime == NULL) return ESP_ERR_INVALID_ARG;
    if (!ready) return ESP_ERR_INVALID_STATE;
    *datetime = latest;
    return ESP_OK;
}

esp_err_t time_service_set(const platform_datetime_t *datetime)
{
    esp_err_t err = platform_rtc_set(datetime);
    if (err == ESP_OK) {
        esp_err_t clock_err = sync_system_clock(datetime);
        if (clock_err != ESP_OK) return clock_err;
    }
    return err;
}

esp_err_t time_service_sync_network(uint32_t timeout_ms)
{
    if (network_time_synced) return ESP_OK;
    if (!sntp_initialized) {
        esp_sntp_config_t config = ESP_NETIF_SNTP_DEFAULT_CONFIG("pool.ntp.org");
        esp_err_t err = esp_netif_sntp_init(&config);
        if (err != ESP_OK) {
            LOGW(TAG, "SNTP init failed: %s", esp_err_to_name(err));
            return err;
        }
        sntp_initialized = true;
    }

    esp_err_t err = esp_netif_sntp_sync_wait(pdMS_TO_TICKS(timeout_ms));
    if (err != ESP_OK) {
        LOGW(TAG, "SNTP sync failed: %s", esp_err_to_name(err));
        return err;
    }

    time_t now = time(NULL);
    struct tm local = {0};
    if (now == (time_t)-1 || localtime_r(&now, &local) == NULL) return ESP_FAIL;
    platform_datetime_t datetime = {
        .year = (uint16_t)(local.tm_year + 1900),
        .month = (uint8_t)(local.tm_mon + 1),
        .day = (uint8_t)local.tm_mday,
        .weekday = (uint8_t)local.tm_wday,
        .hour = (uint8_t)local.tm_hour,
        .minute = (uint8_t)local.tm_min,
        .second = (uint8_t)local.tm_sec,
    };
    err = platform_rtc_set(&datetime);
    if (err != ESP_OK) {
        LOGW(TAG, "Cannot store SNTP time in RTC: %s", esp_err_to_name(err));
        return err;
    }
    latest = datetime;
    ready = true;
    system_clock_synced = true;
    network_time_synced = true;
    LOGI(TAG, "SNTP synchronized: %04u-%02u-%02u %02u:%02u:%02u epoch=%lld",
         datetime.year, datetime.month, datetime.day, datetime.hour, datetime.minute,
         datetime.second, (long long)now);
    return ESP_OK;
}

static void time_task(void *arg)
{
    (void)arg;
    esp_task_wdt_add(NULL);
    while (true) {
        esp_err_t err = platform_rtc_get(&latest);
        if (err == ESP_OK) {
            ready = true;
            if (!system_clock_synced) {
                (void)sync_system_clock(&latest);
            }
            const event_time_t event = {
                .year = latest.year, .month = latest.month, .day = latest.day,
                .hour = latest.hour, .minute = latest.minute, .second = latest.second,
            };
            event_bus_publish(EVENT_TIME_UPDATED, &event, sizeof(event), 0);
        } else {
            LOGW(TAG, "RTC read failed: %s", esp_err_to_name(err));
        }
        esp_task_wdt_reset();
        vTaskDelay(pdMS_TO_TICKS(1000));
    }
    time_task_handle = NULL;
}

static esp_err_t time_init(void)
{
    (void)setenv("TZ", "ICT-7", 1);
    tzset();
    ready = platform_rtc_get(&latest) == ESP_OK;
    system_clock_synced = false;
    network_time_synced = false;
    sntp_initialized = false;
    if (ready) {
        (void)sync_system_clock(&latest);
    }
    return ESP_OK;
}

static esp_err_t time_start(void)
{
    if (time_task_handle != NULL) {
        return ESP_OK;
    }
    return xTaskCreatePinnedToCore(time_task, "time", 3072, NULL, 4, &time_task_handle,
                                   SMARTWATCH_CORE_SYSTEM) == pdPASS
               ? ESP_OK : ESP_ERR_NO_MEM;
}

static esp_err_t time_stop(void)
{
    if (sntp_initialized) {
        esp_netif_sntp_deinit();
        sntp_initialized = false;
    }
    network_time_synced = false;
    if (time_task_handle != NULL) {
        esp_task_wdt_delete(time_task_handle);
        vTaskDelete(time_task_handle);
        time_task_handle = NULL;
    }
    ready = false;
    return ESP_OK;
}

static esp_err_t time_health_check(void)
{
    return ESP_OK;
}

const service_t *time_service_descriptor(void)
{
    static const service_t service = {
        .name = "time",
        .init = time_init,
        .start = time_start,
        .stop = time_stop,
        .health_check = time_health_check,
        .critical = false,
        .auto_recover = false,
    };
    return &service;
}
