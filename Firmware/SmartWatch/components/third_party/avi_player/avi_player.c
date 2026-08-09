/*
 * SPDX-FileCopyrightText: 2024 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include <stdio.h>
#include <string.h>
#include <inttypes.h>
#include <stdbool.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/idf_additions.h"
#include "freertos/event_groups.h"
#include "esp_timer.h"
#include "esp_log.h"
#include "esp_err.h"
#include "esp_check.h"
#include "esp_heap_caps.h"
#include "sdkconfig.h"

#include "avifile.h"
#include "avi_player.h"

static const char *TAG = "avi player";

#define EVENT_FPS_TIME_UP     ((1 << 0))
#define EVENT_START_PLAY      ((1 << 1))
#define EVENT_STOP_PLAY       ((1 << 2))
#define EVENT_DEINIT          ((1 << 3))
#define EVENT_DEINIT_DONE     ((1 << 4))
#define EVENT_VIDEO_BUF_READY ((1 << 5))
#define EVENT_AUDIO_BUF_READY ((1 << 6))

#define EVENT_ALL          (EVENT_FPS_TIME_UP | EVENT_START_PLAY | EVENT_STOP_PLAY | EVENT_DEINIT)
#ifndef AVI_IO_DMA_BUFFER_SIZE
#define AVI_IO_DMA_BUFFER_SIZE (1024)
#endif
#define AVI_IO_DMA_BUFFER_MIN_SIZE (512)
#define AVI_SD_READ_LOG_LIMIT 4
#define AVI_STREAM_ID_MASK 0xFFFF0000U
#define AVI_REC_ID _REV(0x72656320)
#define AVI_JUNK_ID _REV(0x4a554e4b)
#define AVI_IDX1_ID _REV(0x69647831)

typedef enum {
    PLAY_FILE,
    PLAY_MEMORY,
} play_mode_t;

typedef enum {
    AVI_PARSER_NONE,
    AVI_PARSER_HEADER,
    AVI_PARSER_DATA,
    AVI_PARSER_END,
} avi_play_state_t;

typedef struct {
    play_mode_t mode;
    union {
        struct {
            uint8_t *data;
            uint32_t size;
            uint32_t read_offset;
        } memory;
        struct {
            FILE *avi_file;
        } file;
    };
    uint8_t *pbuffer;
    uint8_t *io_buffer;
    size_t io_buffer_size;
    uint32_t sd_read_failures;
    uint32_t sd_read_log_count;
    uint32_t str_size;
    avi_play_state_t state;
    avi_typedef AVI_file;
} avi_data_t;

typedef struct {
    EventGroupHandle_t event_group;
    esp_timer_handle_t timer_handle;
    avi_player_config_t config;
    avi_data_t avi_data;
    bool task_uses_caps;
    bool paused;
    uint32_t fps_time_us;
} avi_player_handle_t;

static avi_player_handle_t *s_avi = NULL;

static void avi_log_memory(const char *stage)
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

static void avi_player_free_handle(void)
{
    if (s_avi == NULL) {
        return;
    }
    if (s_avi->avi_data.pbuffer != NULL) {
        free(s_avi->avi_data.pbuffer);
        s_avi->avi_data.pbuffer = NULL;
    }
    if (s_avi->avi_data.io_buffer != NULL) {
        free(s_avi->avi_data.io_buffer);
        s_avi->avi_data.io_buffer = NULL;
    }
    free(s_avi);
    s_avi = NULL;
}

static bool avi_player_alloc_io_buffer(avi_data_t *avi)
{
    avi_log_memory("before_sd_dma_staging_alloc");
    for (size_t size = AVI_IO_DMA_BUFFER_SIZE; size >= AVI_IO_DMA_BUFFER_MIN_SIZE; size /= 2) {
        avi->io_buffer = heap_caps_aligned_alloc(32, size, MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA | MALLOC_CAP_8BIT);
        if (avi->io_buffer != NULL) {
            avi->io_buffer_size = size;
            ESP_LOGI(TAG, "SD IO DMA staging buffer=%u, internal=%u largest_internal=%u psram=%u",
                     (unsigned int)size,
                     (unsigned int)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
                     (unsigned int)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL),
                     (unsigned int)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
            avi_log_memory("after_sd_dma_staging_alloc");
            return true;
        }
    }
    avi_log_memory("sd_dma_staging_alloc_failed");
    return false;
}

static size_t avi_file_read_to_buffer(avi_data_t *avi, uint8_t *dst, size_t len)
{
    size_t total = 0;

    if (avi->io_buffer == NULL || avi->io_buffer_size == 0) {
        return fread(dst, 1, len, avi->file.avi_file);
    }

    while (total < len) {
        size_t chunk = len - total;
        if (chunk > avi->io_buffer_size) {
            chunk = avi->io_buffer_size;
        }

        size_t read_len = fread(avi->io_buffer, 1, chunk, avi->file.avi_file);
        if (read_len == 0) {
            avi->sd_read_failures++;
            if (avi->sd_read_log_count < AVI_SD_READ_LOG_LIMIT) {
                ESP_LOGE(TAG, "SD read returned 0, failures=%"PRIu32" request=%u staging=%u",
                         avi->sd_read_failures,
                         (unsigned int)chunk,
                         (unsigned int)avi->io_buffer_size);
                avi->sd_read_log_count++;
                avi_log_memory("sd_read_zero");
            }
            break;
        }
        memcpy(dst + total, avi->io_buffer, read_len);
        total += read_len;

        if (read_len != chunk) {
            break;
        }
    }

    return total;
}

static bool avi_skip_data(avi_data_t *avi, uint32_t size)
{
    if (avi->mode == PLAY_MEMORY) {
        if (size > (avi->memory.size - avi->memory.read_offset)) {
            ESP_LOGE(TAG, "chunk size %"PRIu32" exceeds available data", size);
            return false;
        }
        avi->memory.read_offset += size;
        return true;
    }

    if (avi->mode == PLAY_FILE) {
        if (fseek(avi->file.avi_file, size, SEEK_CUR) != 0) {
            ESP_LOGE(TAG, "failed to skip chunk size=%"PRIu32"", size);
            return false;
        }
        return true;
    }

    return false;
}

static uint32_t _REV(uint32_t value)
{
    return (value & 0x000000FFU) << 24 | (value & 0x0000FF00U) << 8 |
           (value & 0x00FF0000U) >> 8 | (value & 0xFF000000U) >> 24;
}

static uint32_t read_frame(avi_data_t *avi, uint8_t *buffer, uint32_t length, uint32_t *fourcc)
{
    AVI_CHUNK_HEAD head;

    if (avi->mode == PLAY_MEMORY) {
        if (sizeof(AVI_CHUNK_HEAD) > (avi->memory.size - avi->memory.read_offset)) {
            ESP_LOGE(TAG, "not enough data for chunk head");
            return 0;
        }
        memcpy(&head, avi->memory.data + avi->memory.read_offset, sizeof(AVI_CHUNK_HEAD));
        avi->memory.read_offset += sizeof(AVI_CHUNK_HEAD);
    } else if (avi->mode == PLAY_FILE) {
        size_t read_len = fread(&head, 1, sizeof(AVI_CHUNK_HEAD), avi->file.avi_file);
        if (read_len != sizeof(AVI_CHUNK_HEAD)) {
            ESP_LOGE(TAG, "failed to read chunk head (%u/%u)", (unsigned int)read_len,
                     (unsigned int)sizeof(AVI_CHUNK_HEAD));
            return 0;
        }
    }

    if (head.FourCC) {
        /* handle FourCC if needed */
    }
    *fourcc = head.FourCC;

    if (head.size % 2) {
        head.size++;    /*!< add a byte if size is odd */
    }

    if (head.FourCC == LIST_ID) {
        uint32_t list_type = 0;
        if (avi->mode == PLAY_MEMORY) {
            if (sizeof(uint32_t) > (avi->memory.size - avi->memory.read_offset)) {
                ESP_LOGE(TAG, "not enough data for LIST type");
                return 0;
            }
            memcpy(buffer, avi->memory.data + avi->memory.read_offset, sizeof(uint32_t));
            avi->memory.read_offset += sizeof(uint32_t);
        } else if (avi->mode == PLAY_FILE) {
            size_t read_len = fread(buffer, 1, sizeof(uint32_t), avi->file.avi_file);
            if (read_len != sizeof(uint32_t)) {
                ESP_LOGE(TAG, "failed to read LIST type (%u/%u)", (unsigned int)read_len,
                         (unsigned int)sizeof(uint32_t));
                return 0;
            }
        }
        memcpy(&list_type, buffer, sizeof(list_type));
        if (list_type != AVI_REC_ID && list_type != MOVI_ID) {
            if (head.size < sizeof(uint32_t) ||
                !avi_skip_data(avi, head.size - sizeof(uint32_t))) {
                return 0;
            }
            return head.size;
        }
        return sizeof(uint32_t);
    }

    uint32_t stream_id = head.FourCC & AVI_STREAM_ID_MASK;
    if (stream_id != DC_ID && stream_id != DB_ID && stream_id != WB_ID) {
        if (!avi_skip_data(avi, head.size)) {
            return 0;
        }
        return head.size;
    }

    if (avi->mode == PLAY_MEMORY) {
        if (head.size > (avi->memory.size - avi->memory.read_offset) || length < head.size) {
            ESP_LOGE(TAG, "frame size %"PRIu32" exceeds available data", head.size);
            return 0;
        }
        memcpy(buffer, avi->memory.data + avi->memory.read_offset, head.size);
        avi->memory.read_offset += head.size;
    } else if (avi->mode == PLAY_FILE) {
        if (length < head.size) {
            ESP_LOGE(TAG, "frame size %"PRIu32" exceeds available data", head.size);
            return 0;
        }
        size_t read_len = avi_file_read_to_buffer(avi, buffer, head.size);
        if (read_len != head.size) {
            ESP_LOGE(TAG, "failed to read frame (%u/%"PRIu32")", (unsigned int)read_len, head.size);
            return 0;
        }
    }

    return head.size;
}

