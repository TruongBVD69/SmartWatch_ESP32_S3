#pragma once

#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"

#define YOUTUBE_RESULTS_MAX 8
#define YOUTUBE_PAGE_MAX 5
#define YOUTUBE_DURATION_MAX (12 * 60 * 60)
#define YOUTUBE_QUERY_MAX 120
#define YOUTUBE_TITLE_MAX 192
#define YOUTUBE_CHANNEL_MAX 96
#define YOUTUBE_THUMB_MAX (16 * 1024)
#define YOUTUBE_STREAM_FPS 20
#define YOUTUBE_STREAM_AUDIO_RATE 16000
#define YOUTUBE_STREAM_PCM_BYTES (YOUTUBE_STREAM_AUDIO_RATE * 2 / YOUTUBE_STREAM_FPS)
#define YOUTUBE_STREAM_JPEG_BYTES (60 * 1024)
#define YOUTUBE_STREAM_PREBUFFER (2 * YOUTUBE_STREAM_FPS)
#define YOUTUBE_STREAM_SEEK_PREBUFFER (3 * YOUTUBE_STREAM_FPS / 2)

typedef struct {
    char id[12];
    char title[YOUTUBE_TITLE_MAX];
    char channel[YOUTUBE_CHANNEL_MAX];
    unsigned duration_s;
} youtube_result_t;

typedef struct youtube_stream youtube_stream_t;

typedef struct {
    uint32_t jpeg_size;
    uint8_t jpeg[YOUTUBE_STREAM_JPEG_BYTES];
    uint8_t pcm[YOUTUBE_STREAM_PCM_BYTES];
} youtube_packet_t;

bool youtube_service_configured(void);
esp_err_t youtube_service_search(const char *query, unsigned page, youtube_result_t *results,
                                 unsigned *count, bool *more, const atomic_bool *cancel);
esp_err_t youtube_service_thumbnail(const char *id, uint8_t *jpeg, size_t *size,
                                    const atomic_bool *cancel);
esp_err_t youtube_stream_start(const char *id, unsigned start_s, bool high_quality, youtube_stream_t **out);
unsigned youtube_stream_queued(const youtube_stream_t *stream);
unsigned youtube_stream_duration(const youtube_stream_t *stream);
bool youtube_stream_finished(const youtube_stream_t *stream, esp_err_t *result);
const youtube_packet_t *youtube_stream_peek(const youtube_stream_t *stream, unsigned offset);
void youtube_stream_consume(youtube_stream_t *stream);
void youtube_stream_stop(youtube_stream_t *stream);
