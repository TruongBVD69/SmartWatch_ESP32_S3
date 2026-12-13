#include "youtube_service.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <inttypes.h>


#include "esp_crt_bundle.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "sdkconfig.h"


#define SEARCH_BYTES 4096

bool youtube_service_configured(void)
{
    return strncmp(CONFIG_SMARTWATCH_YOUTUBE_RELAY_URL, "https://", 8) == 0 &&
           CONFIG_SMARTWATCH_YOUTUBE_RELAY_URL[8] != '\0' &&
           CONFIG_SMARTWATCH_YOUTUBE_RELAY_TOKEN[0] != '\0';
}

static bool id_char(unsigned char c)
{
    return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') ||
           (c >= 'A' && c <= 'Z') || c == '-' || c == '_';
}

static bool valid_id(const char *id)
{
    return strlen(id) == 11 && strspn(id, "0123456789abcdefghijklmnopqrstuvwxyz"
                                       "ABCDEFGHIJKLMNOPQRSTUVWXYZ-_") == 11;
}

typedef struct {
    atomic_uint duration;
    atomic_uint start_s;
} youtube_stream_headers_t;

static esp_err_t stream_header_received(esp_http_client_event_t *event)
{
    if (event->event_id == HTTP_EVENT_ON_HEADER) {
        youtube_stream_headers_t *headers = event->user_data;
        char *end = NULL;
        unsigned long seconds = strtoul(event->header_value, &end, 10);
        if (end != event->header_value && !*end && seconds <= YOUTUBE_DURATION_MAX) {
            if (strcasecmp(event->header_key, "X-SmartWatch-Duration") == 0) {
                atomic_store(&headers->duration, (unsigned)seconds);
            } else if (strcasecmp(event->header_key, "X-SmartWatch-Start") == 0) {
                atomic_store(&headers->start_s, (unsigned)seconds);
            }
        }
    }
    return ESP_OK;
}

static esp_http_client_handle_t open_request(const char *route, const char *value,
                                             int timeout_ms, int receive_buffer, int64_t *length,
                                             youtube_stream_headers_t *headers)
{
    if (!youtube_service_configured()) return NULL;

    char url[640];
    const char *base = CONFIG_SMARTWATCH_YOUTUBE_RELAY_URL;
    size_t base_len = strlen(base);
    while (base_len > 0 && base[base_len - 1] == '/') --base_len;
    int offset = snprintf(url, sizeof(url), "%.*s/api/youtube/%s", (int)base_len, base, route);
    if (offset < 0 || offset >= sizeof(url)) return NULL;
    const char hex[] = "0123456789ABCDEF";
    for (const unsigned char *p = (const unsigned char *)value; *p; ++p) {
        if (offset + 3 >= sizeof(url)) return NULL;
        if (id_char(*p)) {
            url[offset++] = (char)*p;
        } else {
            url[offset++] = '%';
            url[offset++] = hex[*p >> 4];
            url[offset++] = hex[*p & 15];
        }
    }
    url[offset] = '\0';

    const esp_http_client_config_t config = {
        .url = url,
        .timeout_ms = timeout_ms,
        .buffer_size = receive_buffer,
        .disable_auto_redirect = true,
        .crt_bundle_attach = esp_crt_bundle_attach,
        .event_handler = headers ? stream_header_received : NULL,
        .user_data = headers,
    };
    esp_http_client_handle_t client = esp_http_client_init(&config);
    if (!client) return NULL;
    if (esp_http_client_set_header(client, "Authorization",
                                   "Bearer " CONFIG_SMARTWATCH_YOUTUBE_RELAY_TOKEN) == ESP_OK &&
        esp_http_client_open(client, 0) == ESP_OK) {
        *length = esp_http_client_fetch_headers(client);
        if (*length >= 0) return client;
    }
    esp_http_client_cleanup(client);
    return NULL;
}