static bool is_video_chunk(uint32_t fourcc)
{
    uint32_t stream_id = fourcc & AVI_STREAM_ID_MASK;
    return stream_id == DC_ID || stream_id == DB_ID;
}

static bool is_audio_chunk(uint32_t fourcc)
{
    return (fourcc & AVI_STREAM_ID_MASK) == WB_ID;
}

static bool is_container_or_padding_chunk(uint32_t fourcc, const uint8_t *buffer, uint32_t size)
{
    if (fourcc == LIST_ID && size >= sizeof(uint32_t)) {
        uint32_t list_type = 0;
        memcpy(&list_type, buffer, sizeof(list_type));
        return list_type == AVI_REC_ID || list_type == MOVI_ID;
    }
    return fourcc == AVI_JUNK_ID || fourcc == AVI_IDX1_ID;
}

static esp_err_t avi_player(void)
{
    static size_t BytesRD;
    static uint32_t Strtype;
    uint32_t buffer_size = s_avi->config.buffer_size;
    int ret;

    switch (s_avi->avi_data.state) {
    case AVI_PARSER_HEADER: {
        if (s_avi->avi_data.mode == PLAY_MEMORY) {
            memcpy(s_avi->avi_data.pbuffer, s_avi->avi_data.memory.data, buffer_size);
            BytesRD = buffer_size;
        } else {
            BytesRD = avi_file_read_to_buffer(&s_avi->avi_data, s_avi->avi_data.pbuffer, buffer_size);
            if (BytesRD == 0) {
                ESP_LOGE(TAG, "failed to read AVI header");
                xEventGroupSetBits(s_avi->event_group, EVENT_STOP_PLAY);
                return ESP_FAIL;
            }
        }

        ret = avi_parser(&s_avi->avi_data.AVI_file, s_avi->avi_data.pbuffer, BytesRD);
        if (0 > ret) {
            ESP_LOGE(TAG, "parse failed (%d)", ret);
            xEventGroupSetBits(s_avi->event_group, EVENT_STOP_PLAY);
            return ESP_FAIL;
        }

        /*!< Set the video callback */
        if (s_avi->config.audio_set_clock_cb) {
            s_avi->config.audio_set_clock_cb(
                             s_avi->avi_data.AVI_file.auds_sample_rate,
                             s_avi->avi_data.AVI_file.auds_bits,
                             s_avi->avi_data.AVI_file.auds_channels,
                             s_avi->config.user_data);
        }

        if (s_avi->avi_data.AVI_file.vids_fps == 0) {
            ESP_LOGE(TAG, "Invalid FPS (0), aborting playback");
            xEventGroupSetBits(s_avi->event_group, EVENT_STOP_PLAY);
            return ESP_FAIL;
        }

        s_avi->fps_time_us = 1000 * 1000 / s_avi->avi_data.AVI_file.vids_fps;
        ESP_LOGD(TAG, "vids_fps=%d", s_avi->avi_data.AVI_file.vids_fps);
        s_avi->paused = false;
        esp_timer_start_periodic(s_avi->timer_handle, s_avi->fps_time_us);

        if (s_avi->avi_data.mode == PLAY_MEMORY) {
            s_avi->avi_data.memory.read_offset = s_avi->avi_data.AVI_file.movi_start;
        } else {
            fseek(s_avi->avi_data.file.avi_file, s_avi->avi_data.AVI_file.movi_start, SEEK_SET);
        }

        s_avi->avi_data.state = AVI_PARSER_DATA;
        BytesRD = 0;
    }
    case AVI_PARSER_DATA: {
        /*!< clear event */
        xEventGroupClearBits(s_avi->event_group, EVENT_AUDIO_BUF_READY | EVENT_VIDEO_BUF_READY);
        while (1) {
            s_avi->avi_data.str_size = read_frame(&s_avi->avi_data, s_avi->avi_data.pbuffer, buffer_size, &Strtype);
            ESP_LOGD(TAG, "type=%"PRIu32", size=%"PRIu32"", Strtype, s_avi->avi_data.str_size);
            if (s_avi->avi_data.str_size == 0) {
                ESP_LOGE(TAG, "failed to read AVI frame");
                xEventGroupSetBits(s_avi->event_group, EVENT_STOP_PLAY);
                return ESP_FAIL;
            }
            BytesRD += s_avi->avi_data.str_size + 8;

            if (BytesRD >= s_avi->avi_data.AVI_file.movi_size) {
                ESP_LOGI(TAG, "play end");
                s_avi->avi_data.state = AVI_PARSER_END;
                xEventGroupSetBits(s_avi->event_group, EVENT_STOP_PLAY);
                return ESP_OK;
            }

            if (is_container_or_padding_chunk(Strtype, s_avi->avi_data.pbuffer, s_avi->avi_data.str_size)) {
                ESP_LOGD(TAG, "skip container/padding chunk %"PRIx32" size=%"PRIu32"",
                         Strtype, s_avi->avi_data.str_size);
                continue;
            }

            if (is_video_chunk(Strtype)) { // Display frame
                int64_t fr_end = esp_timer_get_time();
                if (s_avi->config.video_cb) {
                    frame_data_t data = {
                        .data = s_avi->avi_data.pbuffer,
                        .data_bytes = s_avi->avi_data.str_size,
                        .type = FRAME_TYPE_VIDEO,
                        .video_info.width = s_avi->avi_data.AVI_file.vids_width,
                        .video_info.height = s_avi->avi_data.AVI_file.vids_height,
                        .video_info.frame_format = s_avi->avi_data.AVI_file.vids_format,
                    };
                    s_avi->config.video_cb(&data, s_avi->config.user_data);
                }
                xEventGroupSetBits(s_avi->event_group, EVENT_VIDEO_BUF_READY);
                ESP_LOGD(TAG, "Draw %"PRIu32"ms", (uint32_t)((esp_timer_get_time() - fr_end) / 1000));
                break;
            } else if (is_audio_chunk(Strtype)) { // Audio output
                if (s_avi->config.audio_cb) {
                    frame_data_t data = {
                        .data = s_avi->avi_data.pbuffer,
                        .data_bytes = s_avi->avi_data.str_size,
                        .type = FRAME_TYPE_AUDIO,
                        .audio_info.channel = s_avi->avi_data.AVI_file.auds_channels,
                        .audio_info.bits_per_sample = s_avi->avi_data.AVI_file.auds_bits,
                        .audio_info.sample_rate = s_avi->avi_data.AVI_file.auds_sample_rate,
                        .audio_info.format = FORMAT_PCM,
                    };
                    s_avi->config.audio_cb(&data, s_avi->config.user_data);
                }
                xEventGroupSetBits(s_avi->event_group, EVENT_AUDIO_BUF_READY);
            } else {
                ESP_LOGW(TAG, "skip unknown AVI chunk %"PRIx32" size=%"PRIu32"", Strtype,
                         s_avi->avi_data.str_size);
            }
        }
        break;
    }
    case AVI_PARSER_END:
        esp_timer_stop(s_avi->timer_handle);
        if (s_avi->avi_data.mode == PLAY_FILE) {
            fclose(s_avi->avi_data.file.avi_file);
        }

        s_avi->avi_data.state = AVI_PARSER_NONE;
        if (s_avi->config.avi_play_end_cb) {
            s_avi->config.avi_play_end_cb(s_avi->config.user_data);
        }

        break;
    default:
        break;
    }
    return ESP_OK;
}

