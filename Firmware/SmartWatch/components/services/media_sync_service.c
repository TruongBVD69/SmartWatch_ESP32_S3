#include "media_sync_service.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <time.h>

#include "esp_attr.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "mbedtls/x509_crt.h"
#include "psa/crypto.h"
#include "sdkconfig.h"
#include "session_manager.h"
#include "storage_service.h"
#include "time_service.h"
#include "wifi_service.h"

#define MEDIA_SYNC_MAX_ITEMS 32
#define MEDIA_SYNC_MAX_INDEX 128
#define MEDIA_SYNC_MANIFEST_BUFFER_SIZE (32 * 1024)
#define MEDIA_SYNC_HTTP_BUFFER_SIZE 8192
#define MEDIA_SYNC_URL_SIZE 1024
#define MEDIA_SYNC_PATH_SIZE 384
#define MEDIA_SYNC_WIFI_WAIT_MS 8000
#define MEDIA_SYNC_HTTP_TIMEOUT_MS 20000
#define MEDIA_SYNC_TIME_SYNC_MS 6000
#define MEDIA_SYNC_MIN_VALID_EPOCH 1704067200LL
#define MEDIA_SYNC_PROGRESS_INTERVAL_MS 350
#define MEDIA_SYNC_SD_RESERVE_BYTES (1024 * 1024)
#define MEDIA_SYNC_MUSIC_TITLES_PATH "/sdcard/music/.titles.tsv"
#define MEDIA_SYNC_MUSIC_TITLES_TEMP_PATH "/sdcard/music/.titles.tsv.part"
#define MEDIA_SYNC_VIDEO_TITLES_PATH "/sdcard/video/.titles.tsv"
#define MEDIA_SYNC_VIDEO_TITLES_TEMP_PATH "/sdcard/video/.titles.tsv.part"

typedef struct {
    uint32_t index;
    uint64_t size;
    char file_name[128];
    char title[192];
    char sha256[65];
    char download_url[384];
} media_manifest_item_t;

EXT_RAM_BSS_ATTR static media_manifest_item_t manifest_items[MEDIA_SYNC_MAX_ITEMS];

static const char *TAG = "media_sync";
extern const uint8_t media_ca_bundle_pem_start[] asm("_binary_media_ca_bundle_pem_start");
extern const uint8_t media_server_leaf_test_pem_start[]
    asm("_binary_media_server_leaf_test_pem_start");
static TaskHandle_t sync_task_handle;
static media_sync_kind_t requested_kind;
static event_media_sync_t sync_snapshot;
static portMUX_TYPE snapshot_lock = portMUX_INITIALIZER_UNLOCKED;

static const char *kind_name(media_sync_kind_t kind)
{
    return kind == MEDIA_SYNC_KIND_MUSIC ? "music" : "video";
}

static const char *kind_extension(media_sync_kind_t kind)
{
    return kind == MEDIA_SYNC_KIND_MUSIC ? ".wav" : ".avi";
}

static const char *kind_directory(media_sync_kind_t kind)
{
    return kind == MEDIA_SYNC_KIND_MUSIC ? "/sdcard/music" : "/sdcard/video";
}

static const char *kind_titles_path(media_sync_kind_t kind)
{
    return kind == MEDIA_SYNC_KIND_MUSIC ? MEDIA_SYNC_MUSIC_TITLES_PATH
                                         : MEDIA_SYNC_VIDEO_TITLES_PATH;
}

static const char *kind_titles_temp_path(media_sync_kind_t kind)
{
    return kind == MEDIA_SYNC_KIND_MUSIC ? MEDIA_SYNC_MUSIC_TITLES_TEMP_PATH
                                         : MEDIA_SYNC_VIDEO_TITLES_TEMP_PATH;
}

static void media_tls_self_test(void)
{
    static bool logged;
    if (logged) return;
    logged = true;

    mbedtls_x509_crt leaf;
    mbedtls_x509_crt ca;
    mbedtls_x509_crt_init(&leaf);
    mbedtls_x509_crt_init(&ca);

    int leaf_ret = mbedtls_x509_crt_parse(
        &leaf, media_server_leaf_test_pem_start,
        strlen((const char *)media_server_leaf_test_pem_start) + 1U);
    int ca_ret = mbedtls_x509_crt_parse(
        &ca, media_ca_bundle_pem_start,
        strlen((const char *)media_ca_bundle_pem_start) + 1U);
    uint32_t flags = 0;
    int verify_ret = 0;
    if (leaf_ret == 0 && ca_ret == 0) {
        verify_ret = mbedtls_x509_crt_verify(
            &leaf, &ca, NULL, "www.truongbvd-embedded.io.vn", &flags, NULL, NULL);
    }

    char verify_info[192] = {0};
    if (flags != 0) {
        (void)mbedtls_x509_crt_verify_info(verify_info, sizeof(verify_info), "", flags);
    }
    if (leaf_ret == 0 && ca_ret == 0 && verify_ret == 0 && flags == 0) {
        ESP_LOGI(TAG, "TLS self-test OK: leaf -> WE1");
    } else {
        ESP_LOGE(TAG,
                 "TLS self-test failed: leaf=-0x%x ca=-0x%x verify=-0x%x flags=0x%08x %s",
                 (unsigned)(leaf_ret < 0 ? -leaf_ret : leaf_ret),
                 (unsigned)(ca_ret < 0 ? -ca_ret : ca_ret),
                 (unsigned)(verify_ret < 0 ? -verify_ret : verify_ret),
                 (unsigned)flags, verify_info);
    }
    mbedtls_x509_crt_free(&ca);
    mbedtls_x509_crt_free(&leaf);
}

