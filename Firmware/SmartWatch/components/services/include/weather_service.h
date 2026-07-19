#pragma once

#include <stdbool.h>

#include "esp_err.h"
#include "service_manager.h"
#include "event_bus.h"

typedef struct {
    float temperature_c;
    int weather_code;
    bool is_day;
    char condition[32];
    char location[128];
    char display_name[128];
    weather_state_t state;
    esp_err_t last_error;
} weather_snapshot_t;

esp_err_t weather_service_set_location(const char *location);
const char *weather_service_get_location(void);
esp_err_t weather_service_set_enabled(bool enabled);
bool weather_service_is_enabled(void);
esp_err_t weather_service_set_active(bool active);
bool weather_service_is_active(void);
esp_err_t weather_service_refresh_async(void);
esp_err_t weather_service_get_snapshot(weather_snapshot_t *snapshot);
const service_t *weather_service_descriptor(void);