static void avi_player_task(void *args)
{
    EventBits_t uxBits;
    bool exit = false;
    while (!exit) {
        uxBits = xEventGroupWaitBits(s_avi->event_group, EVENT_ALL, pdTRUE, pdFALSE, portMAX_DELAY);
        if (uxBits & EVENT_STOP_PLAY) {
            s_avi->avi_data.state = AVI_PARSER_END;
            esp_err_t ret = avi_player();
            if (ret != ESP_OK) {
                ESP_LOGI(TAG, "AVI Perse failed");
            }
        }

        if (uxBits & EVENT_START_PLAY) {
            s_avi->avi_data.state = AVI_PARSER_HEADER;
            esp_err_t ret = avi_player();
            if (ret != ESP_OK) {
                ESP_LOGI(TAG, "AVI Perse failed");
            }
        }

        if (uxBits & EVENT_FPS_TIME_UP) {
            if (s_avi->paused) {
                continue;
            }
            esp_err_t ret = avi_player();
            if (ret != ESP_OK) {
                ESP_LOGI(TAG, "AVI Perse failed");
            }
        }

        if (uxBits & EVENT_DEINIT) {
            exit = true;
            break;
        }

    }
    bool task_uses_caps = s_avi ? s_avi->task_uses_caps : false;
    EventGroupHandle_t event_group = s_avi ? s_avi->event_group : NULL;
    if (event_group != NULL) {
        xEventGroupSetBits(event_group, EVENT_DEINIT_DONE);
    }
    if (task_uses_caps) {
        vTaskDeleteWithCaps(NULL);
    }
    vTaskDelete(NULL);
}

