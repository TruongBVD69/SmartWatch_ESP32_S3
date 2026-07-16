#include "ble_service.h"

#include <string.h>
#include "esp_log.h"
#include "esp_check.h"
#include "event_bus.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "nvs_flash.h"
#include "time_service.h"

#include "nimble/nimble_port.h"
#include "nimble/nimble_port_freertos.h"
#include "host/ble_hs.h"
#include "host/util/util.h"
#include "services/gap/ble_svc_gap.h"
#include "services/gatt/ble_svc_gatt.h"

static const char *TAG = "ble_service";

#define GATT_WATCH_SVC_UUID      0xFFF0
#define GATT_TIME_CHR_UUID       0xFFF1
#define GATT_MUSIC_CHR_UUID      0xFFF2

static uint16_t time_chr_val_handle;
static uint16_t music_chr_val_handle;
static uint16_t ble_conn_handle = BLE_HS_CONN_HANDLE_NONE;
static TaskHandle_t ble_host_task_handle = NULL;
static bool ble_started = false;
static ble_track_metadata_t current_track = {
    .title = "No Track Playing",
    .artist = "Unknown Artist"
};

static int gatt_svr_chr_access(uint16_t conn_handle, uint16_t attr_handle,
                               struct ble_gatt_access_ctxt *ctxt, void *arg);

static const struct ble_gatt_svc_def gatt_svr_svcs[] = {
    {
        .type = BLE_GATT_SVC_TYPE_PRIMARY,
        .uuid = BLE_UUID16_DECLARE(GATT_WATCH_SVC_UUID),
        .characteristics = (struct ble_gatt_chr_def[]) {
            {
                .uuid = BLE_UUID16_DECLARE(GATT_TIME_CHR_UUID),
                .access_cb = gatt_svr_chr_access,
                .flags = BLE_GATT_CHR_F_READ | BLE_GATT_CHR_F_WRITE,
                .val_handle = &time_chr_val_handle,
            },
            {
                .uuid = BLE_UUID16_DECLARE(GATT_MUSIC_CHR_UUID),
                .access_cb = gatt_svr_chr_access,
                .flags = BLE_GATT_CHR_F_READ | BLE_GATT_CHR_F_WRITE | BLE_GATT_CHR_F_NOTIFY,
                .val_handle = &music_chr_val_handle,
            },
            {
                0, /* No more characteristics in this service */
            }
        },
    },
    {
        0, /* No more services */
    }
};

static int gatt_svr_chr_access(uint16_t conn_handle, uint16_t attr_handle,
                               struct ble_gatt_access_ctxt *ctxt, void *arg)
{
    uint16_t uuid16 = ble_uuid_u16(ctxt->chr->uuid);

    if (uuid16 == GATT_TIME_CHR_UUID) {
        if (ctxt->op == BLE_GATT_ACCESS_OP_WRITE_CHR) {
            uint16_t len = OS_MBUF_PKTLEN(ctxt->om);
            if (len >= 7) {
                uint8_t data[7];
                int rc = ble_hs_mbuf_to_flat(ctxt->om, data, 7, NULL);
                if (rc == 0) {
                    platform_datetime_t dt = {
                        .year = (data[0] << 8) | data[1],
                        .month = data[2],
                        .day = data[3],
                        .hour = data[4],
                        .minute = data[5],
                        .second = data[6],
                        .weekday = 0
                    };
                    esp_err_t err = time_service_set(&dt);
                    if (err == ESP_OK) {
                        ESP_LOGI(TAG, "Time synced via BLE: %04d-%02d-%02d %02d:%02d:%02d",
                                 dt.year, dt.month, dt.day, dt.hour, dt.minute, dt.second);
                        // Publish event
                        event_ble_t ev = { .type = BLE_EVENT_TIME_SYNCED };
                        event_bus_publish(EVENT_BLE, &ev, sizeof(ev), 0);
                    } else {
                        ESP_LOGE(TAG, "Failed to set RTC time");
                    }
                }
                return 0;
            }
            return BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN;
        } else if (ctxt->op == BLE_GATT_ACCESS_OP_READ_CHR) {
            platform_datetime_t dt = {0};
            if (time_service_get(&dt) == ESP_OK) {
                uint8_t data[7] = {
                    (uint8_t)(dt.year >> 8), (uint8_t)(dt.year & 0xFF),
                    (uint8_t)dt.month, (uint8_t)dt.day,
                    (uint8_t)dt.hour, (uint8_t)dt.minute, (uint8_t)dt.second
                };
                int rc = os_mbuf_append(ctxt->om, data, 7);
                return rc == 0 ? 0 : BLE_ATT_ERR_INSUFFICIENT_RES;
            }
            return BLE_ATT_ERR_UNLIKELY;
        }
    }

