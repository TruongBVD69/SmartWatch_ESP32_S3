#include "app_manager.h"

#include <stddef.h>

#include "event_bus.h"

static const app_t *registry[APP_ID_MAX];
static bool initialized[APP_ID_MAX];
static const app_t *current;

static void publish_app_event(const app_t *app, event_app_state_kind_t state)
{
    if (app == NULL) return;
    const event_app_t event = {
        .app_id = app->id,
        .state = state,
    };
    event_bus_publish(EVENT_APP_STATE, &event, sizeof(event), 0);
}

static esp_err_t app_ensure_initialized(const app_t *app)
{
    if (app == NULL) return ESP_ERR_INVALID_ARG;
    if (initialized[app->id]) return ESP_OK;

    if (app->init != NULL) {
        esp_err_t err = app->init();
        if (err != ESP_OK) return err;
    }
    initialized[app->id] = true;
    return ESP_OK;
}

static esp_err_t app_enter(const app_t *app, void *param)
{
    if (app == NULL) return ESP_ERR_INVALID_ARG;
    esp_err_t err = app->enter(param);
    if (err == ESP_OK) {
        publish_app_event(app, EVENT_APP_STATE_ENTERED);
    }
    return err;
}

static esp_err_t app_leave(const app_t *app)
{
    if (app == NULL) return ESP_OK;
    esp_err_t err = app->exit != NULL ? app->exit() : ESP_OK;
    if (err == ESP_OK) {
        publish_app_event(app, EVENT_APP_STATE_EXITED);
    }
    return err;
}

esp_err_t app_manager_init(void)
{
    current = NULL;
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
        err = app_leave(previous);
        if (err != ESP_OK) return err;
    }
    current = NULL;

    err = app_enter(next, param);
    if (err != ESP_OK) {
        /* Best-effort rollback keeps the device usable without retaining any
         * navigation history. */
        if (previous != NULL && app_enter(previous, NULL) == ESP_OK) {
            current = previous;
        }
        return err;
    }

    current = next;
    return ESP_OK;
}

esp_err_t app_manager_start(app_id_t id)
{
    return app_manager_open(id, NULL);
}

esp_err_t app_manager_open_root(app_id_t id, void *param)
{
    return app_manager_open(id, param);
}

esp_err_t app_manager_back(void)
{
    if (current == NULL || current->id == APP_ID_WATCHFACE) {
        return ESP_ERR_NOT_FOUND;
    }
    return app_manager_open(current->id == APP_ID_LAUNCHER
                                ? APP_ID_WATCHFACE
                                : APP_ID_LAUNCHER,
                            NULL);
}

const app_t *app_manager_current(void)
{
    return current;
}