esp_err_t avi_player_get_video_buffer(void **buffer, size_t *buffer_size, video_frame_info_t *info, TickType_t ticks_to_wait)
{
    ESP_RETURN_ON_FALSE(buffer != NULL, ESP_ERR_INVALID_ARG, TAG, "buffer can’t be NULL");
    ESP_RETURN_ON_FALSE(info != NULL, ESP_ERR_INVALID_ARG, TAG, "info can’t be NULL");
    ESP_RETURN_ON_FALSE(buffer_size != NULL, ESP_ERR_INVALID_ARG, TAG, "buffer_size can’t be 0");

    /*!< Get the EVENT_VIDEO_BUF_READY */
    EventBits_t uxBits = xEventGroupWaitBits(s_avi->event_group, EVENT_VIDEO_BUF_READY, pdTRUE, pdFALSE, ticks_to_wait);
    if (!(uxBits & EVENT_VIDEO_BUF_READY)) {
        return ESP_ERR_TIMEOUT;
    }

    if (*buffer_size < s_avi->avi_data.str_size) {
        ESP_LOGE(TAG, "buffer size is too small");
        return ESP_ERR_NO_MEM;
    }

    memcpy(*buffer, s_avi->avi_data.pbuffer, s_avi->avi_data.str_size);
    *buffer_size = s_avi->avi_data.str_size;
    info->width = s_avi->avi_data.AVI_file.vids_width;
    info->height = s_avi->avi_data.AVI_file.vids_height;
    info->frame_format = s_avi->avi_data.AVI_file.vids_format;
    return ESP_OK;
}

