#include <stdio.h>
#include <string.h>
#include "esp_lcd_panel_ops.h"
#include "esp_lcd_panel_io.h"
#include "esp_lcd_panel_io_additions.h"
#include "esp_err.h"
#include "esp_log.h"
#include "esp_check.h"
#include "esp_vfs_fat.h"
#include "esp_spiffs.h"
#include "esp_heap_caps.h"
#include "esp_timer.h"
#include "driver/gpio.h"
#include "driver/ledc.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#include "esp_lcd_co5300.h"
#include "esp_lcd_touch_ft3168.h"

#include "esp_codec_dev_defaults.h"
#include "bsp/esp32_s3_touch_amoled_2_06.h"
#include "bsp_err_check.h"
#include "bsp/display.h"
#include "bsp/touch.h"

static const char *TAG = "ESP32-S3-Touch-AMOLED-2.06";

static i2c_master_bus_handle_t i2c_handle = NULL; // I2C Handle
static bool i2c_initialized = false;
static lv_indev_t *disp_indev = NULL;
sdmmc_card_t *bsp_sdcard = NULL; // Global uSD card handler
static esp_lcd_touch_handle_t tp = NULL;
static esp_lcd_panel_handle_t panel_handle = NULL; // LCD panel handle
static esp_lcd_panel_io_handle_t io_handle = NULL;
static bsp_display_transfer_stats_t lcd_transfer_stats;
uint8_t brightness;
static i2s_chan_handle_t i2s_tx_chan = NULL;
static i2s_chan_handle_t i2s_rx_chan = NULL;
static bool i2s_tx_enabled = false;
static bool i2s_rx_enabled = false;
static const audio_codec_data_if_t *i2s_tx_data_if = NULL;
static const audio_codec_data_if_t *i2s_rx_data_if = NULL;
static const audio_codec_gpio_if_t *speaker_gpio_if = NULL;
static const audio_codec_ctrl_if_t *speaker_ctrl_if = NULL;
static const audio_codec_ctrl_if_t *microphone_ctrl_if = NULL;
static const audio_codec_if_t *speaker_codec_if = NULL;
static const audio_codec_if_t *microphone_codec_if = NULL;
static esp_codec_dev_handle_t speaker_codec_dev = NULL;
static esp_codec_dev_handle_t microphone_codec_dev = NULL;
static bool i2s_init_need_tx = true;
static bool i2s_init_need_rx = true;

