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
#define SENSOR_ACCEL_KALMAN_Q               0.0007f
#define SENSOR_ACCEL_KALMAN_R               0.0180f
#define SENSOR_GYRO_KALMAN_Q                0.0012f
#define SENSOR_GYRO_KALMAN_R                0.0900f
#define SENSOR_FILTER_ALPHA                 0.18f
#define SENSOR_GYRO_DEADBAND_DPS            0.20f
#define SENSOR_STATIONARY_ACCEL_DELTA_G     0.018f
#define SENSOR_STATIONARY_GYRO_DPS          1.8f
#define SENSOR_STATIONARY_BIAS_ALPHA        0.006f
#define SENSOR_CALIBRATION_SAMPLES          40
#define SENSOR_CALIBRATION_STABLE_DELTA_G   0.08f
#define SENSOR_CALIBRATION_STABLE_GYRO_DPS  12.0f
#define STEP_INTERVAL_MIN_MS                300
#define STEP_INTERVAL_MAX_MS                1500
#define STEP_CONFIRM_CANDIDATES             2
#define STEP_INTERVAL_SPREAD_MAX_MS         520
#define STEP_CANDIDATE_TIMEOUT_MS           1800
#define STEP_WALK_HOLD_MS                   3000
#define STEP_ACTIVITY_TIMEOUT_MS            4500
#define STEP_GRAVITY_ALPHA                  0.96f
#define STEP_DYNAMIC_ALPHA                  0.35f
#define STEP_ACTIVITY_ALPHA                 0.08f
#define STEP_NOISE_ALPHA                    0.015f
#define STEP_PEAK_THRESHOLD_MIN             0.035f
#define STEP_PEAK_THRESHOLD_MAX             0.18f
#define STEP_PEAK_REJECT_G                  0.90f
#define STEP_VALLEY_THRESHOLD_MIN           0.015f
#define STEP_GYRO_GATE_DPS                  8.0f
#define STEP_ACTIVITY_GATE                  0.025f
#define STEP_JERK_GATE_G                    0.010f
#define SENSOR_EVENT_PERIOD_MS              500
#define SENSOR_DEBUG_LOG_PERIOD_MS          10000
#define SENSOR_ERROR_LOG_PERIOD_MS          5000
#define STEP_DATE_CHECK_PERIOD_MS           60000
#define STEP_DATE_RETRY_PERIOD_MS           1000
#define STEP_SAVE_PERIOD_MS                 30000
#define STEP_SAVE_DELTA                     20U
#define STEP_STORAGE_KEY_COUNT              "steps_count"
#define STEP_STORAGE_KEY_DATE               "steps_date"
#define IMU_STORAGE_KEY_ENABLED             "imu_enabled"

typedef struct {
    bool initialized;
    float gravity_mag;
    float dynamic_lp;
    float motion_lp;
    float noise_floor;
    float last_dynamic_lp;
    float jerk_lp;
    float peak_value;
    bool armed;
    bool rising;
    uint32_t step_count;
    uint32_t last_candidate_ms;
    uint32_t last_step_ms;
    uint32_t last_motion_ms;
    uint32_t last_walk_ms;
    uint16_t cadence_spm;
    uint8_t confidence;
    bool walking;
    uint8_t candidate_count;
    uint16_t recent_intervals[6];
    uint8_t recent_count;
} pedometer_state_t;

typedef struct {
    bool initialized;
    float estimate;
    float error;
    float q;
    float r;
} kalman_1d_t;

typedef struct {
    kalman_1d_t accel_x;
    kalman_1d_t accel_y;
    kalman_1d_t accel_z;
    kalman_1d_t gyro_x;
    kalman_1d_t gyro_y;
    kalman_1d_t gyro_z;
} imu_filter_state_t;

typedef struct {
    bool calibrated;
    bool filter_ready;
    uint16_t sample_count;
    float accel_x_sum;
    float accel_y_sum;
    float accel_z_sum;
    float gyro_x_sum;
    float gyro_y_sum;
    float gyro_z_sum;
    float accel_mag_min;
    float accel_mag_max;
    float gyro_x_bias;
    float gyro_y_bias;
    float gyro_z_bias;
    float stationary_accel_mag;
    uint32_t stationary_ms;
    platform_imu_sample_t filtered;
} imu_calibration_state_t;

