#include "wifi_service.h"

#include <string.h>
#include "esp_log.h"
#include "esp_wifi.h"
#include "esp_check.h"
#include "esp_event.h"
#include "event_bus.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "storage_manager.h"

static const char *TAG = "wifi_service";

#define WIFI_PREF_ENABLED       "wifi_enabled"
#define WIFI_PREF_SSID          "wifi_ssid"
#define WIFI_PREF_PASSWORD      "wifi_pass"
#define WIFI_DEFAULT_ENABLED    1U

static esp_netif_t *sta_netif = NULL;
static bool wifi_initialized = false;
static bool wifi_enabled = false;
static bool wifi_scan_in_progress = false;
static bool wifi_autoconnect_in_progress = false;
static wifi_state_t current_state = WIFI_STATE_DISCONNECTED;
static char current_ip[16] = {0};
static wifi_scan_result_t last_scan_results[WIFI_SERVICE_MAX_SCAN_RESULTS];
static size_t last_scan_count;
static char connected_ssid[33] = {0};

static esp_err_t wifi_scan_blocking(wifi_scan_result_t *results, size_t max_results, size_t *count);
static esp_err_t wifi_start_radio(void);
static esp_err_t wifi_stop(void);
static esp_err_t wifi_autoconnect_async(void);

static uint32_t wifi_get_pref_u32(const char *key, uint32_t default_value)
{
    uint32_t value = 0;
    return storage_manager_get_u32(key, &value) == ESP_OK ? value : default_value;
}

static void publish_wifi_state(wifi_state_t state, const char *ip)
{
    current_state = state;
    if (ip) {
        strncpy(current_ip, ip, sizeof(current_ip) - 1);
        current_ip[sizeof(current_ip) - 1] = '\0';
    } else {
        current_ip[0] = '\0';
    }
    
    event_wifi_t event = {
        .type = WIFI_SERVICE_EVENT_STATE_CHANGED,
        .state = current_state,
    };
    strcpy(event.ip_addr, current_ip);
    event_bus_publish(EVENT_WIFI, &event, sizeof(event), 0);
}

static void publish_wifi_scan_event(wifi_event_type_t type, esp_err_t status)
{
    event_wifi_t event = {
        .type = type,
        .state = current_state,
        .scan_status = status,
        .scan_count = last_scan_count,
    };
    strcpy(event.ip_addr, current_ip);
    if (last_scan_count > 0) {
        memcpy(event.scan_results, last_scan_results,
               last_scan_count * sizeof(last_scan_results[0]));
    }
    event_bus_publish(EVENT_WIFI, &event, sizeof(event), 0);
}

static void wifi_event_handler(void* arg, esp_event_base_t event_base,
                              int32_t event_id, void* event_data)
{
    if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_START) {
        ESP_LOGI(TAG, "Wi-Fi STA started");
    } else if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_DISCONNECTED) {
        ESP_LOGI(TAG, "Wi-Fi disconnected");
        connected_ssid[0] = '\0';
        publish_wifi_state(WIFI_STATE_DISCONNECTED, NULL);
    } else if (event_base == IP_EVENT && event_id == IP_EVENT_STA_GOT_IP) {
        ip_event_got_ip_t* event = (ip_event_got_ip_t*) event_data;
        char ip_str[16];
        esp_ip4addr_ntoa(&event->ip_info.ip, ip_str, sizeof(ip_str));
        ESP_LOGI(TAG, "Wi-Fi connected! IP Address: %s", ip_str);
        publish_wifi_state(WIFI_STATE_CONNECTED, ip_str);
    }
}

