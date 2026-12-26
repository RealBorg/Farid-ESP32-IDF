// Host adapters for running the production USB parser and settings code on a PTY.
#include <arpa/inet.h>
#include <assert.h>
#include <poll.h>
#include <time.h>
#include <unistd.h>
#include <zlib.h>
#include "farid.h"
#include "track_file.h"

#define ESP_LOGW(...) ((void)0)
#define ESP_LOGI(...) ((void)0)
#define ESP_ERROR_CHECK(x) assert((x) == 0)
#define ESP_OK 0
#define ESP_ERR_NO_MEM 1
#define portMAX_DELAY -1
#define pdPASS 1
#define xTaskCreate(fn, name, size, arg, priority, handle) (fn(arg), 1)
#define usb_serial_jtag_driver_install(cfg) ((void)(cfg), 0)
#define usb_serial_jtag_vfs_use_driver() ((void)0)
#define esp_rom_crc32_le crc32
#define vTaskDelay(ms) ((void)0)
#define USB_FILES_ROOT "storage"
#define CONFIG_PATH USB_FILES_ROOT "/config.json"
#define CLOCK_PATH USB_FILES_ROOT "/clockstate.json"
#define POSITION_PATH USB_FILES_ROOT "/position.json"
#include <fcntl.h>
#include <string.h>

static int writes;
static ssize_t counted_write(int fd, const void *buf, size_t n)
{
    writes++;
    return write(fd, buf, n);
}
#define write counted_write
typedef struct {
    int rx_buffer_size, tx_buffer_size;
} usb_serial_jtag_driver_config_t;

static int64_t esp_timer_get_time(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1000000LL + t.tv_nsec / 1000;
}
static int usb_serial_jtag_read_bytes(char *p, size_t n, int wait)
{
    struct pollfd fd = {.fd = 0, .events = POLLIN};
    return poll(&fd, 1, wait) > 0 ? read(0, p, n) : 0;
}
#include "settings.c"
#undef write
#define UART_NUM_0 0
#define uart_driver_install(...) 0
#define uart_vfs_dev_use_driver(n) ((void)0)
#define uart_read_bytes(id, p, n, ms) usb_serial_jtag_read_bytes(p, n, ms)
#include "usb.c"

static bool state_locked, track_locked;
void state_files_lock(void)
{
    assert(!state_locked && !track_locked);
    state_locked = true;
}
void state_files_unlock(void)
{
    assert(state_locked);
    state_locked = false;
}
void tracks_quiesce(void)
{
    assert(!track_locked && !state_locked);
    track_locked = true;
}
void tracks_resume(void)
{
    assert(track_locked);
    track_locked = false;
}

const char *upload_config(const char *data)
{
    return config_write(data);
}
bool send_text(const char *data)
{
    return !strcmp(data, "hello §");
}
const char *gnss_query(const char *name,uint8_t out[CASIC_PAYLOAD_BYTES],size_t *len)
{
    if(!BOARD_GNSS) return "no GNSS on this board";
    memset(out,0,64);
    if(!strcmp(name,"rate")){
        out[0]=0xe8;out[1]=3;*len=4;
    } else if(!strcmp(name,"version")){
        memcpy(out,"FW",2);memcpy(out+32,"HW",2);*len=64;
    } else if(!strcmp(name,"pps")){
        const uint8_t sample[]={0x40,0x42,15,0,0xa0,0x86,1,0,3};
        memcpy(out,sample,sizeof sample);*len=16;
    } else if(!strcmp(name,"nav-dop")){
        *len=28;out[26]=0x80;out[27]=0x3f; // TDOP = 1.0
    } else if(!strcmp(name,"nav-clock")){
        *len=64;
    } else if(!strcmp(name,"tim-tp")){
        *len=24;out[18]=0x11;out[19]=3;
    } else if(!strcmp(name,"cfg-tmode")){
        *len=40;out[0]=2;
    } else return "unknown GNSS query";
    return NULL;
}
bool send_beacon(void)
{
    return true;
}
bool tracks_mounted(void)
{
    return access("unmounted", F_OK) != 0;
}
// Do not provide tracks_export() or tracks_clear(): USB must not link to
// the virtual HTTP operations that merge or clear pending RAM samples.
void sleep_request(bool shutdown, void (*accepted)(void))
{
    assert(shutdown);
    accepted();
    _exit(0);
}
void reboot_request(void (*accepted)(void))
{
    load_settings();
    assert(settings.baud == 115200 && settings.lora_channel == 18);
    assert(settings.home_set && settings.home_latitude == 48.2 && settings.home_longitude == -16.3);
    assert(settings.lora_rx && !settings.lora_tx);
    assert(settings.ntp_broadcast == 16 && settings.ntp_listen);
    assert(!strcmp(settings.ntp_server, "ntp.example.org"));
    // Three successful config replacements and one temporary write whose
    // rename failed (destination was a directory).
    assert(writes == 4);
    mapping_t m = {.baud = 115200, .source = PPS, .calibrated = true, .latency = 1234, .ppb = -123};
    calibration_t offsets;
    restore_offsets(&offsets);
    offsets.baud = 115200;
    offsets.entries[SAT_SLOT] = (offset_t){.ns = -3456789, .floor_us = 10000, .valid = true};
    offsets.entries[RADIO_SLOT] = (offset_t){.ns = 751, .peer = 42, .valid = true};
    save_clock(m, &offsets);
    save_clock(m, &offsets);
    assert(writes == 5);
    load_settings();
    receiver_t r = {.baud = 115200};
    restore_clock(&r);
    restore_offsets(&offsets);
    assert(offsets.entries[SAT_SLOT].ns == -3456789 && offsets.entries[SAT_SLOT].valid);
    assert(offsets.entries[RADIO_SLOT].ns == 751 && offsets.entries[RADIO_SLOT].peer == 42);
    settings.lora_sf++;
    restore_offsets(&offsets);
    assert(!offsets.entries[RADIO_SLOT].valid);
    assert(r.delay == 1234 && r.initial_ppm == -0.123);
    accepted();
    _exit(0);
}
int main(void)
{
    load_settings();
    usb_start();
}
