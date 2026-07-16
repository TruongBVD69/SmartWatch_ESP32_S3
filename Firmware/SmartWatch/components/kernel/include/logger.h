#pragma once

#include "esp_log.h"
#include "esp_system.h"

#define LOGE(tag, format, ...) ESP_LOGE(tag, format, ##__VA_ARGS__)
#define LOGW(tag, format, ...) ESP_LOGW(tag, format, ##__VA_ARGS__)
#define LOGI(tag, format, ...) ESP_LOGI(tag, format, ##__VA_ARGS__)
#define LOGD(tag, format, ...) ESP_LOGD(tag, format, ##__VA_ARGS__)

void logger_init(void);
bool logger_has_crash_record(void);
esp_reset_reason_t logger_get_last_crash_reason(void);
void logger_clear_crash_record(void);