esp_err_t avi_player_get_audio_buffer(void **buffer, size_t *buffer_size, audio_frame_info_t *info, TickType_t ticks_to_wait)
{
    ESP_RETURN_ON_FALSE(buffer != NULL, ESP_ERR_INVALID_ARG, TAG, "buffer can’t be NULL");
    ESP_RETURN_ON_FALSE(info != NULL, ESP_ERR_INVALID_ARG, TAG, "info can’t be NULL");
    ESP_RETURN_ON_FALSE(buffer_size != NULL, ESP_ERR_INVALID_ARG, TAG, "buffer_size can’t be 0");

    /*!< Get the EVENT_AUDIO_BUF_READY */
    EventBits_t uxBits = xEventGroupWaitBits(s_avi->event_group, EVENT_AUDIO_BUF_READY, pdTRUE, pdFALSE, ticks_to_wait);
    if (!(uxBits & EVENT_AUDIO_BUF_READY)) {
        return ESP_ERR_TIMEOUT;
    }

    if (*buffer_size < s_avi->avi_data.str_size) {
        ESP_LOGE(TAG, "buffer size is too small");
        return ESP_ERR_NO_MEM;
    }

    memcpy(*buffer, s_avi->avi_data.pbuffer, s_avi->avi_data.str_size);
    *buffer_size = s_avi->avi_data.str_size;
    info->channel = s_avi->avi_data.AVI_file.auds_channels;
    info->bits_per_sample = s_avi->avi_data.AVI_file.auds_bits;
    info->sample_rate = s_avi->avi_data.AVI_file.auds_sample_rate;
    info->format = FORMAT_PCM;
    return ESP_OK;
}

