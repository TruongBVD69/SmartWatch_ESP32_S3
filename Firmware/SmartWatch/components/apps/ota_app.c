#include "ota_app.h"

#include "app_manager.h"
#include "wifi_service.h"
#include "esp_log.h"
#include "esp_ota_ops.h"
#include "esp_http_client.h"
#include "esp_heap_caps.h"
#include "esp_partition.h"
#include "esp_system.h"
#include "event_bus.h"
#include "screen_manager.h"
#include "ui_manager.h"
#include "ui_sound.h"
#include "ui_theme.h"

static const char *TAG = "ota_app";

#define OTA_WIFI_SSID      "SmartWatch_AP"
#define OTA_WIFI_PASSWORD  "12345678"
#define OTA_UPDATE_URL     "http://192.168.1.100:8000/firmware.bin"
#define OTA_DOWNLOAD_BUFFER_SIZE 4096

static lv_obj_t *screen;
static lv_obj_t *status_lbl;
static lv_obj_t *bar;
static lv_obj_t *percent_lbl;
static lv_obj_t *update_btn;
static lv_obj_t *back_btn;

static TaskHandle_t ota_task_handle = NULL;
static bool wifi_connected = false;
static bool ota_running = false;

static void update_status_in_ui(const char *text, lv_color_t color)
{
    if (!ui_manager_lock(100)) return;
    if (status_lbl) {
        lv_label_set_text(status_lbl, text);
        lv_obj_set_style_text_color(status_lbl, color, 0);
    }
    ui_manager_unlock();
}

static void update_progress_in_ui(int percent)
{
    if (!ui_manager_lock(100)) return;
    if (bar) {
        lv_bar_set_value(bar, percent, LV_ANIM_ON);
    }
    if (percent_lbl) {
        lv_label_set_text_fmt(percent_lbl, "%d%%", percent);
    }
    ui_manager_unlock();
}

static void wifi_event_handler(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    if (id != EVENT_WIFI) return;
    const event_wifi_t *event = (const event_wifi_t *)data;
    
    if (event->state == WIFI_STATE_CONNECTED) {
        wifi_connected = true;
        update_status_in_ui("Wi-Fi Connected", ui_theme_success());
    } else if (event->state == WIFI_STATE_DISCONNECTED) {
        wifi_connected = false;
        if (!ota_running) {
            update_status_in_ui("Wi-Fi Disconnected", ui_theme_danger());
        }
    }
}