    if (uuid16 == GATT_MUSIC_CHR_UUID) {
        if (ctxt->op == BLE_GATT_ACCESS_OP_WRITE_CHR) {
            uint16_t len = OS_MBUF_PKTLEN(ctxt->om);
            char buf[128];
            if (len >= sizeof(buf)) {
                len = sizeof(buf) - 1;
            }
            int rc = ble_hs_mbuf_to_flat(ctxt->om, buf, len, NULL);
            if (rc == 0) {
                buf[len] = '\0';
                char *sep = strchr(buf, ';');
                if (sep) {
                    *sep = '\0';
                    strncpy(current_track.title, buf, sizeof(current_track.title) - 1);
                    current_track.title[sizeof(current_track.title) - 1] = '\0';
                    strncpy(current_track.artist, sep + 1, sizeof(current_track.artist) - 1);
                    current_track.artist[sizeof(current_track.artist) - 1] = '\0';
                } else {
                    strncpy(current_track.title, buf, sizeof(current_track.title) - 1);
                    current_track.title[sizeof(current_track.title) - 1] = '\0';
                    strcpy(current_track.artist, "Unknown");
                }
                ESP_LOGI(TAG, "Music track updated: %s - %s", current_track.title, current_track.artist);
                
                // Publish event
                event_ble_t ev = {
                    .type = BLE_EVENT_TRACK_CHANGED,
                    .data.track = current_track
                };
                event_bus_publish(EVENT_BLE, &ev, sizeof(ev), 0);
            }
            return 0;
        } else if (ctxt->op == BLE_GATT_ACCESS_OP_READ_CHR) {
            char buf[130];
            int len = snprintf(buf, sizeof(buf), "%s;%s", current_track.title, current_track.artist);
            int rc = os_mbuf_append(ctxt->om, buf, len);
            return rc == 0 ? 0 : BLE_ATT_ERR_INSUFFICIENT_RES;
        }
    }

    return BLE_ATT_ERR_UNLIKELY;
}

static void ble_advertise(void)
{
    struct ble_gap_adv_params adv_params;
    struct ble_hs_adv_fields fields;
    int rc;

    memset(&fields, 0, sizeof(fields));
    fields.flags = BLE_HS_ADV_F_DISC_GEN | BLE_HS_ADV_F_BREDR_UNSUP;

    const char *name = "SmartWatch S3";
    fields.name = (uint8_t *)name;
    fields.name_len = strlen(name);
    fields.name_is_complete = 1;

    fields.uuids16 = (ble_uuid16_t[]){ BLE_UUID16_INIT(GATT_WATCH_SVC_UUID) };
    fields.num_uuids16 = 1;
    fields.uuids16_is_complete = 1;

    rc = ble_gap_adv_set_fields(&fields);
    if (rc != 0) {
        ESP_LOGE(TAG, "error setting advertisement fields; rc=%d", rc);
        return;
    }

    memset(&adv_params, 0, sizeof(adv_params));
    adv_params.conn_mode = BLE_GAP_CONN_MODE_UND;
    adv_params.disc_mode = BLE_GAP_DISC_MODE_GEN;

    rc = ble_gap_adv_start(BLE_OWN_ADDR_PUBLIC, NULL, BLE_HS_FOREVER,
                           &adv_params, NULL, NULL);
    if (rc != 0) {
        ESP_LOGE(TAG, "error enabling advertisement; rc=%d", rc);
        return;
    }
    ESP_LOGI(TAG, "BLE advertising started...");
}