esp_err_t avi_player_play_from_memory(uint8_t *avi_data, size_t avi_size)
{
    ESP_RETURN_ON_FALSE(s_avi->avi_data.state == AVI_PARSER_NONE, ESP_ERR_INVALID_STATE, TAG, "AVI player not ready");
    s_avi->avi_data.mode = PLAY_MEMORY;
    s_avi->avi_data.memory.data = avi_data;
    s_avi->avi_data.memory.size = avi_size;
    s_avi->avi_data.memory.read_offset = 0;
    xEventGroupSetBits(s_avi->event_group, EVENT_START_PLAY);
    return ESP_OK;
}

esp_err_t avi_player_play_from_file(const char *filename)
{
    ESP_RETURN_ON_FALSE(s_avi->avi_data.state == AVI_PARSER_NONE, ESP_ERR_INVALID_STATE, TAG, "AVI player not ready");

    s_avi->avi_data.mode = PLAY_FILE;
    s_avi->avi_data.file.avi_file = fopen(filename, "rb");
    if (s_avi->avi_data.file.avi_file == NULL) {
        ESP_LOGE(TAG, "Cannot open %s", filename);
        return ESP_FAIL;
    }
    setvbuf(s_avi->avi_data.file.avi_file, NULL, _IONBF, 0);
    xEventGroupSetBits(s_avi->event_group, EVENT_START_PLAY);
    return ESP_OK;
}