static void ota_update_task(void *pvParameter)
{
    ESP_LOGI(TAG, "Starting OTA update task");
    ota_running = true;
    update_status_in_ui("Connecting server...", ui_theme_warning());

    esp_http_client_config_t config = {
        .url = OTA_UPDATE_URL,
        .timeout_ms = 8000,
        .keep_alive_enable = true,
    };
    
    esp_http_client_handle_t client = esp_http_client_init(&config);
    if (client == NULL) {
        ESP_LOGE(TAG, "Failed to initialize HTTP client");
        update_status_in_ui("HTTP client init failed", ui_theme_danger());
        ota_running = false;
        vTaskDelete(NULL);
        return;
    }

    esp_err_t err = esp_http_client_open(client, 0);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Failed to open HTTP connection: %s", esp_err_to_name(err));
        update_status_in_ui("Server connection failed", ui_theme_danger());
        esp_http_client_cleanup(client);
        ota_running = false;
        vTaskDelete(NULL);
        return;
    }

    int content_length = esp_http_client_fetch_headers(client);
    if (content_length <= 0) {
        ESP_LOGE(TAG, "Failed to get content length or empty file");
        update_status_in_ui("Invalid firmware file", ui_theme_danger());
        esp_http_client_cleanup(client);
        ota_running = false;
        vTaskDelete(NULL);
        return;
    }

    const esp_partition_t *update_partition = esp_ota_get_next_update_partition(NULL);
    if (update_partition == NULL) {
        ESP_LOGE(TAG, "Failed to get next update partition");
        update_status_in_ui("OTA partition missing", ui_theme_danger());
        esp_http_client_cleanup(client);
        ota_running = false;
        vTaskDelete(NULL);
        return;
    }

    ESP_LOGI(TAG, "Writing to partition sub-type %d at offset 0x%lx",
             update_partition->subtype, (unsigned long)update_partition->address);

    esp_ota_handle_t update_handle = 0;
    err = esp_ota_begin(update_partition, OTA_SIZE_UNKNOWN, &update_handle);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_ota_begin failed: %s", esp_err_to_name(err));
        update_status_in_ui("OTA initialization failed", ui_theme_danger());
        esp_http_client_cleanup(client);
        ota_running = false;
        vTaskDelete(NULL);
        return;
    }

    update_status_in_ui("Downloading update...", ui_theme_accent());

    char *upgrade_data_buf = heap_caps_malloc(OTA_DOWNLOAD_BUFFER_SIZE,
                                              MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (upgrade_data_buf == NULL) {
        upgrade_data_buf = heap_caps_malloc(OTA_DOWNLOAD_BUFFER_SIZE, MALLOC_CAP_8BIT);
    }
    if (upgrade_data_buf == NULL) {
        ESP_LOGE(TAG, "Failed to allocate download buffer");
        update_status_in_ui("Out of memory", ui_theme_danger());
        esp_ota_end(update_handle);
        esp_http_client_cleanup(client);
        ota_running = false;
        vTaskDelete(NULL);
        return;
    }

    int binary_file_length = 0;
    while (1) {
        int data_read = esp_http_client_read(client, upgrade_data_buf, OTA_DOWNLOAD_BUFFER_SIZE);
        if (data_read < 0) {
            ESP_LOGE(TAG, "Error: SSL data read error");
            break;
        } else if (data_read > 0) {
            err = esp_ota_write(update_handle, (const void *)upgrade_data_buf, data_read);
            if (err != ESP_OK) {
                ESP_LOGE(TAG, "esp_ota_write failed: %s", esp_err_to_name(err));
                break;
            }
            binary_file_length += data_read;
            int percentage = (binary_file_length * 100) / content_length;
            update_progress_in_ui(percentage);
        } else if (data_read == 0) {
            ESP_LOGI(TAG, "Connection closed, all data read");
            break;
        }
    }

    free(upgrade_data_buf);
    esp_http_client_cleanup(client);

    if (err == ESP_OK && binary_file_length == content_length) {
        err = esp_ota_end(update_handle);
        if (err == ESP_OK) {
            err = esp_ota_set_boot_partition(update_partition);
            if (err == ESP_OK) {
                const esp_partition_t *boot_partition = esp_ota_get_boot_partition();
                ESP_LOGI(TAG, "Next boot partition set: sub-type %d at offset 0x%lx",
                         boot_partition->subtype, (unsigned long)boot_partition->address);
                update_status_in_ui("Update successful! Rebooting...", ui_theme_success());
                vTaskDelay(pdMS_TO_TICKS(2000));
                esp_restart();
            } else {
                ESP_LOGE(TAG, "esp_ota_set_boot_partition failed! err=0x%x", err);
                update_status_in_ui("Boot partition set failed", ui_theme_danger());
            }
        } else {
            ESP_LOGE(TAG, "esp_ota_end failed! err=0x%x", err);
            update_status_in_ui("OTA signature check failed", ui_theme_danger());
        }
    } else {
        esp_ota_end(update_handle);
        update_status_in_ui("Download failed / interrupted", ui_theme_danger());
    }

    ota_running = false;
    if (ui_manager_lock(100)) {
        if (update_btn) lv_obj_clear_state(update_btn, LV_STATE_DISABLED);
        if (back_btn) lv_obj_clear_state(back_btn, LV_STATE_DISABLED);
        ui_manager_unlock();
    }
    ota_task_handle = NULL;
    vTaskDelete(NULL);
}

static void update_click_event_cb(lv_event_t *e)
{
    (void)e;
    ui_sound_try_play_tap();

    if (ota_running) return;

    if (!wifi_connected) {
        update_status_in_ui("Connecting Wi-Fi...", ui_theme_warning());
        wifi_service_connect(OTA_WIFI_SSID, OTA_WIFI_PASSWORD);
        
        // Wait up to 5 seconds for Wi-Fi in the background, or let task handle it
    }

    if (ui_manager_lock(100)) {
        if (update_btn) lv_obj_add_state(update_btn, LV_STATE_DISABLED);
        if (back_btn) lv_obj_add_state(back_btn, LV_STATE_DISABLED);
        if (bar) lv_bar_set_value(bar, 0, LV_ANIM_OFF);
        if (percent_lbl) lv_label_set_text(percent_lbl, "0%");
        ui_manager_unlock();
    }

    // Launch update task
    xTaskCreatePinnedToCore(&ota_update_task, "ota_task", 8192, NULL, 5, &ota_task_handle, 1);
}

static void back_click_event_cb(lv_event_t *e)
{
    (void)e;
    ui_sound_try_play_tap();
    if (!ota_running) {
        app_manager_back();
    }
}

