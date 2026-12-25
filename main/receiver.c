#include "casic.h"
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
static mapping_t cached_clock;
static receiver_t receiver = {.bias = CONFIG_FARID_BIAS_MS * 1000};

static activity_t activity;
// Each estimator owns its filter. Publish value copies only. Never do
// selection arithmetic, JSON formatting or I/O inside the PPS spinlock.
static clock_bank_t bank;
static SemaphoreHandle_t bank_lock;
static uint32_t generation, last_revision, last_peer;
static source_t last_source;
static int32_t last_applied;
static int64_t last_edge_ns;
static calibration_t offsets;

void checkpoint_clocks(void)
{
    xSemaphoreTake(bank_lock, portMAX_DELAY);
    calibration_t snapshot = offsets;
    mapping_t m = bank.clocks[PPS_SLOT];
    xSemaphoreGive(bank_lock);
    if (!fresh(m, esp_timer_get_time()))
        m = (mapping_t){0};
    save_clock(m, &snapshot);
}

// Persist peer identities independently of the radio's transient slot order.
static void calibrate_slot(unsigned slot)
{
    mapping_t *m = bank.clocks + slot;
    learner_t *l = bank.offsets + slot;
    unsigned key = slot;
    if (slot >= RADIO_SLOT) {
        key = CLOCK_COUNT;
        for (unsigned i = RADIO_SLOT; i < CLOCK_COUNT; i++) {
            if (offsets.entries[i].peer == m->upstream) {
                key = i;
                break;
            }
            if (!offsets.entries[i].valid)
                key = i;
        }
        if (key == CLOCK_COUNT)
            key = slot;
        if (l->value.peer != m->upstream)
            *l = (learner_t){0};
    } else if (offsets.baud != m->baud) {
        offsets.baud = m->baud;
        for (unsigned i = SAT_SLOT; i < IP_SLOT; i++) {
            offsets.entries[i] = (offset_t){0};
            bank.offsets[i] = (learner_t){0};
        }
    }
    if (!l->value.valid && offsets.entries[key].peer == m->upstream)
        l->value = offsets.entries[key];
    learn_offset(&bank, slot, esp_timer_get_time(), settings.calibration);
    if (l->value.valid)
        offsets.entries[key] = l->value;
}

// Caller owns bank_lock. Keep only the selected value on the packet path.
static void publish_selection(void)
{
    unsigned previous_mask = bank.live_mask;
    maintain_clocks(&bank, esp_timer_get_time());
    for (unsigned i = 0; i < CLOCK_COUNT; i++)
        if ((previous_mask ^ bank.live_mask) & (1U << i))
            observe(i, bank.live_mask & (1U << i) ? "acquired" : "lost",
                    bank.now * 1000, 0, 0, bank.clocks[i].upstream);
    mapping_t m = serving_clock(&bank, bank.selected);
    if (((previous_mask ^ bank.live_mask) & (1U << bank.selected)) || m.source != last_source ||
        m.upstream != last_peer || m.revision != last_revision || m.applied_ns != last_applied) {
        last_applied = m.applied_ns;
        last_source = m.source;
        last_peer = m.upstream;
        last_revision = m.revision;
        generation++;
    }
    m.revision = generation;
    portENTER_CRITICAL(&guard);
    cached_clock = m;
    portEXIT_CRITICAL(&guard);
}

void clock_housekeeping(void)
{
    xSemaphoreTake(bank_lock, portMAX_DELAY);
    publish_selection();
    xSemaphoreGive(bank_lock);
}

