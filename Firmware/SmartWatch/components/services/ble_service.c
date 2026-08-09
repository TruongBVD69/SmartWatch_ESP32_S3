#include "ble_service.h"

#include <string.h>
#include "esp_log.h"
#include "esp_check.h"
#include "event_bus.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "nvs_flash.h"
#include "storage_manager.h"
#include "time_service.h"

#include "nimble/nimble_port.h"
#include "nimble/nimble_port_freertos.h"
#include "host/ble_hs.h"
#include "host/util/util.h"
#include "services/gap/ble_svc_gap.h"
#include "services/gatt/ble_svc_gatt.h"

static const char *TAG = "ble_service";

#define BLE_DEFAULT_DEVICE_NAME "SmartWatch S3"
#define BLE_NVS_DEVICE_NAME_KEY "ble_name"
#define BLE_NVS_ENABLED_KEY "ble_enabled"
#define BLE_DEFAULT_ENABLED 1U
#define BLE_DEVICE_NAME_MAX_LEN 31

#define GATT_WATCH_SVC_UUID      0xFFF0
#define GATT_TIME_CHR_UUID       0xFFF1
#define GATT_MUSIC_CHR_UUID      0xFFF2

#define HID_SVC_UUID             0x1812
#define HID_CHR_REPORT_MAP_UUID  0x2A4B
#define HID_CHR_REPORT_UUID      0x2A4D
#define HID_CHR_PROTOCOL_UUID    0x2A4E
#define HID_CHR_INFO_UUID        0x2A4A
#define HID_CHR_CONTROL_UUID     0x2A4C
#define HID_DSC_REPORT_REF_UUID  0x2908

#define HID_REPORT_TYPE_INPUT    0x01
#define HID_PROTOCOL_REPORT      0x01
#define HID_CONSUMER_REPORT_ID   0x03

#define HID_CC_BUTTON_PLAY_PAUSE 0x0D
#define HID_CC_BUTTON_NEXT       0x0A
#define HID_CC_BUTTON_PREV       0x0B
#define HID_CC_VOLUME_UP         0x40
#define HID_CC_VOLUME_DOWN       0x80

static uint16_t time_chr_val_handle;
static uint16_t music_chr_val_handle;
static uint16_t hid_input_report_val_handle;
static uint16_t ble_conn_handle = BLE_HS_CONN_HANDLE_NONE;
static uint8_t ble_own_addr_type;
static uint8_t hid_protocol_mode = HID_PROTOCOL_REPORT;
static uint8_t hid_input_report[2];
static bool hid_notify_enabled;
static TaskHandle_t ble_host_task_handle = NULL;
static bool ble_started = false;
static bool ble_initialized = false;
static char ble_device_name[BLE_DEVICE_NAME_MAX_LEN + 1] = BLE_DEFAULT_DEVICE_NAME;
static ble_track_metadata_t current_track = {
    .title = "No Track Playing",
    .artist = "Unknown Artist"
};

static int gatt_svr_chr_access(uint16_t conn_handle, uint16_t attr_handle,
                               struct ble_gatt_access_ctxt *ctxt, void *arg);
static int hid_chr_access(uint16_t conn_handle, uint16_t attr_handle,
                          struct ble_gatt_access_ctxt *ctxt, void *arg);
static int hid_report_ref_access(uint16_t conn_handle, uint16_t attr_handle,
                                 struct ble_gatt_access_ctxt *ctxt, void *arg);
static esp_err_t hid_send_consumer_report(const uint8_t report[2]);
static void ble_notify_music_command_mirror(uint8_t command);
static esp_err_t ble_start(void);
static esp_err_t ble_stop(void);

static bool ble_pref_enabled(void)
{
    uint32_t enabled = BLE_DEFAULT_ENABLED;
    (void)storage_manager_get_u32(BLE_NVS_ENABLED_KEY, &enabled);
    return enabled != 0U;
}

