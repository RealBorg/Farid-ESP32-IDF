#pragma once
#include <stdbool.h>
#include "esp_http_server.h"
#include "cJSON.h"
#include <stdint.h>
enum page {
    TIME_PAGE,
    DETAIL,
    SYSTEM,
    BOARD,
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
    GNSS = PAGES,
    PERF,
    CRASH
};
extern const char *titles[PAGES];
void pages_register(httpd_handle_t http);
typedef struct {
    bool valid;
    double day, lat, lon, alt;
    int seconds[3];
} daily_t;
cJSON *page_data(int page, daily_t cache[2]);
typedef struct {
    double lat, lon, alt, hdop, speed, course;
    int quality, sats;
    int64_t tick;
} position_t;
void navigation(int page, cJSON *obj, position_t *pos);
esp_err_t track_csv(httpd_req_t *req);
void radio_start(void);
void radio_data(cJSON *obj, bool stats);
bool radio_send(const char *text, unsigned addr, unsigned net);
void coordinates(int page, cJSON *o, position_t p, double unix_s, daily_t *cache);
bool current_position(position_t *out);
