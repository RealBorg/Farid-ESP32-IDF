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
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <sys/stat.h>

#define CHUNK 2048
#ifndef USB_FILES_ROOT
#define USB_FILES_ROOT "/tracks"
#endif
#define FILE_NAME_MAX 255
#define UPLOAD_TEMP USB_FILES_ROOT "/.farid-upload.tmp"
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

// Decode in place. File chunks may contain any byte; command arguments may not.
static bool decode_hex(char *data, size_t limit, size_t *size)
{
    size_t len = strlen(data);
    if (len % 2 || len / 2 > limit)
        return false;
    for (size_t i = 0; i < len; i += 2) {
        int a = digit(data[i]), b = digit(data[i + 1]);
        if (a < 0 || b < 0)
            return false;
        data[i / 2] = a * 16 + b;
    }
    *size = len / 2;
    return true;
}

static char *payload(void)
{
    char *start = strchr(line + 10, ' ');
    if (!start)
        return NULL;
    *start++ = 0;
    size_t size;
    if (!decode_hex(start, CONFIG_LIMIT, &size) || memchr(start, 0, size))
        return NULL;
    start[size] = 0;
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

// The USB namespace consists of actual regular files in the LittleFS root.
static bool file_name(const char *name)
{
    size_t n = strlen(name);
    if (!n || n > FILE_NAME_MAX || !strcmp(name, ".") || !strcmp(name, "..") ||
        !strcmp(name, ".farid-upload.tmp") || !strcmp(name, "config.json.tmp") ||
        !strcmp(name, "clockstate.json.tmp") || !strcmp(name, "position.json.tmp"))
        return false;
    for (const unsigned char *p = (const unsigned char *)name; *p; p++)
        if (*p < 32 || *p == 127 || *p == '/' || *p == '\\')
            return false;
    return true;
}

static bool state_file(const char *name)
{
    return !strcmp(name, "config.json") || !strcmp(name, "clockstate.json") ||
           !strcmp(name, "position.json");
}

// Serialize saved track I/O with HTTP and autosave, without accessing the RAM ring.
// Checkpoints use the housekeeping lock. Unrelated files have only the USB task
// as their owner and may be transferred while tracking and checkpoints continue.
static void file_lock(const char *name)
{
    if (state_file(name))
        state_files_lock();
    else if (!strcmp(name, "nav_track.csv"))
        tracks_quiesce();
}
static void file_unlock(const char *name)
{
    if (state_file(name))
        state_files_unlock();
    else if (!strcmp(name, "nav_track.csv"))
        tracks_resume();
}

static const char *file_error(int error)
{
    if (error == ENOENT)
        return "File not found";
    if (error == ENOSPC)
        return "LittleFS full";
    return "LittleFS file operation failed";
}

static const char *list_files(void)
{
    DIR *dir = opendir(USB_FILES_ROOT);
    if (!dir)
        return file_error(errno);
    const char *error = NULL;
    for (;;) {
        errno = 0;
        struct dirent *entry = readdir(dir);
        if (!entry) {
            if (errno)
                error = file_error(errno);
            break;
        }
        if (!file_name(entry->d_name))
            continue;
        char path[sizeof USB_FILES_ROOT + FILE_NAME_MAX + 1];
        snprintf(path, sizeof path, "%s/%s", USB_FILES_ROOT, entry->d_name);
        struct stat st;
        if (stat(path, &st)) {
            if (errno == ENOENT) // A concurrent checkpoint or track change.
                continue;
            error = file_error(errno);
            break;
        }
        if (!S_ISREG(st.st_mode))
            continue;
        if (!send_data(NULL, entry->d_name, strlen(entry->d_name)) || !send_data(NULL, "\n", 1)) {
            error = "USB transfer interrupted";
            break;
        }
    }
    closedir(dir);
    return error;
}

static const char *direct_file(const char *name, bool remove_file)
{
    if (!file_name(name))
        return "Invalid file name";
    // The receive buffer is reused by send_data(), so keep the name and path.
    char saved[FILE_NAME_MAX + 1], path[sizeof USB_FILES_ROOT + FILE_NAME_MAX + 1];
    strcpy(saved, name);
    snprintf(path, sizeof path, "%s/%s", USB_FILES_ROOT, saved);
    const char *error = NULL;
    file_lock(saved);
    struct stat st;
    if (stat(path, &st))
        error = file_error(errno);
    else if (!S_ISREG(st.st_mode))
        error = "Not a regular file";
    else if (remove_file) {
        if (unlink(path))
            error = file_error(errno);
    } else {
        FILE *f = fopen(path, "rb");
        if (!f)
            error = file_error(errno);
        else {
            char buf[CHUNK];
            size_t n;
            while ((n = fread(buf, 1, sizeof buf, f)))
                if (!send_data(NULL, buf, n)) {
                    error = "USB transfer interrupted";
                    break;
                }
            if (ferror(f))
                error = "LittleFS read failed";
            if (fclose(f) && !error)
                error = "LittleFS read failed";
        }
    }
    file_unlock(saved);
    return error;
}

// Each ready reply grants exactly one chunk (or end) for that sequence number.
// Stage the binary upload under a reserved name and publish only after fsync.
static const char *put_file(const char *name)
{
    if (!file_name(name))
        return "Invalid file name";
    if (!strcmp(name, "config.json"))
        return "Use validated config.json upload";
    char saved[FILE_NAME_MAX + 1], path[sizeof USB_FILES_ROOT + FILE_NAME_MAX + 1];
    strcpy(saved, name);
    snprintf(path, sizeof path, "%s/%s", USB_FILES_ROOT, saved);
    int fd = open(UPLOAD_TEMP, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (fd < 0)
        return file_error(errno);
    const char *error = NULL;
    for (;;) {
        unsigned expected = sequence;
        usb_reply("ready", "", 0);
        if (!receive(3000)) {
            error = "USB upload interrupted";
            break;
        }
        char prefix[40];
        snprintf(prefix, sizeof prefix, "%s end %u", session, expected);
        if (!strcmp(line, prefix))
            break;
        int n = snprintf(prefix, sizeof prefix, "%s chunk %u ", session, expected);
        size_t size;
        if (strncmp(line, prefix, n) || !decode_hex(line + n, CHUNK, &size) || !size) {
            error = "Invalid USB upload chunk";
            break;
        }
        ssize_t written = write(fd, line + n, size);
        if (written != (ssize_t)size) {
            error = written < 0 ? file_error(errno) : "LittleFS short write";
            break;
        }
    }
    if (!error && fsync(fd))
        error = file_error(errno);
    if (close(fd) && !error)
        error = file_error(errno);
    if (!error) {
        // Only the final replacement needs to exclude track export/save or
        // checkpoint writers. The old file remains intact during transfer.
        file_lock(saved);
        if (rename(UPLOAD_TEMP, path))
            error = file_error(errno);
        file_unlock(saved);
    }
    if (error)
        unlink(UPLOAD_TEMP);
    return error;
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
        if (!strcmp(cmd, "ls") || !strcmp(cmd, "cat") || !strcmp(cmd, "rm") ||
            !strcmp(cmd, "put") || !strcmp(cmd, "track") || !strcmp(cmd, "clear") ||
            !strcmp(cmd, "config") || !strcmp(cmd, "clock") || !strcmp(cmd, "upload")) {
            const char *err = NULL;
            if (!tracks_mounted())
                err = "LittleFS not mounted (tracks)";
            else if (!strcmp(cmd, "ls"))
                err = list_files();
            else if (!strcmp(cmd, "upload"))
                err = upload_config(data);
            else if (!strcmp(cmd, "put"))
                err = put_file(data);
            else if (!strcmp(cmd, "cat") || !strcmp(cmd, "rm"))
                err = direct_file(data, !strcmp(cmd, "rm"));
            else {
                // Older clients also get direct disk access, never the virtual HTTP track.
                const char *name = !strcmp(cmd, "config") ? "config.json"
                                   : !strcmp(cmd, "clock") ? "clockstate.json" : "nav_track.csv";
                err = direct_file(name, !strcmp(cmd, "clear"));
            }
            if (err) {
                usb_reply("error", err, strlen(err));
                continue;
            }
            ok = true;
        } else if (!strcmp(cmd, "gnss")) {
            uint8_t buf[CASIC_PAYLOAD_BYTES];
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
    // Discard an incomplete upload left by a reset/power loss.
    if (tracks_mounted())
        (void)unlink(UPLOAD_TEMP);
    line = malloc(2 * CONFIG_LIMIT + 65);
    ESP_ERROR_CHECK(line && xTaskCreate(usb_task, "faridctl", 10240, NULL, 3, NULL) == pdPASS
                        ? ESP_OK
                        : ESP_ERR_NO_MEM);
}