static const uint8_t hid_report_map[] = {
    0x05, 0x0C,        // Usage Page (Consumer)
    0x09, 0x01,        // Usage (Consumer Control)
    0xA1, 0x01,        // Collection (Application)
    0x85, HID_CONSUMER_REPORT_ID, // Report ID
    0x09, 0x02,        //   Usage (Numeric Key Pad)
    0xA1, 0x02,        //   Collection (Logical)
    0x05, 0x09,        //     Usage Page (Button)
    0x19, 0x01,        //     Usage Minimum (0x01)
    0x29, 0x0A,        //     Usage Maximum (0x0A)
    0x15, 0x01,        //     Logical Minimum (1)
    0x25, 0x0A,        //     Logical Maximum (10)
    0x75, 0x04,        //     Report Size (4)
    0x95, 0x01,        //     Report Count (1)
    0x81, 0x00,        //     Input (Data, Array, Absolute)
    0xC0,              //   End Collection
    0x05, 0x0C,        //   Usage Page (Consumer)
    0x09, 0x86,        //   Usage (Channel)
    0x15, 0xFF,        //   Logical Minimum (-1)
    0x25, 0x01,        //   Logical Maximum (1)
    0x75, 0x02,        //   Report Size (2)
    0x95, 0x01,        //   Report Count (1)
    0x81, 0x46,        //   Input (Data, Variable, Relative, Null State)
    0x09, 0xE9,        //   Usage (Volume Increment)
    0x09, 0xEA,        //   Usage (Volume Decrement)
    0x15, 0x00,        //   Logical Minimum (0)
    0x75, 0x01,        //   Report Size (1)
    0x95, 0x02,        //   Report Count (2)
    0x81, 0x02,        //   Input (Data, Variable, Absolute)
    0x09, 0xE2,        //   Usage (Mute)
    0x09, 0x30,        //   Usage (Power)
    0x09, 0x83,        //   Usage (Recall Last)
    0x09, 0x81,        //   Usage (Assign Selection)
    0x09, 0xB0,        //   Usage (Play)
    0x09, 0xB1,        //   Usage (Pause)
    0x09, 0xB2,        //   Usage (Record)
    0x09, 0xB3,        //   Usage (Fast Forward)
    0x09, 0xB4,        //   Usage (Rewind)
    0x09, 0xB5,        //   Usage (Scan Next Track)
    0x09, 0xB6,        //   Usage (Scan Previous Track)
    0x09, 0xB7,        //   Usage (Stop)
    0x09, 0xCD,        //   Usage (Play/Pause)
    0x15, 0x01,        //   Logical Minimum (1)
    0x25, 0x0D,        //   Logical Maximum (13)
    0x75, 0x04,        //   Report Size (4)
    0x95, 0x01,        //   Report Count (1)
    0x81, 0x00,        //   Input (Data, Array, Absolute)
    0x09, 0x80,        //   Usage (Selection)
    0xA1, 0x02,        //   Collection (Logical)
    0x05, 0x09,        //     Usage Page (Button)
    0x19, 0x01,        //     Usage Minimum (0x01)
    0x29, 0x03,        //     Usage Maximum (0x03)
    0x15, 0x01,        //     Logical Minimum (1)
    0x25, 0x03,        //     Logical Maximum (3)
    0x75, 0x02,        //     Report Size (2)
    0x81, 0x00,        //     Input (Data, Array, Absolute)
    0xC0,              //   End Collection
    0x81, 0x03,        //   Input (Constant, Variable, Absolute)
    0xC0,              // End Collection
};

static const uint8_t hid_information[] = {
    0x11, 0x01,       // bcdHID 1.11
    0x00,             // bCountryCode
    0x02,             // Flags: normally connectable
};

static const uint8_t hid_input_report_ref[] = {
    HID_CONSUMER_REPORT_ID,
    HID_REPORT_TYPE_INPUT,
};

static struct ble_gatt_dsc_def hid_input_report_descriptors[] = {
    {
        .uuid = BLE_UUID16_DECLARE(HID_DSC_REPORT_REF_UUID),
        .att_flags = BLE_ATT_F_READ | BLE_ATT_F_READ_ENC,
        .access_cb = hid_report_ref_access,
    },
    {
        0,
    }
};