esp_err_t avi_player_play_stop(void)
{
    ESP_RETURN_ON_FALSE(s_avi->avi_data.state == AVI_PARSER_HEADER || s_avi->avi_data.state == AVI_PARSER_DATA,
                        ESP_ERR_INVALID_STATE, TAG, "AVI player not playing");
    s_avi->paused = false;
    xEventGroupSetBits(s_avi->event_group, EVENT_STOP_PLAY);
    return ESP_OK;
}

esp_err_t avi_player_pause(void)
{
    ESP_RETURN_ON_FALSE(s_avi != NULL, ESP_ERR_INVALID_STATE, TAG, "AVI player not initialized");
    ESP_RETURN_ON_FALSE(s_avi->avi_data.state == AVI_PARSER_HEADER || s_avi->avi_data.state == AVI_PARSER_DATA,
                        ESP_ERR_INVALID_STATE, TAG, "AVI player not playing");
    if (s_avi->paused) {
        return ESP_OK;
    }
    s_avi->paused = true;
    esp_timer_stop(s_avi->timer_handle);
    return ESP_OK;
}

esp_err_t avi_player_resume(void)
{
    ESP_RETURN_ON_FALSE(s_avi != NULL, ESP_ERR_INVALID_STATE, TAG, "AVI player not initialized");
    ESP_RETURN_ON_FALSE(s_avi->avi_data.state == AVI_PARSER_HEADER || s_avi->avi_data.state == AVI_PARSER_DATA,
                        ESP_ERR_INVALID_STATE, TAG, "AVI player not playing");
    if (!s_avi->paused) {
        return ESP_OK;
    }
    if (s_avi->fps_time_us == 0 && s_avi->avi_data.AVI_file.vids_fps > 0) {
        s_avi->fps_time_us = 1000 * 1000 / s_avi->avi_data.AVI_file.vids_fps;
    }
    if (s_avi->fps_time_us > 0) {
        esp_err_t err = esp_timer_start_periodic(s_avi->timer_handle, s_avi->fps_time_us);
        if (err != ESP_OK) {
            return err;
        }
    }
    s_avi->paused = false;
    /* Do not wait one complete frame period after the user presses Play. */
    xEventGroupSetBits(s_avi->event_group, EVENT_FPS_TIME_UP);
    return ESP_OK;
}

static void esp_timer_cb(void *arg)
{
    /*!< Give the Event */
    xEventGroupSetBits(s_avi->event_group, EVENT_FPS_TIME_UP);
}