static void publish_local(void)
{
    xSemaphoreTake(bank_lock, portMAX_DELAY);
    if (bank.clocks[PPS_SLOT].revision != receiver.pulse_map.revision)
        bank.ranked_at = 0;
    if (receiver.pulse_map.tick > bank.clocks[PPS_SLOT].tick)
        observe(PPS_SLOT, "pair", receiver.paired == (last_edge_ns + 500) / 1000 ?
                last_edge_ns : receiver.paired * 1000, receiver.paired_epoch * NTP_NS, 0, 0);
    bank.clocks[PPS_SLOT] = receiver.pulse_map;
    unsigned updated = RTC_SLOT;
    for (unsigned i = RTC_SLOT; i < IP_SLOT; i++) {
        const mapping_t *m = &receiver.serial[i - RTC_SLOT].map;
        if (bank.clocks[i].revision != m->revision)
            bank.ranked_at = 0;
        if (m->tick > bank.clocks[i].tick) {
            updated = i;
            int64_t start = m->tick - m->wire;
            observe(i, "gga", start * 1000, (start + m->raw - settings.calibration) * 1000, 0, 0);
        }
        bank.clocks[i] = *m;
        bank.clocks[i].baud = receiver.baud;
    }
    if (updated >= SAT_SLOT)
        calibrate_slot(updated);
    publish_selection();
    xSemaphoreGive(bank_lock);
}

void remember_radio_reference(unsigned slot, int64_t edge)
{
    xSemaphoreTake(bank_lock, portMAX_DELAY);
    capture_ip_reference(&bank, slot, edge);
    xSemaphoreGive(bank_lock);
}

void remote_time(unsigned slot, mapping_t m)
{
    if (slot < IP_SLOT || slot >= CLOCK_COUNT)
        return;
    xSemaphoreTake(bank_lock, portMAX_DELAY);
    if (bank.clocks[slot].upstream != m.upstream || bank.clocks[slot].revision != m.revision)
        bank.ranked_at = 0;
    if (bank.clocks[slot].upstream != m.upstream && (bank.live_mask & (1U << slot))) {
        observe(slot, "lost", esp_timer_get_time() * 1000, 0, 0, bank.clocks[slot].upstream);
        bank.live_mask &= ~(1U << slot);
    }
    bank.clocks[slot] = m;
    if (m.source) {
        observe(slot, slot == IP_SLOT ? "ntp" : "lora", m.event_ns, m.observation_ns, 0, m.upstream);
        if (slot >= RADIO_SLOT)
            calibrate_slot(slot);
    }
    publish_selection();
    xSemaphoreGive(bank_lock);
}

mapping_t nmea_snapshot(void)
{
    xSemaphoreTake(bank_lock, portMAX_DELAY);
    mapping_t m = serving_clock(&bank, serial_slot(&bank));
    xSemaphoreGive(bank_lock);
    return m;
}

mapping_t gnss_snapshot(void)
{
    xSemaphoreTake(bank_lock, portMAX_DELAY);
    mapping_t m = serving_clock(&bank, local_slot(&bank, esp_timer_get_time()));
    xSemaphoreGive(bank_lock);
    return m;
}

// Never feed the selected LoRa peer back into a broadcast. A V4 can
// continue transmitting its own GNSS observations even if a peer wins.
mapping_t broadcast_snapshot(void)
{
    mapping_t m = gnss_snapshot();
    if (!strcmp(ntp_reference(&m, esp_timer_get_time()), "LCL")) {
        xSemaphoreTake(bank_lock, portMAX_DELAY);
        m = bank.clocks[IP_SLOT];
        xSemaphoreGive(bank_lock);
    }
    return m;
}

mapping_t clock_snapshot(clock_bank_t *copy, activity_t *out)
{
    if (copy)
        xSemaphoreTake(bank_lock, portMAX_DELAY);
    portENTER_CRITICAL(&guard);
    mapping_t m = cached_clock;
    if (out)
        *out = activity;
    portEXIT_CRITICAL(&guard);
    if (copy) {
        *copy = bank;
        copy->now = esp_timer_get_time();
        xSemaphoreGive(bank_lock);
    }
    return m;
}

mapping_t receiver_status(activity_t *out)
{
    return clock_snapshot(NULL, out);
}

mapping_t snapshot(void)
{
    return clock_snapshot(NULL, NULL);
}

static QueueHandle_t captures, radio_edges;
static uint32_t per_us, anchor_count;
static int64_t anchor_us;
static bool aligned;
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