static pedometer_state_t pedometer;
static imu_calibration_state_t imu_calibration;
static imu_filter_state_t imu_filter;
static uint32_t last_debug_log_ms;
static uint32_t last_imu_error_log_ms;
static uint32_t active_step_date;
static uint32_t last_saved_step_count;
static uint32_t last_step_save_ms;
static uint32_t last_step_date_check_ms;
static bool sensor_service_enabled_cached = true;

static float clampf(float value, float min_value, float max_value)
{
    if (value < min_value) return min_value;
    if (value > max_value) return max_value;
    return value;
}

static float deadbandf(float value, float threshold)
{
    return fabsf(value) < threshold ? 0.0f : value;
}

static void kalman_1d_reset(kalman_1d_t *filter, float q, float r)
{
    filter->initialized = false;
    filter->estimate = 0.0f;
    filter->error = 1.0f;
    filter->q = q;
    filter->r = r;
}

static float kalman_1d_update(kalman_1d_t *filter, float measurement)
{
    if (!filter->initialized) {
        filter->estimate = measurement;
        filter->error = 1.0f;
        filter->initialized = true;
        return measurement;
    }

    filter->error += filter->q;
    const float gain = filter->error / (filter->error + filter->r);
    filter->estimate += gain * (measurement - filter->estimate);
    filter->error *= (1.0f - gain);
    return filter->estimate;
}

static void imu_filter_reset(void)
{
    kalman_1d_reset(&imu_filter.accel_x, SENSOR_ACCEL_KALMAN_Q, SENSOR_ACCEL_KALMAN_R);
    kalman_1d_reset(&imu_filter.accel_y, SENSOR_ACCEL_KALMAN_Q, SENSOR_ACCEL_KALMAN_R);
    kalman_1d_reset(&imu_filter.accel_z, SENSOR_ACCEL_KALMAN_Q, SENSOR_ACCEL_KALMAN_R);
    kalman_1d_reset(&imu_filter.gyro_x, SENSOR_GYRO_KALMAN_Q, SENSOR_GYRO_KALMAN_R);
    kalman_1d_reset(&imu_filter.gyro_y, SENSOR_GYRO_KALMAN_Q, SENSOR_GYRO_KALMAN_R);
    kalman_1d_reset(&imu_filter.gyro_z, SENSOR_GYRO_KALMAN_Q, SENSOR_GYRO_KALMAN_R);
}

static void imu_calibration_reset(void)
{
    memset(&imu_calibration, 0, sizeof(imu_calibration));
    imu_calibration.accel_mag_min = 1000.0f;
    imu_filter_reset();
}

