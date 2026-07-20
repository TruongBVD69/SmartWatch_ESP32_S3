#include "app_manager.h"

#include <stdbool.h>
#include <stddef.h>
#include <string.h>

#include "event_bus.h"
#include "logger.h"
#include "service_manager.h"

#define APP_HISTORY_DEPTH 8

static const app_t *registry[APP_ID_MAX];
static bool initialized[APP_ID_MAX];
static const app_t *current;
static app_id_t history[APP_HISTORY_DEPTH];
static size_t history_depth;
static const char *TAG = "app_manager";

static const char *ALL_MANAGED_SERVICES[] = {
    "battery", "time", "sensor", "audio", "storage", "ble", "wifi", "weather",
};

static const char *WATCHFACE_SERVICES[] = {
    "battery", "time", "sensor", "wifi", "weather",
};

static const char *SETTINGS_SERVICES[] = {
    "battery", "time", "storage", "wifi", "ble", "weather",
};

static const char *DIAGNOSTICS_SERVICES[] = {
    "battery", "time", "sensor", "audio", "storage", "ble", "wifi", "weather",
};

static const char *VIDEOPLAYER_SERVICES[] = {
    "storage",
};

static const char *BLE_CONTROL_SERVICES[] = {
    "ble",
};

static const char *OTA_SERVICES[] = {
    "battery", "storage", "wifi",
};

static const char *STEPS_SERVICES[] = {
    "time", "sensor",
};

static void publish_app_event(const app_t *app, event_app_state_kind_t state)
{
    if (app == NULL) return;
    const event_app_t event = {
        .app_id = app->id,
        .state = state,
    };
    event_bus_publish(EVENT_APP_STATE, &event, sizeof(event), 0);
}

static void history_push(app_id_t id)
{
    if (history_depth > 0 && history[history_depth - 1] == id) {
        return;
    }
    if (history_depth < APP_HISTORY_DEPTH) {
        history[history_depth++] = id;
        return;
    }
    for (size_t i = 1; i < APP_HISTORY_DEPTH; ++i) {
        history[i - 1] = history[i];
    }
    history[APP_HISTORY_DEPTH - 1] = id;
}

static void history_remove(app_id_t id)
{
    size_t write = 0;
    for (size_t read = 0; read < history_depth; ++read) {
        if (history[read] != id) {
            history[write++] = history[read];
        }
    }
    history_depth = write;
}

static const app_t *history_pop_valid(void)
{
    while (history_depth > 0) {
        app_id_t id = history[--history_depth];
        if (id >= 0 && id < APP_ID_MAX && registry[id] != NULL) {
            return registry[id];
        }
    }
    return NULL;
}

