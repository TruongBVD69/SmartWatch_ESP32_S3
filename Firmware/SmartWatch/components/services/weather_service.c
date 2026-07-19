#include "weather_service.h"

#include <ctype.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "esp_err.h"
#include "esp_log.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "event_bus.h"
#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"
#include "freertos/task.h"
#include "storage_manager.h"
#include "wifi_service.h"

#define WEATHER_PREF_LOCATION_KEY "weather_loc"
#define WEATHER_PREF_ENABLED_KEY  "weather_enabled"
#define WEATHER_PREF_PROVINCE_KEY "weather_prov"
#define WEATHER_PREF_WARD_KEY     "weather_ward"
#define WEATHER_DEFAULT_ENABLED   0U
#define WEATHER_LOCATION_MAX_LEN   127
#define WEATHER_DISPLAY_MAX_LEN    95
#define WEATHER_CONDITION_MAX_LEN  31

#define WEATHER_HTTP_TIMEOUT_MS    8000
#define WEATHER_TASK_STACK         4096
#define WEATHER_REFRESH_MIN_MS     600000U

static const char *TAG = "weather_service";

typedef struct {
    double latitude;
    double longitude;
    char name[WEATHER_LOCATION_MAX_LEN + 1];
    char country[WEATHER_LOCATION_MAX_LEN + 1];
} weather_geo_t;

static TaskHandle_t weather_task_handle = NULL;
static bool weather_initialized = false;
static bool weather_refresh_in_progress = false;
static bool weather_enabled_cached = false;
static bool weather_active = false;
static uint32_t weather_last_ready_ms = 0;
static weather_snapshot_t weather_snapshot = {
    .state = WEATHER_STATE_IDLE,
    .last_error = ESP_OK,
    .temperature_c = 0.0f,
    .weather_code = -1,
    .is_day = true,
    .condition = "Set location",
    .location = "",
    .display_name = "",
};
static char weather_location[WEATHER_LOCATION_MAX_LEN + 1] = {0};

static uint32_t weather_get_pref_u32(const char *key, uint32_t default_value)
{
    uint32_t value = 0;
    return storage_manager_get_u32(key, &value) == ESP_OK ? value : default_value;
}

static void weather_restore_location_from_saved_parts(void)
{
    char province[64] = {0};
    char ward[64] = {0};

    if (storage_manager_get_str(WEATHER_PREF_PROVINCE_KEY, province, sizeof(province)) != ESP_OK ||
        province[0] == '\0') {
        return;
    }

    (void)storage_manager_get_str(WEATHER_PREF_WARD_KEY, ward, sizeof(ward));
    if (ward[0] != '\0') {
        snprintf(weather_location, sizeof(weather_location), "%.48s, %.32s, Vietnam", ward, province);
    } else {
        snprintf(weather_location, sizeof(weather_location), "%.32s, Vietnam", province);
    }

    esp_err_t err = storage_manager_set_str(WEATHER_PREF_LOCATION_KEY, weather_location);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "Restore location save failed: %s", esp_err_to_name(err));
    } else {
        ESP_LOGI(TAG, "Restored location from saved selection: '%s'", weather_location);
    }
}

static void weather_publish_state(weather_state_t state, esp_err_t err)
{
    weather_snapshot.state = state;
    weather_snapshot.last_error = err;

    event_weather_t event = {
        .state = weather_snapshot.state,
        .last_error = weather_snapshot.last_error,
        .temperature_c = weather_snapshot.temperature_c,
        .weather_code = weather_snapshot.weather_code,
        .is_day = weather_snapshot.is_day,
    };
    strncpy(event.condition, weather_snapshot.condition, sizeof(event.condition) - 1);
    strncpy(event.location, weather_snapshot.location, sizeof(event.location) - 1);
    strncpy(event.display_name, weather_snapshot.display_name, sizeof(event.display_name) - 1);
    event_bus_publish(EVENT_WEATHER, &event, sizeof(event), 0);
}