esp_err_t wifi_service_connect(const char *ssid, const char *password)
{
    if (!wifi_initialized || ssid == NULL || ssid[0] == '\0') {
        return ESP_ERR_INVALID_STATE;
    }

    (void)storage_manager_set_u32(WIFI_PREF_ENABLED, 1U);
    (void)storage_manager_set_str(WIFI_PREF_SSID, ssid);
    (void)storage_manager_set_str(WIFI_PREF_PASSWORD, password ? password : "");

    publish_wifi_state(WIFI_STATE_CONNECTING, NULL);
    strncpy(connected_ssid, ssid, sizeof(connected_ssid) - 1);
    connected_ssid[sizeof(connected_ssid) - 1] = '\0';

    wifi_config_t wifi_config = {0};
    strncpy((char *)wifi_config.sta.ssid, ssid, sizeof(wifi_config.sta.ssid) - 1);
    if (password) {
        strncpy((char *)wifi_config.sta.password, password, sizeof(wifi_config.sta.password) - 1);
    }
    wifi_config.sta.threshold.authmode = password != NULL && password[0] != '\0'
                                              ? WIFI_AUTH_WPA_PSK
                                              : WIFI_AUTH_OPEN;

    ESP_RETURN_ON_ERROR(esp_wifi_set_mode(WIFI_MODE_STA), TAG, "set mode failed");
    ESP_RETURN_ON_ERROR(esp_wifi_set_config(WIFI_IF_STA, &wifi_config), TAG, "set config failed");
    ESP_RETURN_ON_ERROR(wifi_start_radio(), TAG, "start failed");
    ESP_RETURN_ON_ERROR(esp_wifi_connect(), TAG, "connect failed");
    
    return ESP_OK;
}

esp_err_t wifi_service_disconnect(void)
{
    if (!wifi_initialized || !wifi_enabled) {
        return ESP_ERR_INVALID_STATE;
    }
    return esp_wifi_disconnect();
}

esp_err_t wifi_service_forget_saved_network(void)
{
    (void)storage_manager_set_str(WIFI_PREF_SSID, "");
    (void)storage_manager_set_str(WIFI_PREF_PASSWORD, "");
    connected_ssid[0] = '\0';
    if (!wifi_initialized || !wifi_enabled) {
        publish_wifi_state(WIFI_STATE_DISCONNECTED, NULL);
        return ESP_OK;
    }
    return wifi_service_disconnect();
}

esp_err_t wifi_service_set_enabled(bool enabled)
{
    esp_err_t err = storage_manager_set_u32(WIFI_PREF_ENABLED, enabled ? 1U : 0U);
    if (err != ESP_OK) {
        return err;
    }

    if (!wifi_initialized) {
        return ESP_OK;
    }

    if (!enabled) {
        return wifi_stop();
    }

    ESP_RETURN_ON_ERROR(wifi_start_radio(), TAG, "start failed");
    return wifi_autoconnect_async();
}

esp_err_t wifi_service_scan(wifi_scan_result_t *results, size_t max_results, size_t *count)
{
    return wifi_scan_blocking(results, max_results, count);
}

static esp_err_t wifi_scan_blocking(wifi_scan_result_t *results, size_t max_results, size_t *count)
{
    if (!wifi_initialized || results == NULL || count == NULL || max_results == 0) {
        return ESP_ERR_INVALID_ARG;
    }

    *count = 0;
    ESP_RETURN_ON_ERROR(esp_wifi_set_mode(WIFI_MODE_STA), TAG, "set mode failed");
    ESP_RETURN_ON_ERROR(wifi_start_radio(), TAG, "start failed");

    wifi_scan_config_t scan_config = {0};
    esp_err_t err = esp_wifi_scan_start(&scan_config, true);
    if (err != ESP_OK) {
        return err;
    }

    uint16_t ap_count = 0;
    ESP_RETURN_ON_ERROR(esp_wifi_scan_get_ap_num(&ap_count), TAG, "scan count failed");
    if (ap_count == 0) {
        return ESP_OK;
    }

    wifi_ap_record_t ap_records[WIFI_SERVICE_MAX_SCAN_RESULTS] = {0};
    uint16_t fetch_count = ap_count > WIFI_SERVICE_MAX_SCAN_RESULTS
                               ? WIFI_SERVICE_MAX_SCAN_RESULTS
                               : ap_count;
    ESP_RETURN_ON_ERROR(esp_wifi_scan_get_ap_records(&fetch_count, ap_records),
                        TAG, "scan records failed");

    size_t out_count = fetch_count > max_results ? max_results : fetch_count;
    for (size_t i = 0; i < out_count; ++i) {
        strncpy(results[i].ssid, (const char *)ap_records[i].ssid, sizeof(results[i].ssid) - 1);
        results[i].ssid[sizeof(results[i].ssid) - 1] = '\0';
        results[i].rssi = ap_records[i].rssi;
        results[i].channel = ap_records[i].primary;
        results[i].secure = ap_records[i].authmode != WIFI_AUTH_OPEN;
    }
    *count = out_count;
    return ESP_OK;
}

