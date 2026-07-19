#pragma once

#include "esp_err.h"
#include "platform_imu.h"
#include "service_manager.h"

typedef struct {
    uint32_t step_count;
    uint16_t cadence_spm;
    uint8_t step_confidence;
    bool walking;
    bool enabled;
    bool calibrated;
    bool calibrating;
    uint8_t calibration_percent;
} sensor_service_step_state_t;

esp_err_t sensor_service_read(platform_imu_sample_t *sample);
esp_err_t sensor_service_get_step_state(sensor_service_step_state_t *state);
esp_err_t sensor_service_set_enabled(bool enabled);
bool sensor_service_is_enabled(void);
esp_err_t sensor_service_set_step_enabled(bool enabled);
bool sensor_service_is_step_enabled(void);
const service_t *sensor_service_descriptor(void);
