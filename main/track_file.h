#pragma once
#include "board.h"
#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

#define CAPACITY (BOARD_GNSS ? 1440 : 1)
#define INTERVAL 60

typedef struct {
    int64_t sec;
    double lat, lon, alt;
} point_t;

typedef bool (*csv_sink_t)(void *, const char *, size_t);
typedef struct {
    point_t *data;
    unsigned next, count;
    int64_t last_tick;
    bool sampled;
} track_buffer_t;
void buffer_record(track_buffer_t *b, point_t p, int64_t tick);
unsigned buffer_copy(const track_buffer_t *b, point_t *out);
void buffer_saved(track_buffer_t *b, unsigned end);
bool append_track(const char *path, const point_t *copy, unsigned n);
bool export_track(const char *path, const point_t *copy, unsigned n, csv_sink_t send, void *ctx);
bool clear_track(const char *path);
bool tracks_mounted(void);
bool tracks_clear(void);
bool tracks_export(csv_sink_t sink, void *ctx);