static void bsp_log_memory(const char *stage)
{
    ESP_LOGI(TAG,
             "mem[%s]: dma=%u largest_dma=%u min_dma=%u internal8=%u largest_internal8=%u psram8=%u",
             stage,
             (unsigned int)heap_caps_get_free_size(MALLOC_CAP_DMA),
             (unsigned int)heap_caps_get_largest_free_block(MALLOC_CAP_DMA),
             (unsigned int)heap_caps_get_minimum_free_size(MALLOC_CAP_DMA),
             (unsigned int)heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
             (unsigned int)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
             (unsigned int)heap_caps_get_free_size(MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
}

#define BSP_ES7210_CODEC_ADDR ES7210_CODEC_DEFAULT_ADDR
#define BSP_I2S_GPIO_CFG       \
    {                          \
        .mclk = BSP_I2S_MCLK,  \
        .bclk = BSP_I2S_SCLK,  \
        .ws = BSP_I2S_LCLK,    \
        .dout = BSP_I2S_DOUT,  \
        .din = BSP_I2S_DSIN,   \
        .invert_flags = {      \
            .mclk_inv = false, \
            .bclk_inv = false, \
            .ws_inv = false,   \
        },                     \
    }

static const co5300_lcd_init_cmd_t lcd_init_cmds[] = {
    {0x11, (uint8_t[]){0x00}, 0, 120},
    {0xC4, (uint8_t[]){0x80}, 1, 0},
    {0x44, (uint8_t[]){0x01, 0xD1}, 2, 0},
    {0x35, (uint8_t[]){0x00}, 1, 0},
    {0x53, (uint8_t[]){0x20}, 1, 10},
    {0x63, (uint8_t[]){0xFF}, 1, 10},
    {0x51, (uint8_t[]){0x00}, 1, 10},
    {0x2A, (uint8_t[]){0x00, 0x16, 0x01, 0xAF}, 4, 0},
    {0x2B, (uint8_t[]){0x00, 0x00, 0x01, 0xF5}, 4, 0},
    {0x29, (uint8_t[]){0x00}, 0, 10},
    /* Keep panel brightness at 0 during the vendor init sequence. */
    {0x51, (uint8_t[]){0x00}, 1, 0},
};

#define BSP_I2S_DUPLEX_MONO_CFG(_sample_rate)                                                         \
    {                                                                                                 \
        .clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(_sample_rate),                                          \
        .slot_cfg = I2S_STD_PHILIP_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_16BIT, I2S_SLOT_MODE_MONO), \
        .gpio_cfg = BSP_I2S_GPIO_CFG,                                                                 \
    }

/**************************************************************************************************
 *
 * I2C Function
 *
 **************************************************************************************************/
esp_err_t bsp_i2c_init(void)
{
    /* I2C was initialized before */
    if (i2c_initialized)
    {
        return ESP_OK;
    }

    i2c_master_bus_config_t i2c_bus_conf = {
        .clk_source = I2C_CLK_SRC_DEFAULT,
        .sda_io_num = BSP_I2C_SDA,
        .scl_io_num = BSP_I2C_SCL,
        .i2c_port = BSP_I2C_NUM,
    };
    BSP_ERROR_CHECK_RETURN_ERR(i2c_new_master_bus(&i2c_bus_conf, &i2c_handle));

    i2c_initialized = true;

    return ESP_OK;
}

esp_err_t bsp_i2c_deinit(void)
{
    BSP_ERROR_CHECK_RETURN_ERR(i2c_del_master_bus(i2c_handle));
    i2c_initialized = false;
    return ESP_OK;
}

i2c_master_bus_handle_t bsp_i2c_get_handle(void)
{
    bsp_i2c_init();
    return i2c_handle;
}

esp_err_t bsp_spiffs_mount(void)
{
    esp_vfs_spiffs_conf_t conf = {
        .base_path = CONFIG_BSP_SPIFFS_MOUNT_POINT,
        .partition_label = CONFIG_BSP_SPIFFS_PARTITION_LABEL,
        .max_files = CONFIG_BSP_SPIFFS_MAX_FILES,
#ifdef CONFIG_BSP_SPIFFS_FORMAT_ON_MOUNT_FAIL
        .format_if_mount_failed = true,
#else
        .format_if_mount_failed = false,
#endif
    };

    esp_err_t ret_val = esp_vfs_spiffs_register(&conf);

    BSP_ERROR_CHECK_RETURN_ERR(ret_val);

    size_t total = 0, used = 0;
    ret_val = esp_spiffs_info(conf.partition_label, &total, &used);
    if (ret_val != ESP_OK)
    {
        ESP_LOGE(TAG, "Failed to get SPIFFS partition information (%s)", esp_err_to_name(ret_val));
    }
    else
    {
        ESP_LOGI(TAG, "Partition size: total: %d, used: %d", total, used);
    }

    return ret_val;
}

esp_err_t bsp_spiffs_unmount(void)
{
    return esp_vfs_spiffs_unregister(CONFIG_BSP_SPIFFS_PARTITION_LABEL);
}

esp_err_t bsp_sdcard_mount(void)
{
    const esp_vfs_fat_sdmmc_mount_config_t mount_config = {
#ifdef CONFIG_BSP_SD_FORMAT_ON_MOUNT_FAIL
        .format_if_mount_failed = true,
#else
        .format_if_mount_failed = false,
#endif
        .max_files = 5,
        .allocation_unit_size = 16 * 1024};

    const sdmmc_host_t host = SDMMC_HOST_DEFAULT();
    const sdmmc_slot_config_t slot_config = {
        .clk = BSP_SD_CLK,
        .cmd = BSP_SD_CMD,
        .d0 = BSP_SD_D0,
        .d1 = GPIO_NUM_NC,
        .d2 = GPIO_NUM_NC,
        .d3 = GPIO_NUM_NC,
        .d4 = GPIO_NUM_NC,
        .d5 = GPIO_NUM_NC,
        .d6 = GPIO_NUM_NC,
        .d7 = GPIO_NUM_NC,
        .cd = SDMMC_SLOT_NO_CD,
        .wp = SDMMC_SLOT_NO_WP,
        .width = 1,
        .flags = 0,
    };

#if CONFIG_FATFS_LFN_NONE
    ESP_LOGW(TAG, "Warning: Long filenames on SD card are disabled in menuconfig!");
#endif

    return esp_vfs_fat_sdmmc_mount(BSP_SD_MOUNT_POINT, &host, &slot_config, &mount_config, &bsp_sdcard);
}

esp_err_t bsp_sdcard_unmount(void)
{
    return esp_vfs_fat_sdcard_unmount(BSP_SD_MOUNT_POINT, bsp_sdcard);
}

esp_err_t bsp_audio_init(const i2s_std_config_t *i2s_config)
{
    esp_err_t ret = ESP_FAIL;
    if ((!i2s_init_need_tx || i2s_tx_chan) && (!i2s_init_need_rx || i2s_rx_chan))
    {
        /* Audio was initialized before */
        return ESP_OK;
    }

    /* Setup I2S peripheral */
    bsp_log_memory("before_i2s_new_channel");
    i2s_chan_config_t chan_cfg = I2S_CHANNEL_DEFAULT_CONFIG(CONFIG_BSP_I2S_NUM, I2S_ROLE_MASTER);
    chan_cfg.auto_clear = true; // Auto clear the legacy data in the DMA buffer
    /* Keep enough queued audio for SD reads, PCM visualization and short task
     * preemptions. The old 3 x 128 ring held only ~8.7 ms at 44.1 kHz stereo,
     * which was easy to underrun and produced audible crackling. */
    chan_cfg.dma_desc_num = 8;
    chan_cfg.dma_frame_num = 256;

    i2s_chan_handle_t *tx_chan = i2s_init_need_tx && i2s_tx_chan == NULL ? &i2s_tx_chan : NULL;
    i2s_chan_handle_t *rx_chan = i2s_init_need_rx && i2s_rx_chan == NULL ? &i2s_rx_chan : NULL;
    ret = i2s_new_channel(&chan_cfg, tx_chan, rx_chan);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "I2S new channel failed: %s", esp_err_to_name(ret));
        return ret;
    }
    bsp_log_memory("after_i2s_new_channel");

    /* Setup I2S channels */
    const i2s_std_config_t std_cfg_default = BSP_I2S_DUPLEX_MONO_CFG(22050);
    const i2s_std_config_t *p_i2s_cfg = &std_cfg_default;
    if (i2s_config != NULL)
    {
        p_i2s_cfg = i2s_config;
    }

    if (tx_chan != NULL && i2s_tx_chan != NULL)
    {
        ESP_GOTO_ON_ERROR(i2s_channel_init_std_mode(i2s_tx_chan, p_i2s_cfg), err, TAG, "I2S channel initialization failed");
        ESP_GOTO_ON_ERROR(i2s_channel_enable(i2s_tx_chan), err, TAG, "I2S enabling failed");
        i2s_tx_enabled = true;
    }
    if (rx_chan != NULL && i2s_rx_chan != NULL)
    {
        ESP_GOTO_ON_ERROR(i2s_channel_init_std_mode(i2s_rx_chan, p_i2s_cfg), err, TAG, "I2S channel initialization failed");
        ESP_GOTO_ON_ERROR(i2s_channel_enable(i2s_rx_chan), err, TAG, "I2S enabling failed");
        i2s_rx_enabled = true;
    }

    if (i2s_init_need_tx && i2s_tx_data_if == NULL) {
        audio_codec_i2s_cfg_t tx_i2s_cfg = {
            .port = CONFIG_BSP_I2S_NUM,
            .tx_handle = i2s_tx_chan,
        };
        i2s_tx_data_if = audio_codec_new_i2s_data(&tx_i2s_cfg);
        BSP_NULL_CHECK_GOTO(i2s_tx_data_if, err);
    }

    if (i2s_init_need_rx && i2s_rx_data_if == NULL) {
        audio_codec_i2s_cfg_t rx_i2s_cfg = {
            .port = CONFIG_BSP_I2S_NUM,
            .rx_handle = i2s_rx_chan,
        };
        i2s_rx_data_if = audio_codec_new_i2s_data(&rx_i2s_cfg);
        BSP_NULL_CHECK_GOTO(i2s_rx_data_if, err);
    }

    bsp_log_memory("after_i2s_init");
    return ESP_OK;