static esp_err_t ota_init(void)
{
    if (!ui_manager_lock(1000)) return ESP_ERR_TIMEOUT;

    screen = ui_manager_create_screen();
    lv_obj_set_style_bg_color(screen, lv_color_hex(0x000000), 0);
    lv_obj_set_style_bg_opa(screen, LV_OPA_COVER, 0);

    // Screen Title
    lv_obj_t *title = lv_label_create(screen);
    lv_label_set_text(title, "System Update");
    lv_obj_set_style_text_color(title, ui_theme_text_primary(), 0);
    lv_obj_align(title, LV_ALIGN_TOP_MID, 0, 30);

    // Info card container
    lv_obj_t *card = lv_obj_create(screen);
    lv_obj_set_size(card, 362, 160);
    lv_obj_align(card, LV_ALIGN_TOP_MID, 0, 84);
    lv_obj_set_style_bg_color(card, lv_color_hex(0x1C1C1E), 0);
    lv_obj_set_style_bg_opa(card, LV_OPA_COVER, 0);
    lv_obj_set_style_border_color(card, lv_color_hex(0x2C2C2E), 0);
    lv_obj_set_style_border_width(card, 1, 0);
    lv_obj_set_style_radius(card, 18, 0);
    lv_obj_set_style_pad_all(card, 16, 0);
    lv_obj_clear_flag(card, LV_OBJ_FLAG_SCROLLABLE);

    // Status message
    status_lbl = lv_label_create(card);
    lv_label_set_text(status_lbl, "Connect to Wi-Fi to upgrade");
    lv_obj_set_width(status_lbl, 330);
    lv_obj_set_style_text_align(status_lbl, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_color(status_lbl, ui_theme_text_secondary(), 0);
    lv_obj_align(status_lbl, LV_ALIGN_TOP_MID, 0, 16);

    // Progress Bar
    bar = lv_bar_create(card);
    lv_obj_set_size(bar, 310, 16);
    lv_obj_align(bar, LV_ALIGN_TOP_MID, 0, 68);
    lv_obj_set_style_bg_color(bar, lv_color_hex(0x2C2C2E), LV_PART_MAIN);
    lv_obj_set_style_bg_color(bar, lv_color_hex(0x30D158), LV_PART_INDICATOR); // Apple Green
    lv_bar_set_range(bar, 0, 100);
    lv_bar_set_value(bar, 0, LV_ANIM_OFF);

    // Percentage
    percent_lbl = lv_label_create(card);
    lv_label_set_text(percent_lbl, "0%");
    lv_obj_set_style_text_color(percent_lbl, ui_theme_text_primary(), 0);
    lv_obj_align(percent_lbl, LV_ALIGN_TOP_MID, 0, 102);

    // Action button: Update
    update_btn = lv_button_create(screen);
    lv_obj_set_size(update_btn, 160, 52);
    lv_obj_align(update_btn, LV_ALIGN_BOTTOM_LEFT, 32, -36);
    lv_obj_set_style_radius(update_btn, 26, 0);
    lv_obj_set_style_bg_color(update_btn, lv_color_hex(0x30D158), 0); // Apple Green
    lv_obj_add_event_cb(update_btn, update_click_event_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_t *update_lbl = lv_label_create(update_btn);
    lv_label_set_text(update_lbl, "Update");
    lv_obj_set_style_text_color(update_lbl, lv_color_hex(0xFFFFFFFF), 0);
    lv_obj_center(update_lbl);

    // Action button: Back
    back_btn = lv_button_create(screen);
    lv_obj_set_size(back_btn, 160, 52);
    lv_obj_align(back_btn, LV_ALIGN_BOTTOM_RIGHT, -32, -36);
    lv_obj_set_style_radius(back_btn, 26, 0);
    lv_obj_set_style_bg_color(back_btn, lv_color_hex(0xFF453A), 0); // Apple Red
    lv_obj_add_event_cb(back_btn, back_click_event_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_t *back_lbl = lv_label_create(back_btn);
    lv_label_set_text(back_lbl, "Back");
    lv_obj_set_style_text_color(back_lbl, lv_color_hex(0xFFFFFFFF), 0);
    lv_obj_center(back_lbl);

    ui_manager_unlock();
    return ESP_OK;
}

static esp_err_t ota_enter(void *param)
{
    (void)param;
    event_bus_subscribe(EVENT_WIFI, wifi_event_handler, NULL);
    return screen_manager_show(screen);
}

static esp_err_t ota_exit(void)
{
    event_bus_unsubscribe(EVENT_WIFI, wifi_event_handler);
    return ESP_OK;
}

const app_t *ota_app_descriptor(void)
{
    static const app_t app = {
        .id = APP_ID_OTA,
        .name = "ota",
        .init = ota_init,
        .enter = ota_enter,
        .exit = ota_exit,
        .pause = NULL,
        .resume = NULL,
    };
    return &app;
}