static const struct ble_gatt_svc_def gatt_svr_svcs[] = {
    {
        .type = BLE_GATT_SVC_TYPE_PRIMARY,
        .uuid = BLE_UUID16_DECLARE(HID_SVC_UUID),
        .characteristics = (struct ble_gatt_chr_def[]) {
            {
                .uuid = BLE_UUID16_DECLARE(HID_CHR_INFO_UUID),
                .access_cb = hid_chr_access,
                .flags = BLE_GATT_CHR_F_READ | BLE_GATT_CHR_F_READ_ENC,
            },
            {
                .uuid = BLE_UUID16_DECLARE(HID_CHR_REPORT_MAP_UUID),
                .access_cb = hid_chr_access,
                .flags = BLE_GATT_CHR_F_READ | BLE_GATT_CHR_F_READ_ENC,
            },
            {
                .uuid = BLE_UUID16_DECLARE(HID_CHR_PROTOCOL_UUID),
                .access_cb = hid_chr_access,
                .flags = BLE_GATT_CHR_F_READ | BLE_GATT_CHR_F_READ_ENC |
                         BLE_GATT_CHR_F_WRITE_NO_RSP | BLE_GATT_CHR_F_WRITE_ENC,
            },
            {
                .uuid = BLE_UUID16_DECLARE(HID_CHR_CONTROL_UUID),
                .access_cb = hid_chr_access,
                .flags = BLE_GATT_CHR_F_WRITE_NO_RSP | BLE_GATT_CHR_F_WRITE_ENC,
            },
            {
                .uuid = BLE_UUID16_DECLARE(HID_CHR_REPORT_UUID),
                .access_cb = hid_chr_access,
                .descriptors = hid_input_report_descriptors,
                .flags = BLE_GATT_CHR_F_READ | BLE_GATT_CHR_F_READ_ENC |
                         BLE_GATT_CHR_F_NOTIFY | BLE_GATT_CHR_F_NOTIFY_INDICATE_ENC,
                .val_handle = &hid_input_report_val_handle,
            },
            {
                0,
            }
        },
    },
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

static int hid_report_ref_access(uint16_t conn_handle, uint16_t attr_handle,
                                 struct ble_gatt_access_ctxt *ctxt, void *arg)
{
    (void)conn_handle;
    (void)attr_handle;
    (void)arg;

    if (ctxt->op != BLE_GATT_ACCESS_OP_READ_DSC) {
        return BLE_ATT_ERR_UNLIKELY;
    }

    int rc = os_mbuf_append(ctxt->om, hid_input_report_ref, sizeof(hid_input_report_ref));
    return rc == 0 ? 0 : BLE_ATT_ERR_INSUFFICIENT_RES;
}

static int hid_chr_access(uint16_t conn_handle, uint16_t attr_handle,
                          struct ble_gatt_access_ctxt *ctxt, void *arg)
{
    (void)conn_handle;
    (void)attr_handle;
    (void)arg;

    uint16_t uuid16 = ble_uuid_u16(ctxt->chr->uuid);
    int rc;

    switch (uuid16) {
    case HID_CHR_INFO_UUID:
        if (ctxt->op != BLE_GATT_ACCESS_OP_READ_CHR) {
            return BLE_ATT_ERR_UNLIKELY;
        }
        rc = os_mbuf_append(ctxt->om, hid_information, sizeof(hid_information));
        return rc == 0 ? 0 : BLE_ATT_ERR_INSUFFICIENT_RES;

    case HID_CHR_REPORT_MAP_UUID:
        if (ctxt->op != BLE_GATT_ACCESS_OP_READ_CHR) {
            return BLE_ATT_ERR_UNLIKELY;
        }
        rc = os_mbuf_append(ctxt->om, hid_report_map, sizeof(hid_report_map));
        return rc == 0 ? 0 : BLE_ATT_ERR_INSUFFICIENT_RES;

    case HID_CHR_PROTOCOL_UUID:
        if (ctxt->op == BLE_GATT_ACCESS_OP_READ_CHR) {
            rc = os_mbuf_append(ctxt->om, &hid_protocol_mode, sizeof(hid_protocol_mode));
            return rc == 0 ? 0 : BLE_ATT_ERR_INSUFFICIENT_RES;
        }
        if (ctxt->op == BLE_GATT_ACCESS_OP_WRITE_CHR) {
            uint8_t mode = 0;
            rc = ble_hs_mbuf_to_flat(ctxt->om, &mode, sizeof(mode), NULL);
            if (rc != 0) {
                return BLE_ATT_ERR_UNLIKELY;
            }
            hid_protocol_mode = mode;
            return 0;
        }
        return BLE_ATT_ERR_UNLIKELY;

    case HID_CHR_CONTROL_UUID:
        if (ctxt->op == BLE_GATT_ACCESS_OP_WRITE_CHR) {
            return 0;
        }
        return BLE_ATT_ERR_UNLIKELY;

    case HID_CHR_REPORT_UUID:
        if (ctxt->op != BLE_GATT_ACCESS_OP_READ_CHR) {
            return BLE_ATT_ERR_UNLIKELY;
        }
        rc = os_mbuf_append(ctxt->om, &hid_input_report, sizeof(hid_input_report));
        return rc == 0 ? 0 : BLE_ATT_ERR_INSUFFICIENT_RES;

    default:
        return BLE_ATT_ERR_UNLIKELY;
    }
}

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
    if (!ble_started || !ble_pref_enabled()) {
        return;
    }

    struct ble_gap_adv_params adv_params;
    struct ble_hs_adv_fields fields;
    int rc;

    memset(&fields, 0, sizeof(fields));
    fields.flags = BLE_HS_ADV_F_DISC_GEN | BLE_HS_ADV_F_BREDR_UNSUP;

    const char *name = ble_device_name;
    fields.name = (uint8_t *)name;
    fields.name_len = strlen(name);
    fields.name_is_complete = 1;

    fields.appearance = 0x03C0; // Generic HID
    fields.uuids16 = (ble_uuid16_t[]){
        BLE_UUID16_INIT(HID_SVC_UUID),
        BLE_UUID16_INIT(GATT_WATCH_SVC_UUID),
    };
    fields.num_uuids16 = 2;
    fields.uuids16_is_complete = 1;

    rc = ble_gap_adv_set_fields(&fields);
    if (rc != 0) {
        ESP_LOGE(TAG, "error setting advertisement fields; rc=%d", rc);
        return;
    }

    memset(&adv_params, 0, sizeof(adv_params));
    adv_params.conn_mode = BLE_GAP_CONN_MODE_UND;
    adv_params.disc_mode = BLE_GAP_DISC_MODE_GEN;

    rc = ble_gap_adv_start(ble_own_addr_type, NULL, BLE_HS_FOREVER,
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
            ble_gap_security_initiate(ble_conn_handle);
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
    case BLE_GAP_EVENT_SUBSCRIBE:
        ESP_LOGI(TAG, "BLE subscribe attr=%u notify=%d indicate=%d",
                 event->subscribe.attr_handle,
                 event->subscribe.cur_notify,
                 event->subscribe.cur_indicate);
        if (event->subscribe.attr_handle == hid_input_report_val_handle + 1 ||
            event->subscribe.attr_handle == hid_input_report_val_handle) {
            hid_notify_enabled = event->subscribe.cur_notify;
            ESP_LOGI(TAG, "HID consumer notify %s", hid_notify_enabled ? "enabled" : "disabled");
        }
        break;
    case BLE_GAP_EVENT_ENC_CHANGE:
        ESP_LOGI(TAG, "BLE encryption changed status=%d", event->enc_change.status);
        break;
    default:
        break;
    }
    return 0;
}