err:
    if (i2s_tx_data_if)
    {
        audio_codec_delete_data_if(i2s_tx_data_if);
        i2s_tx_data_if = NULL;
    }
    if (i2s_rx_data_if)
    {
        audio_codec_delete_data_if(i2s_rx_data_if);
        i2s_rx_data_if = NULL;
    }
    if (i2s_tx_chan)
    {
        if (i2s_tx_enabled) {
            i2s_channel_disable(i2s_tx_chan);
            i2s_tx_enabled = false;
        }
        i2s_del_channel(i2s_tx_chan);
        i2s_tx_chan = NULL;
    }
    if (i2s_rx_chan)
    {
        if (i2s_rx_enabled) {
            i2s_channel_disable(i2s_rx_chan);
            i2s_rx_enabled = false;
        }
        i2s_del_channel(i2s_rx_chan);
        i2s_rx_chan = NULL;
    }

    return ret;
}

esp_codec_dev_handle_t bsp_audio_codec_speaker_init(void)
{
    if (speaker_codec_dev != NULL)
    {
        return speaker_codec_dev;
    }
    if (i2s_tx_data_if == NULL)
    {
        /* Initilize I2C */
        if (bsp_i2c_init() != ESP_OK) {
            return NULL;
        }
        /* Configure I2S peripheral and Power Amplifier */
        i2s_init_need_tx = true;
        i2s_init_need_rx = false;
        if (bsp_audio_init(NULL) != ESP_OK) {
            i2s_init_need_rx = true;
            return NULL;
        }
        i2s_init_need_rx = true;
    }
    if (i2s_tx_data_if == NULL) {
        return NULL;
    }

    speaker_gpio_if = audio_codec_new_gpio();

    audio_codec_i2c_cfg_t i2c_cfg = {
        .port = BSP_I2C_NUM,
        .addr = ES8311_CODEC_DEFAULT_ADDR,
        .bus_handle = i2c_handle,
    };
    speaker_ctrl_if = audio_codec_new_i2c_ctrl(&i2c_cfg);
    BSP_NULL_CHECK(speaker_ctrl_if, NULL);

    esp_codec_dev_hw_gain_t gain = {
        .pa_voltage = 5.0,
        .codec_dac_voltage = 3.3,
    };

    es8311_codec_cfg_t es8311_cfg = {
        .ctrl_if = speaker_ctrl_if,
        .gpio_if = speaker_gpio_if,
        .codec_mode = ESP_CODEC_DEV_WORK_MODE_DAC,
        .pa_pin = BSP_POWER_AMP_IO,
        .pa_reverted = false,
        .master_mode = false,
        .use_mclk = true,
        .digital_mic = false,
        .invert_mclk = false,
        .invert_sclk = false,
        .hw_gain = gain,
    };
    speaker_codec_if = es8311_codec_new(&es8311_cfg);
    BSP_NULL_CHECK(speaker_codec_if, NULL);

    esp_codec_dev_cfg_t codec_dev_cfg = {
        .dev_type = ESP_CODEC_DEV_TYPE_OUT,
        .codec_if = speaker_codec_if,
        .data_if = i2s_tx_data_if,
    };
    speaker_codec_dev = esp_codec_dev_new(&codec_dev_cfg);
    return speaker_codec_dev;
}

