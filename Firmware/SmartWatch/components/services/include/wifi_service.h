#pragma once

#include "esp_err.h"
#include "service_manager.h"

typedef enum {
    WIFI_STATE_DISCONNECTED,
    WIFI_STATE_CONNECTING,
    WIFI_STATE_CONNECTED,
} wifi_state_t;

typedef struct {
    wifi_state_t state;
    char ip_addr[16];
} event_wifi_t;

esp_err_t wifi_service_connect(const char *ssid, const char *password);
esp_err_t wifi_service_disconnect(void);
bool wifi_service_is_connected(void);

const service_t *wifi_service_descriptor(void);
