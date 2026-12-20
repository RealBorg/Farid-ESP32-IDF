#include "policy.h"
#include "farid.h"
#include "pages.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "lwip/sockets.h"
#include <stdatomic.h>
#include <math.h>
#include <string.h>
#include <stdlib.h>
#include <stdio.h>

typedef struct {
    int64_t tick;
    char line[251];
} record_t;
typedef struct {
    char id[9];
    int el, az, snr;
    int64_t tick;
} satellite_t;
typedef struct {
    int64_t sec;
    double lat, lon, alt;
} point_t;
#define TRACK_SIZE 256
#define TRACK_INTERVAL 60
static point_t track[TRACK_SIZE];
static unsigned points;
static satellite_t sky[80];
static position_t nav, last_fix;
static double vdop;
static int64_t dop_tick;
static SemaphoreHandle_t lock;
static QueueHandle_t queue;
static atomic_bool enabled;
static atomic_uint drops;
static int clients[2] = {-1, -1};
static atomic_int connected;

void incoming(const char *line, size_t len, int64_t tick)
{
    record_t r = {.tick = tick};
    memcpy(r.line, line, len);
    if (!xQueueSend(queue, &r, 0))
        atomic_fetch_add(&drops, 1);
}

static void parse(record_t *r)
{
    char *f[32], *cursor = r->line;
    int n = 0;
    *strchr(cursor, '*') = 0;
    while (n < 32 && (f[n] = strsep(&cursor, ",")))
        n++;
    char *type = r->line + 3;
    if (n >= 10 && !strcmp(type, "GGA")) {
        nav.tick = r->tick;
        nav.quality = *f[6] && !f[6][1] ? f[6][0] - '0' : 0;
        nav.sats = atoi(f[7]);
        nav.hdop = atof(f[8]);
        nav.alt = atof(f[9]);
        nav.lat = nmea_degrees(f[2], f[3], true);
        nav.lon = nmea_degrees(f[4], f[5], false);
        if (!*f[2] || !*f[4] || !isfinite(nav.lat) || !isfinite(nav.lon) || !isfinite(nav.alt) ||
            fabs(nav.lat) > 90 || fabs(nav.lon) > 180 || nav.quality < 1 || nav.quality > 5)
            nav.quality = 0;
        if (nav.quality)
            last_fix = nav;
    } else if (n >= 9 && !strcmp(type, "RMC") && !strcmp(f[2], "A")) {
        nav.speed = atof(f[7]) * 1.852;
        nav.course = atof(f[8]);
        if (nav.quality && r->tick - nav.tick <= SECOND)
            last_fix = nav;
    } else if (!strcmp(type, "GSA") && n >= 18 && !strcmp(f[2], "3")) {
        char *end;
        double value = strtod(f[17], &end);
        if (!*end && value > 0 && isfinite(value)) {
            vdop = value;
            dop_tick = r->tick;
        }
    } else if (!strcmp(type, "GSV")) {
        for (int i = 4; i + 3 < n; i += 4) {
            if (!*f[i])
                continue;
            char id[9];
            snprintf(id, sizeof id, "%.2s%.5s", f[0] + 1, f[i]);
            satellite_t *slot = sky;
            for (int j = 0; j < 80; j++) {
                if (!strcmp(sky[j].id, id)) {
                    slot = sky + j;
                    break;
                }
                if (sky[j].tick < slot->tick)
                    slot = sky + j;
            }
            strcpy(slot->id, id);
            slot->el = atoi(f[i + 1]);
            slot->az = atoi(f[i + 2]);
            slot->snr = atoi(f[i + 3]);
            slot->tick = r->tick;
        }
    }

    mapping_t m = snapshot();
    if (nav.quality && m.source >= FIX && m.tick == nav.tick) {
        int64_t sec = m.utc / SECOND;
        if (!points || sec - track[(points - 1) % TRACK_SIZE].sec >= TRACK_INTERVAL) {
            track[points++ % TRACK_SIZE] = (point_t){sec, nav.lat, nav.lon, nav.alt};
        }
    }
}
static void disconnect_peer(int *fd)
{
    close(*fd);
    *fd = -1;
    atomic_fetch_sub(&connected, 1);
}
static void worker(void *arg)
{
    int listener = -1;
    int64_t retry = 0;
    for (;;) {
        int64_t now = esp_timer_get_time();
        if (enabled && listener < 0 && now >= retry) {
            retry = now + 5 * SECOND;
            struct sockaddr_in addr = {.sin_family = AF_INET, .sin_port = htons(2947)};
            listener = socket(AF_INET, SOCK_STREAM, 0);
            if (listener >= 0 &&
                (bind(listener, (void *)&addr, sizeof addr) || listen(listener, 2) ||
                 fcntl(listener, F_SETFL, O_NONBLOCK) < 0)) {
                close(listener);
                listener = -1;
            }
            note(listener < 0 ? "TCP 2947 retry" : "TCP 2947 ready");
        }
        if (listener >= 0) {
            int fd = accept(listener, NULL, NULL);
            if (fd >= 0) {
                int i = clients[0] < 0 ? 0 : 1;
                if (clients[i] >= 0 || fcntl(fd, F_SETFL, O_NONBLOCK) < 0)
                    close(fd);
                else {
                    clients[i] = fd;
                    atomic_fetch_add(&connected, 1);
                }
            }
        }
        record_t r;
        bool got = xQueueReceive(queue, &r, pdMS_TO_TICKS(100));
        for (int i = 0; i < 2; i++) {
            int fd = clients[i];
            if (fd < 0)
                continue;
            char discard[128];
            int n = recv(fd, discard, sizeof discard, MSG_DONTWAIT);
            if (!n || (n < 0 && errno != EWOULDBLOCK && errno != EAGAIN) ||
                (got && send(fd, r.line, strlen(r.line), MSG_DONTWAIT) != (int)strlen(r.line)))
                disconnect_peer(&clients[i]);
        }
        if (got) {
            xSemaphoreTake(lock, portMAX_DELAY);
            parse(&r);
            xSemaphoreGive(lock);
        }
    }
}
void stream_init(void)
{
    lock = xSemaphoreCreateMutex();
    queue = xQueueCreate(32, sizeof(record_t));
    ESP_ERROR_CHECK(lock && queue &&
                            xTaskCreate(worker, "navigation", 5120, NULL, 5, NULL) == pdPASS
                        ? ESP_OK
                        : ESP_ERR_NO_MEM);
}
void stream_start(void)
{
    enabled = true;
}

