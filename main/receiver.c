#include "casic.h"
#include "clock_service.h"
#include "observations.h"
#include "controls.h"
#include "ntp_client.h"
#include "block.h"
#include "driver/uart_vfs.h"
#include <fcntl.h>
#include <sys/select.h>
#include <unistd.h>
#include "farid.h"
#include "driver/gpio.h"
#include "driver/mcpwm_cap.h"
#include "driver/uart.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include <inttypes.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>

static portMUX_TYPE guard = portMUX_INITIALIZER_UNLOCKED;
static receiver_t receiver = {.bias = CONFIG_FARID_BIAS_MS * 1000};

static activity_t activity;
void receiver_activity(activity_t *out)
{
    portENTER_CRITICAL(&guard);
    *out = activity;
    portEXIT_CRITICAL(&guard);
}

static void publish_local(void)
{
    clock_local_update(&receiver);
}

static QueueHandle_t captures, radio_edges;
static uint32_t per_us, anchor_count;
static int64_t anchor_us;
static bool aligned, dio_enabled, channel_enabled;
static mcpwm_cap_channel_handle_t channel, dio;
static atomic_bool paused, asleep;
static struct {
    int64_t local, utc;
} anchors[4];
static unsigned edges;

static bool IRAM_ATTR capture(mcpwm_cap_channel_handle_t chan,
                              const mcpwm_capture_event_data_t *event, void *arg)
{
    BaseType_t wake = pdFALSE;
    xQueueSendFromISR((QueueHandle_t)arg, &event->cap_value, &wake);
    return wake == pdTRUE;
}

// Use a software capture solely to extend the wrapping peripheral counter.
// Both external channels share this epoch, including the fractional tick.
static int64_t edge_ns(uint32_t count)
{
    return capture_ns(anchor_us, anchor_count, per_us, count, esp_timer_get_time());
}

void discard_radio_edges(void)
{
    if (radio_edges)
        xQueueReset(radio_edges);
}

int64_t radio_edge_ns(bool tx, bool done)
{
    uint32_t count;
    if (!aligned || !xQueueReceive(radio_edges, &count, 1))
        return 0;
    int64_t stamp = edge_ns(count);
    if (uxQueueMessagesWaiting(radio_edges) ||
        llabs(esp_timer_get_time() - stamp / 1000) > SECOND) {
        discard_radio_edges();
        return 0;
    }
    if (done)
        observe(CLOCK_COUNT, tx ? "tx" : "rx", stamp, 0, count, 0);
    return stamp;
}

// Once a following PPS has been dated, interpolate the earlier DIO1 event
// directly between raw captures. Never extrapolate across a missing PPS.
int64_t pps_event_ns(int64_t event)
{
    int64_t a = 0, b = 0, utc = 0;
    portENTER_CRITICAL(&guard);
    for (unsigned i = 1; i < 4 && i < edges; i++) {
        unsigned j = (edges - i - 1) % 4, k = (j + 1) % 4;
        if (anchors[j].local <= event && event <= anchors[k].local &&
            anchors[k].utc == anchors[j].utc + 1000000000LL) {
            a = anchors[j].local;
            b = anchors[k].local;
            utc = anchors[j].utc;
            break;
        }
    }
    portEXIT_CRITICAL(&guard);
    return interpolate_ns(a, b, utc, event);
}

static void stop_capture_channels(void)
{
    if (channel_enabled) {
        ESP_ERROR_CHECK_WITHOUT_ABORT(mcpwm_capture_channel_disable(channel));
        channel_enabled = false;
    }
    if (dio_enabled) {
        ESP_ERROR_CHECK_WITHOUT_ABORT(mcpwm_capture_channel_disable(dio));
        dio_enabled = false;
    }
    aligned = false;
}