esp_err_t youtube_service_search(const char *query, unsigned page, youtube_result_t *results,
                                 unsigned *count, bool *more, const atomic_bool *cancel)
{
    *count = 0;
    *more = false;
    if (page >= YOUTUBE_PAGE_MAX) return ESP_ERR_INVALID_ARG;
    char route[32];
    snprintf(route, sizeof(route), "search?v=3&page=%u&q=", page);
    int64_t length;
    esp_http_client_handle_t client = open_request(route, query, 17000, 1024, &length, NULL);
    if (!client) return ESP_FAIL;
    char *body = NULL;
    esp_err_t result = ESP_FAIL;
    int status = esp_http_client_get_status_code(client);
    if (status == 409) {
        result = ESP_ERR_NOT_FOUND;
        goto done;
    }
    if (status != 200 || length >= SEARCH_BYTES) goto done;
    body = heap_caps_malloc(SEARCH_BYTES, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!body) {
        result = ESP_ERR_NO_MEM;
        goto done;
    }
    int used = 0;
    while (!atomic_load(cancel) && used < SEARCH_BYTES - 1) {
        int bytes = esp_http_client_read(client, body + used, SEARCH_BYTES - 1 - used);
        if (bytes < 0) goto done;
        if (bytes == 0) break;
        used += bytes;
    }
    if (atomic_load(cancel) || !esp_http_client_is_complete_data_received(client)) goto done;
    body[used] = '\0';
    char *line = NULL;
    for (char *row = strtok_r(body, "\n", &line); row && *count < YOUTUBE_RESULTS_MAX;
         row = strtok_r(NULL, "\n", &line)) {
        if (strcmp(row, "@more\t1") == 0) {
            *more = true;
            continue;
        }
        char *title = strchr(row, '\t');
        if (!title) continue;
        *title++ = '\0';
        char *channel = strchr(title, '\t');
        unsigned duration = 0;
        if (channel) {
            *channel++ = '\0';
            char *end = NULL;
            unsigned long seconds = strtoul(title, &end, 10);
            if (*end || seconds == 0 || seconds > YOUTUBE_DURATION_MAX) continue;
            duration = seconds;
            title = strchr(channel, '\t');
            if (!title) continue;
            *title++ = '\0';
            if (strlen(channel) >= YOUTUBE_CHANNEL_MAX) continue;
        }
        if (!valid_id(row) || strlen(title) >= YOUTUBE_TITLE_MAX) continue;
        memcpy(results[*count].id, row, sizeof(results[*count].id));
        strcpy(results[*count].title, title);
        strlcpy(results[*count].channel, channel ? channel : "", YOUTUBE_CHANNEL_MAX);
        results[*count].duration_s = duration;
        ++*count;
    }
    result = ESP_OK;
done:
    free(body);
    esp_http_client_cleanup(client);
    return result;
}

esp_err_t youtube_service_thumbnail(const char *id, uint8_t *jpeg, size_t *size,
                                    const atomic_bool *cancel)
{
    *size = 0;
    if (!valid_id(id) || atomic_load(cancel)) return ESP_ERR_INVALID_ARG;
    int64_t length;
    esp_http_client_handle_t client = open_request("thumbnail?id=", id, 2500, 1024, &length, NULL);
    if (!client) return ESP_ERR_TIMEOUT;
    esp_err_t result = ESP_ERR_INVALID_RESPONSE;
    if (esp_http_client_get_status_code(client) == 200 && length >= 4 && length <= YOUTUBE_THUMB_MAX) {
        while (*size < (size_t)length && !atomic_load(cancel)) {
            int bytes = esp_http_client_read(client, (char *)jpeg + *size, (size_t)length - *size);
            if (bytes <= 0) break;
            *size += bytes;
        }
        if (*size == (size_t)length && esp_http_client_is_complete_data_received(client)) result = ESP_OK;
    }
    esp_http_client_cleanup(client);
    return result;
}

#define STREAM_SLOTS 64
#define STREAM_HEADER_TIMEOUT_MS 35000
#define STREAM_READ_TIMEOUT_MS 2000
#define STREAM_STALL_US INT64_C(12000000)
#define STREAM_REPORT_US INT64_C(3000000)
#define STREAM_RECONNECT_MAX 3

struct youtube_stream {
    atomic_bool cancelled;
    atomic_bool done;
    atomic_uint refs;
    atomic_uint written;
    atomic_uint consumed;
    youtube_stream_headers_t headers;
    esp_err_t result;
    char id[12];
    unsigned start_s;
    bool high_quality;
    youtube_packet_t packets[STREAM_SLOTS];
};

static atomic_bool stream_worker_busy;

static void stream_release(youtube_stream_t *stream)
{
    if (atomic_fetch_sub(&stream->refs, 1) == 1) free(stream);
}

static esp_err_t receive_exact(esp_http_client_handle_t client, void *buffer,
                               size_t size, const youtube_stream_t *stream)
{
    char *cursor = buffer;
    int64_t deadline = esp_timer_get_time() + STREAM_STALL_US;
    while (size && !atomic_load(&stream->cancelled)) {
        int bytes = esp_http_client_read(client, cursor, size > 8192 ? 8192 : (int)size);
        if (bytes == -ESP_ERR_HTTP_EAGAIN) {
            if (esp_timer_get_time() >= deadline) return ESP_ERR_TIMEOUT;
            vTaskDelay(1);
            continue;
        }
        if (bytes <= 0) {
            ESP_LOGW("youtube_service", "HTTPS stream closed with %u bytes still expected (read=%d)",
                     (unsigned)size, bytes);
            return ESP_ERR_HTTP_CONNECTION_CLOSED;
        }
        size -= bytes;
        cursor += bytes;
        deadline = esp_timer_get_time() + STREAM_STALL_US;
    }
    return size ? ESP_ERR_INVALID_STATE : ESP_OK;
}