static int ble_gap_event(struct ble_gap_event *event, void *arg)
{
    switch (event->type) {
    case BLE_GAP_EVENT_CONNECT:
        if (event->connect.status == 0) {
            ESP_LOGI(TAG, "BLE Connected!");
            ble_conn_handle = event->connect.conn_handle;
            event_ble_t ev = { .type = BLE_EVENT_CONNECTED };
            event_bus_publish(EVENT_BLE, &ev, sizeof(ev), 0);
        } else {
            ble_advertise();
        }
        break;
    case BLE_GAP_EVENT_DISCONNECT:
        ESP_LOGI(TAG, "BLE Disconnected!");
        ble_conn_handle = BLE_HS_CONN_HANDLE_NONE;
        event_ble_t ev = { .type = BLE_EVENT_DISCONNECTED };
        event_bus_publish(EVENT_BLE, &ev, sizeof(ev), 0);
        ble_advertise();
        break;
    case BLE_GAP_EVENT_ADV_COMPLETE:
        ble_advertise();
        break;
    default:
        break;
    }
    return 0;
}

static void ble_on_sync(void)
{
    int rc = ble_hs_util_ensure_addr(0);
    assert(rc == 0);
    ble_advertise();
}

static void ble_host_task(void *param)
{
    ESP_LOGI(TAG, "BLE Host Task Started");
    nimble_port_run();
    nimble_port_freertos_deinit();
}

esp_err_t ble_service_send_media_command(uint8_t command)
{
    if (ble_conn_handle == BLE_HS_CONN_HANDLE_NONE) {
        return ESP_ERR_INVALID_STATE;
    }
    
    struct os_mbuf *om = ble_hs_mbuf_from_flat(&command, 1);
    if (!om) {
        return ESP_ERR_NO_MEM;
    }

    int rc = ble_gattc_notify_custom(ble_conn_handle, music_chr_val_handle, om);
    if (rc != 0) {
        ESP_LOGE(TAG, "Failed to send BLE media command %u: rc=%d", command, rc);
        return ESP_FAIL;
    }
    ESP_LOGI(TAG, "Sent BLE media command %u", command);
    return ESP_OK;
}

static esp_err_t ble_init(void)
{
    static struct ble_gap_event_listener gap_listener;

    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        err = nvs_flash_init();
    }
    ESP_RETURN_ON_ERROR(err, TAG, "NVS flash init failed");

    err = nimble_port_init();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Failed to init NimBLE: %s", esp_err_to_name(err));
        return err;
    }

    ble_hs_cfg.sync_cb = ble_on_sync;
    ble_hs_cfg.gatts_register_cb = NULL;

    ble_svc_gap_init();
    ble_svc_gatt_init();

    err = ble_gatts_count_cfg(gatt_svr_svcs);
    if (err != 0) return ESP_FAIL;

    err = ble_gatts_add_svcs(gatt_svr_svcs);
    if (err != 0) return ESP_FAIL;

    err = ble_svc_gap_device_name_set("SmartWatch S3");
    if (err != 0) return ESP_FAIL;

    int rc = ble_gap_event_listener_register(&gap_listener, ble_gap_event, NULL);
    if (rc != 0) return ESP_FAIL;

    return ESP_OK;
}

static esp_err_t ble_start(void)
{
    if (ble_started) return ESP_OK;
    
    if (xTaskCreatePinnedToCore(ble_host_task, "ble_host", 4096, NULL, 5, 
                                &ble_host_task_handle, 0) != pdPASS) {
        return ESP_ERR_NO_MEM;
    }
    
    ble_started = true;
    return ESP_OK;
}

static esp_err_t ble_stop(void)
{
    if (!ble_started) return ESP_OK;

    int rc = nimble_port_stop();
    if (rc == 0) {
        nimble_port_deinit();
        ble_host_task_handle = NULL;
        ble_started = false;
        return ESP_OK;
    }
    return ESP_FAIL;
}

static esp_err_t ble_health_check(void)
{
    return ble_started ? ESP_OK : ESP_ERR_INVALID_STATE;
}

const service_t *ble_service_descriptor(void)
{
    static const service_t service = {
        .name = "ble",
        .init = ble_init,
        .start = ble_start,
        .stop = ble_stop,
        .health_check = ble_health_check,
        .critical = false,
        .auto_recover = true,
    };
    return &service;
}