esp_codec_dev_handle_t bsp_audio_codec_microphone_init(void)
{
    if (microphone_codec_dev != NULL)
    {
        return microphone_codec_dev;
    }
    if (i2s_rx_data_if == NULL)
    {
        /* Initilize I2C */
        if (bsp_i2c_init() != ESP_OK) {
            return NULL;
        }
        /* Configure I2S peripheral and Power Amplifier */
        i2s_init_need_tx = false;
        i2s_init_need_rx = true;
        if (bsp_audio_init(NULL) != ESP_OK) {
            i2s_init_need_tx = true;
            return NULL;
        }
        i2s_init_need_tx = true;
    }
    if (i2s_rx_data_if == NULL) {
        return NULL;
    }

    audio_codec_i2c_cfg_t i2c_cfg = {
        .port = BSP_I2C_NUM,
        .addr = BSP_ES7210_CODEC_ADDR,
        .bus_handle = i2c_handle,
    };
    microphone_ctrl_if = audio_codec_new_i2c_ctrl(&i2c_cfg);
    BSP_NULL_CHECK(microphone_ctrl_if, NULL);

    es7210_codec_cfg_t es7210_cfg = {
        .ctrl_if = microphone_ctrl_if,
    };
    microphone_codec_if = es7210_codec_new(&es7210_cfg);
    BSP_NULL_CHECK(microphone_codec_if, NULL);

    esp_codec_dev_cfg_t codec_es7210_dev_cfg = {
        .dev_type = ESP_CODEC_DEV_TYPE_IN,
        .codec_if = microphone_codec_if,
        .data_if = i2s_rx_data_if,
    };
    microphone_codec_dev = esp_codec_dev_new(&codec_es7210_dev_cfg);
    return microphone_codec_dev;
}

esp_err_t bsp_audio_deinit(void)
{
    if (speaker_codec_dev) {
        esp_codec_dev_delete(speaker_codec_dev);
        speaker_codec_dev = NULL;
    }
    if (microphone_codec_dev) {
        esp_codec_dev_delete(microphone_codec_dev);
        microphone_codec_dev = NULL;
    }
    if (speaker_codec_if) {
        audio_codec_delete_codec_if(speaker_codec_if);
        speaker_codec_if = NULL;
    }
    if (microphone_codec_if) {
        audio_codec_delete_codec_if(microphone_codec_if);
        microphone_codec_if = NULL;
    }
    if (speaker_ctrl_if) {
        audio_codec_delete_ctrl_if(speaker_ctrl_if);
        speaker_ctrl_if = NULL;
    }
    if (microphone_ctrl_if) {
        audio_codec_delete_ctrl_if(microphone_ctrl_if);
        microphone_ctrl_if = NULL;
    }
    if (speaker_gpio_if) {
        audio_codec_delete_gpio_if(speaker_gpio_if);
        speaker_gpio_if = NULL;
    }
    if (i2s_tx_data_if) {
        audio_codec_delete_data_if(i2s_tx_data_if);
        i2s_tx_data_if = NULL;
    }
    if (i2s_rx_data_if) {
        audio_codec_delete_data_if(i2s_rx_data_if);
        i2s_rx_data_if = NULL;
    }
    if (i2s_tx_chan) {
        esp_err_t err = i2s_channel_disable(i2s_tx_chan);
        if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
            ESP_LOGW(TAG, "TX channel disable failed during deinit: %s", esp_err_to_name(err));
        }
        i2s_tx_enabled = false;
        i2s_del_channel(i2s_tx_chan);
        i2s_tx_chan = NULL;
    }
    if (i2s_rx_chan) {
        esp_err_t err = i2s_channel_disable(i2s_rx_chan);
        if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
            ESP_LOGW(TAG, "RX channel disable failed during deinit: %s", esp_err_to_name(err));
        }
        i2s_rx_enabled = false;
        i2s_del_channel(i2s_rx_chan);
        i2s_rx_chan = NULL;
    }
    return ESP_OK;
}

void bsp_audio_set_channel_state(bool tx_enabled, bool rx_enabled)
{
    i2s_tx_enabled = tx_enabled;
    i2s_rx_enabled = rx_enabled;
}

#define LCD_CMD_BITS (8)
#define LCD_PARAM_BITS (8)
#define LCD_LEDC_CH (CONFIG_BSP_DISPLAY_BRIGHTNESS_LEDC_CH)
#define LVGL_TICK_PERIOD_MS (CONFIG_BSP_DISPLAY_LVGL_TICK)
#define LVGL_MAX_SLEEP_MS (CONFIG_BSP_DISPLAY_LVGL_MAX_SLEEP)

esp_err_t bsp_display_brightness_init(void)
{
    /* Keep panel dark until the application has a first frame ready. */
    bsp_display_brightness_set(0);
    return ESP_OK;
}

