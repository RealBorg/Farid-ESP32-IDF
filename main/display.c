#include "screen.h"
#include "policy.h"
#include "controls.h"
#include "menu.h"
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
static bool off;
static const char *actions[] = {
    "SEND BEACON",   "ENABLE WIFI AP", "ENABLE WIFI STA", "DISABLE WIFI",
    "SAVE TRACKING", "STANDBY",        "POWER OFF",       "BACK"};
static enum action items[8];
static int count;
static const char *notice;
static int64_t until;

static void feedback(const char *msg)
{
    notice = msg;
    until = esp_timer_get_time() + 2 * SECOND;
    note("%s", msg);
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
    uint8_t cmd[] = {0,    0xae, 0x20, 0,    0x40, 0xa1, 0xc8, 0xa8, 63,   0xd3, 0,    0xda, 0x12,
                     0xd5, 0x80, 0xd9, 0xf1, 0xdb, 0x30, 0x81, 150,  0xa4, 0xa6, 0x8d, 0x14, 0xaf};
    return send_bytes(cmd, sizeof cmd);
}
static void row(int y, const char *s, bool inverse)
{
    uint8_t *p = frame + 1 + y * 128;
    for (int x = 1; *s && x <= 124; x += 5, s++) {
        unsigned ch = (unsigned char)*s;
        if (ch == 0xc2 && (unsigned char)s[1] == 0xa7) {
            s++;
            memcpy(p + x, (uint8_t[]){0x1a, 0x25, 0x49, 0x32}, 4);
            continue;
        }
        if (ch == 0xc2 && (unsigned char)s[1] == 0xb0) {
            s++;
            memcpy(p + x, (uint8_t[]){2, 5, 2, 0}, 4);
            continue;
        }
        memcpy(p + x, tiny[ch >= 32 && ch < 127 ? ch - 32 : 31], 4);
    }
    if (inverse)
        for (int i = 0; i < 128; i++)
            p[i] ^= 255;
}
static void render(void)
{
    memset(frame + 1, 0, 1024);
    if (menu >= 0) {
        row(0, "ACTIONS", true);
        for (int i = 0; i < count; i++)
            row(i + 1, actions[items[i]], menu == i);
        return;
    }
    if (notice && esp_timer_get_time() < until) {
        row(0, "FARID", true);
        row(3, notice, false);
        return;
    }
    static daily_t cache[2];
    cJSON *o = page_data(page, cache);
    screen_t view;
    layout(&view, page, o, esp_timer_get_time() / 3000000);
    char header[26];
    const char *title = page == TIME_PAGE ? "UTC" : titles[page];
    snprintf(header, sizeof header, "%s%*s", title, 25 - (int)strlen(title), view.right);
    row(0, header, true);
    if (view.time[0])
        draw_clock(frame + 1, &view);
    else if (page == NAV && view.rows[0][0]) {
        draw_position(frame + 1, &view);
        row(6, view.rows[6], false);
    } else if ((page == ECEF || page == ECI) && view.rows[0][0] == 'X') {
        // Scale each 4x8 glyph to 6x16, keeping room for signs and units.
        for (int i = 0; i < 3; i++) {
            const char *s = view.rows[2 * i];
            for (int j = 0; s[j] && j < 18; j++) {
                const uint8_t *g = tiny[(unsigned char)s[j] - 32];
                for (int x = 0; x < 6; x++)
                    for (int y = 0; y < 16; y++)
                        if (g[x * 4 / 6] & (1 << (y / 2)))
                            frame[1 + (1 + 2 * i + y / 8) * 128 + j * 7 + x] |= 1 << (y % 8);
            }
        }
        row(7, view.rows[6], false);
    } else
        for (int i = 0; i < 7; i++)
            row(i + 1, view.rows[i], false);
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
    notice = NULL;
    if (menu < 0) {
        if (hold) {
            enum link_mode mode = network_mode();
            count = menu_items(items, mode == LINK_AP, mode == LINK_STA, ap_available());
            menu = 0;
        } else
            page = (page + 1) % PAGES;
        return;
    }
    if (!hold) {
        menu = (menu + 1) % count;
        return;
    }
    enum action selected = items[menu];
    menu = -1;
    switch (selected) {
    case BEACON:
        feedback(!settings.lora_tx ? "TX DISABLED" : send_beacon() ? "BEACON QUEUED" : "NO FIX OR RADIO BUSY");
        break;
    case AP_ON:
    case STA_ON:
    case WIFI_OFF: {
        enum link_mode mode = selected == AP_ON    ? LINK_AP
                              : selected == STA_ON ? LINK_STA
                                                   : LINK_OFF;
        feedback(network_select(mode) ? "WIFI MODE SET" : "CHECK WIFI CONFIG");
        break;
    }
    case SAVE_TRACK:
        feedback(tracks_save() ? "TRACK SAVED" : "SAVE FAILED OR BUSY");
        break;
    case STANDBY:
    case POWER_OFF:
        sleep_screen();
        device_sleep(selected == POWER_OFF);
        press(false); // Turn the OLED back on without changing page.
        break;
    case BACK:
        break;
    }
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
            last = now = esp_timer_get_time();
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
        xTaskCreate(display_task, "display", 12288, NULL, 3, NULL) != pdPASS)
        note("OLED unavailable");
}