void navigation(int page, cJSON *o, position_t *pos)
{
    int64_t now = esp_timer_get_time();
    xSemaphoreTake(lock, portMAX_DELAY);
    bool live = nav.quality && now - nav.tick <= 3 * SECOND;
    *pos = last_fix;
    int used = live ? nav.sats : 0, visible = 0, signals = 0;
    double vertical = live && dop_tick && now - dop_tick <= 3 * SECOND ? vdop : NAN;
    cJSON *rows = page == SKY ? cJSON_AddArrayToObject(o, "satellites") : NULL;
    for (int i = 0; i < 80; i++) {
        satellite_t s = sky[i];
        if (!s.tick || now - s.tick > 15 * SECOND)
            continue;
        visible++;
        signals += s.snr > 0;
        if (!rows)
            continue;
        cJSON *row = cJSON_CreateObject();
        cJSON_AddStringToObject(row, "id", s.id);
        cJSON_AddNumberToObject(row, "elevation", s.el);
        cJSON_AddNumberToObject(row, "azimuth", s.az);
        cJSON_AddNumberToObject(row, "snr", s.snr);
        cJSON_AddItemToArray(rows, row);
    }
    if (page == TRACK) {
        cJSON_AddNumberToObject(o, "points", points < TRACK_SIZE ? points : TRACK_SIZE);
        cJSON_AddNumberToObject(o, "interval_s", TRACK_INTERVAL);
        if (points)
            cJSON_AddNumberToObject(o, "last_utc", track[(points - 1) % TRACK_SIZE].sec);
        cJSON *recent = cJSON_AddArrayToObject(o, "recent");
        for (unsigned i = 0; i < 6 && i < points; i++) {
            point_t pt = track[(points - 1 - i) % TRACK_SIZE];
            cJSON *row = cJSON_CreateObject();
            cJSON_AddNumberToObject(row, "utc", pt.sec);
            cJSON_AddNumberToObject(row, "latitude", pt.lat);
            cJSON_AddNumberToObject(row, "longitude", pt.lon);
            cJSON_AddNumberToObject(row, "altitude_m", pt.alt);
            cJSON_AddItemToArray(recent, row);
        }
    }
    xSemaphoreGive(lock);
    if ((page >= NAV && page <= TRACK) || page == GNSS) {
        if (pos->quality)
            cJSON_AddNumberToObject(o, "position_age_s", (now - pos->tick) / SECOND);
        cJSON_AddBoolToObject(o, "live", live);
    }
    if (page != SKY && page != TRACK) {
        cJSON_AddNumberToObject(o, "fix", live ? pos->quality : 0);
        cJSON_AddNumberToObject(o, "satellites", visible > used ? visible : used);
        cJSON_AddNumberToObject(o, "used", used);
        cJSON_AddNumberToObject(o, "signals", signals);
        if (page == NAV_STAT || page == GNSS) {
            if (live && pos->hdop > 0 && isfinite(pos->hdop))
                cJSON_AddNumberToObject(o, "hdop", pos->hdop);
            else
                cJSON_AddNullToObject(o, "hdop");
            if (isfinite(vertical))
                cJSON_AddNumberToObject(o, "vdop", vertical);
            else
                cJSON_AddNullToObject(o, "vdop");
        }
    }
    if (page == GNSS || page == NAV_STAT) {
        cJSON_AddNumberToObject(o, "gps_baud", snapshot().baud);
        cJSON_AddNumberToObject(o, "uart_bytes", uart_count());
        cJSON_AddNumberToObject(o, "valid_nmea", nmea_count());
        cJSON_AddNumberToObject(o, "queue_drops", atomic_load(&drops));
        cJSON_AddNumberToObject(o, "tcp_clients", atomic_load(&connected));
    }
}
esp_err_t track_csv(httpd_req_t *req)
{
    static point_t copy[TRACK_SIZE]; // Only the HTTP task uses this buffer.
    xSemaphoreTake(lock, portMAX_DELAY);
    unsigned n = points < TRACK_SIZE ? points : TRACK_SIZE;
    for (unsigned i = 0; i < n; i++)
        copy[i] = track[(points - n + i) % TRACK_SIZE];
    xSemaphoreGive(lock);
    httpd_resp_set_type(req, "text/csv");
    esp_err_t err = httpd_resp_sendstr_chunk(req, "unix,latitude,longitude,altitude_m\r\n");
    for (unsigned i = 0; i < n && !err; i++) {
        char line[100];
        snprintf(line, sizeof line, "%lld,%.7f,%.7f,%.2f\r\n", (long long)copy[i].sec, copy[i].lat,
                 copy[i].lon, copy[i].alt);
        err = httpd_resp_sendstr_chunk(req, line);
    }
    return err ? err : httpd_resp_send_chunk(req, NULL, 0);
}

bool current_position(position_t *out)
{
    xSemaphoreTake(lock, portMAX_DELAY);
    *out = nav;
    xSemaphoreGive(lock);
    return out->quality && esp_timer_get_time() - out->tick <= 3 * SECOND;
}