static void ble_on_sync(void)
{
    int rc = ble_hs_id_infer_auto(0, &ble_own_addr_type);
    if (rc != 0) {
        ESP_LOGE(TAG, "BLE address inference failed; rc=%d", rc);
        return;
    }
    ble_advertise();
}

static void ble_host_task(void *param)
{
    (void)param;
    ESP_LOGI(TAG, "BLE Host Task Started");
    nimble_port_run();
    nimble_port_freertos_deinit();
    ble_host_task_handle = NULL;
    vTaskDelete(NULL);
}

esp_err_t ble_service_send_media_command(uint8_t command)
{
    if (ble_conn_handle == BLE_HS_CONN_HANDLE_NONE) {
        return ESP_ERR_INVALID_STATE;
    }

    uint8_t report[2] = {0, 0};
    switch (command) {
    case BLE_MEDIA_CMD_PLAY_PAUSE:
        report[1] = HID_CC_BUTTON_PLAY_PAUSE;
        break;
    case BLE_MEDIA_CMD_NEXT:
        report[1] = HID_CC_BUTTON_NEXT;
        break;
    case BLE_MEDIA_CMD_PREV:
        report[1] = HID_CC_BUTTON_PREV;
        break;
    case BLE_MEDIA_CMD_VOL_UP:
        report[0] = HID_CC_VOLUME_UP;
        break;
    case BLE_MEDIA_CMD_VOL_DOWN:
        report[0] = HID_CC_VOLUME_DOWN;
        break;
    default:
        return ESP_ERR_INVALID_ARG;
    }

    esp_err_t hid_err = hid_send_consumer_report(report);
    if (hid_err != ESP_OK) {
        return hid_err;
    }

    ble_notify_music_command_mirror(command);
    ESP_LOGI(TAG, "Sent HID media command %u", command);
    return ESP_OK;
}