static void wifi_scan_task(void *arg)
{
    (void)arg;
    memset(last_scan_results, 0, sizeof(last_scan_results));
    last_scan_count = 0;
    publish_wifi_scan_event(WIFI_SERVICE_EVENT_SCAN_STARTED, ESP_OK);

    esp_err_t err = wifi_scan_blocking(last_scan_results, WIFI_SERVICE_MAX_SCAN_RESULTS,
                                       &last_scan_count);
    wifi_scan_in_progress = false;
    publish_wifi_scan_event(WIFI_SERVICE_EVENT_SCAN_DONE, err);
    vTaskDelete(NULL);
}

static void wifi_autoconnect_task(void *arg)
{
    (void)arg;

    if (wifi_get_pref_u32(WIFI_PREF_ENABLED, WIFI_DEFAULT_ENABLED) == 0U) {
        wifi_autoconnect_in_progress = false;
        vTaskDelete(NULL);
        return;
    }

    char saved_ssid[33] = {0};
    char saved_password[65] = {0};
    if (storage_manager_get_str(WIFI_PREF_SSID, saved_ssid, sizeof(saved_ssid)) != ESP_OK ||
        saved_ssid[0] == '\0') {
        wifi_autoconnect_in_progress = false;
        vTaskDelete(NULL);
        return;
    }
    (void)storage_manager_get_str(WIFI_PREF_PASSWORD, saved_password, sizeof(saved_password));

    wifi_scan_result_t results[WIFI_SERVICE_MAX_SCAN_RESULTS] = {0};
    size_t count = 0;
    esp_err_t err = wifi_scan_blocking(results, WIFI_SERVICE_MAX_SCAN_RESULTS, &count);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "Auto-connect scan failed: %s", esp_err_to_name(err));
        wifi_autoconnect_in_progress = false;
        vTaskDelete(NULL);
        return;
    }

    bool found = false;
    for (size_t i = 0; i < count; ++i) {
        if (strcmp(results[i].ssid, saved_ssid) == 0) {
            found = true;
            break;
        }
    }

    if (found) {
        if (wifi_get_pref_u32(WIFI_PREF_ENABLED, WIFI_DEFAULT_ENABLED) != 0U) {
            ESP_LOGI(TAG, "Auto-connecting saved Wi-Fi: %s", saved_ssid);
            (void)wifi_service_connect(saved_ssid, saved_password);
        }
    } else {
        ESP_LOGI(TAG, "Saved Wi-Fi not found during boot scan: %s", saved_ssid);
    }

    wifi_autoconnect_in_progress = false;
    vTaskDelete(NULL);
}

