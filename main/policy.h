#pragma once
#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

// Reject malformed GGA coordinates before they can change radio state.
static inline double nmea_degrees(const char *field, const char *side, bool latitude)
{
    if (!side[0] || side[1] || !strchr(latitude ? "NS" : "EW", side[0]))
        return NAN;
    size_t digits = strspn(field, "0123456789");
    if (digits != (latitude ? 4 : 5))
        return NAN;
    const char *tail = field + digits;
    if (*tail && (*tail != '.' || !tail[1] || tail[1 + strspn(tail + 1, "0123456789")]))
        return NAN;
    double raw = strtod(field, NULL);
    double d = floor(raw / 100), minutes = raw - 100 * d;
    double result = d + minutes / 60;
    if (minutes >= 60 || result > (latitude ? 90 : 180))
        return NAN;
    return *side == 'W' || *side == 'S' ? -result : result;
}

enum location { UNKNOWN, HOME, AWAY };
static inline double distance_m(double lat, double lon, double home_lat, double home_lon)
{
    const double rad = 3.141592653589793 / 180;
    double x = sin((lat - home_lat) * rad / 2), y = sin((lon - home_lon) * rad / 2);
    double h = x * x + cos(lat * rad) * cos(home_lat * rad) * y * y;
    return 12742000 * asin(sqrt(fmin(1, h)));
}
static inline enum location locate(bool valid, double meters)
{
    return !valid ? UNKNOWN : meters <= 100 ? HOME : AWAY;
}
// A connected station stays connected. Loss of position never toggles the radio.
static inline bool want_wifi(enum location place, bool enabled, bool connected)
{
    return place == HOME || (enabled && (connected || place != AWAY));
}
static inline int profile_mhz(int mv)
{
    return mv >= 4100 ? 160 : 80;
}
static inline int idle_seconds(int mv)
{
    return mv >= 4100 ? 300 : 30;
}
static inline bool expired(int64_t idle_us, int timeout_s, bool pressed)
{
    return !pressed && idle_us >= timeout_s * 1000000LL;
}
