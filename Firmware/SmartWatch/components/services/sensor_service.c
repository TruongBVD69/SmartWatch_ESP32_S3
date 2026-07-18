#include "sensor_service.h"

#include <inttypes.h>
#include <math.h>
#include <string.h>
#include <sys/param.h>

#include "esp_task_wdt.h"
#include "event_bus.h"
#include "freertos/FreeRTOS.h"
#include "freertos/portmacro.h"
#include "freertos/task.h"
#include "logger.h"
#include "storage_manager.h"
#include "time_service.h"

static const char *TAG = "sensor_service";
enum {
    SMARTWATCH_CORE_SYSTEM = 0,
};
static platform_imu_sample_t latest;
static bool ready;
static TaskHandle_t sensor_task_handle;
static portMUX_TYPE sensor_lock = portMUX_INITIALIZER_UNLOCKED;
static uint32_t last_event_publish_ms;
static uint32_t last_published_step_count;
static uint8_t last_published_confidence;
static bool last_published_walking;

#define SENSOR_SAMPLE_PERIOD_MS             40
#define STEP_INTERVAL_MIN_MS                220
#define STEP_INTERVAL_MAX_MS                1800
#define STEP_ACTIVITY_TIMEOUT_MS            2000
#define STEP_GRAVITY_ALPHA                  0.96f
#define STEP_DYNAMIC_ALPHA                  0.45f
#define STEP_ACTIVITY_ALPHA                 0.12f
#define STEP_NOISE_ALPHA                    0.02f
#define STEP_PEAK_THRESHOLD_MIN             0.045f
#define STEP_PEAK_THRESHOLD_MAX             0.18f
#define STEP_VALLEY_THRESHOLD_MIN           0.018f
#define STEP_GYRO_GATE_DPS                  7.0f
#define STEP_ACTIVITY_GATE                  0.025f
#define SENSOR_EVENT_PERIOD_MS              500
#define SENSOR_DEBUG_LOG_PERIOD_MS          10000
#define STEP_DATE_CHECK_PERIOD_MS           60000
#define STEP_DATE_RETRY_PERIOD_MS           1000
#define STEP_SAVE_PERIOD_MS                 30000
#define STEP_SAVE_DELTA                     20U
#define STEP_STORAGE_KEY_COUNT              "steps_count"
#define STEP_STORAGE_KEY_DATE               "steps_date"

typedef struct {
    bool initialized;
    float gravity_mag;
    float dynamic_lp;
    float motion_lp;
    float noise_floor;
    float peak_value;
    bool armed;
    bool rising;
    uint32_t step_count;
    uint32_t last_step_ms;
    uint32_t last_motion_ms;
    uint16_t cadence_spm;
    uint8_t confidence;
    bool walking;
    uint16_t recent_intervals[6];
    uint8_t recent_count;
} pedometer_state_t;

static pedometer_state_t pedometer;
static uint32_t last_debug_log_ms;
static uint32_t active_step_date;
static uint32_t last_saved_step_count;
static uint32_t last_step_save_ms;
static uint32_t last_step_date_check_ms;

static float clampf(float value, float min_value, float max_value)
{
    if (value < min_value) return min_value;
    if (value > max_value) return max_value;
    return value;
}

static uint32_t sensor_now_ms(void)
{
    return (uint32_t)(xTaskGetTickCount() * portTICK_PERIOD_MS);
}

static uint32_t step_date_from_datetime(const platform_datetime_t *datetime)
{
    if (datetime == NULL || datetime->year == 0 || datetime->month == 0 ||
        datetime->month > 12 || datetime->day == 0 || datetime->day > 31) {
        return 0;
    }
    return ((uint32_t)datetime->year * 10000U) +
           ((uint32_t)datetime->month * 100U) +
           (uint32_t)datetime->day;
}

static uint32_t step_current_date(void)
{
    platform_datetime_t datetime = {0};
    if (time_service_get(&datetime) != ESP_OK) {
        return 0;
    }
    return step_date_from_datetime(&datetime);
}

static void step_persist_count(uint32_t count, uint32_t date)
{
    if (date == 0) {
        return;
    }
    (void)storage_manager_set_u32(STEP_STORAGE_KEY_DATE, date);
    (void)storage_manager_set_u32(STEP_STORAGE_KEY_COUNT, count);
    last_saved_step_count = count;
    last_step_save_ms = sensor_now_ms();
}