static esp_err_t wifi_autoconnect_async(void)
{
    if (wifi_autoconnect_in_progress) {
        return ESP_OK;
    }
    wifi_autoconnect_in_progress = true;
    if (xTaskCreatePinnedToCore(wifi_autoconnect_task, "wifi_auto", 4096, NULL, 4, NULL, 0) != pdPASS) {
        wifi_autoconnect_in_progress = false;
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

esp_err_t wifi_service_scan_async(void)
{
    if (!wifi_initialized) {
        return ESP_ERR_INVALID_STATE;
    }
    if (wifi_scan_in_progress) {
        return ESP_ERR_INVALID_STATE;
    }
    wifi_scan_in_progress = true;
    if (xTaskCreatePinnedToCore(wifi_scan_task, "wifi_scan", 4096, NULL, 4, NULL, 0) != pdPASS) {
        wifi_scan_in_progress = false;
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

bool wifi_service_is_connected(void)
{
    return current_state == WIFI_STATE_CONNECTED;
}

bool wifi_service_is_enabled(void)
{
    return wifi_get_pref_u32(WIFI_PREF_ENABLED, WIFI_DEFAULT_ENABLED) != 0U;
}

wifi_state_t wifi_service_get_state(void)
{
    return current_state;
}

const char *wifi_service_get_connected_ssid(void)
{
    if (current_state == WIFI_STATE_CONNECTED) {
        return connected_ssid;
    }
    return NULL;
}

static esp_err_t wifi_init(void)
{
    if (wifi_initialized) return ESP_OK;

    esp_err_t err = esp_netif_init();
    if (err != ESP_OK) return err;

    err = esp_event_loop_create_default();
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        // INVALID_STATE means it's already created, which is fine
        return err;
    }

    sta_netif = esp_netif_create_default_wifi_sta();
    if (sta_netif == NULL) {
        return ESP_ERR_NO_MEM;
    }

    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    err = esp_wifi_init(&cfg);
    if (err != ESP_OK) return err;

    err = esp_event_handler_instance_register(WIFI_EVENT, ESP_EVENT_ANY_ID,
                                              &wifi_event_handler, NULL, NULL);
    if (err != ESP_OK) return err;

    err = esp_event_handler_instance_register(IP_EVENT, IP_EVENT_STA_GOT_IP,
                                              &wifi_event_handler, NULL, NULL);
    if (err != ESP_OK) return err;

    err = esp_wifi_set_storage(WIFI_STORAGE_RAM);
    if (err != ESP_OK) return err;

    wifi_initialized = true;
    return ESP_OK;
}

static esp_err_t wifi_start(void)
{
    if (!wifi_initialized) return ESP_ERR_INVALID_STATE;
    if (wifi_get_pref_u32(WIFI_PREF_ENABLED, WIFI_DEFAULT_ENABLED) == 0U) {
        return ESP_OK;
    }
    ESP_RETURN_ON_ERROR(wifi_start_radio(), TAG, "start failed");
    return wifi_autoconnect_async();
}

static esp_err_t wifi_start_radio(void)
{
    if (wifi_enabled) return ESP_OK;
    ESP_RETURN_ON_ERROR(esp_wifi_set_mode(WIFI_MODE_STA), TAG, "set mode failed");
    ESP_RETURN_ON_ERROR(esp_wifi_start(), TAG, "start failed");
    wifi_enabled = true;
    return ESP_OK;
}

static esp_err_t wifi_stop(void)
{
    wifi_autoconnect_in_progress = false;
    if (!wifi_initialized || !wifi_enabled) return ESP_OK;
    esp_wifi_disconnect();
    esp_wifi_stop();
    wifi_enabled = false;
    publish_wifi_state(WIFI_STATE_DISCONNECTED, NULL);
    return ESP_OK;
}

static esp_err_t wifi_health_check(void)
{
    return wifi_initialized ? ESP_OK : ESP_ERR_INVALID_STATE;
}

const service_t *wifi_service_descriptor(void)
{
    static const service_t service = {
        .name = "wifi",
        .init = wifi_init,
        .start = wifi_start,
        .stop = wifi_stop,
        .health_check = wifi_health_check,
        .critical = false,
        .auto_recover = true,
    };
    return &service;
}
