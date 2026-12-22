#pragma once
#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <time.h>

static inline bool beacon_text(char *buf, size_t cap, int64_t utc, double lat, double lon)
{
    time_t sec = utc / 1000000;
    struct tm tm;
    char date[24];
    if (utc <= 0 || !(fabs(lat) <= 90 && fabs(lon) <= 180) || !gmtime_r(&sec, &tm) ||
        !strftime(date, sizeof date, "%Y-%m-%dT%H:%M:%S", &tm))
        return false;
    int n = snprintf(buf, cap, "§%s.%06dZ %.6f%c %.6f%c", date, (int)(utc % 1000000), fabs(lat),
                     lat < 0 ? 'S' : 'N', fabs(lon), lon < 0 ? 'W' : 'E');
    return n > 0 && (size_t)n < cap;
}

static inline uint32_t carrier_word(unsigned channel)
{
    // SX1262 frequency step = 32 MHz / 2^25
    return (850u + channel) << 20;
}

static inline bool long_symbols(unsigned sf, unsigned bw)
{
    return (1u << sf) >= (2000u << bw);
}