ble_state_t ble_service_get_state(void)
{
    if (!ble_pref_enabled()) {
        return BLE_STATE_DISCONNECTED;
    }
    if (ble_conn_handle != BLE_HS_CONN_HANDLE_NONE) {
        return BLE_STATE_CONNECTED;
    }
    return ble_started ? BLE_STATE_ADVERTISING : BLE_STATE_DISCONNECTED;
}

bool ble_service_is_enabled(void)
{
    return ble_pref_enabled();
}

esp_err_t ble_service_set_enabled(bool enabled)
{
    esp_err_t err = storage_manager_set_u32(BLE_NVS_ENABLED_KEY, enabled ? 1U : 0U);
    if (err != ESP_OK) {
        return err;
    }

    if (!ble_initialized || !ble_started) {
        return ESP_OK;
    }

    if (!enabled) {
        (void)ble_gap_adv_stop();
        if (ble_conn_handle != BLE_HS_CONN_HANDLE_NONE) {
            int rc = ble_gap_terminate(ble_conn_handle, BLE_ERR_REM_USER_CONN_TERM);
            if (rc != 0 && rc != BLE_HS_EALREADY) {
                ESP_LOGW(TAG, "BLE disconnect request failed; rc=%d", rc);
                return ESP_FAIL;
            }
        }
        return ESP_OK;
    }

    if (ble_conn_handle == BLE_HS_CONN_HANDLE_NONE) {
        (void)ble_gap_adv_stop();
        ble_advertise();
    }
    return ESP_OK;
}

const char *ble_service_get_device_name(void)
{
    return ble_device_name;
}

esp_err_t ble_service_set_device_name(const char *name)
{
    if (name == NULL || name[0] == '\0') {
        return ESP_ERR_INVALID_ARG;
    }

    char next_name[BLE_DEVICE_NAME_MAX_LEN + 1] = {0};
    strncpy(next_name, name, BLE_DEVICE_NAME_MAX_LEN);
    next_name[BLE_DEVICE_NAME_MAX_LEN] = '\0';
    strncpy(ble_device_name, next_name, sizeof(ble_device_name) - 1);
    ble_device_name[sizeof(ble_device_name) - 1] = '\0';
    (void)storage_manager_set_str(BLE_NVS_DEVICE_NAME_KEY, ble_device_name);

    if (!ble_initialized) {
        return ESP_OK;
    }

    int rc = ble_svc_gap_device_name_set(ble_device_name);
    if (rc != 0) {
        return ESP_FAIL;
    }
    if (ble_started && ble_conn_handle == BLE_HS_CONN_HANDLE_NONE) {
        (void)ble_gap_adv_stop();
        ble_advertise();
    }
    return ESP_OK;
}