static void imu_filter_sample(const platform_imu_sample_t *raw, platform_imu_sample_t *out)
{
    platform_imu_sample_t corrected = *raw;
    corrected.gyro_x = deadbandf(corrected.gyro_x - imu_calibration.gyro_x_bias,
                                 SENSOR_GYRO_DEADBAND_DPS);
    corrected.gyro_y = deadbandf(corrected.gyro_y - imu_calibration.gyro_y_bias,
                                 SENSOR_GYRO_DEADBAND_DPS);
    corrected.gyro_z = deadbandf(corrected.gyro_z - imu_calibration.gyro_z_bias,
                                 SENSOR_GYRO_DEADBAND_DPS);

    if (imu_calibration.calibrated) {
        const float accel_mag = sqrtf(raw->accel_x * raw->accel_x +
                                      raw->accel_y * raw->accel_y +
                                      raw->accel_z * raw->accel_z);
        if (imu_calibration.stationary_accel_mag <= 0.0f) {
            imu_calibration.stationary_accel_mag = accel_mag;
        }
        const float accel_delta = fabsf(accel_mag - imu_calibration.stationary_accel_mag);
        const float gyro_mag = sqrtf(corrected.gyro_x * corrected.gyro_x +
                                     corrected.gyro_y * corrected.gyro_y +
                                     corrected.gyro_z * corrected.gyro_z);
        const bool stationary = accel_delta <= SENSOR_STATIONARY_ACCEL_DELTA_G &&
                                gyro_mag <= SENSOR_STATIONARY_GYRO_DPS;
        if (stationary) {
            imu_calibration.stationary_ms += SENSOR_SAMPLE_PERIOD_MS;
            imu_calibration.gyro_x_bias =
                (1.0f - SENSOR_STATIONARY_BIAS_ALPHA) * imu_calibration.gyro_x_bias +
                SENSOR_STATIONARY_BIAS_ALPHA * raw->gyro_x;
            imu_calibration.gyro_y_bias =
                (1.0f - SENSOR_STATIONARY_BIAS_ALPHA) * imu_calibration.gyro_y_bias +
                SENSOR_STATIONARY_BIAS_ALPHA * raw->gyro_y;
            imu_calibration.gyro_z_bias =
                (1.0f - SENSOR_STATIONARY_BIAS_ALPHA) * imu_calibration.gyro_z_bias +
                SENSOR_STATIONARY_BIAS_ALPHA * raw->gyro_z;
            corrected.gyro_x = 0.0f;
            corrected.gyro_y = 0.0f;
            corrected.gyro_z = 0.0f;
        } else {
            imu_calibration.stationary_ms = 0;
        }
        imu_calibration.stationary_accel_mag =
            0.98f * imu_calibration.stationary_accel_mag + 0.02f * accel_mag;
    }

    corrected.accel_x = kalman_1d_update(&imu_filter.accel_x, corrected.accel_x);
    corrected.accel_y = kalman_1d_update(&imu_filter.accel_y, corrected.accel_y);
    corrected.accel_z = kalman_1d_update(&imu_filter.accel_z, corrected.accel_z);
    corrected.gyro_x = kalman_1d_update(&imu_filter.gyro_x, corrected.gyro_x);
    corrected.gyro_y = kalman_1d_update(&imu_filter.gyro_y, corrected.gyro_y);
    corrected.gyro_z = kalman_1d_update(&imu_filter.gyro_z, corrected.gyro_z);

    if (!imu_calibration.filter_ready) {
        imu_calibration.filtered = corrected;
        imu_calibration.filter_ready = true;
    } else {
        imu_calibration.filtered.accel_x =
            SENSOR_FILTER_ALPHA * corrected.accel_x +
            (1.0f - SENSOR_FILTER_ALPHA) * imu_calibration.filtered.accel_x;
        imu_calibration.filtered.accel_y =
            SENSOR_FILTER_ALPHA * corrected.accel_y +
            (1.0f - SENSOR_FILTER_ALPHA) * imu_calibration.filtered.accel_y;
        imu_calibration.filtered.accel_z =
            SENSOR_FILTER_ALPHA * corrected.accel_z +
            (1.0f - SENSOR_FILTER_ALPHA) * imu_calibration.filtered.accel_z;
        imu_calibration.filtered.gyro_x =
            SENSOR_FILTER_ALPHA * corrected.gyro_x +
            (1.0f - SENSOR_FILTER_ALPHA) * imu_calibration.filtered.gyro_x;
        imu_calibration.filtered.gyro_y =
            SENSOR_FILTER_ALPHA * corrected.gyro_y +
            (1.0f - SENSOR_FILTER_ALPHA) * imu_calibration.filtered.gyro_y;
        imu_calibration.filtered.gyro_z =
            SENSOR_FILTER_ALPHA * corrected.gyro_z +
            (1.0f - SENSOR_FILTER_ALPHA) * imu_calibration.filtered.gyro_z;
        imu_calibration.filtered.temperature_c = corrected.temperature_c;
    }
    *out = imu_calibration.filtered;
}