esp_err_t bsp_display_brightness_set(int brightness_percent)
{
    if (panel_handle == NULL)
    {
        ESP_LOGE(TAG, "Panel handle is not initialized");
        return ESP_ERR_INVALID_STATE;
    }

    if (brightness_percent < 0 || brightness_percent > 100)
    {
        ESP_LOGE(TAG, "Invalid brightness percentage. Should be between 0 and 100.");
        return ESP_ERR_INVALID_ARG;
    }

    brightness = (uint8_t)(brightness_percent * 255 / 100);

    uint32_t lcd_cmd = 0x51;
    lcd_cmd &= 0xff;
    lcd_cmd <<= 8;
    lcd_cmd |= 0x02 << 24;
    uint8_t param = brightness;
    esp_lcd_panel_io_tx_param(io_handle, lcd_cmd, &param, 1);

    return ESP_OK;
}

int bsp_display_brightness_get(void)
{
    if (panel_handle == NULL)
    {
        ESP_LOGE(TAG, "Panel handle is not initialized");
        return -1;
    }

    return brightness * 100 / 255;
}

esp_err_t bsp_display_backlight_off(void)
{
    ESP_LOGI(TAG, "Backlight off");
    return bsp_display_brightness_set(0);
}

esp_err_t bsp_display_backlight_on(void)
{
    ESP_LOGI(TAG, "Backlight on");
    return bsp_display_brightness_set(100);
}
#if LVGL_VERSION_MAJOR >= 9
static void rounder_event_cb(lv_event_t *e)
{
    lv_area_t *area = (lv_area_t *)lv_event_get_param(e);
    uint16_t x1 = area->x1;
    uint16_t x2 = area->x2;

    uint16_t y1 = area->y1;
    uint16_t y2 = area->y2;

    // round the start of coordinate down to the nearest 2M number
    area->x1 = (x1 >> 1) << 1;
    area->y1 = (y1 >> 1) << 1;
    // round the end of coordinate up to the nearest 2N+1 number
    area->x2 = ((x2 >> 1) << 1) + 1;
    area->y2 = ((y2 >> 1) << 1) + 1;
}
#else
static void bsp_lvgl_rounder_cb(lv_disp_drv_t *disp_drv, lv_area_t *area)
{
    uint16_t x1 = area->x1;
    uint16_t x2 = area->x2;

    uint16_t y1 = area->y1;
    uint16_t y2 = area->y2;

    // round the start of coordinate down to the nearest 2M number
    area->x1 = (x1 >> 1) << 1;
    area->y1 = (y1 >> 1) << 1;
    // round the end of coordinate up to the nearest 2N+1 number
    area->x2 = ((x2 >> 1) << 1) + 1;
    area->y2 = ((y2 >> 1) << 1) + 1;
}
#endif

bsp_display_transfer_stats_t bsp_display_get_transfer_stats(void)
{
    return lcd_transfer_stats;
}

#if LVGL_VERSION_MAJOR >= 9
static struct {
    uint8_t *strip[2];
    size_t strip_bytes;
    SemaphoreHandle_t done;
    unsigned next;
    bool in_flight;
} lcd_dma;

static struct {
    lv_area_t area;
    int32_t bitmap_y1;
    int32_t bitmap_y2;
    const uint8_t *pixels;
    uint32_t stride;
} lcd_bitmap_source;

bool bsp_display_set_bitmap_source(int32_t x, int32_t y, uint32_t width, uint32_t height,
                                   int32_t bitmap_y1, int32_t bitmap_y2,
                                   const uint8_t *pixels, uint32_t stride)
{
    if (pixels == NULL || lcd_dma.strip_bytes == 0) {
        lcd_bitmap_source.pixels = NULL;
        return false;
    }
    lv_area_set(&lcd_bitmap_source.area, x, y, x + (int32_t)width - 1, y + (int32_t)height - 1);
    lcd_bitmap_source.bitmap_y1 = bitmap_y1;
    lcd_bitmap_source.bitmap_y2 = bitmap_y2;
    lcd_bitmap_source.pixels = pixels;
    lcd_bitmap_source.stride = stride;
    return true;
}

static bool lcd_color_done_cb(esp_lcd_panel_io_handle_t io, esp_lcd_panel_io_event_data_t *event, void *ctx)
{
    (void)io;
    (void)event;
    BaseType_t wake = pdFALSE;
    xSemaphoreGiveFromISR((SemaphoreHandle_t)ctx, &wake);
    return wake == pdTRUE;
}

// Merge the copy and byte swap so RGB565 pixels only pass through SRAM once.
static void __attribute__((optimize("O2"))) lcd_copy_rgb565(uint8_t *dst, const uint8_t *src, size_t bytes)
{
    if ((((uintptr_t)dst | (uintptr_t)src | bytes) & 3U) == 0) {
        dst = __builtin_assume_aligned(dst, 4);
        src = __builtin_assume_aligned(src, 4);
        for (size_t offset = 0; offset < bytes; offset += sizeof(uint32_t)) {
            uint32_t pair;
            memcpy(&pair, src + offset, sizeof(pair));
            pair = ((pair & 0x00ff00ffU) << 8) | ((pair & 0xff00ff00U) >> 8);
            memcpy(dst + offset, &pair, sizeof(pair));
        }
    } else {
        memcpy(dst, src, bytes);
        lv_draw_sw_rgb565_swap(dst, (uint32_t)(bytes / sizeof(uint16_t)));
    }
}

