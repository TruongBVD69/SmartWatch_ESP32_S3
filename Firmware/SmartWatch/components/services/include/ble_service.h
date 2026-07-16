#pragma once

#include "esp_err.h"
#include "service_manager.h"

// BLE Connection status
typedef enum {
    BLE_STATE_DISCONNECTED,
    BLE_STATE_ADVERTISING,
    BLE_STATE_CONNECTED,
} ble_state_t;

// BLE Event types
typedef enum {
    BLE_EVENT_CONNECTED,
    BLE_EVENT_DISCONNECTED,
    BLE_EVENT_TIME_SYNCED,
    BLE_EVENT_TRACK_CHANGED,
} ble_event_type_t;

// BLE Track metadata structure
typedef struct {
    char title[64];
    char artist[64];
} ble_track_metadata_t;

// BLE event bus structure
typedef struct {
    ble_event_type_t type;
    union {
        ble_track_metadata_t track;
    } data;
} event_ble_t;

esp_err_t ble_service_send_media_command(uint8_t command);

// Media command codes (sent from watch to phone)
#define BLE_MEDIA_CMD_PLAY_PAUSE   1
#define BLE_MEDIA_CMD_NEXT         2
#define BLE_MEDIA_CMD_PREV         3
#define BLE_MEDIA_CMD_VOL_UP       4
#define BLE_MEDIA_CMD_VOL_DOWN     5

const service_t *ble_service_descriptor(void);
