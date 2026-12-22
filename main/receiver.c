#include "controls.h"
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
#include "freertos/task.h"
#include <inttypes.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>

static portMUX_TYPE guard = portMUX_INITIALIZER_UNLOCKED;
static mapping_t published;
static receiver_t receiver = {.bias = CONFIG_FARID_BIAS_MS * 1000};

static activity_t activity;
mapping_t receiver_status(activity_t *out)
{
    portENTER_CRITICAL(&guard);
    mapping_t m = published;
    if (out)
        *out = activity;
    portEXIT_CRITICAL(&guard);
    return m;
}
mapping_t snapshot(void)
{
    return receiver_status(NULL);
}
static QueueHandle_t captures;
static int64_t origin;
static uint32_t per_us;
static bool aligned;
static mcpwm_cap_channel_handle_t channel;
static atomic_bool paused, asleep;

void receiver_pause(bool pause)
{
    paused = pause;
    while (asleep != pause)
        vTaskDelay(pdMS_TO_TICKS(20));
}

static void align_pps(void);
static bool IRAM_ATTR capture(mcpwm_cap_channel_handle_t chan,
                              const mcpwm_capture_event_data_t *event, void *arg)
{
    BaseType_t wake = pdFALSE;
    xQueueSendFromISR(captures, &event->cap_value, &wake);
    return wake == pdTRUE;
}
static void start_pps(void)
{
    static StaticQueue_t storage;
    static uint32_t counts[8];
    captures = xQueueCreateStatic(8, sizeof(uint32_t), (uint8_t *)counts, &storage);
    ESP_ERROR_CHECK(captures ? ESP_OK : ESP_ERR_NO_MEM);
    mcpwm_cap_timer_handle_t timer;
    mcpwm_capture_timer_config_t cfg = {.group_id = 0, .clk_src = MCPWM_CAPTURE_CLK_SRC_DEFAULT};
    ESP_ERROR_CHECK(mcpwm_new_capture_timer(&cfg, &timer));
    uint32_t hz;
    ESP_ERROR_CHECK(mcpwm_capture_timer_get_resolution(timer, &hz));
    ESP_ERROR_CHECK(hz && hz % 1000000 == 0 ? ESP_OK : ESP_ERR_NOT_SUPPORTED);
    per_us = hz / 1000000;
    mcpwm_capture_channel_config_t input = {.gpio_num = 41, .prescale = 1, .flags.pos_edge = true};
    ESP_ERROR_CHECK(mcpwm_new_capture_channel(timer, &input, &channel));
    mcpwm_capture_event_callbacks_t callbacks = {.on_cap = capture};
    ESP_ERROR_CHECK(mcpwm_capture_channel_register_event_callbacks(channel, &callbacks, NULL));
    ESP_ERROR_CHECK(mcpwm_capture_timer_enable(timer));
    ESP_ERROR_CHECK(mcpwm_capture_timer_start(timer));
    align_pps();
}
static void align_pps(void)
{
    xQueueReset(captures);
    ESP_ERROR_CHECK(mcpwm_capture_channel_enable(channel));
    // Align capture time without disturbing the live receiver. Both clocks
    // run from the board crystal. Keep power management/light sleep disabled.
    int64_t before = esp_timer_get_time();
    ESP_ERROR_CHECK(mcpwm_capture_channel_trigger_soft_catch(channel));
    int64_t after = esp_timer_get_time();
    uint32_t count;
    if (!xQueueReceive(captures, &count, pdMS_TO_TICKS(100)) || after - before > 100) {
        ESP_LOGW("pps", "alignment failed; continuing with NMEA");
        ESP_ERROR_CHECK(mcpwm_capture_channel_disable(channel));
        return;
    }
    // With no sub-window information model the alignment instant as uniform.
    // This shared uncertainty cannot be averaged away with more PPS edges.
    receiver.alignment_variance = (after - before) * (after - before) / 12.;
    aligned = true;
    origin = (before + after) / 2 - count / per_us;
    ESP_LOGI("pps", "capture %" PRIu32 " Hz, alignment window %" PRId64 " us", hz, after - before);
}
static void drain_pps(void)
{
    uint32_t count;
    while (xQueueReceive(captures, &count, 0)) {
        // Pick the nearest counter wrap using task time. Scheduling latency
        // cancels out; the hardware edge, not the task wakeup, defines phase.
        int64_t now = esp_timer_get_time();
        int64_t t = capture_us(origin, per_us, count, now);
        if (now - t < 1500000 && t <= now + 100)
            pulse(&receiver, t);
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
    receiver.map.baud = baud;
    portENTER_CRITICAL(&guard);
    published = receiver.map;
    portEXIT_CRITICAL(&guard);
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
    publish_block(&pending);
    pending.nav.tick = 0;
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
            gpio_set_level(40, 0);
            if (aligned)
                ESP_ERROR_CHECK(mcpwm_capture_channel_disable(channel));
            aligned = false;
            used = 0;
            memset(&pending, 0, sizeof pending);
            // The capture counter and esp_timer need a new alignment after sleep.
            int baud = receiver.baud;
            uint32_t revision = receiver.map.revision;
            double delay = receiver.delay;
            double ppm = receiver.cal_tick ? receiver.pps.rate : receiver.initial_ppm;
            memset(&receiver, 0, sizeof receiver);
            receiver.map.revision = revision + 1;
            receiver.map.baud = receiver.baud = baud;
            receiver.bias = CONFIG_FARID_BIAS_MS * 1000;
            receiver.calibration = settings.calibration;
            receiver.initial_ppm = ppm;
            receiver.delay = delay;
            portENTER_CRITICAL(&guard);
            published = receiver.map;
            activity = (activity_t){0};
            portEXIT_CRITICAL(&guard);
            asleep = true;
            while (paused)
                vTaskDelay(pdMS_TO_TICKS(20));
            uart_flush_input(UART_NUM_1);
            if (settings.pps)
                align_pps();
            gpio_set_level(40, 1);
            deadline = esp_timer_get_time() + 3500000;
            asleep = false;
        }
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
            bool changed = sentence(&receiver, line, used, tick);
            portENTER_CRITICAL(&guard);
            if (changed)
                published = receiver.map;
            activity = (activity_t){tick, receiver.signal, receiver.fixed ? receiver.gga_tick : 0};
            portEXIT_CRITICAL(&guard);
            incoming(line, used, tick);
            if (pending.complete)
                finish_block();
            used = 0;
        }
        if (now - logged >= 10 * SECOND) {
            mapping_t m = receiver.map;
            ESP_LOGI("gnss", "source %d fresh %d pairs %u utc_us %" PRId64 " uncertainty %d us",
                     m.source, fresh(m, now), (unsigned)m.pairs,
                     m.source ? utc_at(m, now) : INT64_C(0), (int)m.uncertainty);
            logged = now;
        }
    }
}
void receiver_start(void)
{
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
    if (settings.pps)
        start_pps();

    ESP_ERROR_CHECK(xTaskCreatePinnedToCore(uart_task, "gnss", 8192, NULL, 18, NULL, 1) == pdPASS
                        ? ESP_OK
                        : ESP_ERR_NO_MEM);
}