static void align_capture(void)
{
    // A missing capture peripheral must not prevent NMEA, IP or text LoRa.
    if (!dio || !per_us)
        return;
    if (mcpwm_capture_channel_enable(dio) != ESP_OK)
        goto failed;
    dio_enabled = true;
    for (int attempt = 0; attempt < 3; attempt++) {
        discard_radio_edges();
        int64_t before = esp_timer_get_time();
        if (mcpwm_capture_channel_trigger_soft_catch(dio) != ESP_OK)
            break;
        int64_t after = esp_timer_get_time();
        if (!xQueueReceive(radio_edges, &anchor_count, pdMS_TO_TICKS(100)) || after - before > 100)
            continue;
        anchor_us = (before + after) / 2;
        receiver.alignment_variance = (after - before) * (after - before) / 12.;
        receiver.capture_quantum_ns = (1000 + per_us - 1) / per_us;
        aligned = true;
        if (channel) {
            xQueueReset(captures);
            channel_enabled = mcpwm_capture_channel_enable(channel) == ESP_OK;
            if (!channel_enabled)
                ESP_LOGW("pps", "PPS capture unavailable; using serial time");
        }
        observations_rate(per_us);
        ESP_LOGI("pps", "capture %u ticks/us, alignment window %" PRId64 " us", (unsigned)per_us,
                 after - before);
        return;
    }
failed:
    stop_capture_channels();
    ESP_LOGW("pps", "hardware capture alignment failed; using serial/IP time");
}

void receiver_pause(bool pause)
{
    if (pause) {
        clock_service_pause();
        if (BOARD_GNSS) {
            paused = true;
            while (!asleep)
                vTaskDelay(pdMS_TO_TICKS(20));
        }
        navigation_pause();
        stop_capture_channels();
        portENTER_CRITICAL(&guard);
        edges = 0;
        portEXIT_CRITICAL(&guard);
    } else {
        align_capture();
        clock_service_resume();
        paused = false;
        while (asleep)
            vTaskDelay(pdMS_TO_TICKS(20));
    }
}

// The DIO1 capture is optional; the radio also polls its GPIO level.
// Keep partial initialization local and release failed driver objects.
static void start_capture(void)
{
    static StaticQueue_t storage[2];
    static uint32_t counts[2][8];
    captures = xQueueCreateStatic(8, sizeof(uint32_t), (uint8_t *)counts[0], &storage[0]);
    radio_edges = xQueueCreateStatic(8, sizeof(uint32_t), (uint8_t *)counts[1], &storage[1]);
    mcpwm_cap_timer_handle_t timer = NULL;
    bool enabled = false;
    uint32_t hz = 0;
    mcpwm_capture_timer_config_t cfg = {.group_id = 0, .clk_src = MCPWM_CAPTURE_CLK_SRC_DEFAULT};
    if (!captures || !radio_edges ||
        mcpwm_new_capture_timer(&cfg, &timer) != ESP_OK ||
        mcpwm_capture_timer_get_resolution(timer, &hz) != ESP_OK || !hz || hz % 1000000)
        goto failed;
    per_us = hz / 1000000;
    mcpwm_capture_channel_config_t input = {.gpio_num = 14, .prescale = 1, .flags.pos_edge = true};
    mcpwm_capture_event_callbacks_t callbacks = {.on_cap = capture};
    if (mcpwm_new_capture_channel(timer, &input, &dio) != ESP_OK ||
        mcpwm_capture_channel_register_event_callbacks(dio, &callbacks, radio_edges) != ESP_OK)
        goto failed;
    if (BOARD_GNSS && settings.pps) {
        input.gpio_num = 41;
        if (mcpwm_new_capture_channel(timer, &input, &channel) != ESP_OK ||
            mcpwm_capture_channel_register_event_callbacks(channel, &callbacks, captures) != ESP_OK) {
            if (channel)
                mcpwm_del_capture_channel(channel);
            channel = NULL;
            ESP_LOGW("pps", "PPS channel unavailable");
        }
    }
    if (mcpwm_capture_timer_enable(timer) != ESP_OK)
        goto failed;
    enabled = true;
    if (mcpwm_capture_timer_start(timer) != ESP_OK)
        goto failed;
    align_capture();
    return;
failed:
    if (channel)
        mcpwm_del_capture_channel(channel);
    if (dio)
        mcpwm_del_capture_channel(dio);
    if (enabled)
        mcpwm_capture_timer_disable(timer);
    if (timer)
        mcpwm_del_capture_timer(timer);
    dio = channel = NULL;
    per_us = 0;
    ESP_LOGW("pps", "capture setup failed; using serial/IP time");
}