static void lcd_flush_with_staging(lv_display_t *disp, const lv_area_t *area, uint8_t *pixels)
{
    const uint32_t width = (uint32_t)lv_area_get_width(area);
    const size_t row_bytes = width * sizeof(uint16_t);
    const lv_area_t *cached_area = &lcd_bitmap_source.area;
    const bool from_bitmap = lcd_bitmap_source.pixels != NULL &&
                             area->x1 >= cached_area->x1 && area->y1 >= cached_area->y1 &&
                             area->x2 <= cached_area->x2 && area->y2 <= cached_area->y2;
    const size_t src_stride = from_bitmap ? lcd_bitmap_source.stride
                                          : lv_display_get_buf_active(disp)->header.stride;
    // The LVGL rounder aligns the original area. Preserve that alignment when
    // splitting it again, including for areas narrower than the panel.
    const int32_t max_rows = (int32_t)(lcd_dma.strip_bytes / row_bytes) & ~1;

    for (int32_t y = area->y1; y <= area->y2;) {
        const int32_t remaining = area->y2 - y + 1;
        const int32_t rows = remaining < max_rows ? remaining : max_rows;
        uint8_t *dst = lcd_dma.strip[lcd_dma.next];

        // Fill the free buffer while GDMA reads the other one. CASET/RASET for
        // this strip must wait until the previous color transfer is complete.
        int64_t start_us = esp_timer_get_time();
        int32_t image_rows = rows;
        int32_t image_y = y;
        size_t source_x = 0;
        const uint8_t *source = pixels;
        int32_t source_y = area->y1;
        if (from_bitmap) {
            image_y = LV_MIN(y + rows, LV_MAX(y, lcd_bitmap_source.bitmap_y1));
            const int32_t end = LV_MIN(y + rows, lcd_bitmap_source.bitmap_y2 + 1);
            image_rows = LV_MAX(0, end - image_y);
            const int32_t top_rows = image_y - y;
            memset(dst, 0, top_rows * row_bytes);
            memset(dst + (top_rows + image_rows) * row_bytes, 0, (rows - top_rows - image_rows) * row_bytes);
            source = lcd_bitmap_source.pixels;
            source_y = lcd_bitmap_source.bitmap_y1;
            source_x = (area->x1 - cached_area->x1) * sizeof(uint16_t);
        }
        if (image_rows > 0) {
            uint8_t *image_dst = dst + (image_y - y) * row_bytes;
            source += (image_y - source_y) * src_stride + source_x;
            if (src_stride == row_bytes) {
                lcd_copy_rgb565(image_dst, source, row_bytes * image_rows);
            } else {
                for (int32_t row = 0; row < image_rows; ++row) {
                    lcd_copy_rgb565(image_dst + row * row_bytes, source + row * src_stride, row_bytes);
                }
            }
        }
        lcd_transfer_stats.prepare_us += (uint32_t)(esp_timer_get_time() - start_us);

        if (lcd_dma.in_flight) {
            start_us = esp_timer_get_time();
            const BaseType_t finished = xSemaphoreTake(lcd_dma.done, pdMS_TO_TICKS(100));
            lcd_transfer_stats.wait_us += (uint32_t)(esp_timer_get_time() - start_us);
            if (finished != pdTRUE) {
                // Keep the busy buffer reserved until the callback arrives.
                ESP_LOGE(TAG, "LCD color transfer timed out");
                break;
            }
            lcd_dma.in_flight = false;
        }

        start_us = esp_timer_get_time();
        const esp_err_t err = esp_lcd_panel_draw_bitmap(panel_handle, area->x1, y,
                                                        area->x2 + 1, y + rows, dst);
        lcd_transfer_stats.submit_us += (uint32_t)(esp_timer_get_time() - start_us);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "LCD strip submission failed: %s", esp_err_to_name(err));
            break;
        }
        lcd_transfer_stats.strips++;
        if (from_bitmap) {
            lcd_transfer_stats.bitmap_pixels += width * (uint32_t)image_rows;
            lcd_transfer_stats.bitmap_background_pixels += width * (uint32_t)(rows - image_rows);
        }
        lcd_dma.in_flight = true;
        lcd_dma.next ^= 1;
        y += rows;
    }

    // DMA only owns the internal strip. LVGL may reuse its PSRAM draw buffer.
    lv_display_flush_ready(disp);
}

static bool lcd_enable_staging(lv_display_t *disp, size_t strip_bytes)
{
    if (strip_bytes < 2 * BSP_LCD_H_RES * sizeof(uint16_t)) {
        return false;
    }
    const uint32_t caps = MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT;
    lcd_dma.strip[0] = heap_caps_aligned_alloc(32, strip_bytes, caps);
    lcd_dma.strip[1] = heap_caps_aligned_alloc(32, strip_bytes, caps);
    lcd_dma.done = xSemaphoreCreateBinary();
    const esp_lcd_panel_io_callbacks_t callbacks = {
        .on_color_trans_done = lcd_color_done_cb,
    };
    if (lcd_dma.strip[0] && lcd_dma.strip[1] && lcd_dma.done &&
        esp_lcd_panel_io_register_event_callbacks(io_handle, &callbacks, lcd_dma.done) == ESP_OK) {
        lcd_dma.strip_bytes = strip_bytes;
        lv_display_set_flush_cb(disp, lcd_flush_with_staging);
        ESP_LOGI(TAG, "LCD DMA pipeline: 2 internal strips of %u bytes", (unsigned int)strip_bytes);
        return true;
    }

    heap_caps_free(lcd_dma.strip[0]);
    heap_caps_free(lcd_dma.strip[1]);
    if (lcd_dma.done != NULL) {
        vSemaphoreDelete(lcd_dma.done);
    }
    lcd_dma.strip[0] = NULL;
    lcd_dma.strip[1] = NULL;
    lcd_dma.done = NULL;
    return false;
}
#else
bool bsp_display_set_bitmap_source(int32_t x, int32_t y, uint32_t width, uint32_t height,
                                   int32_t bitmap_y1, int32_t bitmap_y2,
                                   const uint8_t *pixels, uint32_t stride)
{
    (void)x;
    (void)y;
    (void)width;
    (void)height;
    (void)bitmap_y1;
    (void)bitmap_y2;
    (void)pixels;
    (void)stride;
    return false;
}
#endif