esp_err_t avi_player_init(avi_player_config_t config)
{
    ESP_LOGI(TAG, "AVI Player Version: %d.%d.%d", AVI_PLAYER_VER_MAJOR, AVI_PLAYER_VER_MINOR, AVI_PLAYER_VER_PATCH);
    ESP_RETURN_ON_FALSE(s_avi == NULL, ESP_ERR_INVALID_STATE, TAG, "avi player already initialized");
    avi_log_memory("before_avi_handle_alloc");
    s_avi = (avi_player_handle_t *)heap_caps_calloc(1, sizeof(avi_player_handle_t),
                                                    MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (s_avi == NULL) {
        s_avi = (avi_player_handle_t *)calloc(1, sizeof(avi_player_handle_t));
    }
    ESP_RETURN_ON_FALSE(s_avi != NULL, ESP_ERR_NO_MEM, TAG, "Cannot alloc memory for player handle");
    s_avi->config = config;

    if (s_avi->config.buffer_size == 0) {
        s_avi->config.buffer_size = 20 * 1024;
    }
    if (s_avi->config.priority == 0) {
        s_avi->config.priority = 5;
    }

    s_avi->avi_data.pbuffer = heap_caps_malloc(s_avi->config.buffer_size,
                                               MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (s_avi->avi_data.pbuffer == NULL) {
        s_avi->avi_data.pbuffer = heap_caps_malloc(s_avi->config.buffer_size, MALLOC_CAP_8BIT);
    }
    if (s_avi->avi_data.pbuffer == NULL) {
        ESP_LOGE(TAG, "Cannot alloc memory for player");
        avi_player_free_handle();
        return ESP_ERR_NO_MEM;
    }
    avi_log_memory("after_avi_frame_buffer_alloc");

    if (!avi_player_alloc_io_buffer(&s_avi->avi_data)) {
        ESP_LOGE(TAG, "Cannot alloc SD IO DMA buffer, internal=%u largest_internal=%u psram=%u",
                 (unsigned int)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
                 (unsigned int)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL),
                 (unsigned int)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
        avi_player_free_handle();
        return ESP_ERR_NO_MEM;
    }

    esp_timer_create_args_t timer = {0};
    timer.arg = NULL;
    timer.callback = esp_timer_cb;
    timer.dispatch_method = ESP_TIMER_TASK;
    timer.name = "avi_player_timer";
    s_avi->event_group = xEventGroupCreate();
    if (s_avi->event_group == NULL) {
        ESP_LOGE(TAG, "Cannot create event group");
        avi_player_free_handle();
        return ESP_ERR_NO_MEM;
    }

    esp_err_t err = esp_timer_create(&timer, &s_avi->timer_handle);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Cannot create timer: %s", esp_err_to_name(err));
        vEventGroupDelete(s_avi->event_group);
        avi_player_free_handle();
        return err;
    }

    BaseType_t task_ok = xTaskCreatePinnedToCore(avi_player_task, "avi_player", 4096, NULL,
                                                 s_avi->config.priority, NULL, s_avi->config.coreID);
    if (task_ok != pdPASS) {
        ESP_LOGE(TAG, "Cannot create AVI player task, free 8bit=%u, internal=%u, psram=%u",
                 (unsigned int)heap_caps_get_free_size(MALLOC_CAP_8BIT),
                 (unsigned int)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
                 (unsigned int)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
        esp_timer_delete(s_avi->timer_handle);
        vEventGroupDelete(s_avi->event_group);
        avi_player_free_handle();
        return ESP_ERR_NO_MEM;
    }
    avi_log_memory("after_avi_player_init");
    return ESP_OK;
}

esp_err_t avi_player_deinit(void)
{
    if (s_avi == NULL) {
        return ESP_FAIL;
    }

    xEventGroupSetBits(s_avi->event_group, EVENT_DEINIT);
    EventBits_t uxBits = xEventGroupWaitBits(s_avi->event_group, EVENT_DEINIT_DONE, pdTRUE, pdTRUE, pdMS_TO_TICKS(1000));
    if (!(uxBits & EVENT_DEINIT_DONE)) {
        ESP_LOGE(TAG, "AVI player deinit timeout");
        return ESP_ERR_TIMEOUT;
    }

    if (s_avi->timer_handle != NULL) {
        esp_timer_stop(s_avi->timer_handle);
        esp_timer_delete(s_avi->timer_handle);
    }

    if (s_avi->event_group != NULL) {
        vEventGroupDelete(s_avi->event_group);
        s_avi->event_group = NULL;
    }

    ESP_LOGI(TAG, "AVI stats: sd_read_failures=%"PRIu32" staging=%u",
             s_avi->avi_data.sd_read_failures,
             (unsigned int)s_avi->avi_data.io_buffer_size);
    avi_log_memory("before_avi_free");
    avi_player_free_handle();
    avi_log_memory("after_avi_free");
    return ESP_OK;
}