static bool imu_calibration_update(const platform_imu_sample_t *raw)
{
    const float accel_mag = sqrtf(raw->accel_x * raw->accel_x +
                                  raw->accel_y * raw->accel_y +
                                  raw->accel_z * raw->accel_z);

    if (imu_calibration.sample_count == 0) {
        imu_calibration.accel_mag_min = accel_mag;
        imu_calibration.accel_mag_max = accel_mag;
    } else {
        if (accel_mag < imu_calibration.accel_mag_min) {
            imu_calibration.accel_mag_min = accel_mag;
        }
        if (accel_mag > imu_calibration.accel_mag_max) {
            imu_calibration.accel_mag_max = accel_mag;
        }
    }

    imu_calibration.accel_x_sum += raw->accel_x;
    imu_calibration.accel_y_sum += raw->accel_y;
    imu_calibration.accel_z_sum += raw->accel_z;
    imu_calibration.gyro_x_sum += raw->gyro_x;
    imu_calibration.gyro_y_sum += raw->gyro_y;
    imu_calibration.gyro_z_sum += raw->gyro_z;
    imu_calibration.sample_count++;

    if (imu_calibration.sample_count < SENSOR_CALIBRATION_SAMPLES) {
        return false;
    }

    const float inv_count = 1.0f / (float)imu_calibration.sample_count;
    const float gyro_x_bias = imu_calibration.gyro_x_sum * inv_count;
    const float gyro_y_bias = imu_calibration.gyro_y_sum * inv_count;
    const float gyro_z_bias = imu_calibration.gyro_z_sum * inv_count;
    const float gyro_mag = sqrtf(gyro_x_bias * gyro_x_bias +
                                 gyro_y_bias * gyro_y_bias +
                                 gyro_z_bias * gyro_z_bias);
    const float accel_delta = imu_calibration.accel_mag_max - imu_calibration.accel_mag_min;
    if (accel_delta <= SENSOR_CALIBRATION_STABLE_DELTA_G &&
        gyro_mag <= SENSOR_CALIBRATION_STABLE_GYRO_DPS) {
        imu_calibration.gyro_x_bias = gyro_x_bias;
        imu_calibration.gyro_y_bias = gyro_y_bias;
        imu_calibration.gyro_z_bias = gyro_z_bias;
        imu_calibration.calibrated = true;
        imu_calibration.filter_ready = false;
        LOGI(TAG, "IMU calibrated: gyro_bias=%.2f,%.2f,%.2f accel_delta=%.3fg",
             gyro_x_bias, gyro_y_bias, gyro_z_bias, accel_delta);
        return true;
    }

    LOGW(TAG, "IMU calibration retry: accel_delta=%.3fg gyro=%.2fdps", accel_delta, gyro_mag);
    imu_calibration_reset();
    return false;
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

static bool pedometer_intervals_consistent(const pedometer_state_t *state)
{
    if (state->recent_count < 2) {
        return false;
    }
    uint16_t min_interval = state->recent_intervals[0];
    uint16_t max_interval = state->recent_intervals[0];
    for (uint8_t i = 1; i < state->recent_count; ++i) {
        min_interval = MIN(min_interval, state->recent_intervals[i]);
        max_interval = MAX(max_interval, state->recent_intervals[i]);
    }
    return (max_interval - min_interval) <= STEP_INTERVAL_SPREAD_MAX_MS;
}

static void pedometer_reset_candidates(pedometer_state_t *state, uint32_t now_ms)
{
    if (now_ms == 0) {
        state->last_candidate_ms = 0;
        state->candidate_count = 0;
        state->recent_count = 0;
        return;
    }
    state->last_candidate_ms = now_ms;
    state->candidate_count = 1;
    state->recent_count = 0;
}

static bool pedometer_accept_candidate(pedometer_state_t *state, uint32_t now_ms, float amplitude,
                                       float gyro_mag)
{
    if (amplitude > STEP_PEAK_REJECT_G) {
        pedometer_reset_candidates(state, 0);
        return false;
    }

    if (state->last_candidate_ms == 0) {
        pedometer_reset_candidates(state, now_ms);
        return false;
    }

    const uint32_t interval_ms = now_ms - state->last_candidate_ms;
    if (interval_ms < STEP_INTERVAL_MIN_MS) {
        return false;
    }
    if (interval_ms > STEP_INTERVAL_MAX_MS) {
        pedometer_reset_candidates(state, now_ms);
        return false;
    }

    pedometer_push_interval(state, (uint16_t)interval_ms);
    state->last_candidate_ms = now_ms;
    if (state->candidate_count < 10) {
        state->candidate_count++;
    }
    state->cadence_spm = pedometer_compute_cadence(state);
    state->confidence = pedometer_compute_confidence(state, amplitude, gyro_mag,
                                                     (uint16_t)interval_ms);

    if (state->candidate_count < STEP_CONFIRM_CANDIDATES ||
        !pedometer_intervals_consistent(state)) {
        return false;
    }

    const uint32_t steps_to_add = state->last_step_ms == 0 ? state->candidate_count : 1U;
    state->step_count += steps_to_add;
    state->last_step_ms = now_ms;
    state->last_walk_ms = now_ms;
    state->walking = true;
    if (state->confidence < 65) {
        state->confidence = 65;
    }
    return true;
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
    const float jerk = fabsf(state->dynamic_lp - state->last_dynamic_lp);
    state->last_dynamic_lp = state->dynamic_lp;
    state->jerk_lp = 0.35f * jerk + 0.65f * state->jerk_lp;
    state->motion_lp = STEP_ACTIVITY_ALPHA * fabsf(state->dynamic_lp) +
                       (1.0f - STEP_ACTIVITY_ALPHA) * state->motion_lp;
    state->noise_floor = STEP_NOISE_ALPHA * fabsf(hp) +
                         (1.0f - STEP_NOISE_ALPHA) * state->noise_floor;

    const float peak_threshold = clampf(state->noise_floor * 4.0f + 0.025f,
                                        STEP_PEAK_THRESHOLD_MIN, STEP_PEAK_THRESHOLD_MAX);
    const float valley_threshold = clampf(state->noise_floor * 2.0f + 0.012f,
                                          STEP_VALLEY_THRESHOLD_MIN, 0.09f);
    const bool motion_gate = (state->motion_lp >= STEP_ACTIVITY_GATE &&
                              state->jerk_lp >= STEP_JERK_GATE_G) ||
                             gyro_mag >= STEP_GYRO_GATE_DPS;
    if (motion_gate) {
        state->last_motion_ms = now_ms;
    } else if (state->last_motion_ms != 0 &&
               (now_ms - state->last_motion_ms) > STEP_ACTIVITY_TIMEOUT_MS) {
        state->walking = false;
        state->candidate_count = 0;
        state->last_candidate_ms = 0;
        state->last_step_ms = 0;
        state->recent_count = 0;
        state->cadence_spm = 0;
        state->confidence = 0;
        state->armed = false;
        state->rising = false;
        state->peak_value = 0.0f;
    }

    if (state->walking && state->last_walk_ms != 0 &&
        (now_ms - state->last_walk_ms) > STEP_WALK_HOLD_MS) {
        state->walking = false;
        state->confidence = 0;
        state->cadence_spm = 0;
    }

    if (state->last_candidate_ms != 0 &&
        (now_ms - state->last_candidate_ms) > STEP_CANDIDATE_TIMEOUT_MS) {
        pedometer_reset_candidates(state, 0);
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
        const bool strong_motion = state->motion_lp >= (STEP_ACTIVITY_GATE * 1.5f) ||
                                   gyro_mag >= (STEP_GYRO_GATE_DPS * 1.5f);
        if ((state->armed || strong_motion) && motion_gate && state->peak_value <= STEP_PEAK_REJECT_G) {
            counted = pedometer_accept_candidate(state, now_ms, state->peak_value, gyro_mag);
        }
        state->rising = false;
        state->peak_value = 0.0f;
        state->armed = false;
    }

    (void)sample;
    return counted;
}

static uint8_t imu_calibration_percent(void)
{
    if (imu_calibration.calibrated) {
        return 100;
    }
    uint32_t percent = ((uint32_t)imu_calibration.sample_count * 100U) /
                       SENSOR_CALIBRATION_SAMPLES;
    return (uint8_t)MIN(percent, 99U);
}

esp_err_t sensor_service_read(platform_imu_sample_t *sample)
{
    if (sample == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!sensor_service_enabled_cached) {
        return ESP_ERR_INVALID_STATE;
    }
    if (!ready) {
        platform_imu_sample_t raw = {0};
        esp_err_t err = platform_imu_read(&raw);
        if (err == ESP_OK) {
            if (!imu_calibration.calibrated) {
                (void)imu_calibration_update(&raw);
            }
            imu_filter_sample(&raw, sample);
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
        .enabled = sensor_service_enabled_cached,
        .calibrated = imu_calibration.calibrated,
        .calibrating = sensor_service_enabled_cached && !imu_calibration.calibrated,
        .calibration_percent = imu_calibration_percent(),
    };
    taskEXIT_CRITICAL(&sensor_lock);
    return ESP_OK;
}

bool sensor_service_is_step_enabled(void)
{
    return sensor_service_is_enabled();
}

esp_err_t sensor_service_set_enabled(bool enabled)
{
    esp_err_t err = storage_manager_set_u32(IMU_STORAGE_KEY_ENABLED, enabled ? 1U : 0U);
    if (err != ESP_OK) {
        return err;
    }

    sensor_service_enabled_cached = enabled;
    if (!enabled) {
        (void)service_manager_stop("sensor");
        (void)platform_imu_set_enabled(false);
    } else {
        (void)platform_imu_set_enabled(true);
        imu_calibration_reset();
        (void)service_manager_restart("sensor");
    }
    LOGI(TAG, "IMU service %s", enabled ? "enabled" : "disabled");
    return ESP_OK;
}

bool sensor_service_is_enabled(void)
{
    return sensor_service_enabled_cached;
}

esp_err_t sensor_service_set_step_enabled(bool enabled)
{
    return sensor_service_set_enabled(enabled);
}

static void sensor_task(void *arg)
{
    (void)arg;
    esp_task_wdt_add(NULL);
    while (true) {
        platform_imu_sample_t raw = {0};
        esp_err_t err = platform_imu_read(&raw);
        if (err == ESP_OK) {
            if (!imu_calibration.calibrated) {
                (void)imu_calibration_update(&raw);
            }
            imu_filter_sample(&raw, &latest);
            ready = true;
            const float accel_mag = sqrtf(latest.accel_x * latest.accel_x +
                                          latest.accel_y * latest.accel_y +
                                          latest.accel_z * latest.accel_z);
            const float gyro_mag = sqrtf(latest.gyro_x * latest.gyro_x +
                                         latest.gyro_y * latest.gyro_y +
                                         latest.gyro_z * latest.gyro_z);
            const uint32_t now_ms = sensor_now_ms();
            taskENTER_CRITICAL(&sensor_lock);
            const bool steps_enabled = sensor_service_enabled_cached;
            const bool calibrated = imu_calibration.calibrated;
            taskEXIT_CRITICAL(&sensor_lock);
            if (steps_enabled && calibrated) {
                step_rollover_if_needed(now_ms);
            }
            taskENTER_CRITICAL(&sensor_lock);
            if (steps_enabled && calibrated) {
                (void)pedometer_process_sample(&pedometer, &latest, accel_mag, gyro_mag, now_ms);
            } else {
                pedometer.cadence_spm = 0;
                pedometer.confidence = 0;
                pedometer.walking = false;
            }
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
            if (steps_enabled && calibrated) {
                step_save_if_needed(step_count, now_ms);
            }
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
                LOGI(TAG, "Motion: cal=%d acc=%.03fg gyro=%.2f dyn=%.03f mot=%.03f jerk=%.03f cand=%u step=%lu cad=%u conf=%u walk=%d temp=%.1fC",
                     calibrated,
                     accel_mag, gyro_mag, pedometer.dynamic_lp, pedometer.motion_lp,
                     pedometer.jerk_lp, pedometer.candidate_count,
                     (unsigned long)step_count, cadence_spm,
                     confidence, walking, latest.temperature_c);
            }
        } else {
            const uint32_t now_ms = sensor_now_ms();
            if (err != ESP_ERR_TIMEOUT ||
                (now_ms - last_imu_error_log_ms) >= SENSOR_ERROR_LOG_PERIOD_MS) {
                last_imu_error_log_ms = now_ms;
                LOGW(TAG, "IMU read failed: %s", esp_err_to_name(err));
            }
            if (err != ESP_ERR_TIMEOUT) {
                ready = false;
                taskENTER_CRITICAL(&sensor_lock);
                pedometer_reset_runtime(&pedometer);
                taskEXIT_CRITICAL(&sensor_lock);
            }
        }
        esp_task_wdt_reset();
        vTaskDelay(pdMS_TO_TICKS(SENSOR_SAMPLE_PERIOD_MS));
    }
}

static esp_err_t sensor_init(void)
{
    uint32_t saved_enabled = 1U;
    if (storage_manager_get_u32(IMU_STORAGE_KEY_ENABLED, &saved_enabled) == ESP_OK) {
        sensor_service_enabled_cached = saved_enabled != 0U;
    } else {
        sensor_service_enabled_cached = true;
        (void)storage_manager_set_u32(IMU_STORAGE_KEY_ENABLED, 1U);
    }
    (void)platform_imu_set_enabled(sensor_service_enabled_cached);
    memset(&pedometer, 0, sizeof(pedometer));
    imu_calibration_reset();
    active_step_date = 0;
    last_saved_step_count = 0;
    last_step_save_ms = 0;
    last_step_date_check_ms = 0;
    step_load_persisted();
    last_event_publish_ms = 0;
    last_published_step_count = 0;
    last_published_confidence = 0;
    last_published_walking = false;
    last_imu_error_log_ms = 0;
    ready = false;
    return ESP_OK;
}

static esp_err_t sensor_start(void)
{
    if (sensor_task_handle != NULL) {
        return ESP_OK;
    }
    if (!sensor_service_enabled_cached) {
        ready = false;
        return ESP_OK;
    }
    imu_calibration_reset();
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
    imu_calibration_reset();
    return ESP_OK;
}

static esp_err_t sensor_health_check(void)
{
    if (!sensor_service_enabled_cached) {
        return ESP_OK;
    }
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
