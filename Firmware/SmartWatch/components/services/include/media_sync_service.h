#pragma once

#include <stdbool.h>

#include "esp_err.h"
#include "event_bus.h"
#include "service_manager.h"

esp_err_t media_sync_service_request(media_sync_kind_t kind);
bool media_sync_service_is_running(void);
esp_err_t media_sync_service_get_snapshot(event_media_sync_t *snapshot);

const service_t *media_sync_service_descriptor(void);