static void ble_notify_music_command_mirror(uint8_t command)
{
    if (ble_conn_handle == BLE_HS_CONN_HANDLE_NONE || music_chr_val_handle == 0) {
        return;
    }

    struct os_mbuf *om = ble_hs_mbuf_from_flat(&command, sizeof(command));
    if (om == NULL) {
        ESP_LOGW(TAG, "Failed to alloc media command mirror");
        return;
    }

    int rc = ble_gatts_notify_custom(ble_conn_handle, music_chr_val_handle, om);
    if (rc != 0) {
        ESP_LOGW(TAG, "Media command mirror notify skipped; rc=%d", rc);
    }
}

static esp_err_t hid_send_consumer_report(const uint8_t report[2])
{
    if (ble_conn_handle == BLE_HS_CONN_HANDLE_NONE) {
        return ESP_ERR_INVALID_STATE;
    }

    if (!hid_notify_enabled) {
        ESP_LOGW(TAG, "HID report notify is not enabled by phone yet");
    }

    memcpy(hid_input_report, report, sizeof(hid_input_report));
    struct os_mbuf *om = ble_hs_mbuf_from_flat(hid_input_report, sizeof(hid_input_report));
    if (om == NULL) {
        return ESP_ERR_NO_MEM;
    }

    int rc = ble_gatts_notify_custom(ble_conn_handle, hid_input_report_val_handle, om);
    if (rc != 0) {
        ESP_LOGE(TAG, "Failed to send HID report [%02x %02x]: rc=%d",
                 report[0], report[1], rc);
        return ESP_FAIL;
    }

    vTaskDelay(pdMS_TO_TICKS(20));

    memset(hid_input_report, 0, sizeof(hid_input_report));
    om = ble_hs_mbuf_from_flat(hid_input_report, sizeof(hid_input_report));
    if (om == NULL) {
        return ESP_ERR_NO_MEM;
    }

    rc = ble_gatts_notify_custom(ble_conn_handle, hid_input_report_val_handle, om);
    if (rc != 0) {
        ESP_LOGE(TAG, "Failed to send HID release report: rc=%d", rc);
        return ESP_FAIL;
    }
    return ESP_OK;
}

static esp_err_t ble_init(void)
{
    static struct ble_gap_event_listener gap_listener;
    if (ble_initialized) return ESP_OK;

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
    ble_hs_cfg.sm_io_cap = BLE_HS_IO_NO_INPUT_OUTPUT;
    ble_hs_cfg.sm_bonding = 1;
    ble_hs_cfg.sm_mitm = 0;
    ble_hs_cfg.sm_sc = 1;

    ble_svc_gap_init();
    ble_svc_gatt_init();

    err = ble_gatts_count_cfg(gatt_svr_svcs);
    if (err != 0) return ESP_FAIL;

    err = ble_gatts_add_svcs(gatt_svr_svcs);
    if (err != 0) return ESP_FAIL;

    if (storage_manager_get_str(BLE_NVS_DEVICE_NAME_KEY, ble_device_name,
                                sizeof(ble_device_name)) != ESP_OK) {
        strncpy(ble_device_name, BLE_DEFAULT_DEVICE_NAME, sizeof(ble_device_name) - 1);
        ble_device_name[sizeof(ble_device_name) - 1] = '\0';
    }

    err = ble_svc_gap_device_name_set(ble_device_name);
    if (err != 0) return ESP_FAIL;

    err = ble_svc_gap_device_appearance_set(0x03C0);
    if (err != 0) return ESP_FAIL;

    int rc = ble_gap_event_listener_register(&gap_listener, ble_gap_event, NULL);
    if (rc != 0) return ESP_FAIL;

    ble_initialized = true;
    return ESP_OK;
}

static esp_err_t ble_start(void)
{
    if (!ble_pref_enabled()) return ESP_OK;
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

    ble_started = false;
    int rc = nimble_port_stop();
    if (rc == 0) {
        nimble_port_deinit();
        ble_host_task_handle = NULL;
        ble_initialized = false;
        ble_conn_handle = BLE_HS_CONN_HANDLE_NONE;
        return ESP_OK;
    }
    ble_started = true;
    return ESP_FAIL;
}

static esp_err_t ble_health_check(void)
{
    if (!ble_pref_enabled()) return ESP_OK;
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
