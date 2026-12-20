#pragma once
#include "screen.h"
typedef struct {
    bool valid;
    double day, lat, lon, alt;
    int seconds[3];
    double az[3], el[3], phase[2];
} daily_t;
typedef struct {
    double lat, lon, alt, hdop, speed, course;
    int quality, sats;
    int64_t tick;
} position_t;
void coordinates(int page, cJSON *o, position_t p, double unix_s, daily_t *cache);
