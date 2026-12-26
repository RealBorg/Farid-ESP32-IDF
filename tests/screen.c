#include "astro.h"
#include "tx_power.h"
#include <assert.h>
#include <stdio.h>
#include <math.h>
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

static cJSON *item(cJSON *obj, const char *key)
{
    cJSON *value = cJSON_GetObjectItemCaseSensitive(obj, key);
    assert(value);
    return value;
}

static double num(cJSON *obj, const char *key)
{
    cJSON *value = item(obj, key);
    assert(cJSON_IsNumber(value));
    return value->valuedouble;
}

static void astro_contract(cJSON *o, bool moon)
{
    assert(cJSON_GetArraySize(o) == (moon ? 9 : 7));
    const char *location[] = {"latitude", "longitude", "altitude"};
    for (int i = 0; i < 3; i++) {
        cJSON *v = item(o, location[i]);
        assert(cJSON_IsNumber(v) || cJSON_IsNull(v));
    }
    const char *events[] = {"now", "rise", "transit", "set"};
    for (int i = 0; i < 4; i++) {
        cJSON *e = item(o, events[i]);
        assert(cJSON_IsObject(e) && cJSON_GetArraySize(e) == (i ? 3 : 4));
        const char *keys[] = {"time", "azimuth", "elevation", "distance"};
        for (int j = 0; j < (i ? 3 : 4); j++) {
            cJSON *v = item(e, keys[j]);
            assert(cJSON_IsNumber(v) || cJSON_IsNull(v));
            if (j == 0 && cJSON_IsNumber(v))
                assert(v->valuedouble == floor(v->valuedouble));
        }
    }
    if (moon) {
        const char *phases[] = {"new", "full"};
        for (int i = 0; i < 2; i++) {
            cJSON *e = item(o, phases[i]), *t = item(e, "time");
            assert(cJSON_IsObject(e) && cJSON_GetArraySize(e) == 1);
            assert(cJSON_IsNull(t) || (cJSON_IsNumber(t) && t->valuedouble == floor(t->valuedouble)));
        }
    }
}