esp_err_t bsp_display_new(const bsp_display_config_t *config, esp_lcd_panel_handle_t *ret_panel, esp_lcd_panel_io_handle_t *ret_io)
{
    esp_err_t ret = ESP_OK;
    assert(config != NULL && config->max_transfer_sz > 0);

    ESP_LOGI(TAG, "Initialize SPI bus");
    const spi_bus_config_t buscfg = CO5300_PANEL_BUS_QSPI_CONFIG(BSP_LCD_PCLK,
                                                                 BSP_LCD_DATA0,
                                                                 BSP_LCD_DATA1,
                                                                 BSP_LCD_DATA2,
                                                                 BSP_LCD_DATA3,
                                                                 config->max_transfer_sz);
    ESP_ERROR_CHECK(spi_bus_initialize(BSP_LCD_SPI_NUM, &buscfg, SPI_DMA_CH_AUTO));

    esp_lcd_panel_io_spi_config_t io_config = CO5300_PANEL_IO_QSPI_CONFIG(BSP_LCD_CS, NULL, NULL);
    io_config.pclk_hz = CONFIG_BSP_LCD_QSPI_CLOCK_MHZ * 1000 * 1000;
    // Stage PSRAM pixels in internal DMA RAM and bound the number of queued copies.
    io_config.flags.psram_dma_direct = 0;
    io_config.trans_queue_depth = 2;
    ESP_LOGI(TAG, "LCD QSPI clock request: %d MHz", CONFIG_BSP_LCD_QSPI_CLOCK_MHZ);
    ESP_LOGI(TAG, "LCD DMA: internal staging, queue depth=%u", (unsigned int)io_config.trans_queue_depth);

    co5300_vendor_config_t vendor_config = {
        .init_cmds = lcd_init_cmds,
        .init_cmds_size = sizeof(lcd_init_cmds) / sizeof(lcd_init_cmds[0]),
        .flags = {
            .use_qspi_interface = 1,
        },
    };
    ESP_ERROR_CHECK(esp_lcd_new_panel_io_spi((esp_lcd_spi_bus_handle_t)BSP_LCD_SPI_NUM, &io_config, &io_handle));
    const esp_lcd_panel_dev_config_t panel_config = {
        .reset_gpio_num = BSP_LCD_RST,
        .rgb_ele_order = LCD_RGB_ELEMENT_ORDER_RGB,
        .bits_per_pixel = BSP_LCD_BITS_PER_PIXEL,
        .vendor_config = &vendor_config,
    };
    ESP_ERROR_CHECK(esp_lcd_new_panel_co5300(io_handle, &panel_config, &panel_handle));
    esp_lcd_panel_reset(panel_handle);
    esp_lcd_panel_init(panel_handle);
    esp_lcd_panel_set_gap(panel_handle, 0x16, 0);
    esp_lcd_panel_disp_on_off(panel_handle, true);

    if (ret_panel)
    {
        *ret_panel = panel_handle;
    }
    if (ret_io)
    {
        *ret_io = io_handle;
    }
    return ret;
}

esp_err_t bsp_touch_new(const bsp_touch_config_t *config, esp_lcd_touch_handle_t *ret_touch)
{
    /* Initilize I2C */
    BSP_ERROR_CHECK_RETURN_ERR(bsp_i2c_init());

    /* Initialize touch */
    const esp_lcd_touch_config_t tp_cfg = {
        .x_max = BSP_LCD_H_RES,
        .y_max = BSP_LCD_V_RES,
        .rst_gpio_num = BSP_LCD_TOUCH_RST,
        .int_gpio_num = BSP_LCD_TOUCH_INT,
        .levels = {
            .reset = 0,
            .interrupt = 0,
        },
        .flags = {
            .swap_xy = 0,
            .mirror_x = 0,
            .mirror_y = 0,
        },
    };
    esp_lcd_panel_io_handle_t tp_io_handle = NULL;
    esp_lcd_panel_io_i2c_config_t tp_io_config = ESP_LCD_TOUCH_IO_I2C_FT3168_CONFIG();
    tp_io_config.scl_speed_hz = 100000;
    ESP_RETURN_ON_ERROR(esp_lcd_new_panel_io_i2c(i2c_handle, &tp_io_config, &tp_io_handle), TAG, "");
    return esp_lcd_touch_new_i2c_ft3168(tp_io_handle, &tp_cfg, ret_touch);
}