static void align_capture(void)
{
    // Use DIO1 for the software latch even when no PPS receiver is fitted.
    ESP_ERROR_CHECK(mcpwm_capture_channel_enable(dio));
    for (int attempt = 0; attempt < 3; attempt++) {
        discard_radio_edges();
        int64_t before = esp_timer_get_time();
        ESP_ERROR_CHECK(mcpwm_capture_channel_trigger_soft_catch(dio));
        int64_t after = esp_timer_get_time();
        if (!xQueueReceive(radio_edges, &anchor_count, pdMS_TO_TICKS(100)) || after - before > 100)
            continue;
        anchor_us = (before + after) / 2;
        receiver.alignment_variance = (after - before) * (after - before) / 12.;
        aligned = true;
        if (channel) {
            xQueueReset(captures);
            ESP_ERROR_CHECK(mcpwm_capture_channel_enable(channel));
        }
        observations_rate(per_us);
        ESP_LOGI("pps", "capture %u ticks/us, alignment window %" PRId64 " us", (unsigned)per_us,
                 after - before);
        return;
    }
    ESP_LOGW("pps", "hardware capture alignment failed");
}

void receiver_pause(bool pause)
{
    if (pause) {
        if (BOARD_GNSS) {
            paused = true;
            while (!asleep)
                vTaskDelay(pdMS_TO_TICKS(20));
        }
        if (aligned && channel)
            ESP_ERROR_CHECK(mcpwm_capture_channel_disable(channel));
        ESP_ERROR_CHECK(mcpwm_capture_channel_disable(dio));
        aligned = false;
        xSemaphoreTake(bank_lock, portMAX_DELAY);
        for (unsigned i = 0; i < CLOCK_COUNT; i++)
            if (bank.live_mask & (1U << i))
                observe(i, "lost", esp_timer_get_time() * 1000, 0, 0, bank.clocks[i].upstream);
        memset(&bank, 0, sizeof bank);
        generation++;
        publish_selection();
        xSemaphoreGive(bank_lock);
        portENTER_CRITICAL(&guard);
        edges = 0;
        portEXIT_CRITICAL(&guard);
    } else {
        align_capture();
        paused = false;
        while (asleep)
            vTaskDelay(pdMS_TO_TICKS(20));
    }
}

static void start_capture(void)
{
    static StaticQueue_t storage[2];
    static uint32_t counts[2][8];
    captures = xQueueCreateStatic(8, sizeof(uint32_t), (uint8_t *)counts[0], &storage[0]);
    radio_edges = xQueueCreateStatic(8, sizeof(uint32_t), (uint8_t *)counts[1], &storage[1]);
    ESP_ERROR_CHECK(captures && radio_edges ? ESP_OK : ESP_ERR_NO_MEM);
    mcpwm_cap_timer_handle_t timer;
    mcpwm_capture_timer_config_t cfg = {.group_id = 0, .clk_src = MCPWM_CAPTURE_CLK_SRC_DEFAULT};
    ESP_ERROR_CHECK(mcpwm_new_capture_timer(&cfg, &timer));
    uint32_t hz;
    ESP_ERROR_CHECK(mcpwm_capture_timer_get_resolution(timer, &hz));
    ESP_ERROR_CHECK(hz && hz % 1000000 == 0 ? ESP_OK : ESP_ERR_NOT_SUPPORTED);
    per_us = hz / 1000000;
    mcpwm_capture_channel_config_t input = {.gpio_num = 14, .prescale = 1, .flags.pos_edge = true};
    mcpwm_capture_event_callbacks_t callbacks = {.on_cap = capture};
    ESP_ERROR_CHECK(mcpwm_new_capture_channel(timer, &input, &dio));
    ESP_ERROR_CHECK(mcpwm_capture_channel_register_event_callbacks(dio, &callbacks, radio_edges));
    if (BOARD_GNSS && settings.pps) {
        input.gpio_num = 41;
        ESP_ERROR_CHECK(mcpwm_new_capture_channel(timer, &input, &channel));
        ESP_ERROR_CHECK(
            mcpwm_capture_channel_register_event_callbacks(channel, &callbacks, captures));
    }
    ESP_ERROR_CHECK(mcpwm_capture_timer_enable(timer));
    ESP_ERROR_CHECK(mcpwm_capture_timer_start(timer));
    align_capture();
}