static esp_err_t stream_receive(youtube_stream_t *stream, esp_http_client_handle_t client,
                                 unsigned written, unsigned overlap)
{
    char signature[4];
    esp_err_t err = receive_exact(client, signature, sizeof(signature), stream);
    if (err != ESP_OK) return err;
    if (memcmp(signature, "SWV1", sizeof(signature)) != 0) return ESP_ERR_INVALID_RESPONSE;

    unsigned interval_frames = 0;
    unsigned interval_pictures = 0;
    unsigned interval_bytes = 0;
    unsigned queue_min = STREAM_SLOTS;
    int64_t interval_start = esp_timer_get_time();
    while (!atomic_load(&stream->cancelled)) {
        if (written - atomic_load(&stream->consumed) >= STREAM_SLOTS) {
            vTaskDelay(1);
            continue;
        }
        uint8_t length[4];
        err = receive_exact(client, length, sizeof(length), stream);
        if (err != ESP_OK) return err;
        uint32_t jpeg_size = (uint32_t)length[0] | ((uint32_t)length[1] << 8) |
                             ((uint32_t)length[2] << 16) | ((uint32_t)length[3] << 24);
        if (jpeg_size == 0) return written && !overlap ? ESP_OK : ESP_ERR_HTTP_CONNECTION_CLOSED;
        if (jpeg_size == UINT32_MAX) return ESP_ERR_HTTP_CONNECTION_CLOSED;
        bool audio_only = jpeg_size == UINT32_MAX - 1;
        if (audio_only) {
            jpeg_size = 0;
        } else if (jpeg_size < 4 || jpeg_size > YOUTUBE_STREAM_JPEG_BYTES) {
            return ESP_ERR_INVALID_SIZE;
        }
        youtube_packet_t *packet = &stream->packets[written % STREAM_SLOTS];
        if (!audio_only) {
            err = receive_exact(client, packet->jpeg, jpeg_size, stream);
            if (err != ESP_OK) return err;
        }
        err = receive_exact(client, packet->pcm, sizeof(packet->pcm), stream);
        if (err != ESP_OK) return err;
        if (overlap) {
            --overlap;
            continue;
        }
        packet->jpeg_size = jpeg_size;
        atomic_store(&stream->written, ++written);

        unsigned queued = written - atomic_load(&stream->consumed);
        if (queued < queue_min) queue_min = queued;
        ++interval_frames;
        if (!audio_only) ++interval_pictures;
        interval_bytes += jpeg_size + sizeof(packet->pcm) + sizeof(length);
        const int64_t now = esp_timer_get_time();
        const int64_t elapsed = now - interval_start;
        if (elapsed >= STREAM_REPORT_US) {
            ESP_LOGI("display_perf", "YouTube receive: frames=%u pictures=%u rate=%.1f fps kbps=%"PRId64
                     " queued=%u min=%u", interval_frames, interval_pictures,
                     (double)interval_frames * 1000000.0 / elapsed,
                     ((int64_t)interval_bytes * 8000) / elapsed, queued, queue_min);
            interval_frames = 0;
            interval_pictures = 0;
            interval_bytes = 0;
            queue_min = STREAM_SLOTS;
            interval_start = now;
        }
    }
    return ESP_ERR_INVALID_STATE;
}

static esp_err_t stream_connection(youtube_stream_t *stream, unsigned written)
{
    const unsigned start = stream->start_s + written / YOUTUBE_STREAM_FPS;
    char route[72];
    snprintf(route, sizeof(route), "stream?v=2&start=%u&quality=%s&id=",
             start, stream->high_quality ? "high" : "low");
    atomic_store(&stream->headers.start_s, UINT32_MAX);
    int64_t length;
    esp_http_client_handle_t client = open_request(route, stream->id, STREAM_HEADER_TIMEOUT_MS, 4096,
                                                  &length, &stream->headers);
    if (!client) return ESP_ERR_TIMEOUT;

    const int status = esp_http_client_get_status_code(client);
    esp_err_t result = ESP_ERR_INVALID_RESPONSE;
    if (status == 200 && (!start || atomic_load(&stream->headers.start_s) == start)) {
        esp_http_client_set_timeout_ms(client, STREAM_READ_TIMEOUT_MS);
        result = stream_receive(stream, client, written, written % YOUTUBE_STREAM_FPS);
    } else {
        ESP_LOGW("youtube_service", "HTTPS relay returned HTTP %d for start=%us", status, start);
        if (status == 422 && written) {
            result = ESP_ERR_HTTP_CONNECTION_CLOSED;
        } else if (status == 200 || status == 422) {
            result = ESP_ERR_NOT_SUPPORTED;
        } else if (status == 502 || status == 503 || status == 504) {
            result = ESP_ERR_TIMEOUT;
        }
    }
    esp_http_client_cleanup(client);
    return result;
}

