#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"
#include "service_manager.h"

#define WIFI_SERVICE_MAX_SCAN_RESULTS 12

typedef enum {
    WIFI_STATE_DISCONNECTED,
    WIFI_STATE_CONNECTING,
    WIFI_STATE_CONNECTED,
} wifi_state_t;

typedef enum {
    WIFI_SERVICE_EVENT_STATE_CHANGED = 0,
    WIFI_SERVICE_EVENT_SCAN_STARTED,
    WIFI_SERVICE_EVENT_SCAN_DONE,
} wifi_event_type_t;

typedef struct {
    char ssid[33];
    int8_t rssi;
    uint8_t channel;
    bool secure;
} wifi_scan_result_t;

typedef struct {
    wifi_event_type_t type;
    wifi_state_t state;
    char ip_addr[16];
    esp_err_t scan_status;
    size_t scan_count;
    wifi_scan_result_t scan_results[WIFI_SERVICE_MAX_SCAN_RESULTS];
} event_wifi_t;

esp_err_t wifi_service_connect(const char *ssid, const char *password);
esp_err_t wifi_service_disconnect(void);
esp_err_t wifi_service_forget_saved_network(void);
esp_err_t wifi_service_set_enabled(bool enabled);
esp_err_t wifi_service_scan(wifi_scan_result_t *results, size_t max_results, size_t *count);
esp_err_t wifi_service_scan_async(void);
bool wifi_service_is_connected(void);
bool wifi_service_is_enabled(void);
wifi_state_t wifi_service_get_state(void);
const char *wifi_service_get_connected_ssid(void);

const service_t *wifi_service_descriptor(void);
