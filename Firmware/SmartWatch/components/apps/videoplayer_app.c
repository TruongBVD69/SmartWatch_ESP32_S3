#include "videoplayer_app.h"

#include <dirent.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "app_manager.h"
#include "esp_log.h"
#include "esp_err.h"
#include "esp_attr.h"
#include "esp_timer.h"
#include "sdkconfig.h"
#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "freertos/queue.h"
#include "freertos/stream_buffer.h"
#include "lvgl.h"
#include "src/misc/cache/instance/lv_image_cache.h"
#include "screen_manager.h"
#include "session_manager.h"
#include "ui_manager.h"
#include "ui_sound.h"
#include "audio_service.h"
#include "media_sync_service.h"
#include "storage_service.h"
#include "youtube_service.h"

#include "storage_manager.h"
#include "esp_heap_caps.h"
#include "esp_jpeg_dec.h"
#include "avi_player.h"
#include "avi_def.h"

#define MAX_VIDEO_FILES 32
#define DISP_WIDTH 320
#define DISP_HEIGHT 200
#define AVI_PLAYER_BUFFER_SIZE (60 * 1024)
#define AVI_PLAY_TASK_STACK_SIZE 4096
#define VIDEO_TARGET_FPS 30
#define VIDEO_PROGRESS_UPDATE_MS 250
#define VIDEO_DECODE_ERROR_LOG_LIMIT 5
#define VIDEO_MEDIA_CORE 1
#define VIDEO_MEDIA_PRIORITY 7
#define VIDEO_DECODE_CORE 1
#define VIDEO_DECODE_PRIORITY 5
#define VIDEO_DECODE_TASK_STACK_SIZE 4096
#define VIDEO_FRAME_QUEUE_DEPTH 3
#define VIDEO_SCAN_CORE 1
#define VIDEO_SCAN_PRIORITY 3
#define VIDEO_AUDIO_CORE 0
#define VIDEO_AUDIO_PRIORITY 4
#define VIDEO_AUDIO_BUFFER_SIZE (48 * 1024)
#define VIDEO_AUDIO_CHUNK_SIZE 1024
#define VIDEO_AUDIO_PREBUFFER_BYTES 12288
#define VIDEO_AUDIO_LOW_WATER_BYTES 2048
#define VIDEO_AUDIO_SEND_TIMEOUT_MS 12
#define VIDEO_AUDIO_MIN_INTERNAL_FREE (10 * 1024)
#define VIDEO_AUDIO_MIN_LARGEST_INTERNAL (3 * 1024)
#define VIDEO_FRAME_PERIOD_US 33333
#define VIDEO_PERF_REPORT_US 2000000
#define VIDEO_MAX_LATE_FRAMES 4
/* CONFIG_FREERTOS_HZ is 100, therefore waits below 10 ms round down to zero.
 * A zero-tick delay only yields to equal/higher-priority tasks and can starve
 * the idle task until the watchdog resets the device. */
#define VIDEO_TASK_POLL_TICKS ((TickType_t)1)

#define VIDEOPLAYER_SCREEN_WIDTH 410
#define VIDEOPLAYER_SCREEN_HEIGHT 502
#define VIDEOPLAYER_SIDE_PADDING 14
#define VIDEOPLAYER_TOP_PADDING 62
#define VIDEOPLAYER_BOTTOM_PADDING 16
#define VIDEOPLAYER_CONTAINER_WIDTH (VIDEOPLAYER_SCREEN_WIDTH - (VIDEOPLAYER_SIDE_PADDING * 2))
#define VIDEOPLAYER_CONTAINER_HEIGHT \
    (VIDEOPLAYER_SCREEN_HEIGHT - VIDEOPLAYER_TOP_PADDING - VIDEOPLAYER_BOTTOM_PADDING)

LV_FONT_DECLARE(ui_font_Title);
LV_FONT_DECLARE(ui_font_Subtitle);
LV_FONT_DECLARE(ui_font_vietnamese_18);
LV_FONT_DECLARE(lv_font_montserrat_14);
LV_FONT_DECLARE(lv_font_montserrat_32);

static lv_obj_t *screen;
static lv_obj_t *list_container;
static lv_obj_t *scroll_container;
static lv_obj_t *playback_container;
static lv_obj_t *canvas;
static lv_obj_t *playback_title_label;
static lv_obj_t *youtube_spinner;
static atomic_bool youtube_worker_busy;
static lv_obj_t *video_sync_status_label;
static lv_obj_t *youtube_status;

static lv_color_t *canvas_buf[2] = {NULL};
static int current_buf_idx = 0;
static jpeg_dec_handle_t jpeg_handle = NULL;
static bool jpeg_decoder_memory_logged = false;

typedef struct {
    uint8_t *data;
    size_t data_capacity;
    size_t data_bytes;
    uint32_t frame_no;
    video_frame_info_t info;
} video_frame_slot_t;

static video_frame_slot_t video_frame_slots[VIDEO_FRAME_QUEUE_DEPTH];
static QueueHandle_t video_frame_free_queue = NULL;
static QueueHandle_t video_frame_ready_queue = NULL;
static TaskHandle_t video_decode_task_handle = NULL;
static volatile bool video_decode_running = false;
static bool video_frame_queues_use_caps = false;

EXT_RAM_BSS_ATTR static char video_files[MAX_VIDEO_FILES][512];
EXT_RAM_BSS_ATTR static char video_titles[MAX_VIDEO_FILES][192];
static int video_file_count = 0;

static volatile bool is_playing = false;
static volatile bool loop_playback = false;
static TaskHandle_t play_task_handle = NULL;
static volatile bool play_task_uses_caps = false;
EXT_RAM_BSS_ATTR static char playing_file_path[512];
EXT_RAM_BSS_ATTR static char playing_title[YOUTUBE_TITLE_MAX];
static bool youtube_playback;
static atomic_uint youtube_seek_request = UINT32_MAX;
static atomic_bool youtube_high_quality;
static bool youtube_slider_dragging;
static uint32_t youtube_clock_origin_frame;
static lv_obj_t *youtube_quality_button;
static lv_obj_t *youtube_quality_label;

static volatile bool is_paused = false;
static volatile bool restart_requested = false;
static volatile int skip_frames = 0;
static lv_obj_t *play_pause_btn_label = NULL;
static float current_volume_percent = 75.0f;
static lv_obj_t *volume_osd_label = NULL;
static lv_timer_t *volume_osd_timer = NULL;

static lv_obj_t *video_progress_bar = NULL;
static lv_obj_t *time_elapsed_label = NULL;
static lv_obj_t *time_total_label = NULL;
static uint32_t video_total_frames = 0;
static uint32_t video_fps = 30;
static volatile uint32_t current_frame = 0;
static volatile uint32_t rendered_frame_count = 0;
static volatile uint32_t displayed_frame_count = 0;
static volatile uint32_t dropped_frame_count = 0;
static volatile uint32_t decoded_frame_count = 0;
static volatile bool videoplayer_active = false;
static volatile bool videoplayer_exiting = false;
static volatile bool video_scan_in_progress = false;
static volatile bool video_rescan_requested = false;
static uint32_t video_render_stride = 1;
static uint32_t last_progress_update_ms = 0;
static StreamBufferHandle_t audio_stream = NULL;
static StaticStreamBuffer_t audio_stream_control;
static uint8_t *audio_stream_storage;
static TaskHandle_t audio_stream_task_handle = NULL;
static volatile bool audio_stream_running = false;
static volatile bool audio_stream_stopping = false;
static volatile bool audio_resume_fast_start = false;
static volatile bool video_audio_enabled = false;
static volatile bool video_audio_payload_started = false;
static volatile uint32_t audio_drop_count = 0;
static int64_t video_start_us = 0;
static int64_t pause_started_us = 0;
static int64_t video_last_perf_report_us = 0;

static const char *TAG = "videoplayer_app";
static uint32_t video_decode_error_logs = 0;

static esp_err_t init_jpeg_decoder(void);
static void deinit_jpeg_decoder(void);
static void update_playback_progress(uint32_t now_ms);
static void youtube_play_task(void *arg);

static void video_log_memory(const char *stage)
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

static uint32_t video_display_frame_period_us(void)
{
    uint32_t fps = video_fps > 0 ? video_fps : VIDEO_TARGET_FPS;
    uint32_t period = 1000000U / fps;
    if (period < VIDEO_FRAME_PERIOD_US) {
        period = VIDEO_FRAME_PERIOD_US;
    }
    if (video_render_stride > 1) {
        period *= video_render_stride;
    }
    return period;
}

static uint32_t video_source_frame_period_us(void)
{
    uint32_t fps = video_fps > 0 ? video_fps : VIDEO_TARGET_FPS;
    uint32_t period = 1000000U / fps;
    return period > 0 ? period : VIDEO_FRAME_PERIOD_US;
}

static void video_perf_maybe_report(void)
{
    int64_t now_us = esp_timer_get_time();
    if (video_last_perf_report_us == 0) {
        video_last_perf_report_us = now_us;
        return;
    }
    if (now_us - video_last_perf_report_us < VIDEO_PERF_REPORT_US) {
        return;
    }
    video_last_perf_report_us = now_us;
    size_t audio_used = audio_stream ? xStreamBufferBytesAvailable(audio_stream) : 0;
    size_t audio_free = audio_stream ? xStreamBufferSpacesAvailable(audio_stream) : 0;
    ESP_LOGI(TAG,
             "Video perf: in=%"PRIu32" decoded=%"PRIu32" displayed=%"PRIu32" dropped=%"PRIu32
             " audio_drop=%"PRIu32" audio=%d audio_buf=%u/%u dma=%u largest_dma=%u",
             current_frame,
             decoded_frame_count,
             displayed_frame_count,
             dropped_frame_count,
             audio_drop_count,
             video_audio_enabled ? 1 : 0,
             (unsigned int)audio_used,
             (unsigned int)(audio_used + audio_free),
             (unsigned int)heap_caps_get_free_size(MALLOC_CAP_DMA),
             (unsigned int)heap_caps_get_largest_free_block(MALLOC_CAP_DMA));
}

static void video_audio_task(void *arg)
{
    (void)arg;
    uint8_t chunk[VIDEO_AUDIO_CHUNK_SIZE];
    bool primed = false;
    bool fast_resume = false;

    while (audio_stream_running) {
        if (is_paused && loop_playback) {
            vTaskDelay(VIDEO_TASK_POLL_TICKS);
            continue;
        }

        if (audio_resume_fast_start) {
            /* Audio already buffered before pause can be played immediately.
             * If the buffer is empty, consume the first chunk that arrives
             * instead of rebuilding the full startup prebuffer. */
            audio_resume_fast_start = false;
            fast_resume = true;
            primed = true;
        }

        if (!primed && audio_stream &&
            xStreamBufferBytesAvailable(audio_stream) < VIDEO_AUDIO_PREBUFFER_BYTES) {
            vTaskDelay(VIDEO_TASK_POLL_TICKS);
            continue;
        }
        primed = true;

        size_t read_len = 0;
        if (audio_stream) {
            read_len = xStreamBufferReceive(audio_stream, chunk, sizeof(chunk), pdMS_TO_TICKS(20));
        }
        if (read_len == 0) {
            primed = fast_resume;
            continue;
        }
        fast_resume = false;

        esp_err_t err = audio_service_write(chunk, read_len);
        if (err != ESP_OK && loop_playback) {
            ESP_LOGW(TAG, "Video audio write failed: %s", esp_err_to_name(err));
            vTaskDelay(pdMS_TO_TICKS(10));
        }
    }

    audio_stream_task_handle = NULL;
    vTaskDelete(NULL);
}

static void video_audio_stream_stop(void)
{
    if (audio_stream_stopping) {
        return;
    }
    audio_stream_stopping = true;

    audio_stream_running = false;
    audio_resume_fast_start = false;
    for (int i = 0; i < 50 && audio_stream_task_handle != NULL; i++) {
        vTaskDelay(VIDEO_TASK_POLL_TICKS);
    }
    if (audio_stream_task_handle == NULL && audio_stream != NULL) {
        vStreamBufferDelete(audio_stream);
        audio_stream = NULL;
        heap_caps_free(audio_stream_storage);
        audio_stream_storage = NULL;
    } else if (audio_stream_task_handle != NULL) {
        ESP_LOGW(TAG, "Video audio worker still stopping");
    }
    video_audio_enabled = false;
    audio_stream_stopping = false;
}