static void weather_set_error_state(void)
{
    snprintf(weather_snapshot.condition, sizeof(weather_snapshot.condition), "%s", "Weather error");
    weather_snapshot.temperature_c = 0.0f;
    weather_snapshot.weather_code = -1;
    weather_snapshot.is_day = true;
    if (weather_enabled_cached && !wifi_service_is_enabled()) {
        (void)storage_manager_set_u32(WEATHER_PREF_ENABLED_KEY, 0U);
        weather_enabled_cached = false;
    }

    if (weather_location[0] != '\0') {
        snprintf(weather_snapshot.location, sizeof(weather_snapshot.location), "%s", weather_location);
        snprintf(weather_snapshot.display_name, sizeof(weather_snapshot.display_name), "%s", weather_location);
    }
}

static void weather_set_disabled_state(void)
{
    snprintf(weather_snapshot.condition, sizeof(weather_snapshot.condition), "%s", "Off");
    snprintf(weather_snapshot.display_name, sizeof(weather_snapshot.display_name), "%s", weather_location);
    weather_snapshot.temperature_c = 0.0f;
    weather_snapshot.weather_code = -1;
    weather_snapshot.is_day = true;
    if (weather_location[0] != '\0') {
        snprintf(weather_snapshot.location, sizeof(weather_snapshot.location), "%s", weather_location);
    }
    weather_publish_state(WEATHER_STATE_IDLE, ESP_OK);
}

static void weather_set_enabled_idle_state(void)
{
    snprintf(weather_snapshot.condition, sizeof(weather_snapshot.condition), "%s",
             weather_location[0] != '\0' ? "On" : "Set location");
    snprintf(weather_snapshot.display_name, sizeof(weather_snapshot.display_name), "%s",
             weather_location);
    weather_snapshot.temperature_c = 0.0f;
    weather_snapshot.weather_code = -1;
    weather_snapshot.is_day = true;
    if (weather_location[0] != '\0') {
        snprintf(weather_snapshot.location, sizeof(weather_snapshot.location), "%s", weather_location);
    }
    weather_publish_state(WEATHER_STATE_IDLE, ESP_OK);
}

static bool json_find_key(const char *json, const char *key, const char **value_out)
{
    if (json == NULL || key == NULL || value_out == NULL) {
        return false;
    }
    char pattern[80];
    snprintf(pattern, sizeof(pattern), "\"%s\"", key);
    const char *p = strstr(json, pattern);
    if (p == NULL) {
        return false;
    }
    p = strchr(p + strlen(pattern), ':');
    if (p == NULL) {
        return false;
    }
    p++;
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') {
        p++;
    }
    *value_out = p;
    return true;
}

static bool json_read_double(const char *json, const char *key, double *out)
{
    const char *p = NULL;
    if (!json_find_key(json, key, &p)) {
        return false;
    }
    char *end = NULL;
    double value = strtod(p, &end);
    if (end == p) {
        return false;
    }
    *out = value;
    return true;
}

static bool json_read_int(const char *json, const char *key, int *out)
{
    const char *p = NULL;
    if (!json_find_key(json, key, &p)) {
        return false;
    }
    char *end = NULL;
    long value = strtol(p, &end, 10);
    if (end == p) {
        return false;
    }
    *out = (int)value;
    return true;
}

static bool json_read_bool(const char *json, const char *key, bool *out)
{
    int value = 0;
    if (!json_read_int(json, key, &value)) {
        return false;
    }
    *out = value != 0;
    return true;
}

static bool json_read_string(const char *json, const char *key, char *out, size_t out_size)
{
    const char *p = NULL;
    if (!json_find_key(json, key, &p)) {
        return false;
    }
    if (*p != '"') {
        return false;
    }
    p++;
    size_t i = 0;
    while (*p != '\0' && *p != '"' && i + 1 < out_size) {
        if (*p == '\\' && p[1] != '\0') {
            p++;
        }
        out[i++] = *p++;
    }
    out[i] = '\0';
    return i > 0 || out_size > 0;
}

