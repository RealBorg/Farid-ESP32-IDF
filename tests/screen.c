#include "screen.h"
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
        "{\"iso8601\":\"2026-12-20T12:34:56Z\",\"source\":\"PPS\",\"ntp_available\":true}", 0);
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
                          "{\"live\":false,\"position_age_s\":125,\"satellites\":7,\"used\":0,"
                          "\"latitude\":48.2,\"longitude\":16.4}",
                          0);
    assert(!strcmp(nav.right, "2m5s") && !strcmp(nav.rows[0], "LAST POSITION"));
    assert(strstr(nav.rows[1], "7 view / 0 used") && strstr(nav.rows[2], "48.2"));
    screen_t sky = sample(
        SKY, "{\"satellites\":[{\"id\":\"GP07\",\"elevation\":32,\"azimuth\":185,\"snr\":41}]}", 0);
    assert(!strcmp(sky.rows[1], "GP07      185   32   41"));
    const char *waypoints =
        "{\"recent\":[{\"utc\":3600,\"latitude\":48.2,\"longitude\":16.4,\"altitude_m\":170}]}";
    screen_t a = sample(TRACK, waypoints, 0), b = sample(TRACK, waypoints, 99);
    assert(!memcmp(&a, &b, sizeof a) && strstr(a.rows[1], "0100 +48.200+16.400 170"));
    screen_t rx = sample(RADIO, "{\"messages\":[\"hello\",\"world\"]}", 0);
    assert(!strcmp(rx.rows[0], "hello") && !strcmp(rx.rows[1], "world") && !rx.rows[2][0]);
    puts("FARID screen tests passed");
}