static void drain_pps(void)
{
    uint32_t count;
    while (xQueueReceive(captures, &count, 0)) {
        int64_t ns = edge_ns(count);
        observe(PPS_SLOT, "pps", ns, 0, count, 0);
        int64_t t = (ns + 500) / 1000, now = esp_timer_get_time();
        if (now - t < 1500000 && t <= now + 100) {
            pulse(&receiver, t);
            if (receiver.edge == t)
                last_edge_ns = ns;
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

// The USB task is the sole requester. Queue value copies so a late reply
// cannot access a caller's stack. The UART task owns framing and writes.
typedef struct {
    casic_query_t query;
    int64_t deadline;
} poll_request_t;
typedef struct {
    int64_t deadline;
    const char *error;
    uint8_t payload[64];
    size_t size;
} poll_result_t;
static QueueHandle_t requests, results;
static poll_request_t active;
static casic_parser_t binary;

const char *gnss_query(const char *name, uint8_t out[64], size_t *size)
{
    if (!BOARD_GNSS)
        return "no GNSS on this board";
    casic_query_t q = !strcmp(name, "version") ? CASIC_VERSION
                      : !strcmp(name, "rate")  ? CASIC_RATE
                      : !strcmp(name, "pps")   ? CASIC_PPS
                                               : CASIC_COUNT;
    if (q == CASIC_COUNT)
        return "unknown GNSS query";
    if (paused)
        return "GNSS asleep";
    poll_request_t req = {q, esp_timer_get_time() + 2 * SECOND};
    if (xQueueSend(requests, &req, 0) != pdTRUE)
        return "GNSS busy";
    poll_result_t result;
    while (xQueueReceive(results, &result, pdMS_TO_TICKS(2500)) == pdTRUE) {
        if (result.deadline != req.deadline)
            continue;
        if (result.error)
            return result.error;
        memcpy(out, result.payload, result.size);
        *size = result.size;
        return NULL;
    }
    return "GNSS task unavailable";
}

static void finish_query(const char *error)
{
    poll_result_t result = {.deadline = active.deadline, .error = error};
    if (!error) {
        result.size = binary.bytes[2];
        memcpy(result.payload, binary.bytes + 6, result.size);
    }
    xQueueOverwrite(results, &result);
    active.deadline = 0;
}

static void poll_gnss(bool ready, int64_t now)
{
    if (active.deadline && now >= active.deadline) {
        binary.used = 0;
        finish_query("CASIC timeout (check gnss rate for binary support)");
    }
    if (active.deadline || xQueueReceive(requests, &active, 0) != pdTRUE)
        return;
    uint8_t frame[10];
    if (!ready || active.deadline <= now)
        finish_query("GNSS UART not ready");
    else if (!casic_request(active.query, frame) ||
             uart_write_bytes(UART_NUM_1, frame, sizeof frame) != (int)sizeof frame)
        finish_query("GNSS UART write failed");
}

static void uart_task(void *arg)
{
    uint8_t bytes[512];
    char line[250];
    size_t used = 0;
    int64_t logged = 0;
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
                else if (status == CASIC_NACK)
                    finish_query("receiver rejected CASIC query");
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
                if (receiver.pulse_map.pps_tick &&
                    receiver.pulse_map.tick == receiver.processed_tick &&
                    receiver.paired == (last_edge_ns + 500) / 1000 &&
                    (!edges || anchors[(edges - 1) % 4].local != last_edge_ns)) {
                    anchors[edges % 4].local = last_edge_ns;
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
    restore_offsets(&offsets);
    bank_lock = xSemaphoreCreateMutex();
    ESP_ERROR_CHECK(bank_lock ? ESP_OK : ESP_ERR_NO_MEM);
    start_capture();
    if (!BOARD_GNSS)
        return;
    requests = xQueueCreate(1, sizeof(poll_request_t));
    results = xQueueCreate(1, sizeof(poll_result_t));
    ESP_ERROR_CHECK(requests && results ? ESP_OK : ESP_ERR_NO_MEM);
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
