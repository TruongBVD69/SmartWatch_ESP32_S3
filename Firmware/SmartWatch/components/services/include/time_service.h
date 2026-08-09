#pragma once

#include <stdint.h>

#include "esp_err.h"
#include "platform_rtc.h"
#include "service_manager.h"

esp_err_t time_service_get(platform_datetime_t *datetime);
esp_err_t time_service_set(const platform_datetime_t *datetime);
esp_err_t time_service_sync_network(uint32_t timeout_ms);
const service_t *time_service_descriptor(void);