static void publish_snapshot(void)
{
    event_media_sync_t copy;
    taskENTER_CRITICAL(&snapshot_lock);
    copy = sync_snapshot;
    taskEXIT_CRITICAL(&snapshot_lock);
    (void)event_bus_publish(EVENT_MEDIA_SYNC, &copy, sizeof(copy), 0);
}

static void set_state(media_sync_state_t state, esp_err_t err, const char *message)
{
    taskENTER_CRITICAL(&snapshot_lock);
    sync_snapshot.state = state;
    sync_snapshot.last_error = err;
    snprintf(sync_snapshot.message, sizeof(sync_snapshot.message), "%s", message != NULL ? message : "");
    taskEXIT_CRITICAL(&snapshot_lock);
    publish_snapshot();
}

static bool has_extension(const char *name, const char *extension)
{
    if (name == NULL || extension == NULL) return false;
    size_t name_len = strlen(name);
    size_t ext_len = strlen(extension);
    return name_len >= ext_len && strcasecmp(name + name_len - ext_len, extension) == 0;
}

static bool safe_file_name(const char *name, const char *extension)
{
    if (name == NULL || name[0] == '\0' || name[0] == '.' || !has_extension(name, extension)) {
        return false;
    }
    for (const unsigned char *p = (const unsigned char *)name; *p != '\0'; ++p) {
        if (!(isalnum(*p) || *p == '_' || *p == '-' || *p == '.')) {
            return false;
        }
    }
    return strchr(name, '/') == NULL && strchr(name, '\\') == NULL;
}

static int file_sequence_index(const char *name, const char *extension)
{
    if (!has_extension(name, extension)) return -1;
    const char *dot = name + strlen(name) - strlen(extension);
    const char *digits = dot;
    while (digits > name && isdigit((unsigned char)digits[-1])) digits--;
    if (digits == dot || digits == name || (digits[-1] != '_' && digits[-1] != '-')) return -1;
    unsigned long value = strtoul(digits, NULL, 10);
    return value > 0 && value <= MEDIA_SYNC_MAX_INDEX ? (int)value : -1;
}

static void scan_local_directory(const char *directory, const char *extension,
                                 uint32_t *count, bool have[MEDIA_SYNC_MAX_INDEX + 1])
{
    DIR *dir = opendir(directory);
    if (dir == NULL) return;
    struct dirent *entry;
    while ((entry = readdir(dir)) != NULL) {
        if (entry->d_name[0] == '.' || !has_extension(entry->d_name, extension)) continue;
        (*count)++;
        int index = file_sequence_index(entry->d_name, extension);
        if (index > 0) have[index] = true;
    }
    closedir(dir);
}

static esp_err_t build_manifest_url(media_sync_kind_t kind, char *url, size_t url_size)
{
    bool have[MEDIA_SYNC_MAX_INDEX + 1] = {0};
    uint32_t local_count = 0;
    if (storage_service_mount_sd() != ESP_OK || !storage_service_lock(5000)) {
        return ESP_ERR_TIMEOUT;
    }
    scan_local_directory(kind_directory(kind), kind_extension(kind), &local_count, have);
    if (kind == MEDIA_SYNC_KIND_VIDEO) {
        scan_local_directory("/sdcard/avi", ".avi", &local_count, have);
    } else {
        scan_local_directory("/sdcard/audio/music", ".wav", &local_count, have);
    }
    storage_service_unlock();

    int written = snprintf(url, url_size,
                           "%s/api/media/manifest/?device=%s&channel=%s&type=%s",
                           CONFIG_SMARTWATCH_MEDIA_SERVER_URL,
                           CONFIG_SMARTWATCH_MEDIA_DEVICE,
                           CONFIG_SMARTWATCH_MEDIA_CHANNEL,
                           kind_name(kind));
    if (written < 0 || (size_t)written >= url_size) return ESP_ERR_INVALID_SIZE;

    size_t used = (size_t)written;
    if (kind == MEDIA_SYNC_KIND_VIDEO) {
        /* Fetch the full video manifest so existing AVI files also receive
         * their UTF-8 display titles. Local filename/size checks still avoid
         * downloading files that are already current. */
        written = snprintf(url + used, url_size - used, "&local_count=0");
        return written >= 0 && (size_t)written < url_size - used ? ESP_OK : ESP_ERR_INVALID_SIZE;
    }

    /* Request the full music manifest so display titles remain available even
     * when every WAV is already present. Local size checks below still prevent
     * existing media from being downloaded again. */
    written = snprintf(url + used, url_size - used, "&have=");
    return written >= 0 && (size_t)written < url_size - used ? ESP_OK
                                                              : ESP_ERR_INVALID_SIZE;
}

