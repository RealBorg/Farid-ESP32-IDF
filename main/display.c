#include "policy.h"
#include "controls.h"
#include "farid.h"
#include "pages.h"
#include "fonts.h"
#include "driver/gpio.h"
#include "driver/i2c_master.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include <stdio.h>
#include <string.h>

static i2c_master_dev_handle_t oled;
static uint8_t frame[1025] = {0x40};
static int page, menu = -1;
static bool dim, off;
static const char *actions[] = {"Back", "Related page", "Select page", "Brightness", "Screen off"};
#define ACTIONS 5
static int related(void)
{
    static const int links[] = {DETAIL,     TIME_PAGE, BOARD,    SYSTEM, SYSTEM,
                                RADIO_STAT, RADIO,     NAV_STAT, ECI,    ECEF,
                                SKY,        NAV,       NAV,      MOON,   SUN};
    return links[page];
}
static bool send_bytes(const uint8_t *b, int n)
{
    return i2c_master_transmit(oled, b, n, 80) == ESP_OK;
}
static bool init(void)
{
    gpio_set_level(21, 0);
    vTaskDelay(pdMS_TO_TICKS(100));
    gpio_set_level(21, 1);
    vTaskDelay(pdMS_TO_TICKS(50));
    uint8_t cmd[] = {0,    0xae, 0x20,           0,    0x40, 0xa1, 0xc8, 0xa8, 63,
                     0xd3, 0,    0xda,           0x12, 0xd5, 0x80, 0xd9, 0xf1, 0xdb,
                     0x30, 0x81, dim ? 12 : 150, 0xa4, 0xa6, 0x8d, 0x14, 0xaf};
    return send_bytes(cmd, sizeof cmd);
}
static void row(int y, const char *s, bool inverse)
{
    uint8_t *p = frame + 1 + y * 128;
    for (int x = 1; *s && x <= 124; x += 5, s++) {
        unsigned ch = (unsigned char)*s;
        memcpy(p + x, tiny[ch >= 32 && ch < 127 ? ch - 32 : 31], 4);
    }
    if (inverse)
        for (int i = 0; i < 128; i++)
            p[i] ^= 255;
}
static void clock_face(const char *iso)
{
    char date[11] = {0};
    memcpy(date, iso, 10);
    row(1, date, false);
    int x = 10;
    for (int i = 11; i < 19; i++) {
        int id = iso[i] == ':' ? 10 : iso[i] - '0';
        if (id < 0 || id > 10)
            return;
        int w = id == 10 ? 6 : 16;
        for (int y = 0; y < 4; y++)
            memcpy(frame + 1 + (2 + y) * 128 + x, digits[id] + y * w, w);
        x += w;
    }
}
static void render(void)
{
    memset(frame + 1, 0, 1024);
    row(0, titles[page], true);
    char line[80];
    if (menu >= 0) {
        if (menu < ACTIONS) {
            for (int i = 0; i < ACTIONS; i++)
                row(i + 1, i == 1 ? titles[related()] : actions[i], menu == i);
        } else {
            for (int i = 0; i < 6; i++)
                row(i + 1, titles[(menu - ACTIONS + i) % PAGES], i == 0);
        }
        row(7, "CLICK NEXT / HOLD SELECT", false);
        return;
    }
    static daily_t cache[2];
    cJSON *o = page_data(page, cache);
    if (!o)
        return;
    cJSON *iso = cJSON_GetObjectItem(o, "iso8601");
    if (page == TIME_PAGE && cJSON_IsString(iso)) {
        clock_face(iso->valuestring);
        row(6,
            cJSON_GetStringValue(cJSON_GetObjectItem(o, "source"))
                ? cJSON_GetStringValue(cJSON_GetObjectItem(o, "source"))
                : "WAIT",
            false);
        row(7, "UTC", false);
    } else {
        int y = 1;
        for (cJSON *v = o->child; v && y <= 7; v = v->next) {
            if (cJSON_IsArray(v)) {
                int n = cJSON_GetArraySize(v);
                if (!n) {
                    row(y++, "Waiting for data", false);
                    continue;
                }
                int start = (esp_timer_get_time() / 3000000 % ((n + 6) / 7)) * 7;
                for (cJSON *a = cJSON_GetArrayItem(v, start); a && y <= 7; a = a->next) {
                    if (cJSON_IsString(a))
                        row(y++, a->valuestring, false);
                    else {
                        const char *id = cJSON_GetStringValue(cJSON_GetObjectItem(a, "id"));
                        snprintf(line, sizeof line, "%s %3.0f %3.0f %2.0f dB", id ? id : "?",
                                 cJSON_GetNumberValue(cJSON_GetObjectItem(a, "elevation")),
                                 cJSON_GetNumberValue(cJSON_GetObjectItem(a, "azimuth")),
                                 cJSON_GetNumberValue(cJSON_GetObjectItem(a, "snr")));
                        row(y++, line, false);
                    }
                }
                continue;
            }
            if (cJSON_IsNumber(v))
                snprintf(line, sizeof line, "%s %.9g", v->string, v->valuedouble);
            else
                snprintf(line, sizeof line, "%s %s", v->string,
                         cJSON_IsString(v) ? v->valuestring
                         : cJSON_IsNull(v) ? "--"
                         : cJSON_IsTrue(v) ? "yes"
                                           : "no");
            row(y++, line, false);
        }
    }
    cJSON_Delete(o);
}
static void sleep_screen(void)
{
    off = true;
    menu = -1;
    uint8_t cmd[] = {0, 0xae};
    send_bytes(cmd, sizeof cmd);
}
static void press(bool hold)
{
    if (off) {
        off = false;
        uint8_t on[] = {0, 0xaf};
        send_bytes(on, sizeof on);
        return;
    }
    if (menu < 0) {
        if (hold)
            menu = 0;
        else
            page = (page + 1) % PAGES;
        return;
    }
    if (!hold) {
        menu = menu < ACTIONS ? (menu + 1) % ACTIONS : ACTIONS + (menu - ACTIONS + 1) % PAGES;
        return;
    }
    if (menu == 2) {
        menu = ACTIONS + page;
        return;
    }
    if (menu >= ACTIONS)
        page = menu - ACTIONS;
    else if (menu == 1)
        page = related();
    else if (menu == 3) {
        dim = !dim;
        uint8_t b[] = {0, 0x81, dim ? 12 : 150};
        send_bytes(b, sizeof b);
    } else if (menu == 4) {
        sleep_screen();
    }
    menu = -1;
}
static void display_task(void *arg)
{
    int64_t next = 0, last = esp_timer_get_time();
    button_t button = {0};
    bool online = false;
    for (;;) {
        int64_t now = esp_timer_get_time();
        enum gesture event = button_event(&button, !gpio_get_level(0), now, off);
        if (event != NONE) {
            press(event == HOLD);
            next = 0;
            last = now;
        }
        if (menu >= 0 && now - last > 20 * SECOND) {
            menu = -1;
            next = 0;
        }
        if (!off && expired(now - last, display_timeout(), button.raw || button.stable))
            sleep_screen();
        if (!off && now >= next) {
            if (!online)
                online = init();
            if (online) {
                render();
                uint8_t addr[] = {0, 0x21, 0, 127, 0x22, 0, 7};
                online = send_bytes(addr, sizeof addr) && send_bytes(frame, sizeof frame);
            }
            if (!online)
                note("OLED retry in 30s");
            next = now + (online ? 250000 : 30 * SECOND);
        }
        vTaskDelay(pdMS_TO_TICKS(10));
    }
}
void display_start(void)
{
    gpio_set_level(36, 0);
    gpio_set_direction(36, GPIO_MODE_OUTPUT);
    gpio_set_direction(21, GPIO_MODE_OUTPUT);
    gpio_set_direction(0, GPIO_MODE_INPUT);
    gpio_set_pull_mode(0, GPIO_PULLUP_ONLY);
    i2c_master_bus_handle_t bus;
    i2c_master_bus_config_t cfg = {.i2c_port = 0,
                                   .sda_io_num = 17,
                                   .scl_io_num = 18,
                                   .clk_source = I2C_CLK_SRC_DEFAULT,
                                   .glitch_ignore_cnt = 7,
                                   .flags.enable_internal_pullup = true};
    i2c_device_config_t dev = {.device_address = 0x3c, .scl_speed_hz = 400000};
    if (i2c_new_master_bus(&cfg, &bus) || i2c_master_bus_add_device(bus, &dev, &oled) ||
        xTaskCreate(display_task, "display", 8192, NULL, 3, NULL) != pdPASS)
        note("OLED unavailable");
}