static lv_display_t *bsp_display_lcd_init(const bsp_display_cfg_t *cfg)
{
    const uint32_t transfer_pixels = cfg->trans_size > 0
                                         ? cfg->trans_size
                                         : BSP_LCD_H_RES * CONFIG_BSP_LCD_RGB_BOUNCE_BUFFER_HEIGHT;
    const bsp_display_config_t disp_config = {
        .max_transfer_sz = transfer_pixels * BSP_LCD_BITS_PER_PIXEL / 8,
    };

    ESP_LOGI(TAG, "LCD transfer: pixels=%lu bytes=%lu",
             (unsigned long)transfer_pixels,
             (unsigned long)disp_config.max_transfer_sz);
    bsp_log_memory("before_lcd_new");
    BSP_ERROR_CHECK_RETURN_NULL(bsp_display_new(&disp_config, &panel_handle, &io_handle));
    bsp_log_memory("after_lcd_new");

    const lvgl_port_display_cfg_t disp_cfg = {
        .io_handle = io_handle,
        .panel_handle = panel_handle,
        .buffer_size = cfg->buffer_size,
        .double_buffer = cfg->double_buffer,
        .trans_size = cfg->trans_size,

        .monochrome = false,
        .hres = BSP_LCD_H_RES,
        .vres = BSP_LCD_V_RES,
#if LVGL_VERSION_MAJOR >= 9
        .color_format = LV_COLOR_FORMAT_RGB565,
#endif

        .rotation = {
            .swap_xy = false,
            .mirror_x = false,
            .mirror_y = false,
        },
        .flags = {
            .sw_rotate = false,
            .buff_dma = cfg->flags.buff_dma,
            .buff_spiram = cfg->flags.buff_spiram,
#if CONFIG_BSP_DISPLAY_LVGL_FULL_REFRESH
            .full_refresh = 1,
#elif CONFIG_BSP_DISPLAY_LVGL_DIRECT_MODE
            .direct_mode = 1,
#endif
#if LVGL_VERSION_MAJOR >= 9
            .swap_bytes = true,
#endif
        }};

    // Install the DMA callback before the LVGL task can issue its first flush.
    lvgl_port_lock(0);
    lv_display_t *disp = lvgl_port_add_disp(&disp_cfg);
    if (!disp)
    {
        lvgl_port_unlock();
        return NULL;
    }

#if LVGL_VERSION_MAJOR >= 9
    lv_display_add_event_cb(disp, rounder_event_cb, LV_EVENT_INVALIDATE_AREA, NULL);
    if (lv_display_get_render_mode(disp) == LV_DISPLAY_RENDER_MODE_PARTIAL &&
        !lcd_enable_staging(disp, disp_config.max_transfer_sz)) {
        ESP_LOGW(TAG, "LCD DMA pipeline unavailable, using standard SPI staging");
    }
#else
    lv_disp_t *disp_v8 = (lv_disp_t *)disp;
    if (disp_v8 && disp_v8->driver) {
        disp_v8->driver->rounder_cb = bsp_lvgl_rounder_cb;
    }
#endif
    lvgl_port_unlock();

    return disp;
}

static lv_indev_t *bsp_display_indev_init(lv_display_t *disp)
{
    esp_err_t err = bsp_touch_new(NULL, &tp);
    if (err != ESP_OK || tp == NULL) {
        ESP_LOGW(TAG, "Touch init failed, continuing without touch: %s", esp_err_to_name(err));
        return NULL;
    }

    /* Add touch input (for selected screen) */
    const lvgl_port_touch_cfg_t touch_cfg = {
        .disp = disp,
        .handle = tp,
    };

    return lvgl_port_add_touch(&touch_cfg);
}

/**********************************************************************************************************
 *
 * Display Function
 *
 **********************************************************************************************************/
lv_display_t *bsp_display_start(void)
{
    bsp_display_cfg_t cfg = {
        .lvgl_port_cfg = ESP_LVGL_PORT_INIT_CONFIG(),
        .buffer_size = BSP_LCD_DRAW_BUFF_SIZE,
        .double_buffer = BSP_LCD_DRAW_BUFF_DOUBLE,
        .flags = {
            .buff_dma = true,
            .buff_spiram = false,
        }};
    return bsp_display_start_with_config(&cfg);
}

lv_display_t *bsp_display_start_with_config(const bsp_display_cfg_t *cfg)
{
    lv_display_t *disp;

    assert(cfg != NULL);
    BSP_ERROR_CHECK_RETURN_NULL(lvgl_port_init(&cfg->lvgl_port_cfg));

    BSP_NULL_CHECK(disp = bsp_display_lcd_init(cfg), NULL);

    disp_indev = bsp_display_indev_init(disp);
    if (disp_indev == NULL) {
        ESP_LOGW(TAG, "Display started without touch input");
    }

    BSP_ERROR_CHECK_RETURN_NULL(bsp_display_brightness_init());

    return disp;
}

lv_indev_t *bsp_display_get_input_dev(void)
{
    return disp_indev;
}

void bsp_display_rotate(lv_display_t *disp, lv_disp_rotation_t rotation)
{
    lv_disp_set_rotation(disp, rotation);
}

bool bsp_display_lock(uint32_t timeout_ms)
{
    return lvgl_port_lock(timeout_ms);
}

void bsp_display_unlock(void)
{
    lvgl_port_unlock();
}
