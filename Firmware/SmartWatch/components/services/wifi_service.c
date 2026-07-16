#include "wifi_service.h"

#include <string.h>
#include "esp_log.h"
#include "esp_wifi.h"
#include "esp_check.h"
#include "esp_event.h"
#include "event_bus.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static const char *TAG = "wifi_service";

static esp_netif_t *sta_netif = NULL;
static bool wifi_started = false;
static wifi_state_t current_state = WIFI_STATE_DISCONNECTED;
static char current_ip[16] = {0};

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
        .state = current_state
    };
    strcpy(event.ip_addr, current_ip);
    event_bus_publish(EVENT_WIFI, &event, sizeof(event), 0);
}

static void wifi_event_handler(void* arg, esp_event_base_t event_base,
                              int32_t event_id, void* event_data)
{
    if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_START) {
        ESP_LOGI(TAG, "Wi-Fi STA started, connecting...");
        esp_wifi_connect();
    } else if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_DISCONNECTED) {
        ESP_LOGI(TAG, "Wi-Fi disconnected");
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
    if (!wifi_started) {
        return ESP_ERR_INVALID_STATE;
    }

    publish_wifi_state(WIFI_STATE_CONNECTING, NULL);

    wifi_config_t wifi_config = {0};
    strncpy((char *)wifi_config.sta.ssid, ssid, sizeof(wifi_config.sta.ssid) - 1);
    if (password) {
        strncpy((char *)wifi_config.sta.password, password, sizeof(wifi_config.sta.password) - 1);
    }
    wifi_config.sta.threshold.authmode = WIFI_AUTH_WPA2_PSK;

    ESP_RETURN_ON_ERROR(esp_wifi_set_mode(WIFI_MODE_STA), TAG, "set mode failed");
    ESP_RETURN_ON_ERROR(esp_wifi_set_config(WIFI_IF_STA, &wifi_config), TAG, "set config failed");
    ESP_RETURN_ON_ERROR(esp_wifi_start(), TAG, "start failed");
    
    return ESP_OK;
}

esp_err_t wifi_service_disconnect(void)
{
    if (!wifi_started) {
        return ESP_ERR_INVALID_STATE;
    }
    return esp_wifi_disconnect();
}

bool wifi_service_is_connected(void)
{
    return current_state == WIFI_STATE_CONNECTED;
}

static esp_err_t wifi_init(void)
{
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

    wifi_started = true;
    return ESP_OK;
}

static esp_err_t wifi_start(void)
{
    return ESP_OK;
}

static esp_err_t wifi_stop(void)
{
    if (!wifi_started) return ESP_OK;
    esp_wifi_stop();
    return ESP_OK;
}

static esp_err_t wifi_health_check(void)
{
    return wifi_started ? ESP_OK : ESP_ERR_INVALID_STATE;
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