static const char *weather_code_to_condition(int code, bool is_day)
{
    switch (code) {
    case 0: return is_day ? "Clear" : "Clear night";
    case 1: return is_day ? "Mainly clear" : "Mainly clear";
    case 2: return "Partly cloudy";
    case 3: return "Overcast";
    case 45: return "Fog";
    case 48: return "Rime fog";
    case 51: return "Light drizzle";
    case 53: return "Drizzle";
    case 55: return "Heavy drizzle";
    case 56: return "Freezing drizzle";
    case 57: return "Freezing drizzle";
    case 61: return "Light rain";
    case 63: return "Rain";
    case 65: return "Heavy rain";
    case 66: return "Freezing rain";
    case 67: return "Freezing rain";
    case 71: return "Light snow";
    case 73: return "Snow";
    case 75: return "Heavy snow";
    case 77: return "Snow grains";
    case 80: return "Rain showers";
    case 81: return "Rain showers";
    case 82: return "Violent showers";
    case 85: return "Snow showers";
    case 86: return "Snow showers";
    case 95: return "Thunderstorm";
    case 96: return "Thunderstorm hail";
    case 99: return "Thunderstorm hail";
    default: return "Unknown";
    }
}

static char *weather_alloc_psram(size_t size)
{
    return (char *)heap_caps_malloc(size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
}

static void url_encode_component(const char *input, char *output, size_t output_size)
{
    static const char hex[] = "0123456789ABCDEF";
    size_t out = 0;
    for (size_t i = 0; input != NULL && input[i] != '\0' && out + 1 < output_size; ++i) {
        unsigned char c = (unsigned char)input[i];
        bool unreserved = (isalnum(c) != 0) || c == '-' || c == '_' || c == '.' || c == '~';
        if (unreserved) {
            output[out++] = (char)c;
        } else if (c == ' ' || c == ',') {
            if (out + 3 >= output_size) break;
            output[out++] = '%';
            output[out++] = c == ' ' ? '2' : '2';
            output[out++] = c == ' ' ? '0' : 'C';
        } else {
            if (out + 3 >= output_size) break;
            output[out++] = '%';
            output[out++] = hex[(c >> 4) & 0x0F];
            output[out++] = hex[c & 0x0F];
        }
    }
    output[out] = '\0';
}

static bool weather_http_get(const char *url, char *buffer, size_t buffer_size)
{
    ESP_LOGI(TAG, "HTTP GET %s", url);

    esp_http_client_config_t config = {
        .url = url,
        .timeout_ms = WEATHER_HTTP_TIMEOUT_MS,
        .transport_type = HTTP_TRANSPORT_OVER_TCP,
    };

    esp_http_client_handle_t client = esp_http_client_init(&config);
    if (client == NULL) {
        ESP_LOGE(TAG, "HTTP init failed");
        return false;
    }

    esp_err_t err = esp_http_client_open(client, 0);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "HTTP open failed: %s", esp_err_to_name(err));
        esp_http_client_cleanup(client);
        return false;
    }

    int content_length = esp_http_client_fetch_headers(client);
    if (content_length < 0) {
        ESP_LOGE(TAG, "HTTP fetch headers failed: %d", content_length);
        esp_http_client_cleanup(client);
        return false;
    }

    size_t used = 0;
    while (true) {
        int read = esp_http_client_read(client, buffer + used, buffer_size - 1 - used);
        if (read < 0) {
            ESP_LOGE(TAG, "HTTP read failed: %d", read);
            esp_http_client_cleanup(client);
            return false;
        }
        if (read == 0) {
            break;
        }
        used += (size_t)read;
        if (used >= buffer_size - 1) {
            break;
        }
    }
    buffer[used] = '\0';
    int status = esp_http_client_get_status_code(client);
    ESP_LOGI(TAG, "HTTP status=%d bytes=%u", status, (unsigned)used);
    esp_http_client_cleanup(client);
    return status >= 200 && status < 300 && used > 0;
}

static bool weather_parse_geocoding(const char *json, weather_geo_t *geo)
{
    if (json == NULL || geo == NULL) {
        return false;
    }

    memset(geo, 0, sizeof(*geo));
    const char *scope = strstr(json, "\"results\":[{");
    if (scope == NULL) {
        scope = json;
    }
    if (!json_read_double(scope, "latitude", &geo->latitude) ||
        !json_read_double(scope, "longitude", &geo->longitude)) {
        return false;
    }
    (void)json_read_string(scope, "name", geo->name, sizeof(geo->name));
    (void)json_read_string(scope, "country", geo->country, sizeof(geo->country));
    return true;
}