static const char *json_value(const char *scope, const char *key)
{
    char pattern[64];
    snprintf(pattern, sizeof(pattern), "\"%s\"", key);
    const char *found = strstr(scope, pattern);
    if (found == NULL) return NULL;
    found = strchr(found + strlen(pattern), ':');
    if (found == NULL) return NULL;
    found++;
    while (isspace((unsigned char)*found)) found++;
    return found;
}

static bool json_u64(const char *scope, const char *key, uint64_t *value)
{
    const char *p = json_value(scope, key);
    if (p == NULL || !isdigit((unsigned char)*p)) return false;
    char *end = NULL;
    unsigned long long parsed = strtoull(p, &end, 10);
    if (end == p) return false;
    *value = (uint64_t)parsed;
    return true;
}

static int json_hex_digit(unsigned char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static bool json_append_utf8(uint32_t codepoint, char *out, size_t out_size, size_t *used)
{
    uint8_t encoded[4];
    size_t length;
    if (codepoint <= 0x7FU) {
        encoded[0] = (uint8_t)codepoint;
        length = 1;
    } else if (codepoint <= 0x7FFU) {
        encoded[0] = (uint8_t)(0xC0U | (codepoint >> 6));
        encoded[1] = (uint8_t)(0x80U | (codepoint & 0x3FU));
        length = 2;
    } else if (codepoint <= 0xFFFFU) {
        if (codepoint >= 0xD800U && codepoint <= 0xDFFFU) return false;
        encoded[0] = (uint8_t)(0xE0U | (codepoint >> 12));
        encoded[1] = (uint8_t)(0x80U | ((codepoint >> 6) & 0x3FU));
        encoded[2] = (uint8_t)(0x80U | (codepoint & 0x3FU));
        length = 3;
    } else if (codepoint <= 0x10FFFFU) {
        encoded[0] = (uint8_t)(0xF0U | (codepoint >> 18));
        encoded[1] = (uint8_t)(0x80U | ((codepoint >> 12) & 0x3FU));
        encoded[2] = (uint8_t)(0x80U | ((codepoint >> 6) & 0x3FU));
        encoded[3] = (uint8_t)(0x80U | (codepoint & 0x3FU));
        length = 4;
    } else {
        return false;
    }
    if (*used + length >= out_size) return false;
    memcpy(out + *used, encoded, length);
    *used += length;
    return true;
}

static bool json_parse_u16_escape(const char **cursor, uint32_t *value)
{
    uint32_t parsed = 0;
    const char *p = *cursor;
    for (size_t i = 0; i < 4; ++i) {
        int digit = json_hex_digit((unsigned char)p[i]);
        if (digit < 0) return false;
        parsed = (parsed << 4) | (uint32_t)digit;
    }
    *cursor = p + 4;
    *value = parsed;
    return true;
}

static bool json_string(const char *scope, const char *key, char *out, size_t out_size)
{
    const char *p = json_value(scope, key);
    if (p == NULL || *p != '"' || out_size == 0) return false;
    p++;
    size_t used = 0;
    while (*p != '\0' && *p != '"') {
        unsigned char c = (unsigned char)*p++;
        if (c == '\\') {
            c = (unsigned char)*p++;
            if (c == '\0') return false;
            if (c == 'u') {
                uint32_t codepoint = 0;
                if (!json_parse_u16_escape(&p, &codepoint)) return false;
                if (codepoint >= 0xD800U && codepoint <= 0xDBFFU) {
                    if (p[0] != '\\' || p[1] != 'u') return false;
                    p += 2;
                    uint32_t low = 0;
                    if (!json_parse_u16_escape(&p, &low) ||
                        low < 0xDC00U || low > 0xDFFFU) {
                        return false;
                    }
                    codepoint = 0x10000U + ((codepoint - 0xD800U) << 10) +
                                (low - 0xDC00U);
                }
                if (!json_append_utf8(codepoint, out, out_size, &used)) return false;
                continue;
            }
            if (c == 'n') c = '\n';
            else if (c == 'r') c = '\r';
            else if (c == 't') c = '\t';
            else if (c == 'b') c = '\b';
            else if (c == 'f') c = '\f';
            else if (c != '"' && c != '\\' && c != '/') return false;
        }
        if (c < 0x20U) return false;
        if (used + 1 >= out_size) return false;
        out[used++] = (char)c;
    }
    if (*p != '"') return false;
    out[used] = '\0';
    return true;
}

static char *matching_object_end(char *start)
{
    int depth = 0;
    bool in_string = false;
    bool escaped = false;
    for (char *p = start; *p != '\0'; ++p) {
        if (in_string) {
            if (escaped) escaped = false;
            else if (*p == '\\') escaped = true;
            else if (*p == '"') in_string = false;
            continue;
        }
        if (*p == '"') in_string = true;
        else if (*p == '{') depth++;
        else if (*p == '}' && --depth == 0) return p;
    }
    return NULL;
}

static esp_err_t parse_manifest(char *json, size_t *item_count)
{
    uint64_t value = 0;
    if (!json_u64(json, "total_count", &value)) return ESP_ERR_INVALID_RESPONSE;
    sync_snapshot.total_count = value > UINT32_MAX ? UINT32_MAX : (uint32_t)value;
    if (json_u64(json, "missing_count", &value)) {
        sync_snapshot.missing_count = value > UINT32_MAX ? UINT32_MAX : (uint32_t)value;
    }

    char *items = strstr(json, "\"items\"");
    if (items == NULL || (items = strchr(items, '[')) == NULL) return ESP_ERR_INVALID_RESPONSE;
    items++;
    size_t count = 0;
    while (count < MEDIA_SYNC_MAX_ITEMS) {
        while (*items != '\0' && *items != '{' && *items != ']') items++;
        if (*items == ']' || *items == '\0') break;
        char *end = matching_object_end(items);
        if (end == NULL) return ESP_ERR_INVALID_RESPONSE;
        char saved = end[1];
        end[1] = '\0';

        media_manifest_item_t *item = &manifest_items[count];
        memset(item, 0, sizeof(*item));
        bool valid = json_u64(items, "index", &value);
        item->index = value > UINT32_MAX ? UINT32_MAX : (uint32_t)value;
        valid = valid && json_u64(items, "size", &item->size);
        valid = valid && json_string(items, "file_name", item->file_name, sizeof(item->file_name));
        if (!json_string(items, "title", item->title, sizeof(item->title)) ||
            item->title[0] == '\0') {
            size_t fallback_length = strlen(item->file_name);
            memmove(item->title, item->file_name, fallback_length);
            item->title[fallback_length] = '\0';
        }
        valid = valid && json_string(items, "sha256", item->sha256, sizeof(item->sha256));
        valid = valid && json_string(items, "download_url", item->download_url,
                                     sizeof(item->download_url));
        end[1] = saved;
        if (!valid) return ESP_ERR_INVALID_RESPONSE;
        count++;
        items = end + 1;
    }
    *item_count = count;
    if (sync_snapshot.missing_count == 0 && count > 0) {
        sync_snapshot.missing_count = (uint32_t)count;
    }
    return ESP_OK;
}

static esp_err_t http_open_get(const char *url, esp_http_client_handle_t *out_client,
                               int64_t *content_length)
{
    esp_http_client_config_t config = {
        .url = url,
        .timeout_ms = MEDIA_SYNC_HTTP_TIMEOUT_MS,
        .buffer_size = 4096,
        .buffer_size_tx = 1024,
        .keep_alive_enable = true,
        .cert_pem = (const char *)media_ca_bundle_pem_start,
    };
    esp_http_client_handle_t client = esp_http_client_init(&config);
    if (client == NULL) return ESP_ERR_NO_MEM;
    if (CONFIG_SMARTWATCH_MEDIA_API_KEY[0] != '\0') {
        (void)esp_http_client_set_header(client, "X-API-Key", CONFIG_SMARTWATCH_MEDIA_API_KEY);
    }
    esp_err_t err = esp_http_client_open(client, 0);
    if (err != ESP_OK) {
        int tls_error = 0;
        int tls_flags = 0;
        esp_err_t detail_err = esp_http_client_get_and_clear_last_tls_error(
            client, &tls_error, &tls_flags);
        ESP_LOGE(TAG,
                 "TLS connect failed: esp_err=%s detail=%s tls=0x%x flags=0x%x epoch=%lld "
                 "internal=%u largest_internal=%u psram=%u",
                 esp_err_to_name(err), esp_err_to_name(detail_err),
                 (unsigned)(tls_error < 0 ? -tls_error : tls_error),
                 (unsigned)tls_flags, (long long)time(NULL),
                 (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
                 (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
                 (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
        esp_http_client_cleanup(client);
        return err;
    }
    int64_t length = esp_http_client_fetch_headers(client);
    int status = esp_http_client_get_status_code(client);
    if (length < 0 || status < 0) {
        int socket_errno = esp_http_client_get_errno(client);
        int tls_error = 0;
        int tls_flags = 0;
        esp_err_t detail_err = esp_http_client_get_and_clear_last_tls_error(
            client, &tls_error, &tls_flags);
        ESP_LOGE(TAG,
                 "HTTP header read failed: length=%lld status=%d errno=%d detail=%s "
                 "tls=0x%x flags=0x%x",
                 (long long)length, status, socket_errno, esp_err_to_name(detail_err),
                 (unsigned)(tls_error < 0 ? -tls_error : tls_error),
                 (unsigned)tls_flags);
        esp_http_client_close(client);
        esp_http_client_cleanup(client);
        return ESP_ERR_HTTP_FETCH_HEADER;
    }
    if (status < 200 || status >= 300) {
        ESP_LOGW(TAG, "GET status=%d url=%s", status, url);
        esp_http_client_close(client);
        esp_http_client_cleanup(client);
        return status == 401 || status == 403 ? ESP_ERR_INVALID_STATE : ESP_FAIL;
    }
    *out_client = client;
    *content_length = length;
    return ESP_OK;
}

static esp_err_t fetch_manifest(media_sync_kind_t kind, char *json, size_t json_size,
                                size_t *item_count)
{
    char *url = heap_caps_malloc(MEDIA_SYNC_URL_SIZE, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (url == NULL) return ESP_ERR_NO_MEM;
    esp_err_t err = build_manifest_url(kind, url, MEDIA_SYNC_URL_SIZE);
    if (err != ESP_OK) {
        heap_caps_free(url);
        return err;
    }
    ESP_LOGI(TAG, "Checking %s manifest", kind_name(kind));

    esp_http_client_handle_t client = NULL;
    int64_t content_length = -1;
    err = http_open_get(url, &client, &content_length);
    heap_caps_free(url);
    if (err != ESP_OK) return err;
    if (content_length >= (int64_t)json_size) {
        esp_http_client_close(client);
        esp_http_client_cleanup(client);
        return ESP_ERR_INVALID_SIZE;
    }

    size_t used = 0;
    while (used + 1 < json_size) {
        int received = esp_http_client_read(client, json + used, json_size - 1 - used);
        if (received < 0) {
            err = ESP_FAIL;
            break;
        }
        if (received == 0) break;
        used += (size_t)received;
    }
    json[used] = '\0';
    bool complete = esp_http_client_is_complete_data_received(client);
    esp_http_client_close(client);
    esp_http_client_cleanup(client);
    if (err != ESP_OK) return err;
    if (!complete || used == 0 || used + 1 >= json_size) return ESP_ERR_INVALID_SIZE;
    return parse_manifest(json, item_count);
}

static bool sha256_matches(const uint8_t digest[32], const char *expected)
{
    if (expected == NULL || strlen(expected) != 64) return false;
    static const char hex[] = "0123456789abcdef";
    for (size_t i = 0; i < 32; ++i) {
        if (tolower((unsigned char)expected[i * 2]) != hex[digest[i] >> 4] ||
            tolower((unsigned char)expected[i * 2 + 1]) != hex[digest[i] & 0x0F]) {
            return false;
        }
    }
    return true;
}

static bool sd_has_space(uint64_t file_size)
{
    struct statvfs info;
    if (statvfs("/sdcard", &info) != 0) return true;
    uint64_t free_bytes = (uint64_t)info.f_bavail * info.f_frsize;
    return free_bytes >= file_size + MEDIA_SYNC_SD_RESERVE_BYTES;
}

static bool manifest_item_current_locked(media_sync_kind_t kind,
                                         const media_manifest_item_t *item)
{
    if (!safe_file_name(item->file_name, kind_extension(kind))) return false;
    char path[MEDIA_SYNC_PATH_SIZE];
    int length = snprintf(path, sizeof(path), "%s/%s",
                          kind_directory(kind), item->file_name);
    if (length < 0 || length >= (int)sizeof(path)) return false;
    struct stat info;
    return stat(path, &info) == 0 &&
           (item->size == 0 || (uint64_t)info.st_size == item->size);
}

static esp_err_t write_media_titles_locked(media_sync_kind_t kind, size_t item_count)
{
    const char *titles_path = kind_titles_path(kind);
    const char *temporary_path = kind_titles_temp_path(kind);
    (void)remove(temporary_path);
    FILE *file = fopen(temporary_path, "wb");
    if (file == NULL) return ESP_FAIL;

    esp_err_t err = ESP_OK;
    for (size_t i = 0; i < item_count && err == ESP_OK; ++i) {
        const media_manifest_item_t *item = &manifest_items[i];
        if (!safe_file_name(item->file_name, kind_extension(kind)) ||
            fprintf(file, "%s\t", item->file_name) < 0) {
            err = ESP_FAIL;
            break;
        }
        for (const unsigned char *p = (const unsigned char *)item->title;
             *p != '\0'; ++p) {
            unsigned char c = *p;
            if (c == '\t' || c == '\r' || c == '\n' || c < 0x20U) c = ' ';
            if (fputc(c, file) == EOF) {
                err = ESP_FAIL;
                break;
            }
        }
        if (err == ESP_OK && fputc('\n', file) == EOF) err = ESP_FAIL;
    }
    if (err == ESP_OK && fflush(file) != 0) err = ESP_FAIL;
    if (fclose(file) != 0 && err == ESP_OK) err = ESP_FAIL;

    if (err == ESP_OK) {
        (void)remove(titles_path);
        if (rename(temporary_path, titles_path) != 0) {
            err = ESP_FAIL;
        } else {
            ESP_LOGI(TAG, "Stored %u UTF-8 %s display title%s",
                     (unsigned)item_count, kind_name(kind),
                     item_count == 1 ? "" : "s");
        }
    }
    if (err != ESP_OK) (void)remove(temporary_path);
    return err;
}

static esp_err_t prepare_manifest_items(media_sync_kind_t kind, size_t item_count,
                                        bool needed[MEDIA_SYNC_MAX_ITEMS],
                                        uint32_t *missing_count)
{
    if (needed == NULL || missing_count == NULL) return ESP_ERR_INVALID_ARG;
    esp_err_t err = storage_service_mount_sd();
    if (err != ESP_OK) return err;
    if (!storage_service_lock(5000)) return ESP_ERR_TIMEOUT;

    (void)mkdir(kind_directory(kind), 0775);
    uint32_t missing = 0;
    for (size_t i = 0; i < item_count; ++i) {
        needed[i] = !manifest_item_current_locked(kind, &manifest_items[i]);
        if (needed[i]) missing++;
    }
    err = write_media_titles_locked(kind, item_count);
    storage_service_unlock();
    if (err != ESP_OK) return err;
    *missing_count = missing;
    return ESP_OK;
}

static esp_err_t resolve_download_url(const char *source, char *url, size_t url_size)
{
    if (strncmp(source, "https://", 8) == 0) {
        size_t base_len = strlen(CONFIG_SMARTWATCH_MEDIA_SERVER_URL);
        if (strncmp(source, CONFIG_SMARTWATCH_MEDIA_SERVER_URL, base_len) != 0 ||
            (source[base_len] != '\0' && source[base_len] != '/')) {
            return ESP_ERR_INVALID_ARG;
        }
        int written = snprintf(url, url_size, "%s", source);
        return written >= 0 && (size_t)written < url_size ? ESP_OK : ESP_ERR_INVALID_SIZE;
    }
    if (source[0] == '/') {
        int written = snprintf(url, url_size, "%s%s", CONFIG_SMARTWATCH_MEDIA_SERVER_URL, source);
        return written >= 0 && (size_t)written < url_size ? ESP_OK : ESP_ERR_INVALID_SIZE;
    }
    if (strncmp(source, "http://", 7) == 0 &&
        strncmp(CONFIG_SMARTWATCH_MEDIA_SERVER_URL, "https://", 8) == 0) {
        const char *source_host = source + 7;
        const char *source_path = strchr(source_host, '/');
        size_t source_host_len = source_path != NULL
                                     ? (size_t)(source_path - source_host)
                                     : strlen(source_host);
        const char *configured_host = CONFIG_SMARTWATCH_MEDIA_SERVER_URL + 8;
        const char *configured_path = strchr(configured_host, '/');
        size_t configured_host_len = configured_path != NULL
                                         ? (size_t)(configured_path - configured_host)
                                         : strlen(configured_host);
        if (source_host_len == configured_host_len &&
            strncasecmp(source_host, configured_host, configured_host_len) == 0) {
            ESP_LOGW(TAG, "Upgrading media download URL to HTTPS for trusted host");
            int written = snprintf(url, url_size, "%s%s", CONFIG_SMARTWATCH_MEDIA_SERVER_URL,
                                   source_path != NULL ? source_path : "");
            return written >= 0 && (size_t)written < url_size ? ESP_OK
                                                               : ESP_ERR_INVALID_SIZE;
        }
    }
    return ESP_ERR_INVALID_ARG;
}

static void update_download_progress(uint32_t item_number, uint64_t bytes, uint64_t size,
                                     const char *file_name)
{
    taskENTER_CRITICAL(&snapshot_lock);
    sync_snapshot.state = MEDIA_SYNC_STATE_DOWNLOADING;
    sync_snapshot.current_item = item_number;
    sync_snapshot.current_bytes = bytes;
    sync_snapshot.current_size = size;
    snprintf(sync_snapshot.file_name, sizeof(sync_snapshot.file_name), "%s", file_name);
    snprintf(sync_snapshot.message, sizeof(sync_snapshot.message), "Downloading %"PRIu32"/%"PRIu32,
             item_number, sync_snapshot.missing_count);
    taskEXIT_CRITICAL(&snapshot_lock);
    publish_snapshot();
}

static esp_err_t download_item(media_sync_kind_t kind, const media_manifest_item_t *item,
                               uint32_t item_number, uint8_t *buffer)
{
    if (!safe_file_name(item->file_name, kind_extension(kind))) return ESP_ERR_INVALID_ARG;
    if (!sd_has_space(item->size)) return ESP_ERR_NO_MEM;

    char target[MEDIA_SYNC_PATH_SIZE];
    char temporary[MEDIA_SYNC_PATH_SIZE];
    int len = snprintf(target, sizeof(target), "%s/%s", kind_directory(kind), item->file_name);
    if (len < 0 || len >= (int)sizeof(target)) return ESP_ERR_INVALID_SIZE;
    len = snprintf(temporary, sizeof(temporary), "%s.part", target);
    if (len < 0 || len >= (int)sizeof(temporary)) return ESP_ERR_INVALID_SIZE;

    if (!storage_service_lock(5000)) return ESP_ERR_TIMEOUT;
    struct stat existing;
    if (stat(target, &existing) == 0 && (item->size == 0 || (uint64_t)existing.st_size == item->size)) {
        storage_service_unlock();
        return ESP_OK;
    }
    (void)mkdir(kind_directory(kind), 0775);
    (void)remove(temporary);
    FILE *file = fopen(temporary, "wb");
    if (file == NULL) {
        storage_service_unlock();
        return ESP_FAIL;
    }

    char *url = heap_caps_malloc(MEDIA_SYNC_URL_SIZE, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (url == NULL) {
        fclose(file);
        remove(temporary);
        storage_service_unlock();
        return ESP_ERR_NO_MEM;
    }
    esp_err_t err = resolve_download_url(item->download_url, url, MEDIA_SYNC_URL_SIZE);
    esp_http_client_handle_t client = NULL;
    int64_t content_length = -1;
    if (err == ESP_OK) err = http_open_get(url, &client, &content_length);
    heap_caps_free(url);
    if (err != ESP_OK) goto cleanup;
    if ((content_length > 0 && item->size > 0 && (uint64_t)content_length != item->size) ||
        !wifi_service_is_connected()) {
        err = ESP_ERR_INVALID_SIZE;
        goto cleanup;
    }

    psa_hash_operation_t sha = PSA_HASH_OPERATION_INIT;
    if (psa_hash_setup(&sha, PSA_ALG_SHA_256) != PSA_SUCCESS) {
        err = ESP_FAIL;
        goto cleanup;
    }

    uint64_t received_total = 0;
    TickType_t last_progress = 0;
    while (true) {
        int received = esp_http_client_read(client, (char *)buffer, MEDIA_SYNC_HTTP_BUFFER_SIZE);
        if (received < 0) {
            err = ESP_FAIL;
            break;
        }
        if (received == 0) break;
        if (fwrite(buffer, 1, (size_t)received, file) != (size_t)received ||
            psa_hash_update(&sha, buffer, (size_t)received) != PSA_SUCCESS) {
            err = ESP_FAIL;
            break;
        }
        received_total += (uint64_t)received;
        if (item->size > 0 && received_total > item->size) {
            err = ESP_ERR_INVALID_SIZE;
            break;
        }
        TickType_t now = xTaskGetTickCount();
        if (now - last_progress >= pdMS_TO_TICKS(MEDIA_SYNC_PROGRESS_INTERVAL_MS)) {
            update_download_progress(item_number, received_total, item->size, item->file_name);
            session_manager_note_activity(SESSION_REASON_POWER_EVENT);
            last_progress = now;
        }
    }

    uint8_t digest[32];
    size_t digest_length = 0;
    if (err == ESP_OK &&
        psa_hash_finish(&sha, digest, sizeof(digest), &digest_length) != PSA_SUCCESS) {
        err = ESP_FAIL;
    } else if (err != ESP_OK) {
        (void)psa_hash_abort(&sha);
    }
    if (err == ESP_OK && digest_length != sizeof(digest)) err = ESP_FAIL;
    if (err == ESP_OK && (!esp_http_client_is_complete_data_received(client) ||
                          (item->size > 0 && received_total != item->size))) {
        err = ESP_ERR_INVALID_SIZE;
    }
    if (err == ESP_OK && !sha256_matches(digest, item->sha256)) err = ESP_ERR_INVALID_CRC;
    if (err == ESP_OK && fflush(file) != 0) err = ESP_FAIL;

cleanup:
    if (client != NULL) {
        esp_http_client_close(client);
        esp_http_client_cleanup(client);
    }
    fclose(file);
    if (err == ESP_OK) {
        (void)remove(target);
        if (rename(temporary, target) != 0) err = ESP_FAIL;
    }
    if (err != ESP_OK) (void)remove(temporary);
    storage_service_unlock();
    return err;
}

static void media_sync_task(void *arg)
{
    (void)arg;
    media_sync_kind_t kind = requested_kind;
    taskENTER_CRITICAL(&snapshot_lock);
    memset(&sync_snapshot, 0, sizeof(sync_snapshot));
    sync_snapshot.kind = kind;
    taskEXIT_CRITICAL(&snapshot_lock);
    set_state(MEDIA_SYNC_STATE_CHECKING, ESP_OK, "Checking for updates");

    if (psa_crypto_init() != PSA_SUCCESS) {
        set_state(MEDIA_SYNC_STATE_ERROR, ESP_FAIL, "Crypto initialization failed");
        goto done;
    }

    if (CONFIG_SMARTWATCH_MEDIA_API_KEY[0] == '\0') {
        set_state(MEDIA_SYNC_STATE_ERROR, ESP_ERR_INVALID_STATE, "Media API key is not configured");
        goto done;
    }

    TickType_t wait_started = xTaskGetTickCount();
    while (!wifi_service_is_connected() &&
           xTaskGetTickCount() - wait_started < pdMS_TO_TICKS(MEDIA_SYNC_WIFI_WAIT_MS)) {
        vTaskDelay(pdMS_TO_TICKS(100));
    }
    if (!wifi_service_is_connected()) {
        set_state(MEDIA_SYNC_STATE_ERROR, ESP_ERR_INVALID_STATE, "Wi-Fi is not connected");
        goto done;
    }

    time_t now = time(NULL);
    if ((long long)now < MEDIA_SYNC_MIN_VALID_EPOCH) {
        esp_err_t time_err = time_service_sync_network(MEDIA_SYNC_TIME_SYNC_MS);
        if (time_err != ESP_OK) {
            ESP_LOGW(TAG, "Network time sync unavailable; trying RTC time: %s epoch=%lld",
                     esp_err_to_name(time_err), (long long)time(NULL));
        }
    }

    media_tls_self_test();

    char *json = heap_caps_malloc(MEDIA_SYNC_MANIFEST_BUFFER_SIZE,
                                  MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    uint8_t *buffer = heap_caps_aligned_alloc(16, MEDIA_SYNC_HTTP_BUFFER_SIZE,
                                              MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (json == NULL || buffer == NULL) {
        if (json != NULL) heap_caps_free(json);
        if (buffer != NULL) heap_caps_free(buffer);
        set_state(MEDIA_SYNC_STATE_ERROR, ESP_ERR_NO_MEM, "Not enough PSRAM for media sync");
        goto done;
    }

    size_t item_count = 0;
    esp_err_t err = fetch_manifest(kind, json, MEDIA_SYNC_MANIFEST_BUFFER_SIZE, &item_count);
    heap_caps_free(json);
    if (err != ESP_OK) {
        heap_caps_free(buffer);
        set_state(MEDIA_SYNC_STATE_ERROR, err,
                  err == ESP_ERR_INVALID_STATE ? "Media API authentication failed"
                                               : "Cannot fetch media manifest");
        goto done;
    }

    bool needed[MEDIA_SYNC_MAX_ITEMS] = {0};
    uint32_t missing_count = 0;
    err = prepare_manifest_items(kind, item_count, needed, &missing_count);
    if (err != ESP_OK) {
        heap_caps_free(buffer);
        set_state(MEDIA_SYNC_STATE_ERROR, err, "Cannot prepare local media library");
        goto done;
    }
    taskENTER_CRITICAL(&snapshot_lock);
    sync_snapshot.missing_count = missing_count;
    taskEXIT_CRITICAL(&snapshot_lock);

    if (missing_count == 0 || item_count == 0) {
        heap_caps_free(buffer);
        set_state(MEDIA_SYNC_STATE_UP_TO_DATE, ESP_OK, "Library is up to date");
        goto done;
    }

    uint32_t downloaded = 0;
    for (size_t i = 0; i < item_count; ++i) {
        if (!needed[i]) continue;
        uint32_t item_number = downloaded + 1U;
        update_download_progress(item_number, 0, manifest_items[i].size,
                                 manifest_items[i].file_name);
        err = download_item(kind, &manifest_items[i], item_number, buffer);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "Download failed file=%s err=%s", manifest_items[i].file_name,
                     esp_err_to_name(err));
            break;
        }
        downloaded++;
        sync_snapshot.downloaded_count = downloaded;
    }
    heap_caps_free(buffer);
    if (err == ESP_OK) {
        char message[96];
        snprintf(message, sizeof(message), "Downloaded %"PRIu32" new file%s", downloaded,
                 downloaded == 1 ? "" : "s");
        set_state(MEDIA_SYNC_STATE_COMPLETE, ESP_OK, message);
    } else {
        set_state(MEDIA_SYNC_STATE_ERROR, err, "Media download failed");
    }

done:
    ESP_LOGI(TAG, "Sync finished type=%s state=%d downloaded=%"PRIu32" err=%s",
             kind_name(kind), sync_snapshot.state, sync_snapshot.downloaded_count,
             esp_err_to_name(sync_snapshot.last_error));
    sync_task_handle = NULL;
    vTaskDelete(NULL);
}

esp_err_t media_sync_service_request(media_sync_kind_t kind)
{
    if (kind != MEDIA_SYNC_KIND_VIDEO && kind != MEDIA_SYNC_KIND_MUSIC) {
        return ESP_ERR_INVALID_ARG;
    }
    if (sync_task_handle != NULL) return ESP_ERR_INVALID_STATE;
    requested_kind = kind;
    if (xTaskCreatePinnedToCore(media_sync_task, "media_sync", 8192, NULL, 3,
                                &sync_task_handle, 0) != pdPASS) {
        sync_task_handle = NULL;
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

bool media_sync_service_is_running(void)
{
    return sync_task_handle != NULL;
}

esp_err_t media_sync_service_get_snapshot(event_media_sync_t *snapshot)
{
    if (snapshot == NULL) return ESP_ERR_INVALID_ARG;
    taskENTER_CRITICAL(&snapshot_lock);
    *snapshot = sync_snapshot;
    taskEXIT_CRITICAL(&snapshot_lock);
    return ESP_OK;
}

static esp_err_t media_sync_health_check(void)
{
    return ESP_OK;
}

const service_t *media_sync_service_descriptor(void)
{
    static const service_t service = {
        .name = "media_sync",
        .health_check = media_sync_health_check,
        .critical = false,
        .auto_recover = false,
    };
    return &service;
}
