#include "farid.h"
#include "pages.h"
#include "esp_littlefs.h"
#include "esp_partition.h"
#include "esp_heap_caps.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include <stdlib.h>

#define TRACK_PATH "/tracks/nav_track.csv"
#include "track_file.h"

// The GNSS task never waits for flash or HTTP. Only one file operation at a
// time may use the snapshot. The ring contains only unsaved records.
static track_buffer_t ram;
static point_t *copy;
static SemaphoreHandle_t memory, file;
static bool mounted;

static bool blank_partition(void)
{
    const esp_partition_t *p =
        esp_partition_find_first(ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_ANY, "tracks");
    uint32_t buf[256];
    if (!p)
        return false;
    for (size_t off = 0; off < p->size; off += sizeof buf) {
        if (esp_partition_read(p, off, buf, sizeof buf) != ESP_OK)
            return false;
        for (size_t j = 0; j < sizeof buf / sizeof *buf; j++)
            if (buf[j] != UINT32_MAX)
                return false;
    }
    return true;
}

void tracks_init(void)
{
    memory = xSemaphoreCreateMutex();
    file = xSemaphoreCreateMutex();
    point_t *ring =
        heap_caps_malloc(2 * CAPACITY * sizeof *ring, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!ring)
        ring = malloc(2 * CAPACITY * sizeof *ring);
    ESP_ERROR_CHECK(memory && file && ring ? ESP_OK : ESP_ERR_NO_MEM);
    ram.data = ring;
    copy = ring + CAPACITY;
    esp_vfs_littlefs_conf_t cfg = {.base_path = "/tracks", .partition_label = "tracks"};
    mounted = esp_vfs_littlefs_register(&cfg) == ESP_OK;
    if (!mounted && blank_partition()) {
        cfg.format_if_mount_failed = true;
        mounted = esp_vfs_littlefs_register(&cfg) == ESP_OK;
    }
    if (!mounted)
        note("Tracks RAM only: mount failed");
}

void track_record(position_t nav, int64_t sec)
{
    xSemaphoreTake(memory, portMAX_DELAY);
    buffer_record(&ram, (point_t){sec, nav.lat, nav.lon, nav.alt});
    xSemaphoreGive(memory);
}

void track_status(cJSON *o)
{
    point_t recent[6];
    xSemaphoreTake(memory, portMAX_DELAY);
    unsigned n = ram.count;
    for (unsigned i = 0; i < 6 && i < n; i++)
        recent[i] = ram.data[(ram.next - 1 - i) % CAPACITY];
    xSemaphoreGive(memory);
    cJSON_AddNumberToObject(o, "points", n);
    cJSON_AddNumberToObject(o, "unsaved", n);
    cJSON_AddBoolToObject(o, "mounted", mounted);
    cJSON_AddNumberToObject(o, "interval_s", INTERVAL);
    if (n)
        cJSON_AddNumberToObject(o, "last_utc", recent[0].sec);
    cJSON *a = cJSON_AddArrayToObject(o, "recent");
    for (unsigned i = 0; i < 6 && i < n; i++) {
        cJSON *row = cJSON_CreateObject();
        cJSON_AddNumberToObject(row, "utc", recent[i].sec);
        cJSON_AddNumberToObject(row, "latitude", recent[i].lat);
        cJSON_AddNumberToObject(row, "longitude", recent[i].lon);
        cJSON_AddNumberToObject(row, "altitude_m", recent[i].alt);
        cJSON_AddItemToArray(a, row);
    }
}

static unsigned pending_copy(unsigned *end)
{
    xSemaphoreTake(memory, portMAX_DELAY);
    if (end)
        *end = ram.next;
    unsigned n = buffer_copy(&ram, copy);
    xSemaphoreGive(memory);
    return n;
}

bool tracks_save(void)
{
    if (!mounted || !xSemaphoreTake(file, 0))
        return false;
    bool ok = tracks_flush_locked();
    xSemaphoreGive(file);
    return ok;
}

bool tracks_flush_locked(void)
{
    unsigned end;
    unsigned n = pending_copy(&end);
    if (!n)
        return true;
    if (!mounted)
        return false;
    bool ok = append_track(TRACK_PATH, copy, n);
    if (ok) {
        xSemaphoreTake(memory, portMAX_DELAY);
        buffer_saved(&ram, end);
        xSemaphoreGive(memory);
    }
    note(ok ? "Saved %u points" : "Track save failed (%u)", n);
    return ok;
}

bool tracks_clear(void)
{
    xSemaphoreTake(file, portMAX_DELAY);
    bool ok = mounted && clear_track(TRACK_PATH);
    if (ok) {
        xSemaphoreTake(memory, portMAX_DELAY);
        ram = (track_buffer_t){.data = ram.data};
        xSemaphoreGive(memory);
    }
    xSemaphoreGive(file);
    return ok;
}

esp_err_t track_delete(httpd_req_t *req)
{
    if (!tracks_clear())
        return httpd_resp_send_500(req);
    return httpd_resp_sendstr(req, "Track cleared");
}

static bool send_csv(void *req, const char *data, size_t len)
{
    return httpd_resp_send_chunk(req, data, len) == ESP_OK;
}

bool tracks_export(csv_sink_t sink, void *ctx)
{
    xSemaphoreTake(file, portMAX_DELAY);
    unsigned n = pending_copy(NULL);
    bool ok = export_track(mounted ? TRACK_PATH : NULL, copy, n, sink, ctx);
    xSemaphoreGive(file);
    return ok;
}

esp_err_t track_csv(httpd_req_t *req)
{
    httpd_resp_set_type(req, "text/csv");
    bool ok = tracks_export(send_csv, req);
    return ok ? httpd_resp_send_chunk(req, NULL, 0) : ESP_FAIL;
}

void tracks_quiesce(void)
{
    xSemaphoreTake(file, portMAX_DELAY);
}

void tracks_resume(void)
{
    xSemaphoreGive(file);
}