static void drain_pps(void)
{
    uint32_t count;
    while (xQueueReceive(captures, &count, 0)) {
        int64_t ns = edge_ns(count);
        observe(PPS_SLOT, "pps", ns, 0, count, 0);
        int64_t t = (ns + 500) / 1000, now = esp_timer_get_time();
        if (now - t < 1500000 && t <= now + 100) {
            pulse_ns(&receiver, ns);
        }
    }
}

static bool command(const char *body)
{
    char line[80];
    int n = pcas(line, sizeof line, body);
    if (n <= 0 || n >= sizeof line || uart_write_bytes(UART_NUM_1, line, n) != n ||
        uart_wait_tx_done(UART_NUM_1, pdMS_TO_TICKS(250)) != ESP_OK) {
        note("PCAS write failed");
        return false;
    }
    vTaskDelay(pdMS_TO_TICKS(100));
    return true;
}
static void tune(unsigned baud)
{
    ESP_ERROR_CHECK(uart_set_baudrate(UART_NUM_1, baud));
    uart_flush_input(UART_NUM_1);
    receiver.baud = baud;
    publish_local();
    note("Listening at %u", baud);
}

// Probe only during acquisition. Never issue a baud command blindly.
static bool acquire(void)
{
    static unsigned attempts;
    if (receiver.baud == 9600 && attempts < 2) {
        attempts++;
        if (command("PCAS01,5")) {
            tune(115200);
            return false;
        }
    }
    const char *setup[] = {"PCAS02,1000", "PCAS03,1,1,1,1,1,1,1,1,0,0,,,0,0", "PCAS04,7"};
    for (int i = 0; i < 3; i++)
        if (!command(setup[i]))
            return false;
    restore_clock(&receiver);
    uart_flush_input(UART_NUM_1);
    note("NMEA verified %d", receiver.baud);
    return true;
}

static block_t pending;
static void finish_block(void)
{
    if (!pending.nav.tick)
        return;
    block_finish(&pending);
    // Use the block's own validated calendar label. A still-fresh PPS
    // estimate can belong to the preceding block during signal loss.
    publish_block(&pending, receiver.processed_tick == pending.nav.tick ? receiver.processed_epoch : 0);
    pending.nav.tick = 0;
}

// USB and HTTP share one request slot. The UART task owns framing and writes;
// serialize callers so neither can consume the other's response. Queue value
// copies so a late reply cannot access a caller's stack.
typedef struct {
    casic_query_t query;
    int64_t deadline;
    bool acknowledged, internal;
    uint8_t frame[CASIC_REQUEST_BYTES];
    unsigned frame_size;
} poll_request_t;
typedef struct {
    int64_t deadline;
    const char *error;
    uint8_t payload[CASIC_PAYLOAD_BYTES];
    size_t size;
} poll_result_t;
static QueueHandle_t requests, results;
static SemaphoreHandle_t query_lock;
static poll_request_t active;
static casic_parser_t binary;
static int64_t next_timeutc;

static const char *exchange_gnss(poll_request_t *req, uint8_t *out, size_t *size)
{
    if (!BOARD_GNSS)
        return "no GNSS on this board";
    if (paused)
        return "GNSS asleep";
    if (!query_lock || !requests || !results)
        return "GNSS task unavailable";
    if (xSemaphoreTake(query_lock, 0) != pdTRUE)
        return "GNSS busy";
    // Allow an in-flight internal timing poll to finish first.
    req->deadline = esp_timer_get_time() + 4 * SECOND;
    const char *error = "GNSS busy";
    if (xQueueSend(requests, req, 0) == pdTRUE) {
        poll_result_t result;
        error = "GNSS task unavailable";
        // One absolute deadline; stale completions cannot extend the wait.
        int64_t until = req->deadline + 500000;
        for (;;) {
            int64_t remaining = until - esp_timer_get_time();
            if (remaining <= 0 ||
                xQueueReceive(results, &result, pdMS_TO_TICKS((remaining + 999) / 1000)) != pdTRUE)
                break;
            if (result.deadline != req->deadline)
                continue;
            error = result.error;
            if (!error && out && size) {
                memcpy(out, result.payload, result.size);
                *size = result.size;
            }
            break;
        }
    }
    xSemaphoreGive(query_lock);
    return error;
}

