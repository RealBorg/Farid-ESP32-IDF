#pragma once
#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

#define CAPACITY 1440
#define INTERVAL 60

typedef struct {
    int64_t sec;
    double lat, lon, alt;
} point_t;

typedef bool (*csv_sink_t)(void *, const char *, size_t);
unsigned copy_pending(point_t *copy, const point_t *ring, unsigned points, unsigned saved);
bool append_track(const char *path, const point_t *copy, unsigned n);
bool export_track(const char *path, const point_t *copy, unsigned n, csv_sink_t send, void *ctx);
bool clear_track(const char *path);
