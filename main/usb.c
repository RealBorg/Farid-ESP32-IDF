// FARID serial protocol. One client at a time on the native USB console.
// Hex keeps control characters out of the console. Frame checksums cover
// session, sequence, command and data. A stalled client cannot hold the file lock.
#include "farid.h"
#include "track_file.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_rom_crc.h"
#ifdef CONFIG_FARID_V3
#include "driver/uart.h"
#include "driver/uart_vfs.h"
#else
#include "driver/usb_serial_jtag.h"
#include "driver/usb_serial_jtag_vfs.h"
#endif
#include "esp_timer.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define CHUNK 2048
static char session[10];
static unsigned sequence;
static char *line;
static size_t fill;

static unsigned checksum(const char *s)
{
    return esp_rom_crc32_le(0, (const uint8_t *)s, strlen(s));
}

static int digit(char c)
{
    if (c >= '0' && c <= '9')
        return c - '0';
    if (c >= 'a' && c <= 'f')
        return c - 'a' + 10;
    return -1;
}

static bool receive(int timeout_ms)
{
    int64_t until = esp_timer_get_time() + timeout_ms * 1000LL;
    size_t n = 0;
    while (!timeout_ms || esp_timer_get_time() < until) {
        char c;
#ifdef CONFIG_FARID_V3
        if (uart_read_bytes(UART_NUM_0, &c, 1, timeout_ms ? 1 : portMAX_DELAY) != 1)
#else
        if (usb_serial_jtag_read_bytes(&c, 1, timeout_ms ? 1 : portMAX_DELAY) != 1)
#endif
            continue;
        if (c == '@')
            n = 0;
        if (c == '\n') {
            line[n] = 0;
            char *end = strrchr(line, ' ');
            if (n >= 22 && line[0] == '@' && line[9] == ' ' &&
                strspn(line + 1, "0123456789abcdef") == 8 && end && strlen(end + 1) == 8) {
                *end = 0;
                char crc[9];
                snprintf(crc, sizeof crc, "%08x", checksum(line));
                if (!strcmp(crc, end + 1))
                    return true;
            }
            n = 0;
        } else if (n < 2 * CONFIG_LIMIT + 64)
            line[n++] = c;
        else
            n = 0;
    }
    return false;
}

static char *payload(void)
{
    char *start = strchr(line + 10, ' ');
    if (!start)
        return NULL;
    *start++ = 0;
    size_t len = strlen(start);
    if (len % 2 || len > CONFIG_LIMIT * 2)
        return NULL;
    char *out = start;
    for (size_t i = 0; i < len; i += 2) {
        int a = digit(start[i]), b = digit(start[i + 1]);
        if (a < 0 || b < 0 || !(a || b))
            return NULL;
        *out++ = a * 16 + b;
    }
    *out = 0;
    return start;
}

static void usb_reply(const char *status, const char *data, size_t n)
{
    static const char hex[] = "0123456789abcdef";
    int off = sprintf(line, "%s %u %s ", session, sequence++, status);
    for (size_t i = 0; i < n; i++) {
        unsigned char c = data[i];
        line[off++] = hex[c >> 4];
        line[off++] = hex[c & 15];
    }
    line[off] = 0;
    unsigned crc = checksum(line);
    off += sprintf(line + off, " %08x\n", crc);
    write(STDOUT_FILENO, line, off);
}

static bool flush_data(void)
{
    if (!fill)
        return true;
    // The response buffer and pending bytes occupy disjoint parts of line.
    usb_reply("data", line + 2 * CHUNK + 64, fill);
    fill = 0;
    char ack[32];
    snprintf(ack, sizeof ack, "%s ack %u", session, sequence);
    return receive(3000) && !strcmp(line, ack);
}

static bool send_data(void *ctx, const char *data, size_t n)
{
    while (n) {
        size_t k = n < CHUNK - fill ? n : CHUNK - fill;
        memcpy(line + 2 * CHUNK + 64 + fill, data, k);
        data += k;
        n -= k;
        fill += k;
        if (fill == CHUNK && !flush_data())
            return false;
    }
    return true;
}

static void accepted(void)
{
    usb_reply("ok", "", 0);
    vTaskDelay(pdMS_TO_TICKS(150));
}

static void usb_task(void *arg)
{
    for (;;) {
        if (!receive(0))
            continue;
        memcpy(session, line, 9);
        session[9] = 0;
        sequence = fill = 0;
        char *data = payload();
        if (!data)
            continue;
        const char *cmd = line + 10;
        bool ok = false;
        if (!strcmp(cmd, "ls")) {
            char *cfg = config_read();
            char *state = download_clockstate();
            const char *names = cfg ? "config.json\n" : "";
            ok = send_data(NULL, names, strlen(names)) &&
                 (!state || send_data(NULL, "clockstate.json\n", sizeof "clockstate.json\n" - 1)) &&
                 send_data(NULL, "nav_track.csv\n", sizeof "nav_track.csv\n" - 1);
            free(cfg);
            free(state);
        } else if (!strcmp(cmd, "config") || !strcmp(cmd, "clock")) {
            char *cfg = !strcmp(cmd, "config") ? config_read() : download_clockstate();
            ok = cfg && send_data(NULL, cfg, strlen(cfg));
            free(cfg);
        } else if (!strcmp(cmd, "upload")) {
            const char *err = tracks_mounted() ? upload_config(data) : "LittleFS not mounted (tracks)";
            if (err) {
                usb_reply("error", err, strlen(err));
                continue;
            }
            ok = true;
        } else if (!strcmp(cmd, "track")) {
            ok = tracks_export(send_data, NULL);
        } else if (!strcmp(cmd, "clear")) {
            ok = tracks_clear();
        } else if (!strcmp(cmd, "gnss")) {
            uint8_t buf[64];
            size_t len = 0;
            const char *err = gnss_query(data, buf, &len);
            if (err) {
                usb_reply("error", err, strlen(err));
                continue;
            }
            ok = send_data(NULL, (const char *)buf, len);
        } else if (!strcmp(cmd, "sendmessage")) {
            ok = send_text(data);
        } else if (!strcmp(cmd, "sendbeacon")) {
            ok = send_beacon();
        } else if (!strcmp(cmd, "poweroff")) {
            sleep_request(true, accepted);
        } else if (!strcmp(cmd, "reboot")) {
            reboot_request(accepted);
        }
        ok = ok && flush_data();
        usb_reply(ok ? "ok" : "error", "", 0);
    }
}

void usb_start(void)
{
#ifdef CONFIG_FARID_V3
    ESP_ERROR_CHECK(uart_driver_install(UART_NUM_0, 2048, 0, 0, NULL, 0));
    uart_vfs_dev_use_driver(UART_NUM_0);
#else
    usb_serial_jtag_driver_config_t cfg = {.rx_buffer_size = 2048, .tx_buffer_size = 1024};
    ESP_ERROR_CHECK(usb_serial_jtag_driver_install(&cfg));
    usb_serial_jtag_vfs_use_driver();
#endif
    line = malloc(2 * CONFIG_LIMIT + 65);
    ESP_ERROR_CHECK(line && xTaskCreate(usb_task, "faridctl", 10240, NULL, 3, NULL) == pdPASS
                        ? ESP_OK
                        : ESP_ERR_NO_MEM);
}
