#pragma once

#include "esp_err.h"

esp_err_t services_init(void);
esp_err_t services_register_all(void);
esp_err_t services_start_background(void);