const char *gnss_query(const char *name, uint8_t out[CASIC_PAYLOAD_BYTES], size_t *size)
{
    poll_request_t req = {.query = casic_query_by_name(name)};
    req.frame_size = casic_request(req.query, req.frame);
    if (!req.frame_size)
        return "unknown GNSS query";
    return exchange_gnss(&req, out, size);
}

const char *gnss_write_config(casic_query_t query, const uint8_t *payload, size_t size)
{
    const casic_config_t *cfg = casic_config(query);
    if (!cfg || query != cfg->query)
        return "unknown GNSS configuration";
    poll_request_t req = {.query = cfg->write};
    req.frame_size = casic_config_request(cfg, payload, size, req.frame);
    if (!req.frame_size)
        return "invalid CASIC configuration length";
    return exchange_gnss(&req, NULL, NULL);
}

static void finish_query(const char *error)
{
    poll_result_t result = {.deadline = active.deadline, .error = error};
    if (!error && !casic_is_write(active.query)) {
        result.size = binary.bytes[2];
        memcpy(result.payload, binary.bytes + 6, result.size);
    }
    bool changed = false;
    if (active.query == CASIC_NAV_TIMEUTC) {
        changed = gnss_timeutc(&receiver, error ? NULL : result.payload,
                               error ? 0 : result.size, esp_timer_get_time());
        if (active.internal && error)
            next_timeutc = esp_timer_get_time() + 3 * SECOND;
    } else if (!error && casic_is_write(active.query)) {
        // A pulse/timing configuration change invalidates earlier evidence.
        changed = gnss_timeutc(&receiver, NULL, 0, esp_timer_get_time());
        next_timeutc = 0;
    }
    if (changed) {
        portENTER_CRITICAL(&guard);
        edges = 0;
        portEXIT_CRITICAL(&guard);
        publish_local();
    }
    if (!active.internal)
        xQueueOverwrite(results, &result);
    active.deadline = 0;
}

static void poll_gnss(bool ready, int64_t now)
{
    if (active.deadline && now >= active.deadline) {
        binary.used = 0;
        finish_query(active.query == CASIC_SET_TP ? "CFG-TP ACK timeout"
                     : active.query == CASIC_SET_TMODE ? "CFG-TMODE ACK timeout"
                     : active.acknowledged ? "CASIC one-shot acknowledged but no report received"
                     : casic_oneshot(active.query) ? "CASIC one-shot timeout"
                     : "CASIC timeout (check gnss rate for binary support)");
    }
    if (active.deadline)
        return;
    // External USB/HTTP requests take priority. Otherwise poll UTC accuracy
    // in the absence of a 3D fix. Never change the receiver's streaming rates.
    if (xQueueReceive(requests, &active, 0) != pdTRUE) {
        if (!ready || !aligned || !channel_enabled || receiver.nmea_3d ||
            now < next_timeutc)
            return;
        active = (poll_request_t){.query = CASIC_NAV_TIMEUTC, .internal = true,
                                  .deadline = now + 1800000};
        active.frame_size = casic_request(active.query, active.frame);
        next_timeutc = now + SECOND;
    }
    if (!ready || active.deadline <= now)
        finish_query("GNSS UART not ready");
    else if (!active.frame_size ||
             uart_write_bytes(UART_NUM_1, active.frame, active.frame_size) != (int)active.frame_size)
        finish_query("GNSS UART write failed");
}