static void astro_test(void)
{
    daily_t cache[2] = {0};
    position_t here = {.lat = 48.169454, .lon = 16.372282, .alt = 222, .quality = 1};
    const double now = 1797768000;
    for (int page = SUN; page <= MOON; page++) {
        bool moon = page == MOON;
        cJSON *o = cJSON_CreateObject();
        coordinates(page, o, here, now + .75, cache);
        astro_contract(o, moon);
        assert(num(o, "latitude") == here.lat && num(o, "longitude") == here.lon &&
               num(o, "altitude") == here.alt);
        cJSON *current = item(o, "now");
        assert(num(current, "time") == now);
        double distance = num(current, "distance");
        assert(moon ? distance > 350e6 && distance < 420e6
                    : distance > 140e9 && distance < 160e9);
        assert(num(current, "azimuth") >= 0 && num(current, "azimuth") < 360);
        assert(fabs(num(current, "elevation")) <= 90);
        const char *events[] = {"rise", "transit", "set"};
        for (int i = 0; i < 3; i++) {
            double t = num(item(o, events[i]), "time");
            assert(t >= floor(now / 86400) * 86400 && t < (floor(now / 86400) + 1) * 86400);
        }
        screen_t astro;
        layout(&astro, page, o, 0);
        assert(strstr(astro.rows[0], "12:00") && strstr(astro.rows[2], "180°"));
        for (int i = 0; i < 7; i++)
            assert(!strchr(astro.rows[i], 'Z'));
        if (moon) {
            assert(num(item(o, "new"), "time") > now && num(item(o, "full"), "time") > now);
            assert(!strcmp(astro.rows[5], "Full: 12-24T01:28"));
            assert(!strcmp(astro.rows[6], "New:  01-07T20:24"));
        }
        cJSON_Delete(o);

        // A missing fix or clock must not leak cached daily event values.
        o = cJSON_CreateObject();
        coordinates(page, o, (position_t){0}, now, cache);
        astro_contract(o, moon);
        assert(cJSON_IsNull(item(o, "latitude")) && num(item(o, "now"), "time") == now);
        assert(cJSON_IsNull(item(item(o, "now"), "distance")));
        assert(cJSON_IsNull(item(item(o, "rise"), "time")));
        if (moon)
            assert(num(item(o, "new"), "time") > now);
        cJSON_Delete(o);

        o = cJSON_CreateObject();
        coordinates(page, o, here, NAN, cache);
        astro_contract(o, moon);
        assert(num(o, "altitude") == here.alt && cJSON_IsNull(item(item(o, "now"), "time")));
        assert(cJSON_IsNull(item(item(o, "set"), "azimuth")));
        if (moon)
            assert(cJSON_IsNull(item(item(o, "full"), "time")));
        cJSON_Delete(o);
    }
    // Polar night has no rise/set, but still returns the complete schema.
    cJSON *o = cJSON_CreateObject();
    coordinates(SUN, o, (position_t){.lat = 85, .lon = -15, .quality = 1}, now, cache);
    astro_contract(o, false);
    assert(num(o, "longitude") == -15);
    assert(cJSON_IsNull(item(item(o, "rise"), "time")));
    assert(cJSON_IsNull(item(item(o, "rise"), "azimuth")));
    assert(cJSON_IsNull(item(item(o, "set"), "elevation")));
    cJSON_Delete(o);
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
    astro_test();
    screen_t sky = sample(
        SKY, "{\"satellites\":[{\"id\":\"GP07\",\"used\":true,\"elevation\":32,\"azimuth\":185,\"snr\":41}]}", 0);
    assert(!strcmp(sky.rows[0], "GP07* A:185 E:32 S:41") && !sky.rows[1][0]);
    cJSON *sky_data = cJSON_CreateObject();
    cJSON *satellites = cJSON_AddArrayToObject(sky_data, "satellites");
    for (int i = 0; i < 8; i++) {
        cJSON *sat = cJSON_CreateObject();
        char id[6];
        snprintf(id, sizeof id, "GL%d", 65 + i);
        cJSON_AddStringToObject(sat, "id", id);
        cJSON_AddNumberToObject(sat, "azimuth", 80);
        cJSON_AddNumberToObject(sat, "elevation", 55);
        cJSON_AddNumberToObject(sat, "snr", 0);
        cJSON_AddItemToArray(satellites, sat);
    }
    layout(&sky, SKY, sky_data, 0);
    assert(!strcmp(sky.rows[0], "GL65 A:80 E:55 S:0"));
    assert(!strcmp(sky.rows[6], "GL71 A:80 E:55 S:0"));
    layout(&sky, SKY, sky_data, 1);
    assert(!strcmp(sky.rows[0], "GL72 A:80 E:55 S:0") && !sky.rows[1][0]);
    cJSON_Delete(sky_data);
    const char *waypoints =
        "{\"recent\":[{\"utc\":3600,\"latitude\":48.2,\"longitude\":16.4,\"altitude_m\":170},"
        "{\"utc\":0,\"latitude\":-90,\"longitude\":-180,\"altitude_m\":12345}]}";
    screen_t a = sample(TRACK, waypoints, 0), b = sample(TRACK, waypoints, 99);
    assert(!memcmp(&a, &b, sizeof a) && !strcmp(a.rows[1], "48.200000 16.400000 170"));
    assert(!strstr(a.rows[0], "UTC") && !strcmp(a.rows[2], "-90.000000 -180.000000"));
    screen_t rx = sample(RADIO, "{\"messages\":[\"hello\",\"world\"]}", 0);
    assert(!strcmp(rx.rows[0], "hello") && !strcmp(rx.rows[1], "world") && !rx.rows[2][0]);
    puts("FARID screen tests passed");
}
