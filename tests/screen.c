#include "astro.h"
#include "tx_power.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

static screen_t sample(int page, const char *json, unsigned cycle)
{
    cJSON *o = cJSON_Parse(json);
    assert(o);
    screen_t v;
    layout(&v, page, o, cycle);
    cJSON_Delete(o);
    return v;
}

static void clock_test(void)
{
    screen_t v = sample(
        TIME_PAGE,
        "{\"iso8601\":\"2026-12-20T12:34:56Z\",\"source\":\"PPS\",\"synchronized\":true}", 0);
    assert(!strcmp(v.right, "PPS SYNC") && !strcmp(v.date, "2026-12-20") &&
           !strcmp(v.time, "12:34:56"));
    uint8_t first[1024] = {0};
    draw_clock(first, &v);
    for (char c = '0'; c <= '9'; c++) {
        uint8_t pixels[1024] = {0};
        v.time[7] = c;
        draw_clock(pixels, &v);
        for (int i = 0; i < 1024; i++) {
            int x = i % 128;
            if (x < 111 || i >= 768)
                assert(first[i] == pixels[i]);
            if (i < 128)
                assert(!pixels[i]);
            if (i >= 256 && i < 640 && ((x >= 18 && x < 21) || (x >= 108 && x < 111)))
                assert(!pixels[i]);
        }
    }
}

int main(void)
{
    clock_test();
    char uptime[24];
    duration_text(uptime, sizeof uptime, 18932, true);
    assert(!strcmp(uptime, "0d5h15m32s"));
    duration_text(uptime, sizeof uptime, 19052, true);
    assert(!strcmp(uptime, "0d5h17m32s"));
    for (int p = NAV; p <= TRACK; p++) {
        screen_t a = sample(p, "{}", 0);
        assert(strstr(a.rows[3], "NOT AVAILABLE"));
    }
    screen_t nav = sample(NAV,
                          "{\"position_age_s\":125,\"latitude\":48.169454,\"longitude\":16.372282,"
                          "\"altitude_m\":222,\"km_h\":0,\"course\":168,\"clock\":\"20:29:00\"}",
                          0);
    assert(!strcmp(nav.right, "125s") && !strcmp(nav.rows[0], "48.169454 N"));
    assert(!strcmp(nav.rows[1], "16.372282 E") && !strcmp(nav.rows[6], "222m 0km/h 168° 20:29:00"));
    uint8_t pixels[1024] = {0};
    draw_position(pixels, &nav);
    for (int i = 0; i < 128; i++)
        assert(!pixels[i] && !pixels[768 + i]);
    screen_t stats = sample(
        NAV_STAT,
        "{\"position_age_s\":0,\"satellites\":19,\"signals\":9,\"used\":4,\"hdop\":2,\"vdop\":6}",
        0);
    assert(!strcmp(stats.rows[2], "SAT: 19 / 9 / 4") && strstr(stats.rows[4], "VDOP: 6.0"));
    screen_t sys = sample(SYSTEM,
                          "{\"ip\":\"192.168.1.105\",\"wifi\":\"STA\",\"uptime\":\"0d0h14m6s\","
                          "\"version\":\"2026-12-20T18:51:21Z\"}",
                          0);
    assert(!strcmp(sys.rows[1], "UP: 0d 0h 14m 06s"));
    assert(!strcmp(sys.rows[5], "VER: 2026-12-20T18:51:21Z"));
    screen_t detail =
        sample(DETAIL,
               "{\"baud\":115200,\"nmea\":true,\"sat\":true,\"fix\":true,\"pps\":true,\"ntp\":true,"
               "\"precision\":-15,\"dispersion_us\":15,\"frequency_ppb\":1818,\"latency_us\":4100,"
               "\"wire_us\":3645}",
               0);
    assert(!strcmp(detail.rows[0], "115.200 BPS [NMEA] [SAT]"));
    assert(!strcmp(detail.rows[1], "[FIX] [PPS] [NTP]"));
    assert(!strcmp(detail.rows[2], "Precision: -15"));
    assert(!strcmp(detail.rows[3], "Dispersion: 15us"));
    assert(strstr(detail.rows[4], "1818 ppb"));
    assert(!strcmp(detail.rows[5], "NMEA latency: 4100us"));
    assert(!strcmp(detail.rows[6], "Wire delay: 3645us"));
    screen_t early =
        sample(DETAIL, "{\"baud\":9600,\"nmea\":true,\"precision\":-15,\"frequency_ppb\":0}", 0);
    assert(!strcmp(early.rows[0], "9.600 BPS [NMEA]"));
    assert(!strcmp(early.rows[2], "Dispersion: --"));
    screen_t radio =
        sample(RADIO_STAT,
               "{\"profile\":\"868 MHz SF7 BW125 "
               "4/5\",\"rx_state\":\"Ready\",\"tx_state\":\"Ready\",\"tx_dbm\":14,\"tx_mw\":25.12}",
               0);
    assert(!strcmp(radio.rows[1], "RX: Ready") && !strcmp(radio.rows[2], "TX: Ready 14dBm 25mW"));
    screen_t wide = sample(
        SYSTEM,
        "{\"ssid\":\"01234567890123456789012345678901\",\"version\":\"2026-12-20T18:51:21Z\"}", 0);
    assert(wide.rows[4][0] && strstr(wide.rows[5], "BAT:") && strstr(wide.rows[6], "VER:"));
    screen_t log =
        sample(LOG, "{\"events\":[\"first\",\"2\",\"3\",\"4\",\"5\",\"6\",\"7\",\"8\"]}", 17);
    assert(!strcmp(log.rows[0], "first") && !strcmp(log.rows[6], "7"));
    assert(radio_drive(4) == -9 && radio_drive(14) == 1 && radio_drive(26) == 13);
    assert(radio_drive(27) == 15 && radio_drive(28) == 17 && radio_drive(29) < -9);
    daily_t cache[2] = {0};
    position_t here = {.lat = 48.169454, .lon = 16.372282, .alt = 222};
    for (int page = SUN; page <= MOON; page++) {
        cJSON *o = cJSON_CreateObject();
        coordinates(page, o, here, 1797768000, cache);
        screen_t astro;
        layout(&astro, page, o, 0);
        assert(strstr(astro.rows[0], "12:00") && strstr(astro.rows[2], "180°"));
        for (int i = 0; i < 7; i++)
            assert(!strchr(astro.rows[i], 'Z'));
        if (page == MOON) {
            assert(!strcmp(astro.rows[5], "Full: 12-24T01:28"));
            assert(!strcmp(astro.rows[6], "New:  01-07T20:24"));
        }
        cJSON_Delete(o);
    }
    screen_t sky = sample(
        SKY, "{\"satellites\":[{\"id\":\"GP07\",\"used\":true,\"elevation\":32,\"azimuth\":185,\"snr\":41}]}", 0);
    assert(!strcmp(sky.rows[1], "GP07    * 185   32   41"));
    const char *waypoints =
        "{\"recent\":[{\"utc\":3600,\"latitude\":48.2,\"longitude\":16.4,\"altitude_m\":170}]}";
    screen_t a = sample(TRACK, waypoints, 0), b = sample(TRACK, waypoints, 99);
    assert(!memcmp(&a, &b, sizeof a) && strstr(a.rows[1], "0100 +48.200+16.400 170"));
    screen_t rx = sample(RADIO, "{\"messages\":[\"hello\",\"world\"]}", 0);
    assert(!strcmp(rx.rows[0], "hello") && !strcmp(rx.rows[1], "world") && !rx.rows[2][0]);
    puts("FARID screen tests passed");
}