static void weather_extract_province_query(const char *location, char *province, size_t province_size)
{
    if (province == NULL || province_size == 0) {
        return;
    }
    province[0] = '\0';
    if (location == NULL || location[0] == '\0') {
        return;
    }

    const char *first_comma = strchr(location, ',');
    if (first_comma == NULL) {
        snprintf(province, province_size, "%.32s", location);
        return;
    }

    const char *start = first_comma + 1;
    while (*start == ' ') {
        start++;
    }

    const char *second_comma = strchr(start, ',');
    if (second_comma == NULL) {
        snprintf(province, province_size, "%.32s", start);
        return;
    }

    size_t len = (size_t)(second_comma - start);
    if (len >= province_size) {
        len = province_size - 1;
    }
    memcpy(province, start, len);
    province[len] = '\0';
}

static bool weather_fetch_geocoding(const char *query, char *geo_url, size_t geo_url_size,
                                    char *json, size_t json_size, weather_geo_t *geo)
{
    if (query == NULL || geo_url == NULL || json == NULL || geo == NULL) {
        return false;
    }

    char *encoded_query = weather_alloc_psram(192);
    if (encoded_query == NULL) {
        ESP_LOGE(TAG, "Refresh failed: no PSRAM for geocoding query");
        return false;
    }

    url_encode_component(query, encoded_query, 192);
    snprintf(geo_url, geo_url_size,
             "http://geocoding-api.open-meteo.com/v1/search?name=%s&count=1&language=en&format=json",
             encoded_query);
    heap_caps_free(encoded_query);

    if (!weather_http_get(geo_url, json, json_size)) {
        return false;
    }

    return weather_parse_geocoding(json, geo);
}

static bool weather_parse_current(const char *json, float *temperature_c, int *weather_code, bool *is_day)
{
    if (json == NULL || temperature_c == NULL || weather_code == NULL || is_day == NULL) {
        return false;
    }

    const char *scope = strstr(json, "\"current\":{");
    if (scope == NULL) {
        scope = json;
    }

    double temp = 0.0;
    if (!json_read_double(scope, "temperature_2m", &temp)) {
        return false;
    }
    *temperature_c = (float)temp;
    if (!json_read_int(scope, "weather_code", weather_code)) {
        return false;
    }
    if (!json_read_bool(scope, "is_day", is_day)) {
        *is_day = true;
    }
    return true;
}