static esp_err_t app_enter(const app_t *app, void *param, bool resumed)
{
    if (app == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    esp_err_t err = ESP_OK;
    if (resumed && app->resume != NULL) {
        err = app->resume();
    } else {
        err = app->enter(param);
    }
    if (err == ESP_OK) {
        publish_app_event(app, resumed ? EVENT_APP_STATE_RESUMED : EVENT_APP_STATE_ENTERED);
    }
    return err;
}

static bool service_name_in_list(const char *name, const char *const *list, size_t count)
{
    if (name == NULL) {
        return false;
    }
    for (size_t i = 0; i < count; ++i) {
        if (strcmp(name, list[i]) == 0) {
            return true;
        }
    }
    return false;
}

static void app_service_policy(app_id_t id, const char *const **services, size_t *count)
{
    *services = NULL;
    *count = 0;
    switch (id) {
    case APP_ID_WATCHFACE:
        *services = WATCHFACE_SERVICES;
        *count = sizeof(WATCHFACE_SERVICES) / sizeof(WATCHFACE_SERVICES[0]);
        break;
    case APP_ID_SETTINGS:
        *services = SETTINGS_SERVICES;
        *count = sizeof(SETTINGS_SERVICES) / sizeof(SETTINGS_SERVICES[0]);
        break;
    case APP_ID_DIAGNOSTICS:
        *services = DIAGNOSTICS_SERVICES;
        *count = sizeof(DIAGNOSTICS_SERVICES) / sizeof(DIAGNOSTICS_SERVICES[0]);
        break;
    case APP_ID_VIDEOPLAYER:
        *services = VIDEOPLAYER_SERVICES;
        *count = sizeof(VIDEOPLAYER_SERVICES) / sizeof(VIDEOPLAYER_SERVICES[0]);
        break;
    case APP_ID_MUSIC:
    case APP_ID_CAMERA:
        *services = BLE_CONTROL_SERVICES;
        *count = sizeof(BLE_CONTROL_SERVICES) / sizeof(BLE_CONTROL_SERVICES[0]);
        break;
    case APP_ID_OTA:
        *services = OTA_SERVICES;
        *count = sizeof(OTA_SERVICES) / sizeof(OTA_SERVICES[0]);
        break;
    case APP_ID_STEPS:
        *services = STEPS_SERVICES;
        *count = sizeof(STEPS_SERVICES) / sizeof(STEPS_SERVICES[0]);
        break;
    case APP_ID_LAUNCHER:
    case APP_ID_XIAOZHI:
    case APP_ID_MAX:
    default:
        break;
    }
}

static void app_apply_service_policy(const app_t *app)
{
    if (app == NULL) {
        return;
    }

    const char *const *needed = NULL;
    size_t needed_count = 0;
    app_service_policy(app->id, &needed, &needed_count);

    for (size_t i = 0; i < sizeof(ALL_MANAGED_SERVICES) / sizeof(ALL_MANAGED_SERVICES[0]); ++i) {
        const char *name = ALL_MANAGED_SERVICES[i];
        if (service_name_in_list(name, needed, needed_count)) {
            continue;
        }
        esp_err_t err = service_manager_stop(name);
        if (err != ESP_OK && err != ESP_ERR_NOT_FOUND) {
            LOGW(TAG, "Stop service %s for app %s failed: %s",
                 name, app->name, esp_err_to_name(err));
        }
    }

    for (size_t i = 0; i < needed_count; ++i) {
        esp_err_t err = service_manager_start(needed[i]);
        if (err != ESP_OK && err != ESP_ERR_NOT_FOUND) {
            LOGW(TAG, "Start service %s for app %s failed: %s",
                 needed[i], app->name, esp_err_to_name(err));
        }
    }

    LOGI(TAG, "Applied service policy app=%s services=%u",
         app->name, (unsigned)needed_count);
}

static esp_err_t app_ensure_initialized(const app_t *app)
{
    if (app == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    if (initialized[app->id]) {
        return ESP_OK;
    }
    if (app->init != NULL) {
        esp_err_t err = app->init();
        if (err != ESP_OK) {
            return err;
        }
    }
    initialized[app->id] = true;
    return ESP_OK;
}

static esp_err_t app_leave(const app_t *app, bool exiting)
{
    if (app == NULL) {
        return ESP_OK;
    }

    esp_err_t err = ESP_OK;
    if (exiting) {
        if (app->exit != NULL) {
            err = app->exit();
        }
        if (err == ESP_OK) {
            publish_app_event(app, EVENT_APP_STATE_EXITED);
        }
        return err;
    }

    if (app->pause != NULL) {
        err = app->pause();
    }
    if (err == ESP_OK) {
        publish_app_event(app, EVENT_APP_STATE_PAUSED);
    }
    return err;
}

esp_err_t app_manager_init(void)
{
    current = NULL;
    history_depth = 0;
    for (size_t i = 0; i < APP_ID_MAX; ++i) {
        registry[i] = NULL;
        initialized[i] = false;
    }
    return ESP_OK;
}

esp_err_t app_manager_register(const app_t *app)
{
    if (app == NULL || app->id < 0 || app->id >= APP_ID_MAX || app->enter == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    if (registry[app->id] != NULL) return ESP_ERR_INVALID_STATE;
    registry[app->id] = app;
    return ESP_OK;
}

esp_err_t app_manager_open(app_id_t id, void *param)
{
    if (id < 0 || id >= APP_ID_MAX || registry[id] == NULL) return ESP_ERR_NOT_FOUND;
    const app_t *next = registry[id];
    if (current == next) return ESP_OK;
    esp_err_t err = app_ensure_initialized(next);
    if (err != ESP_OK) return err;

    const app_t *previous = current;
    if (previous != NULL) {
        err = app_leave(previous, false);
        if (err != ESP_OK) return err;
    }

    history_remove(next->id);
    app_apply_service_policy(next);
    err = app_enter(next, param, false);
    if (err != ESP_OK) {
        if (previous != NULL) {
            app_apply_service_policy(previous);
            app_enter(previous, NULL, previous->resume != NULL);
        }
        return err;
    }

    if (previous != NULL) {
        history_push(previous->id);
    }
    current = next;
    return err;
}

esp_err_t app_manager_start(app_id_t id) { return app_manager_open(id, NULL); }

esp_err_t app_manager_open_root(app_id_t id, void *param)
{
    if (id < 0 || id >= APP_ID_MAX || registry[id] == NULL) {
        return ESP_ERR_NOT_FOUND;
    }

    const app_t *next = registry[id];
    if (current == next && history_depth == 0) {
        return ESP_OK;
    }
    esp_err_t err = app_ensure_initialized(next);
    if (err != ESP_OK) {
        return err;
    }

    if (current != NULL) {
        err = app_leave(current, true);
        if (err != ESP_OK) {
            return err;
        }
    }

    history_depth = 0;
    current = NULL;
    app_apply_service_policy(next);
    err = app_enter(next, param, false);
    if (err != ESP_OK) {
        return err;
    }
    current = next;
    return ESP_OK;
}

esp_err_t app_manager_back(void)
{
    if (history_depth == 0 || current == NULL) return ESP_ERR_NOT_FOUND;

    const app_t *outgoing = current;
    const app_t *previous = history_pop_valid();
    if (previous == NULL) return ESP_ERR_NOT_FOUND;
    esp_err_t err = app_ensure_initialized(previous);
    if (err != ESP_OK) return err;

    err = app_leave(outgoing, true);
    if (err != ESP_OK) return err;

    app_apply_service_policy(previous);
    err = app_enter(previous, NULL, previous->resume != NULL);
    if (err != ESP_OK) return err;

    current = previous;
    return ESP_OK;
}

bool app_manager_can_go_back(void) { return history_depth > 0; }
const app_t *app_manager_current(void) { return current; }
size_t app_manager_history_depth(void) { return history_depth; }

const app_t *app_manager_history_peek(size_t index_from_top)
{
    if (index_from_top >= history_depth) {
        return NULL;
    }
    return registry[history[history_depth - 1 - index_from_top]];
}
