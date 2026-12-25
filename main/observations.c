#include "observations.h"
#include "ntp_client.h"
#include "driver/temperature_sensor.h"
#include "esp_random.h"
#include "freertos/FreeRTOS.h"
#include <inttypes.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>

enum { CAPACITY = 128 };
typedef struct {
    int64_t local, utc;
    const char *kind;
    uint32_t ticks, peer, sequence;
    unsigned slot;
    int temperature;
} event_t;

static portMUX_TYPE lock = portMUX_INITIALIZER_UNLOCKED;
static event_t ring[CAPACITY];
static uint32_t boot, rate, total, sequences[CLOCK_COUNT + 1];
static int temperature = INT32_MIN;
static temperature_sensor_handle_t sensor;

void observations_temperature(void)
{
    if (!sensor || temperature_sensor_enable(sensor) != ESP_OK)
        return;
    float c;
    int value = INT32_MIN;
    if (temperature_sensor_get_celsius(sensor, &c) == ESP_OK && isfinite(c))
        value = lroundf(c * 1000);
    temperature_sensor_disable(sensor);
    portENTER_CRITICAL(&lock);
    temperature = value;
    portEXIT_CRITICAL(&lock);
}

void observations_init(void)
{
    boot = esp_random();
    temperature_sensor_config_t config = TEMPERATURE_SENSOR_CONFIG_DEFAULT(10, 80);
    if (temperature_sensor_install(&config, &sensor) == ESP_OK)
        observations_temperature();
}

void observations_rate(uint32_t ticks_per_us)
{
    portENTER_CRITICAL(&lock);
    rate = ticks_per_us;
    portEXIT_CRITICAL(&lock);
}

void observe(unsigned slot, const char *kind, int64_t local, int64_t utc, uint32_t ticks,
             uint32_t peer)
{
    portENTER_CRITICAL(&lock);
    ring[total++ % CAPACITY] = (event_t){local, utc, kind, ticks, peer, ++sequences[slot],
                                         slot, temperature};
    portEXIT_CRITICAL(&lock);
}

static esp_err_t observations(httpd_req_t *req)
{
    char query[80], value[24], buf[384];
    uint32_t after = 0;
    if (httpd_req_get_url_query_str(req, query, sizeof query) == ESP_OK &&
        httpd_query_key_value(query, "after", value, sizeof value) == ESP_OK)
        after = strtoul(value, NULL, 10);
    portENTER_CRITICAL(&lock);
    uint32_t end = total, ticks = rate;
    portEXIT_CRITICAL(&lock);
    if (after > end)
        after = 0;
    uint32_t start = end - after > CAPACITY ? end - CAPACITY : after;
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    snprintf(buf, sizeof buf, "{\"boot\":%" PRIu32 ",\"ticks_per_us\":%" PRIu32
             ",\"last\":%" PRIu32 ",\"dropped\":%" PRIu32 ",\"events\":[",
             boot, ticks, end, start - after);
    if (httpd_resp_sendstr_chunk(req, buf) != ESP_OK)
        return ESP_FAIL;
    for (uint32_t i = start; i < end; i++) {
        portENTER_CRITICAL(&lock);
        event_t e = ring[i % CAPACITY];
        bool lost = total - i > CAPACITY;
        portEXIT_CRITICAL(&lock);
        if (lost)
            return ESP_FAIL; // A slow reader retries from its previous cursor.
        char temp[16] = "null";
        if (e.temperature != INT32_MIN)
            snprintf(temp, sizeof temp, "%d", e.temperature);
        const uint8_t *p = (const uint8_t *)&e.peer;
        int n = snprintf(buf, sizeof buf,
            "%s{\"seq\":%" PRIu32 ",\"slot\":%u,\"slot_seq\":%" PRIu32
            ",\"kind\":\"%s\",\"local_ns\":%" PRId64 ",\"utc_ns\":%" PRId64
            ",\"ticks\":%" PRIu32 ",\"peer\":\"%u.%u.%u.%u\",\"chip_mC\":%s}",
            i == start ? "" : ",", i + 1, e.slot, e.sequence, e.kind, e.local, e.utc,
            e.ticks, p[0], p[1], p[2], p[3], temp);
        if (n < 0 || (size_t)n >= sizeof buf || httpd_resp_send_chunk(req, buf, n) != ESP_OK)
            return ESP_FAIL;
    }
    if (httpd_resp_sendstr_chunk(req, "]}") != ESP_OK)
        return ESP_FAIL;
    return httpd_resp_send_chunk(req, NULL, 0);
}

void observations_register(httpd_handle_t http)
{
    httpd_uri_t uri = {.uri = "/observations.json", .method = HTTP_GET, .handler = observations};
    ESP_ERROR_CHECK(httpd_register_uri_handler(http, &uri));
}