static void step_load_persisted(void)
{
    const uint32_t today = step_current_date();
    uint32_t saved_date = 0;
    uint32_t saved_count = 0;

    active_step_date = today;
    if (today == 0) {
        return;
    }

    if (storage_manager_get_u32(STEP_STORAGE_KEY_DATE, &saved_date) == ESP_OK &&
        storage_manager_get_u32(STEP_STORAGE_KEY_COUNT, &saved_count) == ESP_OK &&
        saved_date == today) {
        pedometer.step_count = saved_count;
        last_saved_step_count = saved_count;
        return;
    }

    pedometer.step_count = 0;
    step_persist_count(0, today);
}

static void step_rollover_if_needed(uint32_t now_ms)
{
    const uint32_t check_period_ms =
        active_step_date == 0 ? STEP_DATE_RETRY_PERIOD_MS : STEP_DATE_CHECK_PERIOD_MS;
    if ((now_ms - last_step_date_check_ms) < check_period_ms) {
        return;
    }
    last_step_date_check_ms = now_ms;

    const uint32_t today = step_current_date();
    if (today == 0) {
        return;
    }
    if (active_step_date == 0) {
        active_step_date = today;
        return;
    }
    if (today == active_step_date) {
        return;
    }

    taskENTER_CRITICAL(&sensor_lock);
    pedometer.step_count = 0;
    pedometer.cadence_spm = 0;
    pedometer.confidence = 0;
    pedometer.walking = false;
    pedometer.recent_count = 0;
    taskEXIT_CRITICAL(&sensor_lock);

    active_step_date = today;
    step_persist_count(0, today);
    last_published_step_count = UINT32_MAX;
    last_event_publish_ms = 0;
    LOGI(TAG, "Step count reset for new day: %" PRIu32, today);
}

static void step_save_if_needed(uint32_t step_count, uint32_t now_ms)
{
    if (active_step_date == 0) {
        return;
    }
    if (step_count == last_saved_step_count) {
        return;
    }
    if ((step_count - last_saved_step_count) >= STEP_SAVE_DELTA ||
        (now_ms - last_step_save_ms) >= STEP_SAVE_PERIOD_MS) {
        step_persist_count(step_count, active_step_date);
    }
}

static void pedometer_reset_runtime(pedometer_state_t *state)
{
    uint32_t preserved_steps = state->step_count;
    memset(state, 0, sizeof(*state));
    state->step_count = preserved_steps;
}

static void pedometer_push_interval(pedometer_state_t *state, uint16_t interval_ms)
{
    if (state->recent_count < sizeof(state->recent_intervals) / sizeof(state->recent_intervals[0])) {
        state->recent_intervals[state->recent_count++] = interval_ms;
        return;
    }
    memmove(&state->recent_intervals[0], &state->recent_intervals[1],
            sizeof(state->recent_intervals) - sizeof(state->recent_intervals[0]));
    state->recent_intervals[state->recent_count - 1] = interval_ms;
}

static uint16_t pedometer_compute_cadence(const pedometer_state_t *state)
{
    if (state->recent_count == 0) {
        return 0;
    }
    uint32_t sum = 0;
    for (uint8_t i = 0; i < state->recent_count; ++i) {
        sum += state->recent_intervals[i];
    }
    const uint32_t avg_ms = sum / state->recent_count;
    if (avg_ms == 0) {
        return 0;
    }
    return (uint16_t)(60000U / avg_ms);
}

static uint8_t pedometer_compute_confidence(const pedometer_state_t *state, float amplitude,
                                            float gyro_mag, uint16_t interval_ms)
{
    int score = 20;
    score += MIN((int)(amplitude * 180.0f), 30);
    score += MIN((int)(gyro_mag * 1.2f), 20);

    if (interval_ms >= STEP_INTERVAL_MIN_MS && interval_ms <= STEP_INTERVAL_MAX_MS) {
        score += 20;
        if (interval_ms >= 260 && interval_ms <= 900) {
            score += 10;
        }
    }

    if (state->recent_count >= 2) {
        uint16_t min_interval = state->recent_intervals[0];
        uint16_t max_interval = state->recent_intervals[0];
        for (uint8_t i = 1; i < state->recent_count; ++i) {
            min_interval = MIN(min_interval, state->recent_intervals[i]);
            max_interval = MAX(max_interval, state->recent_intervals[i]);
        }
        const uint16_t spread = max_interval - min_interval;
        if (spread < 80) score += 20;
        else if (spread < 140) score += 10;
        else if (spread > 260) score -= 10;
    }

    if (state->recent_count >= 4) {
        score += 10;
    }

    return (uint8_t)MIN(MAX(score, 0), 100);
}