static void stream_worker(void *arg)
{
    youtube_stream_t *stream = arg;
    esp_err_t result = ESP_ERR_INVALID_STATE;
    unsigned retries = 0;
    while (!atomic_load(&stream->cancelled)) {
        unsigned before = atomic_load(&stream->written);
        result = stream_connection(stream, before);
        if (result != ESP_ERR_HTTP_CONNECTION_CLOSED && result != ESP_ERR_TIMEOUT) break;
        if (atomic_load(&stream->cancelled)) break;

        unsigned after = atomic_load(&stream->written);
        unsigned duration = atomic_load(&stream->headers.duration);
        unsigned position = stream->start_s + after / YOUTUBE_STREAM_FPS;
        if (duration && position >= duration) {
            result = ESP_OK;
            break;
        }
        if (after - before >= 5 * YOUTUBE_STREAM_FPS) retries = 0;
        if (retries >= STREAM_RECONNECT_MAX) break;
        ++retries;
        ESP_LOGI("display_perf", "YouTube reconnect: attempt=%u start=%us overlap=%u queued=%u cause=%s",
                 retries, position, after % YOUTUBE_STREAM_FPS,
                 after - atomic_load(&stream->consumed), esp_err_to_name(result));
        vTaskDelay(pdMS_TO_TICKS(retries * 600));
    }
    stream->result = result;
    atomic_store(&stream_worker_busy, false);
    atomic_store(&stream->done, true);
    stream_release(stream);
    vTaskDelete(NULL);
}

esp_err_t youtube_stream_start(const char *id, unsigned start_s, bool high_quality, youtube_stream_t **out)
{
    *out = NULL;
    if (!valid_id(id) || start_s >= YOUTUBE_DURATION_MAX) return ESP_ERR_INVALID_ARG;
    if (atomic_exchange(&stream_worker_busy, true)) return ESP_ERR_INVALID_STATE;
    youtube_stream_t *stream = heap_caps_malloc(sizeof(*stream), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!stream) {
        atomic_store(&stream_worker_busy, false);
        return ESP_ERR_NO_MEM;
    }
    atomic_init(&stream->refs, 2);
    atomic_init(&stream->cancelled, false);
    atomic_init(&stream->done, false);
    atomic_init(&stream->written, 0);
    atomic_init(&stream->consumed, 0);
    atomic_init(&stream->headers.duration, 0);
    atomic_init(&stream->headers.start_s, UINT32_MAX);
    memcpy(stream->id, id, sizeof(stream->id));
    stream->start_s = start_s;
    stream->high_quality = high_quality;
    if (xTaskCreatePinnedToCore(stream_worker, "youtube_https", 6144, stream, 4, NULL, 0) != pdPASS) {
        free(stream);
        atomic_store(&stream_worker_busy, false);
        return ESP_ERR_NO_MEM;
    }
    *out = stream;
    return ESP_OK;
}

unsigned youtube_stream_queued(const youtube_stream_t *stream)
{
    unsigned consumed = atomic_load(&stream->consumed);
    return atomic_load(&stream->written) - consumed;
}

unsigned youtube_stream_duration(const youtube_stream_t *stream)
{
    return atomic_load(&stream->headers.duration);
}

bool youtube_stream_finished(const youtube_stream_t *stream, esp_err_t *result)
{
    if (!atomic_load(&stream->done)) return false;
    *result = stream->result;
    return true;
}

const youtube_packet_t *youtube_stream_peek(const youtube_stream_t *stream, unsigned offset)
{
    unsigned consumed = atomic_load(&stream->consumed);
    if (offset >= atomic_load(&stream->written) - consumed) return NULL;
    return &stream->packets[(consumed + offset) % STREAM_SLOTS];
}

void youtube_stream_consume(youtube_stream_t *stream)
{
    atomic_fetch_add(&stream->consumed, 1);
}

void youtube_stream_stop(youtube_stream_t *stream)
{
    if (!stream) return;
    atomic_store(&stream->cancelled, true);
    for (unsigned i = 0; i < 250 && !atomic_load(&stream->done); ++i) vTaskDelay(1);
    stream_release(stream);
}