static esp_err_t video_audio_stream_start(void)
{
    video_audio_stream_stop();
    if (audio_stream != NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    audio_drop_count = 0;
    video_audio_payload_started = false;
    audio_resume_fast_start = false;

    // The extra byte is the stream buffer's empty/full sentinel.
    audio_stream_storage = heap_caps_malloc(VIDEO_AUDIO_BUFFER_SIZE + 1, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (audio_stream_storage == NULL) {
        ESP_LOGW(TAG, "Video audio PCM allocation failed in PSRAM");
        return ESP_ERR_NO_MEM;
    }
    audio_stream = xStreamBufferCreateStatic(VIDEO_AUDIO_BUFFER_SIZE + 1, VIDEO_AUDIO_CHUNK_SIZE,
                                              audio_stream_storage, &audio_stream_control);
    if (audio_stream == NULL) {
        heap_caps_free(audio_stream_storage);
        audio_stream_storage = NULL;
        return ESP_ERR_NO_MEM;
    }

    audio_stream_running = true;
    BaseType_t ok = xTaskCreatePinnedToCore(video_audio_task, "video_audio", 3072, NULL,
                                            VIDEO_AUDIO_PRIORITY, &audio_stream_task_handle,
                                            VIDEO_AUDIO_CORE);
    if (ok != pdPASS) {
        audio_stream_running = false;
        vStreamBufferDelete(audio_stream);
        audio_stream = NULL;
        heap_caps_free(audio_stream_storage);
        audio_stream_storage = NULL;
        ESP_LOGW(TAG, "Video audio worker allocation failed: largest_internal=%u",
                 (unsigned int)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

static void video_audio_stream_write(const uint8_t *data, size_t len)
{
    if (!audio_stream || !audio_stream_running || data == NULL || len == 0) {
        return;
    }

    size_t sent = xStreamBufferSend(audio_stream, data, len,
                                    pdMS_TO_TICKS(VIDEO_AUDIO_SEND_TIMEOUT_MS));
    if (sent < len) {
        audio_drop_count += (uint32_t)(len - sent);
    }
}

static void set_playback_message(const char *message)
{
    if (playback_title_label && ui_manager_lock(1000)) {
        lv_label_set_text(playback_title_label, message);
        ui_manager_unlock();
    }
}

static void rotate_loading_arc(void *obj, int32_t angle)
{
    lv_arc_set_rotation(obj, angle);
}

static void youtube_set_loading(lv_obj_t *arc, bool show)
{
    lv_anim_delete(arc, NULL);
    if (!show) {
        lv_obj_add_flag(arc, LV_OBJ_FLAG_HIDDEN);
        return;
    }
    lv_obj_remove_flag(arc, LV_OBJ_FLAG_HIDDEN);
    lv_anim_t spin;
    lv_anim_init(&spin);
    lv_anim_set_var(&spin, arc);
    lv_anim_set_exec_cb(&spin, rotate_loading_arc);
    lv_anim_set_values(&spin, 0, 360);
    lv_anim_set_duration(&spin, 950);
    lv_anim_set_repeat_count(&spin, LV_ANIM_REPEAT_INFINITE);
    lv_anim_start(&spin);
}

static lv_obj_t *youtube_loading_arc(lv_obj_t *parent)
{
    lv_obj_t *arc = lv_arc_create(parent);
    lv_obj_set_size(arc, 48, 48);
    lv_obj_remove_style_all(arc);
    lv_obj_set_style_bg_color(arc, lv_color_hex(0x111114), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(arc, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_radius(arc, LV_RADIUS_CIRCLE, LV_PART_MAIN);
    lv_obj_set_style_pad_all(arc, 8, LV_PART_MAIN);
    lv_obj_set_style_arc_opa(arc, LV_OPA_TRANSP, LV_PART_MAIN);
    lv_obj_set_style_arc_width(arc, 4, LV_PART_INDICATOR);
    lv_obj_set_style_arc_opa(arc, LV_OPA_COVER, LV_PART_INDICATOR);
    lv_obj_set_style_arc_color(arc, lv_color_hex(0xFF575F), LV_PART_INDICATOR);
    lv_obj_set_style_arc_rounded(arc, true, LV_PART_INDICATOR);
    lv_arc_set_bg_angles(arc, 0, 360);
    lv_arc_set_angles(arc, 0, 85);
    lv_obj_remove_flag(arc, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(arc, LV_OBJ_FLAG_HIDDEN);
    return arc;
}

static void youtube_show_buffering(bool show)
{
    youtube_set_loading(youtube_spinner, show);
}

static void log_decode_error(const char *message)
{
    if (video_decode_error_logs < VIDEO_DECODE_ERROR_LOG_LIMIT) {
        ESP_LOGE(TAG, "%s", message);
        video_decode_error_logs++;
    }
}

static void show_video_time(lv_obj_t *label, unsigned seconds)
{
    if (seconds >= 3600) {
        lv_label_set_text_fmt(label, "%u:%02u:%02u", seconds / 3600, (seconds / 60) % 60, seconds % 60);
    } else {
        lv_label_set_text_fmt(label, "%02u:%02u", seconds / 60, seconds % 60);
    }
}

static void update_playback_progress(uint32_t now_ms)
{
    if (youtube_playback && (youtube_slider_dragging ||
        atomic_load(&youtube_seek_request) != UINT32_MAX)) return;

    if (now_ms - last_progress_update_ms < VIDEO_PROGRESS_UPDATE_MS) {
        return;
    }
    last_progress_update_ms = now_ms;

    if (video_fps == 0 || (video_total_frames == 0 && !youtube_playback)) {
        return;
    }

    uint32_t current_secs = current_frame / video_fps;
    if (video_progress_bar && video_total_frames > 0) {
        unsigned progress = youtube_playback ? current_secs : (current_frame * 100) / video_total_frames;
        lv_slider_set_value(video_progress_bar, progress, LV_ANIM_OFF);
    }
    if (time_elapsed_label) {
        show_video_time(time_elapsed_label, current_secs);
    }
}

static void delete_play_task(void)
{
#if CONFIG_FREERTOS_TASK_CREATE_ALLOW_EXT_MEM
    if (play_task_uses_caps) {
        play_task_uses_caps = false;
        vTaskDeleteWithCaps(NULL);
    }
#endif
    vTaskDelete(NULL);
}

static void video_frame_pipeline_stop(void)
{
    video_decode_running = false;
    if (video_decode_task_handle != NULL) {
        for (int i = 0; i < 50 && video_decode_task_handle != NULL; i++) {
            vTaskDelay(pdMS_TO_TICKS(10));
        }
    }

    if (video_frame_ready_queue != NULL) {
#if CONFIG_FREERTOS_TASK_CREATE_ALLOW_EXT_MEM
        if (video_frame_queues_use_caps) {
            vQueueDeleteWithCaps(video_frame_ready_queue);
        } else
#endif
        {
            vQueueDelete(video_frame_ready_queue);
        }
        video_frame_ready_queue = NULL;
    }
    if (video_frame_free_queue != NULL) {
#if CONFIG_FREERTOS_TASK_CREATE_ALLOW_EXT_MEM
        if (video_frame_queues_use_caps) {
            vQueueDeleteWithCaps(video_frame_free_queue);
        } else
#endif
        {
            vQueueDelete(video_frame_free_queue);
        }
        video_frame_free_queue = NULL;
    }
    video_frame_queues_use_caps = false;

    for (size_t i = 0; i < VIDEO_FRAME_QUEUE_DEPTH; ++i) {
        free(video_frame_slots[i].data);
        video_frame_slots[i].data = NULL;
        video_frame_slots[i].data_capacity = 0;
        video_frame_slots[i].data_bytes = 0;
        video_frame_slots[i].frame_no = 0;
    }
}

static void video_decode_task(void *arg)
{
    (void)arg;
    video_frame_slot_t *slot = NULL;

    while (video_decode_running) {
        if (is_paused && loop_playback) {
            vTaskDelay(VIDEO_TASK_POLL_TICKS);
            continue;
        }

        if (xQueueReceive(video_frame_ready_queue, &slot, pdMS_TO_TICKS(20)) != pdTRUE) {
            continue;
        }
        if (slot == NULL) {
            continue;
        }

        const uint32_t frame_no = slot->frame_no;

        if (slot->info.frame_format != FORMAT_MJEPG) {
            log_decode_error("Unsupported video stream; AVI must use MJPEG");
            goto release_slot;
        }

        const int64_t now_us = esp_timer_get_time();
        if (video_start_us > 0) {
            const uint32_t frame_period_us = video_source_frame_period_us();
            const uint32_t relative_frame = frame_no - 1U - (youtube_playback ? youtube_clock_origin_frame : 0);
            if (displayed_frame_count == 0) {
                video_start_us = now_us - ((int64_t)relative_frame * frame_period_us);
            }
            const int64_t expected_us = video_start_us + ((int64_t)relative_frame * frame_period_us);
            const int64_t max_late_us = (int64_t)video_display_frame_period_us() * VIDEO_MAX_LATE_FRAMES;
            if (displayed_frame_count > 0 && now_us > expected_us + max_late_us) {
                video_start_us = now_us - ((int64_t)relative_frame * frame_period_us);
                dropped_frame_count++;
                goto release_slot;
            }
        }

        int next_buf_idx = (current_buf_idx + 1) % 2;

        if (init_jpeg_decoder() != ESP_OK) {
            log_decode_error("JPEG decoder init failed");
            goto release_slot;
        }

        jpeg_dec_io_t io = {
            .inbuf = slot->data,
            .inbuf_len = slot->data_bytes,
            .outbuf = (uint8_t *)canvas_buf[next_buf_idx],
        };

        jpeg_dec_header_info_t header_info;
        jpeg_error_t err = jpeg_dec_parse_header(jpeg_handle, &io, &header_info);
        if (err != JPEG_ERR_OK) {
            log_decode_error("JPEG header parse failed; AVI video must be MJPEG/JPEG frames");
            deinit_jpeg_decoder();
            goto release_slot;
        }

        int outbuf_len = 0;
        err = jpeg_dec_get_outbuf_len(jpeg_handle, &outbuf_len);
        if (err != JPEG_ERR_OK) {
            log_decode_error("JPEG output size query failed");
            deinit_jpeg_decoder();
            goto release_slot;
        }

        if (outbuf_len > DISP_WIDTH * DISP_HEIGHT * 2) {
            if (video_decode_error_logs < VIDEO_DECODE_ERROR_LOG_LIMIT) {
                ESP_LOGE(TAG, "Video frame too large: %ux%u out=%d max=%u",
                         (unsigned int)header_info.width,
                         (unsigned int)header_info.height,
                         outbuf_len,
                         (unsigned int)(DISP_WIDTH * DISP_HEIGHT * 2));
                video_decode_error_logs++;
            }
            deinit_jpeg_decoder();
            goto release_slot;
        }

        err = jpeg_dec_process(jpeg_handle, &io);
        if (err != JPEG_ERR_OK) {
            log_decode_error("JPEG decode failed");
            deinit_jpeg_decoder();
            goto release_slot;
        }
        if (!youtube_playback) deinit_jpeg_decoder();
        decoded_frame_count++;

        if (ui_manager_lock(100)) {
            if (canvas != NULL) {
                lv_canvas_set_buffer(canvas, canvas_buf[next_buf_idx], DISP_WIDTH, DISP_HEIGHT, LV_COLOR_FORMAT_RGB565);
                lv_obj_remove_flag(canvas, LV_OBJ_FLAG_HIDDEN);
                current_buf_idx = next_buf_idx;
                rendered_frame_count++;
                displayed_frame_count++;
                lv_obj_invalidate(canvas);
            }

            update_playback_progress(xTaskGetTickCount() * portTICK_PERIOD_MS);
            ui_manager_unlock();
        }

release_slot:
        slot->data_bytes = 0;
        (void)xQueueSend(video_frame_free_queue, &slot, 0);
    }

    video_decode_task_handle = NULL;
    vTaskDelete(NULL);
}

static esp_err_t video_frame_pipeline_start(void)
{
    video_frame_pipeline_stop();

#if CONFIG_FREERTOS_TASK_CREATE_ALLOW_EXT_MEM
    video_frame_free_queue = xQueueCreateWithCaps(VIDEO_FRAME_QUEUE_DEPTH, sizeof(video_frame_slot_t *),
                                                  MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    video_frame_ready_queue = xQueueCreateWithCaps(VIDEO_FRAME_QUEUE_DEPTH, sizeof(video_frame_slot_t *),
                                                   MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    video_frame_queues_use_caps = video_frame_free_queue != NULL && video_frame_ready_queue != NULL;
    if (video_frame_free_queue == NULL || video_frame_ready_queue == NULL) {
        if (video_frame_free_queue != NULL) {
            vQueueDeleteWithCaps(video_frame_free_queue);
            video_frame_free_queue = NULL;
        }
        if (video_frame_ready_queue != NULL) {
            vQueueDeleteWithCaps(video_frame_ready_queue);
            video_frame_ready_queue = NULL;
        }
        video_frame_queues_use_caps = false;
    }
#endif
    if (video_frame_free_queue == NULL) {
        video_frame_free_queue = xQueueCreate(VIDEO_FRAME_QUEUE_DEPTH, sizeof(video_frame_slot_t *));
    }
    if (video_frame_ready_queue == NULL) {
        video_frame_ready_queue = xQueueCreate(VIDEO_FRAME_QUEUE_DEPTH, sizeof(video_frame_slot_t *));
    }
    if (video_frame_free_queue == NULL || video_frame_ready_queue == NULL) {
        video_frame_pipeline_stop();
        return ESP_ERR_NO_MEM;
    }

    for (size_t i = 0; i < VIDEO_FRAME_QUEUE_DEPTH; ++i) {
        video_frame_slots[i].data = heap_caps_aligned_alloc(16, AVI_PLAYER_BUFFER_SIZE,
                                                            MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (video_frame_slots[i].data == NULL) {
            video_frame_pipeline_stop();
            return ESP_ERR_NO_MEM;
        }
        video_frame_slots[i].data_capacity = AVI_PLAYER_BUFFER_SIZE;
        video_frame_slot_t *slot = &video_frame_slots[i];
        if (xQueueSend(video_frame_free_queue, &slot, 0) != pdTRUE) {
            video_frame_pipeline_stop();
            return ESP_FAIL;
        }
    }

    video_decode_running = true;
    BaseType_t ok = xTaskCreatePinnedToCore(video_decode_task, "video_decode",
                                            VIDEO_DECODE_TASK_STACK_SIZE, NULL,
                                            VIDEO_DECODE_PRIORITY,
                                            &video_decode_task_handle,
                                            VIDEO_DECODE_CORE);
    if (ok != pdPASS) {
        video_decode_running = false;
        video_frame_pipeline_stop();
        return ESP_ERR_NO_MEM;
    }

    return ESP_OK;
}

static bool get_avi_duration_info(const char *path, uint32_t *total_frames, uint32_t *fps)
{
    FILE *f = fopen(path, "rb");
    if (!f) {
        return false;
    }
    
    uint8_t buffer[512];
    size_t bytes_read = fread(buffer, 1, sizeof(buffer), f);
    fclose(f);
    
    if (bytes_read < sizeof(AVI_LIST_HEAD) * 2 + sizeof(AVI_AVIH_CHUNK)) {
        return false;
    }
    
    const uint8_t *pdata = buffer;
    AVI_LIST_HEAD *riff = (AVI_LIST_HEAD*)pdata;
    if (riff->List != 0x46464952 || riff->FourCC != 0x20495641) { // "RIFF", "AVI "
        return false;
    }
    pdata += sizeof(AVI_LIST_HEAD);
    
    AVI_LIST_HEAD *list = (AVI_LIST_HEAD*)pdata;
    if (list->List != 0x5453494c || list->FourCC != 0x6c726468) { // "LIST", "hdrl"
        return false;
    }
    pdata += sizeof(AVI_LIST_HEAD);
    
    AVI_AVIH_CHUNK *avih = (AVI_AVIH_CHUNK*)pdata;
    if (avih->FourCC != 0x68697661) { // "avih"
        return false;
    }
    
    *total_frames = avih->total_frames;
    if (avih->us_per_frame > 0) {
        *fps = 1000000 / avih->us_per_frame;
    } else {
        *fps = 30;
    }
    
    return true;
}

static void volume_osd_hide_cb(lv_timer_t *timer)
{
    if (volume_osd_label) {
        lv_obj_add_flag(lv_obj_get_parent(volume_osd_label), LV_OBJ_FLAG_HIDDEN);
    }
    volume_osd_timer = NULL;
}

static void show_volume_osd(void)
{
    if (!volume_osd_label) return;

    char buf[32];
    snprintf(buf, sizeof(buf), "Vol: %d%%", (int)current_volume_percent);
    lv_label_set_text(volume_osd_label, buf);
    lv_obj_remove_flag(lv_obj_get_parent(volume_osd_label), LV_OBJ_FLAG_HIDDEN);

    // Reset the auto-hide timer
    if (volume_osd_timer) {
        lv_timer_reset(volume_osd_timer);
    } else {
        volume_osd_timer = lv_timer_create(volume_osd_hide_cb, 1500, NULL);
        lv_timer_set_repeat_count(volume_osd_timer, 1);
    }
}

static const char *video_path_basename(const char *path)
{
    const char *slash = path != NULL ? strrchr(path, '/') : NULL;
    return slash != NULL ? slash + 1 : (path != NULL ? path : "Unknown");
}

static void format_video_title(char *out, size_t out_size, const char *path)
{
    for (int i = 0; i < video_file_count; ++i) {
        if (strcmp(video_files[i], path) == 0 && video_titles[i][0] != '\0') {
            snprintf(out, out_size, "%s", video_titles[i]);
            return;
        }
    }

    snprintf(out, out_size, "%s", video_path_basename(path));
    size_t length = strlen(out);
    if (length > 4 && strcasecmp(out + length - 4, ".avi") == 0) {
        out[length - 4] = '\0';
    }
}

static void load_video_titles_locked(void)
{
    memset(video_titles, 0, sizeof(video_titles));
    FILE *file = fopen("/sdcard/video/.titles.tsv", "rb");
    if (file == NULL) return;

    char line[384];
    int loaded = 0;
    while (fgets(line, sizeof(line), file) != NULL) {
        char *tab = strchr(line, '\t');
        if (tab == NULL) continue;
        *tab++ = '\0';
        tab[strcspn(tab, "\r\n")] = '\0';
        if (line[0] == '\0' || tab[0] == '\0') continue;
        for (int i = 0; i < video_file_count; ++i) {
            if (strcmp(video_path_basename(video_files[i]), line) == 0) {
                snprintf(video_titles[i], sizeof(video_titles[i]), "%s", tab);
                loaded++;
                break;
            }
        }
    }
    fclose(file);
    ESP_LOGI(TAG, "Loaded %d UTF-8 video display title%s", loaded,
             loaded == 1 ? "" : "s");
}

static void scan_video_files(void)
{
    video_file_count = 0;
    memset(video_titles, 0, sizeof(video_titles));

    if (!storage_service_lock(5000)) {
        ESP_LOGW(TAG, "SD busy; skip video scan");
        return;
    }
    
    if (storage_service_mount_sd() != ESP_OK) {
        ESP_LOGE(TAG, "Failed to mount SD card");
        storage_service_unlock();
        return;
    }

    const char *dirs[] = {"/sdcard/video", "/sdcard/avi"};
    for (int d = 0; d < 2; ++d) {
        DIR *dir = opendir(dirs[d]);
        if (!dir) {
            continue;
        }
        struct dirent *entry;
        while ((entry = readdir(dir)) != NULL && video_file_count < MAX_VIDEO_FILES) {
            if (entry->d_type == DT_REG) {
                char *ext = strrchr(entry->d_name, '.');
                if (ext && (strcasecmp(ext, ".avi") == 0)) {
                    snprintf(video_files[video_file_count], sizeof(video_files[video_file_count]),
                             "%s/%s", dirs[d], entry->d_name);
                    video_file_count++;
                }
            }
        }
        closedir(dir);
    }

    load_video_titles_locked();

    storage_service_unlock();
}

static bool init_canvas_buffers(void)
{
    for (int i = 0; i < 2; i++) {
        if (canvas_buf[i] == NULL) {
            canvas_buf[i] = (lv_color_t *)heap_caps_aligned_calloc(
                16, 1, DISP_WIDTH * DISP_HEIGHT * sizeof(lv_color_t),
                MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
            if (!canvas_buf[i]) {
                ESP_LOGE(TAG, "Failed to alloc canvas buffer %d, free 8bit=%u, internal=%u, psram=%u",
                         i,
                         (unsigned int)heap_caps_get_free_size(MALLOC_CAP_8BIT),
                         (unsigned int)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
                         (unsigned int)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
                for (int j = 0; j < i; j++) {
                    heap_caps_free(canvas_buf[j]);
                    canvas_buf[j] = NULL;
                }
                return false;
            }
        }
    }
    return true;
}

static void free_canvas_buffers(void)
{
    for (int i = 0; i < 2; i++) {
        if (canvas_buf[i] != NULL) {
            heap_caps_free(canvas_buf[i]);
            canvas_buf[i] = NULL;
        }
    }
}

static esp_err_t init_jpeg_decoder(void)
{
    if (jpeg_handle != NULL) {
        return ESP_OK;
    }
    if (!jpeg_decoder_memory_logged) {
        video_log_memory("before_jpeg_decoder_init");
    }
    jpeg_dec_config_t config = DEFAULT_JPEG_DEC_CONFIG();
    config.output_type = JPEG_PIXEL_FORMAT_RGB565_LE;
    jpeg_error_t err = jpeg_dec_open(&config, &jpeg_handle);
    if (err != JPEG_ERR_OK) {
        ESP_LOGE(TAG, "Failed to open JPEG decoder: %d", err);
        return ESP_FAIL;
    }
    if (!jpeg_decoder_memory_logged) {
        video_log_memory("after_jpeg_decoder_init");
        jpeg_decoder_memory_logged = true;
    }
    return ESP_OK;
}

static void deinit_jpeg_decoder(void)
{
    if (jpeg_handle != NULL) {
        jpeg_dec_close(jpeg_handle);
        jpeg_handle = NULL;
    }
}

static void video_cb(frame_data_t *data, void *arg)
{
    if (!data || !data->data || data->data_bytes == 0 || !loop_playback || videoplayer_exiting)
        return;

    if (skip_frames > 0) {
        skip_frames--;
        current_frame++;
        return;
    }

    current_frame++;
    video_perf_maybe_report();

    if (data->video_info.frame_format != FORMAT_MJEPG) {
        log_decode_error("Unsupported video stream; AVI must use MJPEG");
        return;
    }

    if (data->data_bytes > AVI_PLAYER_BUFFER_SIZE) {
        log_decode_error("Video frame exceeds AVI buffer");
        dropped_frame_count++;
        return;
    }

    if (video_render_stride > 1 && (current_frame % video_render_stride) != 0) {
        dropped_frame_count++;
        return;
    }

    if (!youtube_playback && video_audio_enabled && video_audio_payload_started &&
        audio_stream && displayed_frame_count > 0) {
        size_t audio_used = xStreamBufferBytesAvailable(audio_stream);
        if (audio_used < VIDEO_AUDIO_LOW_WATER_BYTES) {
            dropped_frame_count++;
            return;
        }
    }

    if (video_frame_free_queue == NULL || video_frame_ready_queue == NULL) {
        dropped_frame_count++;
        return;
    }

    video_frame_slot_t *slot = NULL;
    if (xQueueReceive(video_frame_free_queue, &slot, 0) != pdTRUE || slot == NULL) {
        dropped_frame_count++;
        return;
    }

    memcpy(slot->data, data->data, data->data_bytes);
    slot->data_bytes = data->data_bytes;
    slot->frame_no = current_frame;
    slot->info = data->video_info;

    if (xQueueSend(video_frame_ready_queue, &slot, 0) != pdTRUE) {
        slot->data_bytes = 0;
        (void)xQueueSend(video_frame_free_queue, &slot, 0);
        dropped_frame_count++;
    }
}

static void audio_cb(frame_data_t *data, void *arg)
{
    if (!data || !data->data || data->data_bytes == 0 || !loop_playback || videoplayer_exiting)
        return;

    if (data->type == FRAME_TYPE_AUDIO) {
        video_audio_payload_started = true;
        video_audio_stream_write(data->data, data->data_bytes);
    }
}

static void audio_set_clock_callback(uint32_t rate, uint32_t bits_cfg, uint32_t ch, void *arg)
{
    if (rate == 0) rate = 16000;
    if (bits_cfg == 0) bits_cfg = 16;
    if (ch == 0) ch = 1;

    video_audio_stream_stop();
    video_audio_enabled = false;

    video_log_memory("before_video_i2s_open");
    ESP_LOGI(TAG, "AVI audio format: rate=%"PRIu32" bits=%"PRIu32" ch=%"PRIu32,
             rate, bits_cfg, ch);
    size_t internal_free = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
    size_t largest_internal = heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL);
    if (internal_free < VIDEO_AUDIO_MIN_INTERNAL_FREE || largest_internal < VIDEO_AUDIO_MIN_LARGEST_INTERNAL) {
        ESP_LOGW(TAG, "Skip AVI audio: internal=%u largest_internal=%u, keep SDMMC playback stable",
                 (unsigned int)internal_free, (unsigned int)largest_internal);
        return;
    }

    ui_sound_stop();
    audio_service_stop();
    vTaskDelay(VIDEO_TASK_POLL_TICKS);

    // Reserve the worker's internal stack before opening the codec's DMA ring.
    // It waits for PCM and the AVI producer stays disabled until both are ready.
    esp_err_t err = video_audio_stream_start();
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "Video audio stream start failed: %s", esp_err_to_name(err));
        return;
    }

    platform_audio_config_t config = {
        .sample_rate_hz = rate,
        .channels = ch,
        .bits_per_sample = bits_cfg
    };
    err = audio_service_start(&config, true, false);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "Video audio start failed: %s", esp_err_to_name(err));
        video_log_memory("video_i2s_open_failed");
        video_audio_stream_stop();
        return;
    }
    video_log_memory("after_video_i2s_open");
    audio_service_set_volume(current_volume_percent);
    video_audio_enabled = true;
    ESP_LOGI("display_perf", "Video audio ready: rate=%lu ch=%lu pcm_psram=%u",
             (unsigned long)rate, (unsigned long)ch, (unsigned int)VIDEO_AUDIO_BUFFER_SIZE);
    ESP_LOGI(TAG, "AVI audio enabled: internal=%u largest_internal=%u psram=%u",
             (unsigned int)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
             (unsigned int)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL),
             (unsigned int)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
}

static void avi_end_cb(void *arg)
{
    is_playing = false;
}

static void videoplayer_request_stop(bool exiting)
{
    videoplayer_exiting = exiting;
    loop_playback = false;
    is_paused = false;
    pause_started_us = 0;
    restart_requested = false;
}

bool videoplayer_app_handle_back(void)
{
    if (loop_playback) {
        videoplayer_request_stop(false);
        return true;
    }
    return false;
}

static void back_async_cb(void *arg)
{
    (void)arg;
    esp_err_t err = app_manager_back();
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "Back navigation failed: %s", esp_err_to_name(err));
    }
}

static void list_back_click_cb(lv_event_t *e)
{
    (void)e;
    videoplayer_request_stop(true);
    if (lv_async_call(back_async_cb, NULL) != LV_RESULT_OK) {
        ESP_LOGW(TAG, "Failed to schedule video back navigation");
    }
}

static void playback_back_click_cb(lv_event_t *e)
{
    (void)e;
    (void)videoplayer_app_handle_back();
}

static void youtube_seek_to(unsigned seconds)
{
    if (!loop_playback || !video_total_frames || !video_fps) return;
    const uint32_t total = video_total_frames / video_fps;
    if (seconds >= total) seconds = total ? total - 1 : 0;
    atomic_store(&youtube_seek_request, seconds);
    lv_slider_set_value(video_progress_bar, seconds, LV_ANIM_OFF);
    show_video_time(time_elapsed_label, seconds);
    youtube_show_buffering(true);
}

static void youtube_slider_event(lv_event_t *event)
{
    if (!youtube_playback || !loop_playback) return;
    lv_event_code_t code = lv_event_get_code(event);
    if (code == LV_EVENT_PRESSED) youtube_slider_dragging = true;
    if (code == LV_EVENT_VALUE_CHANGED && youtube_slider_dragging) {
        show_video_time(time_elapsed_label, lv_slider_get_value(video_progress_bar));
    }
    if (code == LV_EVENT_RELEASED && youtube_slider_dragging) {
        youtube_slider_dragging = false;
        youtube_seek_to(lv_slider_get_value(video_progress_bar));
    } else if (code == LV_EVENT_PRESS_LOST) {
        youtube_slider_dragging = false;
    }
}

static void youtube_quality_event(lv_event_t *event)
{
    (void)event;
    if (!youtube_playback || !loop_playback) return;
    bool high = !atomic_load(&youtube_high_quality);
    atomic_store(&youtube_high_quality, high);
    lv_label_set_text(youtube_quality_label, high ? "Nét" : "Tiết kiệm");
    youtube_seek_to(current_frame / YOUTUBE_STREAM_FPS);
}

static void rewind_click_cb(lv_event_t *e)
{
    if (youtube_playback) {
        unsigned seconds = current_frame / YOUTUBE_STREAM_FPS;
        youtube_seek_to(seconds > 30 ? seconds - 30 : 0);
    } else {
        restart_requested = true;
    }
}

static void play_pause_click_cb(lv_event_t *e)
{
    const int64_t now_us = esp_timer_get_time();
    esp_err_t err = ESP_OK;

    if (!is_paused) {
        audio_resume_fast_start = false;
        if (!youtube_playback) err = avi_player_pause();
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "Pause request failed: %s", esp_err_to_name(err));
            return;
        }
        pause_started_us = now_us;
        is_paused = true;
        ESP_LOGI(TAG, "Video paused at frame=%"PRIu32, current_frame);
    } else {
        if (!youtube_playback) err = avi_player_resume();
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "Resume request failed: %s", esp_err_to_name(err));
            return;
        }
        int64_t paused_us = 0;
        if (pause_started_us > 0 && now_us > pause_started_us) {
            paused_us = now_us - pause_started_us;
            if (video_start_us > 0) {
                video_start_us += paused_us;
            }
            if (video_last_perf_report_us > 0) {
                video_last_perf_report_us += paused_us;
            }
        }
        pause_started_us = 0;
        audio_resume_fast_start = true;
        is_paused = false;
        ESP_LOGI(TAG, "Video resumed after %"PRId64" ms at frame=%"PRIu32,
                 paused_us / 1000, current_frame);
    }

    if (play_pause_btn_label) {
        if (is_paused) {
            lv_label_set_text(play_pause_btn_label, LV_SYMBOL_PLAY);
        } else {
            lv_label_set_text(play_pause_btn_label, LV_SYMBOL_PAUSE);
        }
    }
}

static void forward_click_cb(lv_event_t *e)
{
    if (youtube_playback) {
        youtube_seek_to(current_frame / YOUTUBE_STREAM_FPS + 30);
    } else {
        skip_frames += (int)(video_fps > 0 ? video_fps : VIDEO_TARGET_FPS);
    }
}

static void vol_down_click_cb(lv_event_t *e)
{
    current_volume_percent -= 10.0f;
    if (current_volume_percent < 0.0f) {
        current_volume_percent = 0.0f;
    }
    audio_service_set_volume(current_volume_percent);
    storage_manager_set_u32("set_snd_vol", (uint32_t)current_volume_percent);
    show_volume_osd();
}

static void vol_up_click_cb(lv_event_t *e)
{
    current_volume_percent += 10.0f;
    if (current_volume_percent > 100.0f) {
        current_volume_percent = 100.0f;
    }
    audio_service_set_volume(current_volume_percent);
    storage_manager_set_u32("set_snd_vol", (uint32_t)current_volume_percent);

    uint32_t silent_mode = 0;
    if (current_volume_percent > 0.0f && storage_manager_get_u32("set_silent", &silent_mode) == ESP_OK && silent_mode != 0) {
        storage_manager_set_u32("set_silent", 0);
    }
    show_volume_osd();
}

static void avi_play_task(void *arg)
{
    const char *path = (const char *)arg;
    bool sd_locked = false;

    ui_sound_stop();
    audio_service_stop();
    vTaskDelay(pdMS_TO_TICKS(50));

    if (!init_canvas_buffers()) {
        set_playback_message("Not enough memory for video");
        is_playing = false;
        loop_playback = false;
        delete_play_task();
        return;
    }

    do {
        restart_requested = false;
        is_paused = false;
        videoplayer_exiting = false;
        pause_started_us = 0;
        skip_frames = 0;
        current_frame = 0;
        rendered_frame_count = 0;
        displayed_frame_count = 0;
        dropped_frame_count = 0;
        decoded_frame_count = 0;
        audio_drop_count = 0;
        video_audio_payload_started = false;
        video_start_us = esp_timer_get_time();
        video_last_perf_report_us = video_start_us;
        last_progress_update_ms = 0;

        if (play_pause_btn_label && ui_manager_lock(1000)) {
            lv_label_set_text(play_pause_btn_label, LV_SYMBOL_PAUSE);
            ui_manager_unlock();
        }

        esp_err_t pipe_err = video_frame_pipeline_start();
        if (pipe_err != ESP_OK) {
            char msg[64];
            snprintf(msg, sizeof(msg), "Video pipeline failed: %s", esp_err_to_name(pipe_err));
            ESP_LOGE(TAG, "%s", msg);
            set_playback_message(msg);
            break;
        }

        avi_player_config_t cfg = {
            .buffer_size = AVI_PLAYER_BUFFER_SIZE,
            .video_cb = video_cb,
            .audio_cb = audio_cb,
            .audio_set_clock_cb = audio_set_clock_callback,
            .avi_play_end_cb = avi_end_cb,
            .priority = VIDEO_MEDIA_PRIORITY,
            .coreID = VIDEO_MEDIA_CORE,
            .user_data = NULL,
        };

        video_log_memory("before_avi_player_init");
        ESP_LOGI(TAG, "Starting AVI playback: %s, free 8bit=%u, internal=%u, psram=%u",
                 path,
                 (unsigned int)heap_caps_get_free_size(MALLOC_CAP_8BIT),
                 (unsigned int)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
                 (unsigned int)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));

        if (!storage_service_lock(5000)) {
            ESP_LOGE(TAG, "SD busy; cannot start AVI playback");
            set_playback_message("SD card busy");
            break;
        }
        sd_locked = true;

        esp_err_t init_err = avi_player_init(cfg);
        if (init_err != ESP_OK) {
            char msg[64];
            snprintf(msg, sizeof(msg), "AVI init failed: %s", esp_err_to_name(init_err));
            ESP_LOGE(TAG, "%s", msg);
            set_playback_message(msg);
            break;
        }
        video_log_memory("after_avi_player_init");

        is_playing = true;
        esp_err_t err = avi_player_play_from_file(path);
        if (err != ESP_OK) {
            char msg[64];
            snprintf(msg, sizeof(msg), "AVI open failed: %s", esp_err_to_name(err));
            ESP_LOGE(TAG, "%s", msg);
            set_playback_message(msg);
            is_playing = false;
            loop_playback = false;
        }
        video_log_memory("after_avi_start");

        uint32_t last_keepalive_ms = 0;
        while (is_playing && loop_playback && !restart_requested) {
            uint32_t now_ms = xTaskGetTickCount() * portTICK_PERIOD_MS;
            if (now_ms - last_keepalive_ms >= 1000U) {
                session_manager_note_activity(SESSION_REASON_POWER_EVENT);
                last_keepalive_ms = now_ms;
            }
            vTaskDelay(pdMS_TO_TICKS(30));
        }

        if (is_playing) {
            avi_player_play_stop();
        }
        avi_player_deinit();
        video_frame_pipeline_stop();
        deinit_jpeg_decoder();
        ESP_LOGI(TAG,
                 "Video final: in=%"PRIu32" decoded=%"PRIu32" displayed=%"PRIu32" dropped=%"PRIu32
                 " audio_drop=%"PRIu32" audio=%d play_stack_hwm=%u audio_stack_hwm=%u",
                 current_frame,
                 decoded_frame_count,
                 displayed_frame_count,
                 dropped_frame_count,
                 audio_drop_count,
                 video_audio_enabled ? 1 : 0,
                 (unsigned int)uxTaskGetStackHighWaterMark(NULL),
                 audio_stream_task_handle ? (unsigned int)uxTaskGetStackHighWaterMark(audio_stream_task_handle) : 0);
        video_audio_stream_stop();
        audio_service_stop();
        video_log_memory("after_avi_stop");
        if (sd_locked) {
            storage_service_unlock();
            sd_locked = false;
        }

        if (rendered_frame_count == 0 && !restart_requested) {
            ESP_LOGE(TAG, "AVI ended without rendering any frame. Use AVI with MJPEG video, <= %dx%d.",
                     DISP_WIDTH, DISP_HEIGHT);
            set_playback_message("Unsupported AVI/MJPEG");
            vTaskDelay(pdMS_TO_TICKS(1200));
        }

        is_playing = false;
        vTaskDelay(pdMS_TO_TICKS(100)); // short delay before restart
    } while (restart_requested && loop_playback);

    video_frame_pipeline_stop();
    free_canvas_buffers();
    is_playing = false;
    loop_playback = false;
    if (sd_locked) {
        storage_service_unlock();
    }

    if (!videoplayer_exiting && ui_manager_lock(1000)) {
        lv_obj_add_flag(playback_container, LV_OBJ_FLAG_HIDDEN);
        lv_obj_remove_flag(list_container, LV_OBJ_FLAG_HIDDEN);
        ui_manager_unlock();
    }

    play_task_handle = NULL;
    delete_play_task();
}

#define YOUTUBE_REBUFFER_FRAMES (2 * YOUTUBE_STREAM_FPS)
#define YOUTUBE_AUDIO_LEAD_FRAMES 2

static esp_err_t youtube_play_frames(youtube_stream_t *stream)
{
    const int64_t frame_us = 1000000 / YOUTUBE_STREAM_FPS;
    bool buffering = true;
    unsigned buffer_goal = current_frame ? YOUTUBE_STREAM_SEEK_PREBUFFER : YOUTUBE_STREAM_PREBUFFER;
    uint32_t audio_submitted = current_frame;
    int64_t next_frame_us = 0;
    int64_t keep_awake_us = 0;
    unsigned rebuffer_count = 0;
    while (loop_playback && !videoplayer_exiting) {
        const int64_t now = esp_timer_get_time();
        if (now >= keep_awake_us) {
            session_manager_note_activity(SESSION_REASON_POWER_EVENT);
            keep_awake_us = now + 1000000;
        }
        esp_err_t stream_result = ESP_OK;
        const bool finished = youtube_stream_finished(stream, &stream_result);
        const unsigned queued = youtube_stream_queued(stream);
        if (atomic_load(&youtube_seek_request) != UINT32_MAX) {
            if (queued || finished) return ESP_OK;
            vTaskDelay(1);
            continue;
        }
        if (queued == 0 && finished) {
            if (next_frame_us > now) {
                vTaskDelay(1);
                continue;
            }
            return stream_result;
        }
        if (!queued && !buffering) {
            buffering = true;
            buffer_goal = YOUTUBE_REBUFFER_FRAMES;
            ESP_LOGI("display_perf", "YouTube underrun: count=%u frame=%"PRIu32, ++rebuffer_count, current_frame);
            if (ui_manager_lock(300)) {
                youtube_show_buffering(true);
                ui_manager_unlock();
            }
        }
        if (buffering) {
            if (!finished && queued < buffer_goal) {
                vTaskDelay(1);
                continue;
            }
            if (ui_manager_lock(300)) {
                youtube_show_buffering(false);
                unsigned duration = youtube_stream_duration(stream);
                if (duration) {
                    video_total_frames = duration * YOUTUBE_STREAM_FPS;
                    lv_slider_set_range(video_progress_bar, 0, duration);
                    show_video_time(time_total_label, duration);
                }
                ui_manager_unlock();
            }
            const int64_t ready_us = esp_timer_get_time();
            next_frame_us = ready_us;
            video_start_us = ready_us - ((int64_t)(current_frame - youtube_clock_origin_frame) * frame_us);
            if (is_paused) pause_started_us = ready_us;
            audio_resume_fast_start = true;
            buffering = false;
            ESP_LOGI("display_perf", "YouTube stream buffer: frames=%u", queued);
        }
        if (is_paused) {
            next_frame_us = 0;
            vTaskDelay(1);
            continue;
        }
        if (next_frame_us > now) {
            vTaskDelay(1);
            continue;
        }

        const youtube_packet_t *packet = youtube_stream_peek(stream, 0);
        if (!packet) continue;
        for (; audio_submitted <= current_frame + YOUTUBE_AUDIO_LEAD_FRAMES; ++audio_submitted) {
            const youtube_packet_t *audio = youtube_stream_peek(stream, audio_submitted - current_frame);
            if (!audio) break;
            video_audio_stream_write(audio->pcm, sizeof(audio->pcm));
        }
        if (packet->jpeg_size) {
            frame_data_t frame = {
                .data = (uint8_t *)packet->jpeg,
                .data_bytes = packet->jpeg_size,
                .type = FRAME_TYPE_VIDEO,
                .video_info = {.frame_format = FORMAT_MJEPG, .width = DISP_WIDTH, .height = DISP_HEIGHT},
            };
            video_cb(&frame, NULL);
        } else {
            ++current_frame;
        }
        youtube_stream_consume(stream);
        if (next_frame_us == 0 || now - next_frame_us > frame_us) next_frame_us = now;
        next_frame_us += frame_us;
        vTaskDelay(1);
    }
    return ESP_OK;
}

static void youtube_play_task(void *arg)
{
    const char *id = arg;
    esp_err_t err = ESP_ERR_NO_MEM;
    is_playing = true;
    current_frame = 0;
    rendered_frame_count = 0;
    displayed_frame_count = 0;
    dropped_frame_count = 0;
    decoded_frame_count = 0;
    audio_drop_count = 0;
    last_progress_update_ms = 0;
    video_start_us = 0;
    video_last_perf_report_us = esp_timer_get_time();

    if (init_canvas_buffers()) {
        for (unsigned i = 0; i < 300 && loop_playback && atomic_load(&youtube_worker_busy); ++i) vTaskDelay(1);
        do {
            unsigned start_s = atomic_exchange(&youtube_seek_request, UINT32_MAX);
            if (start_s == UINT32_MAX) start_s = 0;
            current_frame = start_s * YOUTUBE_STREAM_FPS;
            youtube_clock_origin_frame = current_frame;
            video_start_us = 0;
            err = video_frame_pipeline_start();
            youtube_stream_t *stream = NULL;
            if (err == ESP_OK && loop_playback) {
                audio_set_clock_callback(YOUTUBE_STREAM_AUDIO_RATE, 16, 1, NULL);
                err = ESP_FAIL;
                if (video_audio_enabled) {
                    const bool high = atomic_load(&youtube_high_quality);
                    ESP_LOGI("display_perf", "YouTube source: start=%us quality=%s", start_s, high ? "high" : "low");
                    for (unsigned attempt = 0; attempt < 20 && loop_playback; ++attempt) {
                        err = youtube_stream_start(id, start_s, high, &stream);
                        if (err != ESP_ERR_INVALID_STATE) break;
                        vTaskDelay(pdMS_TO_TICKS(150));
                    }
                    if (err == ESP_OK) err = youtube_play_frames(stream);
                }
            }

            if (video_audio_enabled) {
                video_audio_stream_stop();
                audio_service_stop();
            }
            video_frame_pipeline_stop();
            deinit_jpeg_decoder();
            youtube_stream_stop(stream);
        } while (loop_playback && !videoplayer_exiting && atomic_load(&youtube_seek_request) != UINT32_MAX);
    }
    ESP_LOGI("display_perf", "YouTube stream final: frames=%"PRIu32" displayed=%"PRIu32
             " dropped=%"PRIu32" audio_drop=%"PRIu32" status=%s",
             current_frame, displayed_frame_count, dropped_frame_count, audio_drop_count,
             esp_err_to_name(err));
    is_playing = false;
    loop_playback = false;
    while (!ui_manager_lock(100)) vTaskDelay(1);
    youtube_show_buffering(false);
    lv_obj_add_flag(canvas, LV_OBJ_FLAG_HIDDEN);
    if (!videoplayer_exiting) {
        lv_obj_add_flag(playback_container, LV_OBJ_FLAG_HIDDEN);
        lv_obj_remove_flag(list_container, LV_OBJ_FLAG_HIDDEN);
        if (youtube_status) {
            const char *message = "Connection interrupted. Tap to retry";
            if (err == ESP_OK) message = "Tap a video to play";
            if (err == ESP_ERR_NOT_SUPPORTED) message = current_frame ? "Không tua được nguồn video này"
                                                                    : "YouTube source unavailable";
            if (err == ESP_ERR_TIMEOUT) message = "Relay busy or timed out. Tap to retry";
            if (err == ESP_ERR_NO_MEM) message = "Not enough memory for video";
            lv_label_set_text(youtube_status, message);
        }
    }
    ui_manager_unlock();
    free_canvas_buffers();
    play_task_handle = NULL;
    vTaskDelete(NULL);
}

static void videoplayer_open_file(const char *path, const char *title,
                                  uint32_t total_frames, uint32_t fps, bool streaming)
{
    if (is_playing || play_task_handle != NULL) {
        return;
    }

    char display_title[192];
    if (!title) {
        format_video_title(display_title, sizeof(display_title), path);
        title = display_title;
    }
    strlcpy(playing_title, title, sizeof(playing_title));
    lv_label_set_text(playback_title_label, playing_title);
    youtube_show_buffering(streaming);
    youtube_playback = streaming;
    atomic_store(&youtube_seek_request, UINT32_MAX);
    youtube_slider_dragging = false;
    if (streaming) {
        lv_obj_remove_flag(youtube_quality_button, LV_OBJ_FLAG_HIDDEN);
        lv_label_set_text(youtube_quality_label, atomic_load(&youtube_high_quality) ? "Nét" : "Tiết kiệm");
    } else {
        lv_obj_add_flag(youtube_quality_button, LV_OBJ_FLAG_HIDDEN);
    }

    lv_obj_add_flag(list_container, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_flag(canvas, LV_OBJ_FLAG_HIDDEN);
    lv_obj_remove_flag(playback_container, LV_OBJ_FLAG_HIDDEN);

    is_paused = false;
    videoplayer_exiting = false;
    restart_requested = false;
    skip_frames = 0;
    if (play_pause_btn_label) {
        lv_label_set_text(play_pause_btn_label, LV_SYMBOL_PAUSE);
    }

    strncpy(playing_file_path, path, sizeof(playing_file_path));

    uint32_t silent_mode = 0;
    current_volume_percent = 75.0f;
    if (storage_manager_get_u32("set_silent", &silent_mode) == ESP_OK && silent_mode != 0) {
        current_volume_percent = 0.0f;
    } else {
        uint32_t volume = 75;
        if (storage_manager_get_u32("set_snd_vol", &volume) == ESP_OK) {
            if (volume > 100) volume = 100;
            current_volume_percent = (float)volume;
        }
    }
    
    // Read AVI metadata
    video_total_frames = total_frames;
    video_fps = fps ? fps : 30;
    video_render_stride = video_fps > VIDEO_TARGET_FPS ? (video_fps + VIDEO_TARGET_FPS - 1) / VIDEO_TARGET_FPS : 1;
    ESP_LOGI(TAG, "Video metadata: frames=%"PRIu32" fps=%"PRIu32" render_stride=%"PRIu32,
             video_total_frames, video_fps, video_render_stride);

    if (ui_manager_lock(100)) {
        if (video_progress_bar) {
            lv_slider_set_range(video_progress_bar, 0, streaming && fps && total_frames ? total_frames / fps : 100);
            lv_slider_set_value(video_progress_bar, 0, LV_ANIM_OFF);
            if (streaming) {
                lv_obj_add_flag(video_progress_bar, LV_OBJ_FLAG_CLICKABLE);
                lv_obj_set_style_bg_opa(video_progress_bar, LV_OPA_COVER, LV_PART_KNOB);
            } else {
                lv_obj_remove_flag(video_progress_bar, LV_OBJ_FLAG_CLICKABLE);
                lv_obj_set_style_bg_opa(video_progress_bar, LV_OPA_TRANSP, LV_PART_KNOB);
            }
        }
        if (time_elapsed_label) {
            lv_label_set_text(time_elapsed_label, "00:00");
        }
        if (time_total_label) {
            if (video_total_frames > 0 && video_fps > 0) {
                show_video_time(time_total_label, video_total_frames / video_fps);
            } else {
                lv_label_set_text(time_total_label, "--:--");
            }
        }
        ui_manager_unlock();
    }

    loop_playback = true;
    video_decode_error_logs = 0;
    play_task_uses_caps = false;
    ESP_LOGI(TAG, "Creating AVI play task: internal=%u largest_internal=%u psram=%u stack=%u",
             (unsigned int)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
             (unsigned int)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL),
             (unsigned int)heap_caps_get_free_size(MALLOC_CAP_SPIRAM),
             (unsigned int)AVI_PLAY_TASK_STACK_SIZE);
    BaseType_t task_ok = xTaskCreatePinnedToCore(streaming ? youtube_play_task : avi_play_task,
                                                 streaming ? "youtube_play" : "avi_play_task",
                                                 AVI_PLAY_TASK_STACK_SIZE, playing_file_path,
                                                 VIDEO_MEDIA_PRIORITY, &play_task_handle,
                                                 VIDEO_MEDIA_CORE);
    if (task_ok != pdPASS) {
        ESP_LOGE(TAG, "Failed to create AVI play task, free 8bit=%u, internal=%u largest_internal=%u psram=%u",
                 (unsigned int)heap_caps_get_free_size(MALLOC_CAP_8BIT),
                 (unsigned int)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
                 (unsigned int)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL),
                 (unsigned int)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
        loop_playback = false;
        is_playing = false;
        youtube_show_buffering(false);
        lv_label_set_text(playback_title_label, "Playback task failed");
    }
}

static void video_item_click_cb(lv_event_t *e)
{
    const char *path = (const char *)lv_event_get_user_data(e);
    uint32_t frames = 0;
    uint32_t fps = 30;
    get_avi_duration_info(path, &frames, &fps);
    videoplayer_open_file(path, NULL, frames, fps, false);
}

static void refresh_list(void)
{
    uint32_t child_count = lv_obj_get_child_cnt(scroll_container);
    for (int32_t i = (int32_t)child_count - 1; i >= 0; i--) {
        lv_obj_t *child = lv_obj_get_child(scroll_container, i);
        lv_obj_del(child);
    }

    if (video_file_count == 0) {
        lv_obj_t *err_label = lv_label_create(scroll_container);
        lv_label_set_text(err_label, "No AVI files found\nin /sdcard/video\nor /sdcard/avi");
        lv_obj_set_style_text_color(err_label, lv_color_hex(0xFF453A), 0);
        lv_obj_set_style_text_font(err_label, &ui_font_Subtitle, 0);
        lv_obj_set_style_text_align(err_label, LV_TEXT_ALIGN_CENTER, 0);
        lv_obj_align(err_label, LV_ALIGN_CENTER, 0, 0);
        return;
    }

    for (int i = 0; i < video_file_count; i++) {
        lv_obj_t *button = lv_button_create(scroll_container);
        lv_obj_set_width(button, lv_pct(100));
        lv_obj_set_height(button, 80);
        lv_obj_set_style_radius(button, 20, 0);
        lv_obj_set_style_bg_color(button, lv_color_hex(0x1C1C1E), 0);
        lv_obj_set_style_border_width(button, 0, 0);
        lv_obj_set_style_pad_left(button, 12, 0);
        lv_obj_set_style_pad_right(button, 14, 0);
        lv_obj_clear_flag(button, LV_OBJ_FLAG_SCROLLABLE);

        // Icon
        lv_obj_t *icon_badge = lv_obj_create(button);
        lv_obj_set_size(icon_badge, 42, 42);
        lv_obj_align(icon_badge, LV_ALIGN_LEFT_MID, 0, 0);
        lv_obj_set_style_radius(icon_badge, LV_RADIUS_CIRCLE, 0);
        lv_obj_set_style_bg_color(icon_badge, lv_color_hex(0x00C7BE), 0);
        lv_obj_set_style_border_width(icon_badge, 0, 0);
        lv_obj_clear_flag(icon_badge, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_remove_flag(icon_badge, LV_OBJ_FLAG_CLICKABLE);

        lv_obj_t *icon_label = lv_label_create(icon_badge);
        lv_label_set_text(icon_label, LV_SYMBOL_VIDEO);
        lv_obj_set_style_text_color(icon_label, lv_color_hex(0xFFFFFFFF), 0);
        lv_obj_set_style_text_font(icon_label, &lv_font_montserrat_14, 0);
        lv_obj_center(icon_label);
        lv_obj_remove_flag(icon_label, LV_OBJ_FLAG_CLICKABLE);

        // Text
        char display_title[192];
        format_video_title(display_title, sizeof(display_title), video_files[i]);

        lv_obj_t *title = lv_label_create(button);
        lv_label_set_text(title, display_title);
        lv_obj_set_width(title, 200);
        lv_label_set_long_mode(title, LV_LABEL_LONG_DOT);
        lv_obj_align(title, LV_ALIGN_LEFT_MID, 52, 0);
        lv_obj_set_style_text_color(title, lv_color_hex(0xFFFFFFFF), 0);
        lv_obj_set_style_text_font(title, &ui_font_vietnamese_18, 0);
        lv_obj_remove_flag(title, LV_OBJ_FLAG_CLICKABLE);

        // Arrow
        lv_obj_t *arrow = lv_label_create(button);
        lv_label_set_text(arrow, LV_SYMBOL_PLAY);
        lv_obj_align(arrow, LV_ALIGN_RIGHT_MID, 0, 0);
        lv_obj_set_style_text_color(arrow, lv_color_hex(0x55555A), 0);
        lv_obj_set_style_text_font(arrow, &lv_font_montserrat_14, 0);

        lv_obj_add_event_cb(button, video_item_click_cb, LV_EVENT_CLICKED, (void *)video_files[i]);
    }
}

static void show_scan_message_locked(const char *message)
{
    uint32_t child_count = lv_obj_get_child_cnt(scroll_container);
    for (int32_t i = (int32_t)child_count - 1; i >= 0; i--) {
        lv_obj_t *child = lv_obj_get_child(scroll_container, i);
        lv_obj_del(child);
    }

    lv_obj_t *label = lv_label_create(scroll_container);
    lv_label_set_text(label, message);
    lv_obj_set_style_text_color(label, lv_color_hex(0x8E8E93), 0);
    lv_obj_set_style_text_font(label, &ui_font_Subtitle, 0);
    lv_obj_set_style_text_align(label, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_align(label, LV_ALIGN_CENTER, 0, 0);
}

static void video_scan_task(void *arg)
{
    (void)arg;

    scan_video_files();

    video_scan_in_progress = false;
    if (videoplayer_active && ui_manager_lock(1000)) {
        refresh_list();
        ui_manager_unlock();
    }
    if (video_rescan_requested && videoplayer_active) {
        video_rescan_requested = false;
        video_scan_in_progress = true;
        if (xTaskCreatePinnedToCore(video_scan_task, "video_scan", 4096, NULL,
                                    VIDEO_SCAN_PRIORITY, NULL, VIDEO_SCAN_CORE) != pdPASS) {
            video_scan_in_progress = false;
        }
    }
    vTaskDelete(NULL);
}

static void video_schedule_scan(void)
{
    if (video_scan_in_progress) {
        video_rescan_requested = true;
        return;
    }
    video_rescan_requested = false;
    video_scan_in_progress = true;
    if (xTaskCreatePinnedToCore(video_scan_task, "video_scan", 4096, NULL, VIDEO_SCAN_PRIORITY,
                                NULL, VIDEO_SCAN_CORE) != pdPASS) {
        video_scan_in_progress = false;
        ESP_LOGW(TAG, "Failed to create video scan task");
    }
}

static void video_sync_event_handler(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    (void)arg;
    (void)base;
    if (id != EVENT_MEDIA_SYNC || data == NULL || !videoplayer_active) return;
    const event_media_sync_t *event = (const event_media_sync_t *)data;
    if (event->kind != MEDIA_SYNC_KIND_VIDEO) return;

    char text[96];
    if (event->state == MEDIA_SYNC_STATE_CHECKING) {
        snprintf(text, sizeof(text), "Checking online library...");
    } else if (event->state == MEDIA_SYNC_STATE_DOWNLOADING) {
        unsigned percent = event->current_size > 0
                               ? (unsigned)((event->current_bytes * 100U) / event->current_size)
                               : 0;
        snprintf(text, sizeof(text), "Downloading %"PRIu32"/%"PRIu32" - %u%%",
                 event->current_item, event->missing_count, percent);
    } else {
        snprintf(text, sizeof(text), "%s", event->message);
    }

    if (ui_manager_lock(250)) {
        if (video_sync_status_label != NULL) {
            lv_label_set_text(video_sync_status_label, text);
            lv_obj_set_style_text_color(video_sync_status_label,
                                        event->state == MEDIA_SYNC_STATE_ERROR
                                            ? lv_color_hex(0xFF453A)
                                            : event->state == MEDIA_SYNC_STATE_COMPLETE ||
                                                      event->state == MEDIA_SYNC_STATE_UP_TO_DATE
                                                  ? lv_color_hex(0x30D158)
                                                  : lv_color_hex(0x8E8E93),
                                        0);
        }
        ui_manager_unlock();
    }
    if (event->state == MEDIA_SYNC_STATE_COMPLETE ||
        event->state == MEDIA_SYNC_STATE_UP_TO_DATE ||
        event->state == MEDIA_SYNC_STATE_ERROR) {
        video_schedule_scan();
    }
}

typedef struct {
    atomic_bool cancelled;
    atomic_bool done;
    atomic_bool search_ready;
    atomic_uint thumbs_ready;
    atomic_uint refs;
    esp_err_t error;
    unsigned count;
    unsigned page;
    unsigned base;
    bool more;
    char query[YOUTUBE_QUERY_MAX + 1];
    youtube_result_t results[YOUTUBE_RESULTS_MAX];
    uint8_t *thumb_pixels[YOUTUBE_RESULTS_MAX];
} youtube_job_t;

#define YOUTUBE_THUMB_WIDTH 120
#define YOUTUBE_THUMB_HEIGHT 90
#define YOUTUBE_THUMB_STRIDE (YOUTUBE_THUMB_WIDTH * 2)
#define YOUTUBE_THUMB_PIXELS (YOUTUBE_THUMB_STRIDE * YOUTUBE_THUMB_HEIGHT)
#define YOUTUBE_LIST_MAX (YOUTUBE_PAGE_MAX * YOUTUBE_RESULTS_MAX)

static lv_obj_t *youtube_panel;
static lv_obj_t *youtube_query;
static lv_obj_t *youtube_keyboard;
static lv_obj_t *youtube_rows;
static lv_obj_t *youtube_search_spinner;
static lv_obj_t *youtube_more_button;
static lv_timer_t *youtube_timer;
static youtube_job_t *youtube_job;
static bool youtube_results_shown;
static unsigned youtube_thumbs_shown;
static char youtube_pending_query[YOUTUBE_QUERY_MAX + 1];
static unsigned youtube_pending_page;
static char youtube_active_query[YOUTUBE_QUERY_MAX + 1];
static unsigned youtube_next_page;
static unsigned youtube_result_count;
static EXT_RAM_BSS_ATTR youtube_result_t youtube_results[YOUTUBE_LIST_MAX];
static lv_obj_t *youtube_thumb_slots[YOUTUBE_LIST_MAX];
static lv_image_dsc_t youtube_thumbs[YOUTUBE_LIST_MAX];

static void youtube_job_release(youtube_job_t *job)
{
    if (atomic_fetch_sub(&job->refs, 1) == 1) {
        for (unsigned i = 0; i < YOUTUBE_RESULTS_MAX; ++i) free(job->thumb_pixels[i]);
        free(job);
    }
}

static uint8_t *youtube_decode_thumb(uint8_t *jpeg, size_t size)
{
    jpeg_dec_config_t config = DEFAULT_JPEG_DEC_CONFIG();
    config.output_type = JPEG_PIXEL_FORMAT_RGB565_LE;
    jpeg_dec_handle_t decoder = NULL;
    if (jpeg_dec_open(&config, &decoder) != JPEG_ERR_OK) return NULL;

    jpeg_dec_io_t io = {.inbuf = jpeg, .inbuf_len = size};
    jpeg_dec_header_info_t info;
    uint8_t *pixels = NULL;
    int out_len = 0;
    if (jpeg_dec_parse_header(decoder, &io, &info) == JPEG_ERR_OK &&
        info.width == YOUTUBE_THUMB_WIDTH && info.height == YOUTUBE_THUMB_HEIGHT &&
        jpeg_dec_get_outbuf_len(decoder, &out_len) == JPEG_ERR_OK &&
        out_len == YOUTUBE_THUMB_PIXELS) {
        pixels = heap_caps_aligned_alloc(16, YOUTUBE_THUMB_PIXELS, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        io.outbuf = pixels;
        if (pixels && jpeg_dec_process(decoder, &io) != JPEG_ERR_OK) {
            free(pixels);
            pixels = NULL;
        }
    }
    jpeg_dec_close(decoder);
    return pixels;
}

static void youtube_worker(void *arg)
{
    youtube_job_t *job = arg;
    job->error = youtube_service_search(job->query, job->page, job->results, &job->count,
                                        &job->more, &job->cancelled);
    atomic_store(&job->search_ready, true);
    if (job->error == ESP_OK && job->count && !atomic_load(&job->cancelled)) {
        uint8_t *jpeg = heap_caps_malloc(YOUTUBE_THUMB_MAX, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        for (unsigned i = 0; jpeg && i < job->count && !atomic_load(&job->cancelled); ++i) {
            size_t size;
            if (youtube_service_thumbnail(job->results[i].id, jpeg, &size, &job->cancelled) == ESP_OK &&
                !atomic_load(&job->cancelled)) {
                job->thumb_pixels[i] = youtube_decode_thumb(jpeg, size);
            }
            atomic_store(&job->thumbs_ready, i + 1);
        }
        free(jpeg);
    }
    atomic_store(&youtube_worker_busy, false);
    atomic_store(&job->done, true);
    youtube_job_release(job);
    vTaskDelete(NULL);
}

static void youtube_show_keyboard(bool visible)
{
    if (visible) {
        lv_obj_add_flag(youtube_rows, LV_OBJ_FLAG_HIDDEN);
        lv_obj_remove_flag(youtube_keyboard, LV_OBJ_FLAG_HIDDEN);
    } else {
        lv_obj_add_flag(youtube_keyboard, LV_OBJ_FLAG_HIDDEN);
        lv_obj_remove_flag(youtube_rows, LV_OBJ_FLAG_HIDDEN);
    }
}

static void youtube_start(const char *query, unsigned page)
{
    youtube_show_keyboard(false);
    if (play_task_handle) return;
    if (youtube_job) {
        if (youtube_results_shown) {
            strlcpy(youtube_pending_query, query, sizeof(youtube_pending_query));
            youtube_pending_page = page;
            atomic_store(&youtube_job->cancelled, true);
            lv_label_set_text(youtube_status, "");
            youtube_set_loading(youtube_search_spinner, true);
        }
        return;
    }
    if (!youtube_service_configured()) {
        lv_label_set_text(youtube_status, "Set up the HTTPS relay first");
        return;
    }
    youtube_job_t *job = heap_caps_calloc(1, sizeof(*job), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!job) {
        lv_label_set_text(youtube_status, "Not enough memory");
        return;
    }
    atomic_init(&job->refs, 2);
    atomic_init(&job->cancelled, false);
    atomic_init(&job->done, false);
    atomic_init(&job->search_ready, false);
    atomic_init(&job->thumbs_ready, 0);
    job->page = page;
    strlcpy(job->query, query, sizeof(job->query));
    if (atomic_exchange(&youtube_worker_busy, true)) {
        free(job);
        lv_label_set_text(youtube_status, "Previous request is stopping");
        return;
    }
    youtube_job = job;
    youtube_results_shown = false;
    youtube_thumbs_shown = 0;
    if (xTaskCreate(youtube_worker, "youtube", 6144, job, 3, NULL) != pdPASS) {
        youtube_job = NULL;
        atomic_store(&youtube_worker_busy, false);
        free(job);
        lv_label_set_text(youtube_status, "Could not start request");
        return;
    }
    lv_label_set_text(youtube_status, "");
    youtube_set_loading(youtube_search_spinner, true);
}

static void youtube_choose(lv_event_t *event)
{
    if ((youtube_job && !youtube_results_shown) || youtube_pending_query[0] || play_task_handle) return;
    if (youtube_job) atomic_store(&youtube_job->cancelled, true);
    const youtube_result_t *selected = lv_event_get_user_data(event);
    videoplayer_open_file(selected->id, selected->title,
                           selected->duration_s * YOUTUBE_STREAM_FPS, YOUTUBE_STREAM_FPS, true);
}

static void youtube_free_thumbs(void)
{
    for (unsigned i = 0; i < youtube_result_count; ++i) {
        if (youtube_thumbs[i].data) {
            lv_image_cache_drop(&youtube_thumbs[i]);
            free((void *)youtube_thumbs[i].data);
            youtube_thumbs[i].data = NULL;
        }
    }
    youtube_result_count = 0;
}

static void youtube_load_more(lv_event_t *event)
{
    (void)event;
    if (youtube_next_page && youtube_active_query[0]) {
        youtube_start(youtube_active_query, youtube_next_page);
    }
}

static void youtube_render_results(youtube_job_t *job)
{
    youtube_results_shown = true;
    youtube_set_loading(youtube_search_spinner, false);
    if (job->error != ESP_OK) {
        ESP_LOGW(TAG, "YouTube search failed: %s", esp_err_to_name(job->error));
        if (job->error == ESP_ERR_NOT_FOUND && job->page) {
            lv_label_set_text(youtube_status, "Tìm lại để tải thêm kết quả");
            if (youtube_more_button) lv_obj_add_flag(youtube_more_button, LV_OBJ_FLAG_HIDDEN);
        } else {
            lv_label_set_text(youtube_status, "Search failed. Check Wi-Fi and relay");
        }
        return;
    }
    int32_t scroll_y = job->page ? lv_obj_get_scroll_y(youtube_rows) : 0;
    if (!job->page) {
        lv_obj_clean(youtube_rows);
        youtube_more_button = NULL;
        youtube_free_thumbs();
        strlcpy(youtube_active_query, job->query, sizeof(youtube_active_query));
    } else if (youtube_more_button) {
        lv_obj_delete(youtube_more_button);
        youtube_more_button = NULL;
    }
    job->base = youtube_result_count;
    for (unsigned item_index = 0; item_index < job->count && youtube_result_count < YOUTUBE_LIST_MAX; ++item_index) {
        unsigned i = youtube_result_count++;
        youtube_results[i] = job->results[item_index];
        const youtube_result_t *item = &youtube_results[i];
        lv_obj_t *button = lv_button_create(youtube_rows);
        lv_obj_set_size(button, lv_pct(100), 104);
        lv_obj_set_style_pad_all(button, 0, 0);
        lv_obj_set_style_bg_color(button, lv_color_hex(0x17171A), 0);
        lv_obj_set_style_bg_color(button, lv_color_hex(0x2D2D32), LV_STATE_PRESSED);
        lv_obj_set_style_radius(button, 10, 0);
        lv_obj_set_style_shadow_width(button, 0, 0);
        lv_obj_add_event_cb(button, youtube_choose, LV_EVENT_CLICKED, &youtube_results[i]);

        lv_obj_t *thumb = lv_obj_create(button);
        lv_obj_set_size(thumb, YOUTUBE_THUMB_WIDTH, YOUTUBE_THUMB_HEIGHT);
        lv_obj_align(thumb, LV_ALIGN_LEFT_MID, 7, 0);
        lv_obj_set_style_pad_all(thumb, 0, 0);
        lv_obj_set_style_border_width(thumb, 0, 0);
        lv_obj_set_style_radius(thumb, 6, 0);
        lv_obj_set_style_clip_corner(thumb, true, 0);
        lv_obj_set_style_bg_color(thumb, lv_color_hex(0x29292E), 0);
        lv_obj_remove_flag(thumb, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);
        youtube_thumb_slots[i] = lv_image_create(thumb);
        lv_obj_center(youtube_thumb_slots[i]);
        if (item->duration_s) {
            lv_obj_t *duration = lv_label_create(thumb);
            lv_obj_set_style_bg_color(duration, lv_color_black(), 0);
            lv_obj_set_style_bg_opa(duration, LV_OPA_90, 0);
            lv_obj_set_style_pad_hor(duration, 4, 0);
            lv_obj_set_style_radius(duration, 3, 0);
            lv_obj_set_style_text_color(duration, lv_color_white(), 0);
            lv_obj_set_style_text_font(duration, &lv_font_montserrat_14, 0);
            show_video_time(duration, item->duration_s);
            lv_obj_align(duration, LV_ALIGN_BOTTOM_RIGHT, -3, -3);
        }

        lv_obj_t *label = lv_label_create(button);
        lv_obj_set_size(label, 207, 48);
        lv_obj_set_style_text_color(label, lv_color_white(), 0);
        lv_obj_set_style_text_font(label, &ui_font_vietnamese_18, 0);
        lv_label_set_long_mode(label, LV_LABEL_LONG_DOT);
        lv_label_set_text(label, item->title);
        lv_obj_align(label, LV_ALIGN_TOP_LEFT, 138, 12);
        if (item->channel[0]) {
            lv_obj_t *channel = lv_label_create(button);
            lv_obj_set_width(channel, 207);
            lv_label_set_long_mode(channel, LV_LABEL_LONG_DOT);
            lv_obj_set_style_text_font(channel, &ui_font_vietnamese_18, 0);
            lv_obj_set_style_text_color(channel, lv_color_hex(0xA5A5AC), 0);
            lv_label_set_text(channel, item->channel);
            lv_obj_align(channel, LV_ALIGN_BOTTOM_LEFT, 138, -11);
        }
    }
    youtube_next_page = 0;
    if (job->more && job->page + 1 < YOUTUBE_PAGE_MAX && youtube_result_count < YOUTUBE_LIST_MAX) {
        youtube_next_page = job->page + 1;
        youtube_more_button = lv_button_create(youtube_rows);
        lv_obj_set_size(youtube_more_button, lv_pct(100), 52);
        lv_obj_set_style_bg_color(youtube_more_button, lv_color_hex(0x29292E), 0);
        lv_obj_set_style_shadow_width(youtube_more_button, 0, 0);
        lv_obj_add_event_cb(youtube_more_button, youtube_load_more, LV_EVENT_CLICKED, NULL);
        lv_obj_t *label = lv_label_create(youtube_more_button);
        lv_obj_set_style_text_font(label, &ui_font_vietnamese_18, 0);
        lv_label_set_text(label, "Tải thêm");
        lv_obj_center(label);
    }
    lv_obj_update_layout(youtube_rows);
    lv_obj_scroll_to_y(youtube_rows, scroll_y, LV_ANIM_OFF);
    lv_label_set_text(youtube_status, youtube_result_count ? "" : "No videos found");
}

static void youtube_check_job(lv_timer_t *timer)
{
    (void)timer;
    youtube_job_t *job = youtube_job;
    if (!job) return;
    session_manager_note_activity(SESSION_REASON_POWER_EVENT);
    const bool done = atomic_load(&job->done);
    if (!youtube_results_shown && atomic_load(&job->search_ready)) youtube_render_results(job);
    const unsigned ready = atomic_load(&job->thumbs_ready);
    while (youtube_thumbs_shown < ready) {
        unsigned item_index = youtube_thumbs_shown++;
        unsigned i = job->base + item_index;
        if (i >= youtube_result_count || !job->thumb_pixels[item_index]) continue;
        youtube_thumbs[i] = (lv_image_dsc_t){
            .header = {.magic = LV_IMAGE_HEADER_MAGIC, .cf = LV_COLOR_FORMAT_RGB565,
                       .w = YOUTUBE_THUMB_WIDTH, .h = YOUTUBE_THUMB_HEIGHT, .stride = YOUTUBE_THUMB_STRIDE},
            .data_size = YOUTUBE_THUMB_PIXELS,
            .data = job->thumb_pixels[item_index],
        };
        job->thumb_pixels[item_index] = NULL;
        lv_image_set_src(youtube_thumb_slots[i], &youtube_thumbs[i]);
    }
    if (done) {
        youtube_job = NULL;
        youtube_job_release(job);
        if (youtube_pending_query[0]) {
            youtube_set_loading(youtube_search_spinner, false);
            youtube_start(youtube_pending_query, youtube_pending_page);
            youtube_pending_query[0] = '\0';
        }
    }
}

static void youtube_search_event(lv_event_t *event)
{
    lv_event_code_t code = lv_event_get_code(event);
    if (code == LV_EVENT_CANCEL) {
        youtube_show_keyboard(false);
    } else if (code == LV_EVENT_READY || code == LV_EVENT_CLICKED) {
        const char *query = lv_textarea_get_text(youtube_query);
        if (!query[0] || strlen(query) > YOUTUBE_QUERY_MAX) {
            lv_label_set_text(youtube_status, "Enter a shorter search query");
            return;
        }
        youtube_start(query, 0);
    }
}

static void youtube_edit_event(lv_event_t *event)
{
    (void)event;
    if (!youtube_job || youtube_results_shown) youtube_show_keyboard(true);
}

static void youtube_create_panel(void)
{
    youtube_panel = lv_obj_create(list_container);
    lv_obj_set_size(youtube_panel, 410, 502);
    lv_obj_set_style_bg_color(youtube_panel, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(youtube_panel, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(youtube_panel, 0, 0);
    lv_obj_set_style_border_width(youtube_panel, 0, 0);
    lv_obj_set_style_pad_all(youtube_panel, 0, 0);
    lv_obj_clear_flag(youtube_panel, LV_OBJ_FLAG_SCROLLABLE);
    ui_manager_create_back_button(youtube_panel, list_back_click_cb, NULL);

    lv_obj_t *title = lv_label_create(youtube_panel);
    lv_label_set_text(title, "YouTube");
    lv_obj_set_style_text_font(title, &ui_font_Title, 0);
    lv_obj_align(title, LV_ALIGN_TOP_MID, 0, 18);

    youtube_query = lv_textarea_create(youtube_panel);
    lv_textarea_set_one_line(youtube_query, true);
    lv_textarea_set_max_length(youtube_query, YOUTUBE_QUERY_MAX);
    lv_textarea_set_placeholder_text(youtube_query, "Search videos");
    lv_obj_set_size(youtube_query, 302, 50);
    lv_obj_align(youtube_query, LV_ALIGN_TOP_LEFT, 22, 65);
    lv_obj_add_event_cb(youtube_query, youtube_edit_event, LV_EVENT_CLICKED, NULL);

    lv_obj_t *search = lv_button_create(youtube_panel);
    lv_obj_set_size(search, 56, 50);
    lv_obj_align(search, LV_ALIGN_TOP_RIGHT, -22, 65);
    lv_obj_add_event_cb(search, youtube_search_event, LV_EVENT_CLICKED, NULL);
    lv_obj_t *icon = lv_label_create(search);
    lv_label_set_text(icon, "Find");
    lv_obj_center(icon);

    youtube_status = lv_label_create(youtube_panel);
    lv_obj_set_width(youtube_status, 366);
    lv_obj_set_style_text_align(youtube_status, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_align(youtube_status, LV_ALIGN_TOP_MID, 0, 126);

    youtube_rows = lv_obj_create(youtube_panel);
    lv_obj_set_size(youtube_rows, 366, 320);
    lv_obj_align(youtube_rows, LV_ALIGN_BOTTOM_MID, 0, -25);
    lv_obj_set_flex_flow(youtube_rows, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_all(youtube_rows, 4, 0);
    lv_obj_set_style_bg_opa(youtube_rows, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(youtube_rows, 0, 0);
    lv_obj_set_scroll_dir(youtube_rows, LV_DIR_VER);
    lv_obj_set_scrollbar_mode(youtube_rows, LV_SCROLLBAR_MODE_OFF);

    youtube_search_spinner = youtube_loading_arc(youtube_panel);
    lv_obj_align(youtube_search_spinner, LV_ALIGN_CENTER, 0, 24);

    youtube_keyboard = lv_keyboard_create(youtube_panel);
    lv_obj_set_size(youtube_keyboard, 366, 208);
    lv_obj_align(youtube_keyboard, LV_ALIGN_BOTTOM_MID, 0, -25);
    lv_keyboard_set_textarea(youtube_keyboard, youtube_query);
    lv_obj_add_event_cb(youtube_keyboard, youtube_search_event, LV_EVENT_READY, NULL);
    lv_obj_add_event_cb(youtube_keyboard, youtube_search_event, LV_EVENT_CANCEL, NULL);
    youtube_show_keyboard(false);
}

static esp_err_t videoplayer_init(void)
{
    static bool initialized;
    if (initialized) return ESP_OK;
    if (!ui_manager_lock(1000)) return ESP_ERR_TIMEOUT;

    esp_err_t err = event_bus_subscribe(EVENT_MEDIA_SYNC, video_sync_event_handler, NULL);
    if (err != ESP_OK) {
        ui_manager_unlock();
        return err;
    }
    screen = ui_manager_create_screen();
    lv_obj_set_style_bg_color(screen, lv_color_hex(0x000000), 0);
    lv_obj_set_style_bg_opa(screen, LV_OPA_COVER, 0);

    // 1. FILE LIST CONTAINER
    list_container = lv_obj_create(screen);
    lv_obj_set_size(list_container, VIDEOPLAYER_SCREEN_WIDTH, VIDEOPLAYER_SCREEN_HEIGHT);
    lv_obj_align(list_container, LV_ALIGN_CENTER, 0, 0);
    lv_obj_set_style_bg_opa(list_container, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(list_container, 0, 0);
    lv_obj_set_style_pad_all(list_container, 0, 0);
    lv_obj_clear_flag(list_container, LV_OBJ_FLAG_SCROLLABLE);

    // Back Button (Top Left)
    (void)ui_manager_create_back_button(list_container, list_back_click_cb, NULL);

    // Title
    lv_obj_t *title_label = lv_label_create(list_container);
    lv_label_set_text(title_label, "Videos");
    lv_obj_set_style_text_color(title_label, lv_color_hex(0xFFFFFFFF), 0);
    lv_obj_set_style_text_font(title_label, &ui_font_Title, 0);
    lv_obj_align(title_label, LV_ALIGN_TOP_MID, 0, 18);

    video_sync_status_label = lv_label_create(list_container);
    lv_label_set_text(video_sync_status_label, "");
    lv_obj_set_width(video_sync_status_label, 280);
    lv_label_set_long_mode(video_sync_status_label, LV_LABEL_LONG_DOT);
    lv_obj_set_style_text_align(video_sync_status_label, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_color(video_sync_status_label, lv_color_hex(0x8E8E93), 0);
    lv_obj_set_style_text_font(video_sync_status_label, &lv_font_montserrat_14, 0);
    lv_obj_align(video_sync_status_label, LV_ALIGN_TOP_MID, 0, 40);

    // Scroll container
    scroll_container = lv_obj_create(list_container);
    lv_obj_set_size(scroll_container, VIDEOPLAYER_CONTAINER_WIDTH, VIDEOPLAYER_CONTAINER_HEIGHT);
    lv_obj_align(scroll_container, LV_ALIGN_TOP_MID, 0, VIDEOPLAYER_TOP_PADDING);
    lv_obj_set_style_bg_opa(scroll_container, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(scroll_container, 0, 0);
    lv_obj_set_style_pad_left(scroll_container, 0, 0);
    lv_obj_set_style_pad_right(scroll_container, 0, 0);
    lv_obj_set_style_pad_top(scroll_container, 4, 0);
    lv_obj_set_style_pad_bottom(scroll_container, 20, 0);
    lv_obj_set_scroll_dir(scroll_container, LV_DIR_VER);
    lv_obj_set_scrollbar_mode(scroll_container, LV_SCROLLBAR_MODE_OFF);
    lv_obj_set_layout(scroll_container, LV_LAYOUT_FLEX);
    lv_obj_set_flex_flow(scroll_container, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(scroll_container, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_START);
    lv_obj_set_style_pad_row(scroll_container, 10, 0);

    // 2. PLAYBACK CONTAINER
    playback_container = lv_obj_create(screen);
    lv_obj_set_size(playback_container, VIDEOPLAYER_SCREEN_WIDTH, VIDEOPLAYER_SCREEN_HEIGHT);
    lv_obj_align(playback_container, LV_ALIGN_CENTER, 0, 0);
    lv_obj_set_style_bg_color(playback_container, lv_color_hex(0x000000), 0);
    lv_obj_set_style_bg_opa(playback_container, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(playback_container, 0, 0);
    lv_obj_set_style_pad_all(playback_container, 0, 0);
    lv_obj_clear_flag(playback_container, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(playback_container, LV_OBJ_FLAG_HIDDEN);

    // Back Button (Top Left)
    (void)ui_manager_create_back_button(playback_container,
                                        playback_back_click_cb, NULL);

    // Canvas object for display
    canvas = lv_canvas_create(playback_container);
    lv_obj_set_size(canvas, DISP_WIDTH, DISP_HEIGHT);
    lv_obj_align(canvas, LV_ALIGN_CENTER, 0, -50);
    lv_obj_remove_flag(canvas, LV_OBJ_FLAG_CLICKABLE);

    youtube_spinner = youtube_loading_arc(playback_container);
    lv_obj_align_to(youtube_spinner, canvas, LV_ALIGN_CENTER, 0, 0);

    // Video name title label below canvas
    playback_title_label = lv_label_create(playback_container);
    lv_label_set_text(playback_title_label, "Playing...");
    lv_obj_set_width(playback_title_label, VIDEOPLAYER_CONTAINER_WIDTH);
    lv_label_set_long_mode(playback_title_label, LV_LABEL_LONG_DOT);
    lv_obj_set_style_text_align(playback_title_label, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_color(playback_title_label, lv_color_hex(0x8E8E93), 0);
    lv_obj_set_style_text_font(playback_title_label, &ui_font_vietnamese_18, 0);
    lv_obj_align(playback_title_label, LV_ALIGN_CENTER, 0, 75);

    // Progress container
    lv_obj_t *progress_container = lv_obj_create(playback_container);
    lv_obj_set_size(progress_container, VIDEOPLAYER_CONTAINER_WIDTH, 30);
    lv_obj_align(progress_container, LV_ALIGN_CENTER, 0, 115);
    lv_obj_set_style_bg_opa(progress_container, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(progress_container, 0, 0);
    lv_obj_set_style_pad_all(progress_container, 0, 0);
    lv_obj_clear_flag(progress_container, LV_OBJ_FLAG_SCROLLABLE);

    // Left time label (Elapsed time)
    time_elapsed_label = lv_label_create(progress_container);
    lv_label_set_text(time_elapsed_label, "00:00");
    lv_obj_set_style_text_color(time_elapsed_label, lv_color_hex(0x8E8E93), 0);
    lv_obj_set_style_text_font(time_elapsed_label, &lv_font_montserrat_14, 0);
    lv_obj_align(time_elapsed_label, LV_ALIGN_LEFT_MID, 0, 0);

    // Right time label (Total time)
    time_total_label = lv_label_create(progress_container);
    lv_label_set_text(time_total_label, "00:00");
    lv_obj_set_style_text_color(time_total_label, lv_color_hex(0x8E8E93), 0);
    lv_obj_set_style_text_font(time_total_label, &lv_font_montserrat_14, 0);
    lv_obj_align(time_total_label, LV_ALIGN_RIGHT_MID, 0, 0);

    // Progress bar
    video_progress_bar = lv_slider_create(progress_container);
    lv_obj_set_size(video_progress_bar, VIDEOPLAYER_CONTAINER_WIDTH - 148, 7);
    lv_obj_align(video_progress_bar, LV_ALIGN_CENTER, 0, 0);
    lv_obj_set_style_bg_color(video_progress_bar, lv_color_hex(0x2C2C2E), 0);
    lv_obj_set_style_bg_opa(video_progress_bar, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(video_progress_bar, 3, 0);
    lv_obj_set_style_bg_color(video_progress_bar, lv_color_hex(0x00C7BE), LV_PART_INDICATOR);
    lv_obj_set_style_bg_color(video_progress_bar, lv_color_white(), LV_PART_KNOB);
    lv_obj_set_ext_click_area(video_progress_bar, 14);
    lv_obj_add_event_cb(video_progress_bar, youtube_slider_event, LV_EVENT_ALL, NULL);
    lv_slider_set_range(video_progress_bar, 0, 100);
    lv_slider_set_value(video_progress_bar, 0, LV_ANIM_OFF);

    youtube_quality_button = lv_button_create(playback_container);
    lv_obj_set_size(youtube_quality_button, 101, 44);
    lv_obj_align(youtube_quality_button, LV_ALIGN_TOP_RIGHT, -22, 8);
    lv_obj_set_style_bg_color(youtube_quality_button, lv_color_hex(0x27272C), 0);
    lv_obj_set_style_shadow_width(youtube_quality_button, 0, 0);
    lv_obj_add_event_cb(youtube_quality_button, youtube_quality_event, LV_EVENT_CLICKED, NULL);
    youtube_quality_label = lv_label_create(youtube_quality_button);
    lv_obj_set_style_text_font(youtube_quality_label, &ui_font_vietnamese_18, 0);
    lv_obj_center(youtube_quality_label);
    lv_obj_add_flag(youtube_quality_button, LV_OBJ_FLAG_HIDDEN);

    // Control bar container
    lv_obj_t *control_bar = lv_obj_create(playback_container);
    lv_obj_set_size(control_bar, VIDEOPLAYER_CONTAINER_WIDTH, 60);
    lv_obj_align(control_bar, LV_ALIGN_BOTTOM_MID, 0, -25);
    lv_obj_set_style_bg_opa(control_bar, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(control_bar, 0, 0);
    lv_obj_set_style_pad_all(control_bar, 0, 0);
    lv_obj_clear_flag(control_bar, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_layout(control_bar, LV_LAYOUT_FLEX);
    lv_obj_set_flex_flow(control_bar, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(control_bar, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(control_bar, 16, 0); // Spacing reduced to 16px to fit 5 buttons beautifully

    // 1. Volume Down button
    lv_obj_t *vol_down_btn = lv_button_create(control_bar);
    lv_obj_set_size(vol_down_btn, 42, 42);
    lv_obj_set_style_radius(vol_down_btn, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(vol_down_btn, lv_color_hex(0x1C1C1E), 0);
    lv_obj_set_style_border_width(vol_down_btn, 0, 0);
    lv_obj_clear_flag(vol_down_btn, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_event_cb(vol_down_btn, vol_down_click_cb, LV_EVENT_CLICKED, NULL);

    lv_obj_t *vol_down_icon = lv_label_create(vol_down_btn);
    lv_label_set_text(vol_down_icon, LV_SYMBOL_VOLUME_MID);
    lv_obj_set_style_text_color(vol_down_icon, lv_color_hex(0xFFFFFFFF), 0);
    lv_obj_set_style_text_font(vol_down_icon, &lv_font_montserrat_14, 0);
    lv_obj_center(vol_down_icon);

    // 2. Rewind button
    lv_obj_t *rewind_btn = lv_button_create(control_bar);
    lv_obj_set_size(rewind_btn, 42, 42);
    lv_obj_set_style_radius(rewind_btn, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(rewind_btn, lv_color_hex(0x1C1C1E), 0);
    lv_obj_set_style_border_width(rewind_btn, 0, 0);
    lv_obj_clear_flag(rewind_btn, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_event_cb(rewind_btn, rewind_click_cb, LV_EVENT_CLICKED, NULL);

    lv_obj_t *rewind_icon = lv_label_create(rewind_btn);
    lv_label_set_text(rewind_icon, LV_SYMBOL_PREV);
    lv_obj_set_style_text_color(rewind_icon, lv_color_hex(0xFFFFFFFF), 0);
    lv_obj_set_style_text_font(rewind_icon, &lv_font_montserrat_14, 0);
    lv_obj_center(rewind_icon);

    // 3. Play/Pause button
    lv_obj_t *play_pause_btn = lv_button_create(control_bar);
    lv_obj_set_size(play_pause_btn, 50, 50); // Highlighted and slightly larger center button
    lv_obj_set_style_radius(play_pause_btn, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(play_pause_btn, lv_color_hex(0x00C7BE), 0);
    lv_obj_set_style_border_width(play_pause_btn, 0, 0);
    lv_obj_clear_flag(play_pause_btn, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_event_cb(play_pause_btn, play_pause_click_cb, LV_EVENT_CLICKED, NULL);

    play_pause_btn_label = lv_label_create(play_pause_btn);
    lv_label_set_text(play_pause_btn_label, LV_SYMBOL_PAUSE);
    lv_obj_set_style_text_color(play_pause_btn_label, lv_color_hex(0xFFFFFFFF), 0);
    lv_obj_set_style_text_font(play_pause_btn_label, &lv_font_montserrat_14, 0);
    lv_obj_center(play_pause_btn_label);

    // 4. Forward button
    lv_obj_t *forward_btn = lv_button_create(control_bar);
    lv_obj_set_size(forward_btn, 42, 42);
    lv_obj_set_style_radius(forward_btn, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(forward_btn, lv_color_hex(0x1C1C1E), 0);
    lv_obj_set_style_border_width(forward_btn, 0, 0);
    lv_obj_clear_flag(forward_btn, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_event_cb(forward_btn, forward_click_cb, LV_EVENT_CLICKED, NULL);

    lv_obj_t *forward_icon = lv_label_create(forward_btn);
    lv_label_set_text(forward_icon, LV_SYMBOL_NEXT);
    lv_obj_set_style_text_color(forward_icon, lv_color_hex(0xFFFFFFFF), 0);
    lv_obj_set_style_text_font(forward_icon, &lv_font_montserrat_14, 0);
    lv_obj_center(forward_icon);

    // 5. Volume Up button
    lv_obj_t *vol_up_btn = lv_button_create(control_bar);
    lv_obj_set_size(vol_up_btn, 42, 42);
    lv_obj_set_style_radius(vol_up_btn, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(vol_up_btn, lv_color_hex(0x1C1C1E), 0);
    lv_obj_set_style_border_width(vol_up_btn, 0, 0);
    lv_obj_clear_flag(vol_up_btn, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_event_cb(vol_up_btn, vol_up_click_cb, LV_EVENT_CLICKED, NULL);

    lv_obj_t *vol_up_icon = lv_label_create(vol_up_btn);
    lv_label_set_text(vol_up_icon, LV_SYMBOL_VOLUME_MAX);
    lv_obj_set_style_text_color(vol_up_icon, lv_color_hex(0xFFFFFFFF), 0);
    lv_obj_set_style_text_font(vol_up_icon, &lv_font_montserrat_14, 0);
    lv_obj_center(vol_up_icon);

    // Volume OSD popup (hidden by default)
    lv_obj_t *vol_osd_bg = lv_obj_create(playback_container);
    lv_obj_set_size(vol_osd_bg, 140, 40);
    lv_obj_align(vol_osd_bg, LV_ALIGN_TOP_MID, 0, 90);
    lv_obj_set_style_radius(vol_osd_bg, 20, 0);
    lv_obj_set_style_bg_color(vol_osd_bg, lv_color_hex(0x2C2C2E), 0);
    lv_obj_set_style_bg_opa(vol_osd_bg, LV_OPA_80, 0);
    lv_obj_set_style_border_width(vol_osd_bg, 0, 0);
    lv_obj_clear_flag(vol_osd_bg, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_flag(vol_osd_bg, LV_OBJ_FLAG_HIDDEN);

    volume_osd_label = lv_label_create(vol_osd_bg);
    lv_label_set_text(volume_osd_label, "Vol: 75%");
    lv_obj_set_style_text_color(volume_osd_label, lv_color_hex(0xFFFFFFFF), 0);
    lv_obj_set_style_text_font(volume_osd_label, &ui_font_Title, 0);
    lv_obj_center(volume_osd_label);

    ui_manager_unlock();
    initialized = true;
    return ESP_OK;
}

static esp_err_t videoplayer_enter(void *param)
{
    (void)param;
    videoplayer_active = true;
    videoplayer_exiting = false;
    esp_err_t err = screen_manager_show(screen);
    if (err != ESP_OK) {
        videoplayer_active = false;
        return err;
    }

    if (ui_manager_lock(1000)) {
        lv_obj_add_flag(playback_container, LV_OBJ_FLAG_HIDDEN);
        lv_obj_remove_flag(list_container, LV_OBJ_FLAG_HIDDEN);
        show_scan_message_locked(video_scan_in_progress ? "Scanning videos..." : "Scanning videos...");
        lv_label_set_text(video_sync_status_label, "Checking online library...");
        ui_manager_unlock();
    } else {
        ESP_LOGW(TAG, "Failed to refresh list: display lock timeout");
    }

    video_schedule_scan();
    esp_err_t sync_err = media_sync_service_request(MEDIA_SYNC_KIND_VIDEO);
    if (sync_err != ESP_OK && sync_err != ESP_ERR_INVALID_STATE) {
        ESP_LOGW(TAG, "Cannot start video sync: %s", esp_err_to_name(sync_err));
    } else if (sync_err == ESP_ERR_INVALID_STATE) {
        event_media_sync_t snapshot = {0};
        if (media_sync_service_get_snapshot(&snapshot) == ESP_OK &&
            snapshot.kind != MEDIA_SYNC_KIND_VIDEO && ui_manager_lock(250)) {
            lv_label_set_text(video_sync_status_label, "Media sync busy; using local files");
            ui_manager_unlock();
        }
    }
    return ESP_OK;
}

static esp_err_t videoplayer_exit(void)
{
    videoplayer_active = false;
    videoplayer_request_stop(true);
    for (int i = 0; i < 100 && play_task_handle != NULL; ++i) {
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    if (play_task_handle != NULL) {
        ESP_LOGW(TAG, "Video task did not exit before app leave");
    }
    return ESP_OK;
}

static esp_err_t youtube_enter(void *param)
{
    (void)param;
    if (!ui_manager_lock(1000)) return ESP_ERR_TIMEOUT;
    youtube_create_panel();
    lv_label_set_text(youtube_status, youtube_service_configured()
                        ? "Enter a search query" : "Set up the HTTPS relay first");
    lv_obj_add_flag(playback_container, LV_OBJ_FLAG_HIDDEN);
    lv_obj_remove_flag(list_container, LV_OBJ_FLAG_HIDDEN);
    youtube_timer = lv_timer_create(youtube_check_job, 250, NULL);
    esp_err_t err = youtube_timer ? screen_manager_show(screen) : ESP_ERR_NO_MEM;
    if (err != ESP_OK) {
        if (youtube_timer) lv_timer_delete(youtube_timer);
        youtube_timer = NULL;
        lv_obj_delete(youtube_panel);
        youtube_panel = NULL;
    }
    videoplayer_exiting = false;
    ui_manager_unlock();
    return err;
}

static esp_err_t youtube_exit(void)
{
    if (!ui_manager_lock(1000)) return ESP_ERR_TIMEOUT;
    videoplayer_request_stop(true);
    lv_timer_delete(youtube_timer);
    youtube_timer = NULL;
    lv_obj_delete(youtube_panel);
    youtube_free_thumbs();
    youtube_panel = NULL;
    youtube_job_t *job = youtube_job;
    youtube_job = NULL;
    youtube_pending_query[0] = '\0';
    youtube_active_query[0] = '\0';
    youtube_more_button = NULL;
    youtube_next_page = 0;
    if (job) atomic_store(&job->cancelled, true);
    ui_manager_unlock();
    if (job) {
        for (unsigned i = 0; i < 20 && !atomic_load(&job->done); ++i) vTaskDelay(1);
        youtube_job_release(job);
    }
    return videoplayer_exit();
}

const app_t *youtube_app_descriptor(void)
{
    static const app_t app = {
        .id = APP_ID_YOUTUBE,
        .name = "YouTube",
        .init = videoplayer_init,
        .enter = youtube_enter,
        .exit = youtube_exit,
    };
    return &app;
}

const app_t *videoplayer_app_descriptor(void)
{
    static const app_t app = {
        .id = APP_ID_VIDEOPLAYER,
        .name = "Video Player",
        .init = videoplayer_init,
        .enter = videoplayer_enter,
        .exit = videoplayer_exit,
    };
    return &app;
}