static bool pedometer_accept_step(pedometer_state_t *state, uint32_t now_ms, float amplitude,
                                  float gyro_mag)
{
    if (state->last_step_ms != 0) {
        const uint32_t interval_ms = now_ms - state->last_step_ms;
        if (interval_ms < STEP_INTERVAL_MIN_MS) {
            return false;
        }
        if (interval_ms > STEP_INTERVAL_MAX_MS) {
            state->recent_count = 0;
        }
        pedometer_push_interval(state, (uint16_t)interval_ms);
        state->cadence_spm = pedometer_compute_cadence(state);
        state->confidence = pedometer_compute_confidence(state, amplitude, gyro_mag,
                                                         (uint16_t)interval_ms);
    } else {
        state->confidence = 45;
    }

    state->last_step_ms = now_ms;
    state->step_count++;
    state->walking = true;
    if (state->confidence < 35) {
        state->confidence = 35;
    }
    return false;
}

static bool pedometer_process_sample(pedometer_state_t *state, const platform_imu_sample_t *sample,
                                     float accel_mag, float gyro_mag, uint32_t now_ms)
{
    if (!state->initialized) {
        state->gravity_mag = accel_mag;
        state->noise_floor = 0.02f;
        state->initialized = true;
        return false;
    }

    state->gravity_mag = STEP_GRAVITY_ALPHA * state->gravity_mag +
                         (1.0f - STEP_GRAVITY_ALPHA) * accel_mag;
    const float hp = accel_mag - state->gravity_mag;
    state->dynamic_lp = STEP_DYNAMIC_ALPHA * hp + (1.0f - STEP_DYNAMIC_ALPHA) * state->dynamic_lp;
    state->motion_lp = STEP_ACTIVITY_ALPHA * fabsf(state->dynamic_lp) +
                       (1.0f - STEP_ACTIVITY_ALPHA) * state->motion_lp;
    state->noise_floor = STEP_NOISE_ALPHA * fabsf(hp) +
                         (1.0f - STEP_NOISE_ALPHA) * state->noise_floor;

    const float peak_threshold = clampf(state->noise_floor * 4.0f + 0.025f,
                                        STEP_PEAK_THRESHOLD_MIN, STEP_PEAK_THRESHOLD_MAX);
    const float valley_threshold = clampf(state->noise_floor * 2.0f + 0.012f,
                                          STEP_VALLEY_THRESHOLD_MIN, 0.09f);
    const bool motion_gate = state->motion_lp >= STEP_ACTIVITY_GATE || gyro_mag >= STEP_GYRO_GATE_DPS;
    if (motion_gate) {
        state->last_motion_ms = now_ms;
    } else if (state->last_motion_ms != 0 &&
               (now_ms - state->last_motion_ms) > STEP_ACTIVITY_TIMEOUT_MS) {
        state->walking = false;
        state->recent_count = 0;
        state->cadence_spm = 0;
        state->confidence = 0;
        state->armed = false;
        state->rising = false;
        state->peak_value = 0.0f;
    }

    bool counted = false;
    if (state->dynamic_lp < -valley_threshold) {
        state->armed = true;
    }
    if (state->dynamic_lp > state->peak_value) {
        state->peak_value = state->dynamic_lp;
        state->rising = true;
    } else if (state->rising && state->peak_value >= peak_threshold &&
               state->dynamic_lp < (state->peak_value * 0.55f)) {
        if (state->armed && motion_gate) {
            counted = pedometer_accept_step(state, now_ms, state->peak_value, gyro_mag);
        }
        state->rising = false;
        state->peak_value = 0.0f;
        state->armed = false;
    }

    (void)sample;
    return counted;
}

esp_err_t sensor_service_read(platform_imu_sample_t *sample)
{
    if (sample == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!ready) {
        esp_err_t err = platform_imu_read(sample);
        if (err == ESP_OK) {
            latest = *sample;
            ready = true;
        }
        return err;
    }
    *sample = latest;
    return ESP_OK;
}