static bool weather_refresh_from_location(void)
{
    char *geo_url = NULL;
    char *forecast_url = NULL;
    char *json = NULL;

    if (!weather_enabled_cached) {
        ESP_LOGI(TAG, "Refresh skipped: disabled");
        weather_set_disabled_state();
        return false;
    }
    if (!weather_active) {
        ESP_LOGI(TAG, "Refresh skipped: inactive screen");
        weather_set_enabled_idle_state();
        return false;
    }

    if (weather_location[0] == '\0') {
        ESP_LOGW(TAG, "Refresh skipped: location not set");
        snprintf(weather_snapshot.condition, sizeof(weather_snapshot.condition), "%s", "Set location");
        snprintf(weather_snapshot.display_name, sizeof(weather_snapshot.display_name), "%s", "Weather location not set");
        weather_snapshot.temperature_c = 0.0f;
        weather_snapshot.weather_code = -1;
        weather_snapshot.is_day = true;
        weather_publish_state(WEATHER_STATE_IDLE, ESP_OK);
        return false;
    }

    if (!wifi_service_is_enabled() || !wifi_service_is_connected()) {
        ESP_LOGW(TAG, "Refresh skipped: Wi-Fi not ready enabled=%d connected=%d",
                 wifi_service_is_enabled(), wifi_service_is_connected());
        snprintf(weather_snapshot.condition, sizeof(weather_snapshot.condition), "%s", "No Wi-Fi");
        snprintf(weather_snapshot.display_name, sizeof(weather_snapshot.display_name), "%s", weather_location);
        weather_publish_state(WEATHER_STATE_IDLE, ESP_OK);
        return false;
    }

    geo_url = weather_alloc_psram(320);
    forecast_url = weather_alloc_psram(512);
    json = weather_alloc_psram(2048);
    if (geo_url == NULL || forecast_url == NULL || json == NULL) {
        ESP_LOGE(TAG, "Refresh failed: no PSRAM for HTTP buffers");
        weather_set_error_state();
        weather_publish_state(WEATHER_STATE_ERROR, ESP_ERR_NO_MEM);
        goto cleanup;
    }

    ESP_LOGI(TAG, "Refresh started: location='%s'", weather_location);

    weather_geo_t geo = {0};
    char province_query[64] = {0};
    char province_vn[96] = {0};
    weather_extract_province_query(weather_location, province_query, sizeof(province_query));
    if (province_query[0] != '\0') {
        snprintf(province_vn, sizeof(province_vn), "%.63s, Vietnam", province_query);
    }

    bool geo_ok = weather_fetch_geocoding(weather_location, geo_url, 320, json, 2048, &geo);
    if (!geo_ok && province_vn[0] != '\0') {
        geo_ok = weather_fetch_geocoding(province_vn, geo_url, 320, json, 2048, &geo);
    }
    if (!geo_ok && province_query[0] != '\0') {
        geo_ok = weather_fetch_geocoding(province_query, geo_url, 320, json, 2048, &geo);
    }
    if (!geo_ok) {
        ESP_LOGE(TAG, "Geocoding parse failed for location='%s' province='%s'",
                 weather_location, province_query);
        weather_set_error_state();
        weather_publish_state(WEATHER_STATE_ERROR, ESP_FAIL);
        goto cleanup;
    }
    if (geo.name[0] == '\0' && province_query[0] != '\0') {
        snprintf(geo.name, sizeof(geo.name), "%.47s", province_query);
        snprintf(geo.country, sizeof(geo.country), "Vietnam");
    }
    ESP_LOGI(TAG, "Geocoding matched: name='%s' country='%s' lat=%.4f lon=%.4f",
             geo.name, geo.country, geo.latitude, geo.longitude);

    snprintf(forecast_url, 512,
             "http://api.open-meteo.com/v1/forecast?latitude=%.4f&longitude=%.4f&current=temperature_2m,weather_code,is_day&timezone=auto",
             geo.latitude, geo.longitude);

    if (!weather_http_get(forecast_url, json, 2048)) {
        ESP_LOGE(TAG, "Forecast request failed");
        weather_set_error_state();
        weather_publish_state(WEATHER_STATE_ERROR, ESP_FAIL);
        goto cleanup;
    }

    float temperature_c = 0.0f;
    int weather_code = -1;
    bool is_day = true;
    if (!weather_parse_current(json, &temperature_c, &weather_code, &is_day)) {
        ESP_LOGE(TAG, "Forecast parse failed");
        weather_set_error_state();
        weather_publish_state(WEATHER_STATE_ERROR, ESP_FAIL);
        goto cleanup;
    }

    weather_snapshot.temperature_c = temperature_c;
    weather_snapshot.weather_code = weather_code;
    weather_snapshot.is_day = is_day;
    snprintf(weather_snapshot.condition, sizeof(weather_snapshot.condition), "%s",
             weather_code_to_condition(weather_code, is_day));
    snprintf(weather_snapshot.location, sizeof(weather_snapshot.location), "%s", weather_location);
    if (geo.name[0] != '\0' && geo.country[0] != '\0') {
        snprintf(weather_snapshot.display_name, sizeof(weather_snapshot.display_name), "%.47s, %.46s",
                 geo.name, geo.country);
    } else if (geo.name[0] != '\0') {
        snprintf(weather_snapshot.display_name, sizeof(weather_snapshot.display_name), "%s", geo.name);
    } else {
        snprintf(weather_snapshot.display_name, sizeof(weather_snapshot.display_name), "%s", weather_location);
    }

    weather_publish_state(WEATHER_STATE_READY, ESP_OK);
    weather_last_ready_ms = (uint32_t)(xTaskGetTickCount() * portTICK_PERIOD_MS);
    ESP_LOGI(TAG, "Refresh ready: %.1fC code=%d condition='%s'",
             weather_snapshot.temperature_c, weather_snapshot.weather_code,
             weather_snapshot.condition);
cleanup:
    if (geo_url != NULL) heap_caps_free(geo_url);
    if (forecast_url != NULL) heap_caps_free(forecast_url);
    if (json != NULL) heap_caps_free(json);
    return weather_snapshot.state == WEATHER_STATE_READY;
}

static void weather_refresh_task(void *arg)
{
    (void)arg;
    ESP_LOGI(TAG, "Refresh task started");
    (void)weather_refresh_from_location();
    weather_refresh_in_progress = false;
    weather_task_handle = NULL;
    ESP_LOGI(TAG, "Refresh task finished state=%d err=%s", weather_snapshot.state,
             esp_err_to_name(weather_snapshot.last_error));
    vTaskDelete(NULL);
}

