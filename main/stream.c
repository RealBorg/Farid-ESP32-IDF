#include "block.h"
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
static block_t latest;
static nav_state_t public_nav;
static position_t last_fix;
static int64_t last_fix_epoch;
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

void read_block(block_t *b)
{
    xSemaphoreTake(lock, portMAX_DELAY);
    *b = latest;
    xSemaphoreGive(lock);
}

void publish_block(const block_t *b, int64_t epoch)
{
    position_t nav = b->nav;
    xSemaphoreTake(lock, portMAX_DELAY);
    latest = *b;
    nav_update(&public_nav, b, epoch);
    if (public_nav.fix >= 2 && b->position_valid) {
        last_fix = public_nav.position;
        last_fix_epoch = epoch;
    }
    xSemaphoreGive(lock);
    if (nav.quality && isfinite(nav.alt) && b->GNGSA.fix >= 2 && epoch)
        track_record(nav, epoch);
}

cJSON *nav_response(void)
{
    xSemaphoreTake(lock, portMAX_DELAY);
    nav_state_t state = public_nav;
    xSemaphoreGive(lock);
    mapping_t m = snapshot();
    int64_t now = esp_timer_get_time();
    return nav_json(&state, now, m.source ? utc_at(m, now) / SECOND : 0);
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
    }
}
void stream_init(void)
{
    lock = xSemaphoreCreateMutex();
    ESP_ERROR_CHECK(lock ? ESP_OK : ESP_ERR_NO_MEM);
    if (!BOARD_GNSS)
        return;
    if (load_position(&last_fix, &last_fix_epoch)) {
        public_nav.position = last_fix;
        public_nav.epoch = last_fix_epoch;
    }
    queue = xQueueCreate(32, sizeof(record_t));
    ESP_ERROR_CHECK(lock && queue && xTaskCreate(worker, "nmea_tcp", 5120, NULL, 5, NULL) == pdPASS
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
    *pos = last_fix;
    // The stable astronomy API has its own fields, independent of NAV status.
    if (page == SUN || page == MOON) {
        xSemaphoreGive(lock);
        return;
    }
    position_t nav = latest.nav;
    bool live = nav.quality && latest.GNGSA.fix >= 2 && nav.tick && now >= nav.tick && now - nav.tick <= 3 * SECOND;
    int64_t epoch = last_fix_epoch;
    int used = live ? nav.sats : 0, visible = 0, signals = 0;
    double vertical =
        live && latest.GNGSA.fix == 3 && latest.GNGSA.vdop > 0 ? latest.GNGSA.vdop : NAN;
    // GNSS is HTTP-only. Serialize the copy after releasing the receiver lock.
    static block_t http_block;
    if (page == GNSS)
        http_block = latest;
    satellite_t sky[80];
    unsigned count = now - latest.end <= 3 * SECOND ? latest.count : 0;
    memcpy(sky, latest.GNGSV, count * sizeof *sky);
    xSemaphoreGive(lock);
    cJSON *rows = page == SKY ? cJSON_AddArrayToObject(o, "satellites") : NULL;
    for (unsigned i = 0; i < count; i++) {
        satellite_t s = sky[i];
        visible++;
        signals += s.snr > 0;
        if (!rows)
            continue;
        cJSON *row = cJSON_CreateObject();
        cJSON_AddStringToObject(row, "id", s.id);
        cJSON_AddNumberToObject(row, "elevation", s.el < 0 ? 0 : s.el);
        cJSON_AddNumberToObject(row, "azimuth", s.az < 0 ? 0 : s.az);
        cJSON_AddNumberToObject(row, "snr", s.snr < 0 ? 0 : s.snr);
        cJSON_AddBoolToObject(row, "used", s.used);
        cJSON_AddItemToArray(rows, row);
    }
    if (page == TRACK)
        track_status(o);
    if (page == GNSS)
        block_json(&http_block, o);
    if ((page >= NAV && page <= TRACK) || page == GNSS) {
        if (pos->quality) {
            if (pos->tick)
                cJSON_AddNumberToObject(o, "position_age_s", (now - pos->tick) / SECOND);
            else {
                mapping_t m = snapshot();
                int64_t utc = m.source ? utc_at(m, now) / SECOND : 0;
                if (epoch && utc >= epoch)
                    cJSON_AddNumberToObject(o, "position_age_s", utc - epoch);
                else
                    cJSON_AddNullToObject(o, "position_age_s");
            }
            cJSON_AddBoolToObject(o, "position_retained", !pos->tick);
        }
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
        cJSON_AddNumberToObject(o, "gps_baud", nmea_snapshot().baud);
        cJSON_AddNumberToObject(o, "queue_drops", atomic_load(&drops));
        cJSON_AddNumberToObject(o, "tcp_clients", atomic_load(&connected));
    }
}
bool current_position(position_t *out)
{
    xSemaphoreTake(lock, portMAX_DELAY);
    *out = latest.nav;
    bool valid = latest.position_valid && latest.GNGSA.fix >= 2;
    xSemaphoreGive(lock);
    return valid && out->quality && out->tick && esp_timer_get_time() - out->tick <= 3 * SECOND;
}

bool checkpoint_position(void)
{
    xSemaphoreTake(lock, portMAX_DELAY);
    position_t p = last_fix;
    int64_t epoch = last_fix_epoch;
    xSemaphoreGive(lock);
    return save_position(p, epoch);
}

// Standby keeps the last fix, but never resumes with a live navigation flag.
void navigation_pause(void)
{
    xSemaphoreTake(lock, portMAX_DELAY);
    memset(&latest, 0, sizeof latest);
    public_nav.fix = 0;
    public_nav.tick = 0;
    xSemaphoreGive(lock);
}