esp_err_t sensor_service_get_step_state(sensor_service_step_state_t *state)
{
    if (state == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    taskENTER_CRITICAL(&sensor_lock);
    *state = (sensor_service_step_state_t) {
        .step_count = pedometer.step_count,
        .cadence_spm = pedometer.cadence_spm,
        .step_confidence = pedometer.confidence,
        .walking = pedometer.walking,
    };
    taskEXIT_CRITICAL(&sensor_lock);
    return ESP_OK;
}

static void sensor_task(void *arg)
{
    (void)arg;
    esp_task_wdt_add(NULL);
    while (true) {
        esp_err_t err = platform_imu_read(&latest);
        if (err == ESP_OK) {
            ready = true;
            const float accel_mag = sqrtf(latest.accel_x * latest.accel_x +
                                          latest.accel_y * latest.accel_y +
                                          latest.accel_z * latest.accel_z);
            const float gyro_mag = sqrtf(latest.gyro_x * latest.gyro_x +
                                         latest.gyro_y * latest.gyro_y +
                                         latest.gyro_z * latest.gyro_z);
            const uint32_t now_ms = sensor_now_ms();
            step_rollover_if_needed(now_ms);
            taskENTER_CRITICAL(&sensor_lock);
            (void)pedometer_process_sample(&pedometer, &latest, accel_mag, gyro_mag, now_ms);
            const event_sensor_t event = {
                .temperature_c = latest.temperature_c,
                .accel_mag = accel_mag,
                .gyro_mag = gyro_mag,
                .step_count = pedometer.step_count,
                .cadence_spm = pedometer.cadence_spm,
                .step_confidence = pedometer.confidence,
                .walking = pedometer.walking,
            };
            const uint32_t step_count = pedometer.step_count;
            const uint16_t cadence_spm = pedometer.cadence_spm;
            const uint8_t confidence = pedometer.confidence;
            const bool walking = pedometer.walking;
            taskEXIT_CRITICAL(&sensor_lock);
            step_save_if_needed(step_count, now_ms);
            const bool state_changed = step_count != last_published_step_count ||
                                       confidence != last_published_confidence ||
                                       walking != last_published_walking;
            if (state_changed || (now_ms - last_event_publish_ms) >= SENSOR_EVENT_PERIOD_MS) {
                event_bus_publish(EVENT_SENSOR_UPDATED, &event, sizeof(event), 0);
                last_event_publish_ms = now_ms;
                last_published_step_count = step_count;
                last_published_confidence = confidence;
                last_published_walking = walking;
            }
            if ((now_ms - last_debug_log_ms) >= SENSOR_DEBUG_LOG_PERIOD_MS) {
                last_debug_log_ms = now_ms;
                LOGI(TAG, "Motion: acc=%.03fg gyro=%.2f step=%lu cad=%u conf=%u walk=%d temp=%.1fC",
                     accel_mag, gyro_mag, (unsigned long)step_count, cadence_spm,
                     confidence, walking, latest.temperature_c);
            }
        } else {
            LOGW(TAG, "IMU read failed: %s", esp_err_to_name(err));
            ready = false;
            taskENTER_CRITICAL(&sensor_lock);
            pedometer_reset_runtime(&pedometer);
            taskEXIT_CRITICAL(&sensor_lock);
        }
        esp_task_wdt_reset();
        vTaskDelay(pdMS_TO_TICKS(SENSOR_SAMPLE_PERIOD_MS));
    }
}

static esp_err_t sensor_init(void)
{
    memset(&pedometer, 0, sizeof(pedometer));
    active_step_date = 0;
    last_saved_step_count = 0;
    last_step_save_ms = 0;
    last_step_date_check_ms = 0;
    step_load_persisted();
    last_event_publish_ms = 0;
    last_published_step_count = 0;
    last_published_confidence = 0;
    last_published_walking = false;
    ready = platform_imu_read(&latest) == ESP_OK;
    return ESP_OK;
}

static esp_err_t sensor_start(void)
{
    if (sensor_task_handle != NULL) {
        return ESP_OK;
    }
    return xTaskCreatePinnedToCore(sensor_task, "sensor", 3072, NULL, 4, &sensor_task_handle,
                                   SMARTWATCH_CORE_SYSTEM) == pdPASS
               ? ESP_OK : ESP_ERR_NO_MEM;
}

static esp_err_t sensor_stop(void)
{
    if (sensor_task_handle != NULL) {
        esp_task_wdt_delete(sensor_task_handle);
        vTaskDelete(sensor_task_handle);
        sensor_task_handle = NULL;
    }
    ready = false;
    return ESP_OK;
}

static esp_err_t sensor_health_check(void)
{
    platform_imu_sample_t sample = {0};
    return platform_imu_read(&sample);
}

const service_t *sensor_service_descriptor(void)
{
    static const service_t service = {
        .name = "sensor",
        .init = sensor_init,
        .start = sensor_start,
        .stop = sensor_stop,
        .health_check = sensor_health_check,
        .critical = false,
        .auto_recover = true,
    };
    return &service;
}