static void uart_task(void *arg)
{
    uint8_t bytes[512];
    char line[250];
    size_t used = 0;
    int64_t logged = 0, last_nmea = 0;
    bool ready = false;
#if !CONFIG_ESP_CONSOLE_UART
    uart_vfs_dev_register();
#endif
    uart_vfs_dev_use_driver(UART_NUM_1);
    int fd = open("/dev/uart/1", O_RDONLY | O_NONBLOCK);
    ESP_ERROR_CHECK(fd >= 0 && fd < FD_SETSIZE ? ESP_OK : ESP_FAIL);
    tune(settings.baud);
    int64_t deadline = esp_timer_get_time() + 3500000;
    for (;;) {
        if (paused) {
            if (active.deadline)
                finish_query("GNSS asleep");
            binary.used = 0;
            next_timeutc = 0;
            gpio_set_level(40, 0);
            used = 0;
            memset(&pending, 0, sizeof pending);
            // The capture counter and esp_timer need a new alignment after sleep.
            int baud = receiver.baud;
            double delay = receiver.delay;
            double ppm = receiver.cal_tick ? receiver.pps.rate : receiver.initial_ppm;
            memset(&receiver, 0, sizeof receiver);
            receiver.baud = baud;
            publish_local();
            receiver.bias = CONFIG_FARID_BIAS_MS * 1000;
            receiver.calibration = settings.calibration;
            receiver.initial_ppm = ppm;
            receiver.delay = delay;
            portENTER_CRITICAL(&guard);
            activity = (activity_t){0};
            portEXIT_CRITICAL(&guard);
            asleep = true;
            while (paused)
                vTaskDelay(pdMS_TO_TICKS(20));
            uart_flush_input(UART_NUM_1);
            gpio_set_level(40, 1);
            deadline = esp_timer_get_time() + 3500000;
            last_nmea = deadline - 3500000;
            asleep = false;
        }
        poll_gnss(ready, esp_timer_get_time());
        fd_set reads;
        FD_ZERO(&reads);
        FD_SET(fd, &reads);
        struct timeval timeout = {.tv_usec = 20000};
        int selected = select(fd + 1, &reads, NULL, NULL, &timeout);
        // Read raw bytes via the driver to preserve CRLF for wire timing.
        if (selected < 0)
            vTaskDelay(1);
        int n = selected != 0 ? uart_read_bytes(UART_NUM_1, bytes, sizeof bytes, 0) : 0;
        int64_t now = esp_timer_get_time();
        if (pending.nav.tick && now - pending.end > 1500000)
            finish_block();
        if (ready && last_nmea && now - last_nmea > 10 * SECOND) {
            ready = false;
            used = 0;
            memset(&pending, 0, sizeof pending);
            if (gnss_timeutc(&receiver, NULL, 0, now)) {
                portENTER_CRITICAL(&guard);
                edges = 0;
                portEXIT_CRITICAL(&guard);
                publish_local();
            }
            receiver.nmea_3d = false;
            next_timeutc = 0;
            deadline = now + 3500000;
            note("NMEA lost; reacquiring UART");
        }
        if (!ready && now >= deadline) {
            tune(next_baud(settings.baud, receiver.baud));
            deadline = now + 3500000;
            used = 0;
            continue;
        }
        if (aligned)
            drain_pps();
        for (int i = 0; i < n; i++) {
            casic_status_t status;
            if (casic_feed(&binary, bytes[i], active.deadline ? active.query : CASIC_COUNT,
                           &status)) {
                if (status == CASIC_OK)
                    finish_query(NULL);
                else if (status == CASIC_ACK)
                    active.acknowledged = true; // Still waiting for the actual NAV/TIM report.
                else if (status == CASIC_NACK)
                    finish_query(active.query == CASIC_SET_TP ? "receiver rejected CFG-TP write"
                                 : active.query == CASIC_SET_TMODE ? "receiver rejected CFG-TMODE write"
                                 : casic_oneshot(active.query) ? "receiver rejected CASIC one-shot request"
                                                           : "receiver rejected CASIC query");
                else if (status == CASIC_INVALID)
                    finish_query("invalid CASIC response");
                continue;
            }
            if (bytes[i] == '$')
                used = 0;
            if (used == sizeof line || (!used && bytes[i] != '$'))
                continue;
            line[used++] = bytes[i];
            if (bytes[i] != '\n')
                continue;
            int64_t tick = now - wire_us(n - i - 1, receiver.baud);
            if (!valid_nmea(line, used) || (line[1] != 'G' && line[1] != 'B')) {
                used = 0;
                continue;
            }
            last_nmea = now;
            if (!ready) {
                ready = acquire();
                deadline = esp_timer_get_time() + 3500000;
                used = 0;
                break;
            }
            if (!memcmp(line, "$GNGGA,", 7))
                finish_block();
            block_add(&pending, line, used, tick, receiver.baud);
            int64_t before = receiver.processed_tick;
            sentence(&receiver, line, used, tick);
            bool changed = before != receiver.processed_tick;
            if (changed)
                publish_local();
            portENTER_CRITICAL(&guard);
            if (changed) {
                if (receiver.pulse_map.pps_invalid)
                    edges = 0;
                if (!receiver.pulse_map.pps_invalid && receiver.pulse_map.pps_tick &&
                    receiver.pulse_map.tick == receiver.processed_tick &&
                    receiver.paired_ns &&
                    (!edges || anchors[(edges - 1) % 4].local != receiver.paired_ns)) {
                    anchors[edges % 4].local = receiver.paired_ns;
                    anchors[edges % 4].utc = receiver.paired_epoch * 1000000000LL;
                    edges++;
                }
            }
            activity = (activity_t){tick, receiver.signal, receiver.fixed ? receiver.gga_tick : 0};
            portEXIT_CRITICAL(&guard);
            incoming(line, used, tick);
            if (pending.complete)
                finish_block();
            used = 0;
        }
        if (now - logged >= 10 * SECOND) {
            mapping_t m = gnss_snapshot();
            ESP_LOGI("gnss", "source %d fresh %d pairs %u utc_us %" PRId64 " uncertainty %d us",
                     m.source, fresh(m, now), (unsigned)m.pairs,
                     m.source ? utc_at(m, now) : INT64_C(0), (int)m.uncertainty);
            logged = now;
        }
    }
}
void receiver_start(void)
{
    clock_service_start();
    start_capture();
    if (!BOARD_GNSS)
        return;
    requests = xQueueCreate(1, sizeof(poll_request_t));
    results = xQueueCreate(1, sizeof(poll_result_t));
    query_lock = xSemaphoreCreateMutex();
    ESP_ERROR_CHECK(requests && results && query_lock ? ESP_OK : ESP_ERR_NO_MEM);
    receiver.baud = settings.baud;
    receiver.calibration = settings.calibration;
    // Preload output latches before enabling drivers to avoid a reset pulse.
    ESP_ERROR_CHECK(gpio_set_level(42, 1));
    ESP_ERROR_CHECK(gpio_set_level(34, 0));
    ESP_ERROR_CHECK(gpio_set_level(40, 1));
    gpio_config_t pins = {.pin_bit_mask = (1ULL << 34) | (1ULL << 40) | (1ULL << 42),
                          .mode = GPIO_MODE_OUTPUT};
    ESP_ERROR_CHECK(gpio_config(&pins));
    uart_config_t cfg = {.baud_rate = settings.baud,
                         .data_bits = UART_DATA_8_BITS,
                         .parity = UART_PARITY_DISABLE,
                         .stop_bits = UART_STOP_BITS_1,
                         .source_clk = UART_SCLK_DEFAULT};
    ESP_ERROR_CHECK(uart_param_config(UART_NUM_1, &cfg));
    ESP_ERROR_CHECK(uart_set_pin(UART_NUM_1, 38, 39, UART_PIN_NO_CHANGE, UART_PIN_NO_CHANGE));
    ESP_ERROR_CHECK(uart_driver_install(UART_NUM_1, 4096, 0, 0, NULL, 0));
    ESP_ERROR_CHECK(uart_set_rx_full_threshold(UART_NUM_1, 1));

    ESP_ERROR_CHECK(xTaskCreatePinnedToCore(uart_task, "gnss", 8192, NULL, 18, NULL, 1) == pdPASS
                        ? ESP_OK
                        : ESP_ERR_NO_MEM);
}
