#pragma once
#include "cJSON.h"
#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
enum page {
    TIME_PAGE,
    DETAIL,
    SYSTEM,
    LOG,
    RADIO,
    RADIO_STAT,
    NAV,
    ECEF,
    ECI,
    NAV_STAT,
    SKY,
    TRACK,
    SUN,
    MOON,
    PAGES,
    GNSS = PAGES
};
void duration_text(char *out, size_t cap, unsigned seconds, bool full);
// The OLED has one header and seven 25-character rows.
typedef struct {
    char right[18], date[11], time[9], rows[7][30];
} screen_t;
void layout(screen_t *screen, int page, cJSON *data, unsigned cycle);
void draw_position(uint8_t pixels[1024], const screen_t *v);
void draw_clock(uint8_t pixels[1024], const screen_t *screen);
