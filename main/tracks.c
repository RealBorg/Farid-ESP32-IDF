#include "farid.h"
#include "pages.h"
#include "esp_littlefs.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/queue.h"
#include <stdatomic.h>
#include <stdlib.h>

#define TRACK_PATH "/tracks/nav_track.csv"
#include "track_file.h"

// The GNSS task never waits for flash or HTTP. Only one file operation at a
// time may use the snapshot. The ring contains only unsaved records.
static track_buffer_t ram;
static point_t *copy;
static SemaphoreHandle_t memory, file;
static bool mounted;
typedef struct { point_t point; int64_t tick; unsigned generation; } track_sample_t;
static QueueHandle_t samples;
static atomic_uint clear_generation;
static atomic_uint dropped;

// The UART owner queues at most one sample per minute. Slow exports and
// large ring copies must never delay the next GNSS timestamp.
static void drain_samples(void)
{
    track_sample_t sample;
    while (xQueueReceive(samples, &sample, 0))
        if (sample.generation == atomic_load(&clear_generation))
            buffer_record(&ram, sample.point, sample.tick);
}

void tracks_poll(void)
{
    if (xSemaphoreTake(memory, 0)) {
        drain_samples();
        xSemaphoreGive(memory);
    }
}

void tracks_init(void)
{
    memory = xSemaphoreCreateMutex();
    file = xSemaphoreCreateMutex();
    samples = xQueueCreate(16, sizeof(track_sample_t));
    point_t *ring = NULL;
#ifdef CONFIG_SPIRAM
    ring = heap_caps_malloc(2 * CAPACITY * sizeof *ring, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
#endif
    if (!ring)
        ring = malloc(2 * CAPACITY * sizeof *ring);
    ESP_ERROR_CHECK(memory && file && samples && ring ? ESP_OK : ESP_ERR_NO_MEM);
    ram.data = ring;
    copy = ring + CAPACITY;
    // Mount existing tracks without writing a filesystem image during flashing.
    // LittleFS formats and retries only if the initial mount fails.
    esp_vfs_littlefs_conf_t cfg = {.base_path = "/tracks", .partition_label = "tracks",
                                  .format_if_mount_failed = true};
    esp_err_t err = esp_vfs_littlefs_register(&cfg);
    mounted = err == ESP_OK;
    if (!mounted) {
        ESP_LOGE("tracks", "LittleFS mount/format failed: %s",
                 esp_err_to_name(err));
        note("Tracks RAM only: mount failed (%s)", esp_err_to_name(err));
    }
}

bool tracks_mounted(void)
{
    return mounted;
}

void track_record(position_t nav, int64_t sec)
{
    static int64_t next;
    static unsigned generation;
    unsigned current = atomic_load(&clear_generation);
    if (generation != current) {
        next = 0;
        generation = current;
    }
    if (nav.tick < next)
        return;
    track_sample_t sample = {{sec, nav.lat, nav.lon, nav.alt}, nav.tick / SECOND, generation};
    if (!xQueueSend(samples, &sample, 0))
        atomic_fetch_add(&dropped, 1);
    next = nav.tick + INTERVAL * SECOND;
}

void track_status(cJSON *o)
{
    point_t recent[6];
    xSemaphoreTake(memory, portMAX_DELAY);
    drain_samples();
    unsigned n = ram.count;
    for (unsigned i = 0; i < 6 && i < n; i++)
        recent[i] = ram.data[(ram.next - 1 - i) % CAPACITY];
    xSemaphoreGive(memory);
    cJSON_AddNumberToObject(o, "points", n);
    cJSON_AddNumberToObject(o, "queue_drops", atomic_load(&dropped));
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
    drain_samples();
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

static bool tracks_clear(void)
{
    xSemaphoreTake(file, portMAX_DELAY);
    bool ok = mounted && clear_track(TRACK_PATH);
    if (ok) {
        xSemaphoreTake(memory, portMAX_DELAY);
        xQueueReset(samples);
        atomic_fetch_add(&clear_generation, 1);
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

static bool tracks_export(csv_sink_t sink, void *ctx)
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
