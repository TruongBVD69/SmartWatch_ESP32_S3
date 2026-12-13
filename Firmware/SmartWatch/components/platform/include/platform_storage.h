#pragma once

#include <stdint.h>
#include "esp_err.h"

esp_err_t platform_storage_sd_mount(void);
esp_err_t platform_storage_sd_unmount(void);
esp_err_t platform_storage_sd_free_bytes(uint64_t *free_bytes);