static void weather_schedule_refresh(void)
{
    if (!weather_enabled_cached) {
        ESP_LOGI(TAG, "Schedule skipped: disabled");
        return;
    }
    if (!weather_active) {
        ESP_LOGI(TAG, "Schedule skipped: inactive screen");
        return;
    }
    if (weather_refresh_in_progress) {
        ESP_LOGI(TAG, "Schedule skipped: refresh already running");
        return;
    }
    if (weather_location[0] == '\0') {
        ESP_LOGI(TAG, "Schedule skipped: location empty");
        return;
    }
    const uint32_t now_ms = (uint32_t)(xTaskGetTickCount() * portTICK_PERIOD_MS);
    if (weather_snapshot.state == WEATHER_STATE_READY &&
        weather_last_ready_ms != 0 &&
        (now_ms - weather_last_ready_ms) < WEATHER_REFRESH_MIN_MS) {
        ESP_LOGI(TAG, "Schedule skipped: cached age=%ums",
                 (unsigned)(now_ms - weather_last_ready_ms));
        weather_publish_state(WEATHER_STATE_READY, ESP_OK);
        return;
    }
    weather_refresh_in_progress = true;
    weather_publish_state(WEATHER_STATE_LOADING, ESP_OK);
    ESP_LOGI(TAG, "Scheduling refresh: location='%s' wifi_enabled=%d wifi_connected=%d",
             weather_location, wifi_service_is_enabled(), wifi_service_is_connected());
    if (xTaskCreatePinnedToCore(weather_refresh_task, "weather_refresh",
                                WEATHER_TASK_STACK, NULL, 4,
                                &weather_task_handle, 0) != pdPASS) {
        weather_refresh_in_progress = false;
        weather_task_handle = NULL;
        ESP_LOGE(TAG, "Failed to create refresh task: free_internal=%u largest_internal=%u free_psram=%u",
                 (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
                 (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
                 (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
        weather_publish_state(WEATHER_STATE_ERROR, ESP_ERR_NO_MEM);
    }
}

static void weather_wifi_event_handler(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    (void)arg;
    (void)base;
    const event_wifi_t *event = (const event_wifi_t *)data;
    if (event == NULL) {
        return;
    }
    ESP_LOGI(TAG, "Wi-Fi event: state=%u enabled=%d weather_enabled=%d active=%d",
             event->state, wifi_service_is_enabled(), weather_enabled_cached, weather_active);
    if (event->state == WIFI_STATE_CONNECTED && weather_enabled_cached && weather_active) {
        weather_schedule_refresh();
    }
}

esp_err_t weather_service_set_location(const char *location)
{
    if (location == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    while (*location == ' ') {
        location++;
    }

    size_t len = strnlen(location, WEATHER_LOCATION_MAX_LEN);
    if (len == 0) {
        weather_location[0] = '\0';
        weather_snapshot.state = WEATHER_STATE_IDLE;
        snprintf(weather_snapshot.condition, sizeof(weather_snapshot.condition), "%s", "Set location");
        snprintf(weather_snapshot.display_name, sizeof(weather_snapshot.display_name), "%s", "");
        esp_err_t err = storage_manager_set_str(WEATHER_PREF_LOCATION_KEY, "");
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "Clear location save failed: %s", esp_err_to_name(err));
        }
        weather_publish_state(WEATHER_STATE_IDLE, ESP_OK);
        return ESP_OK;
    }

    memcpy(weather_location, location, len);
    weather_location[len] = '\0';
    esp_err_t err = storage_manager_set_str(WEATHER_PREF_LOCATION_KEY, weather_location);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "Location save failed: %s", esp_err_to_name(err));
    }
    ESP_LOGI(TAG, "Location set: '%s' enabled=%d initialized=%d",
             weather_location, weather_enabled_cached, weather_initialized);

    snprintf(weather_snapshot.location, sizeof(weather_snapshot.location), "%s", weather_location);
    snprintf(weather_snapshot.display_name, sizeof(weather_snapshot.display_name), "%s", weather_location);
    weather_schedule_refresh();
    return ESP_OK;
}

const char *weather_service_get_location(void)
{
    return weather_location;
}

esp_err_t weather_service_set_enabled(bool enabled)
{
    if (enabled && !wifi_service_is_enabled()) {
        ESP_LOGW(TAG, "Enable rejected: Wi-Fi disabled");
        return ESP_ERR_INVALID_STATE;
    }

    esp_err_t err = storage_manager_set_u32(WEATHER_PREF_ENABLED_KEY, enabled ? 1U : 0U);
    if (err != ESP_OK) {
        return err;
    }
    weather_enabled_cached = enabled;

    if (!enabled) {
        ESP_LOGI(TAG, "Disabled");
        weather_refresh_in_progress = false;
        weather_set_disabled_state();
        return ESP_OK;
    }

    ESP_LOGI(TAG, "Enabled initialized=%d location='%s' wifi_connected=%d",
             weather_initialized, weather_location, wifi_service_is_connected());
    if (!weather_initialized) {
        return ESP_OK;
    }

    weather_set_enabled_idle_state();
    weather_schedule_refresh();
    return ESP_OK;
}

bool weather_service_is_enabled(void)
{
    return weather_enabled_cached;
}

esp_err_t weather_service_set_active(bool active)
{
    weather_active = active;
    ESP_LOGI(TAG, "Active=%d enabled=%d initialized=%d location='%s'",
             weather_active, weather_enabled_cached, weather_initialized, weather_location);
    if (weather_active && weather_initialized && weather_enabled_cached) {
        weather_set_enabled_idle_state();
        weather_schedule_refresh();
    }
    return ESP_OK;
}

bool weather_service_is_active(void)
{
    return weather_active;
}

esp_err_t weather_service_refresh_async(void)
{
    if (!weather_initialized) {
        return ESP_ERR_INVALID_STATE;
    }
    if (!weather_enabled_cached) {
        weather_set_disabled_state();
        return ESP_OK;
    }
    weather_schedule_refresh();
    return ESP_OK;
}

esp_err_t weather_service_get_snapshot(weather_snapshot_t *snapshot)
{
    if (snapshot == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    *snapshot = weather_snapshot;
    return ESP_OK;
}

static esp_err_t weather_init(void)
{
    if (weather_initialized) {
        return ESP_OK;
    }

    weather_enabled_cached = weather_get_pref_u32(WEATHER_PREF_ENABLED_KEY,
                                                  WEATHER_DEFAULT_ENABLED) != 0U;
    if (storage_manager_get_str(WEATHER_PREF_LOCATION_KEY, weather_location,
                                sizeof(weather_location)) != ESP_OK) {
        weather_location[0] = '\0';
    }
    if (weather_location[0] == '\0') {
        weather_restore_location_from_saved_parts();
    }

    ESP_LOGI(TAG, "Init: enabled=%d location='%s'", weather_enabled_cached,
             weather_location);

    if (weather_location[0] != '\0') {
        snprintf(weather_snapshot.location, sizeof(weather_snapshot.location), "%s", weather_location);
        snprintf(weather_snapshot.display_name, sizeof(weather_snapshot.display_name), "%s", weather_location);
    }
    if (!weather_enabled_cached) {
        weather_set_disabled_state();
    }

    esp_err_t err = event_bus_subscribe(EVENT_WIFI, weather_wifi_event_handler, NULL);
    if (err != ESP_OK) {
        return err;
    }
    weather_initialized = true;
    return ESP_OK;
}

static esp_err_t weather_start(void)
{
    ESP_LOGI(TAG, "Start: enabled=%d location='%s' wifi_connected=%d",
             weather_enabled_cached, weather_location, wifi_service_is_connected());
    if (weather_active && weather_enabled_cached && weather_location[0] != '\0') {
        weather_schedule_refresh();
    }
    return ESP_OK;
}

static esp_err_t weather_stop(void)
{
    weather_refresh_in_progress = false;
    return ESP_OK;
}

static esp_err_t weather_health_check(void)
{
    return ESP_OK;
}

const service_t *weather_service_descriptor(void)
{
    static const service_t service = {
        .name = "weather",
        .init = weather_init,
        .start = weather_start,
        .stop = weather_stop,
        .health_check = weather_health_check,
        .critical = false,
        .auto_recover = false,
    };
    return &service;
}
