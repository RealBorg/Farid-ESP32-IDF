#include "screen.h"
#include "fonts.h"
#include <stdio.h>
#include <string.h>
#include <math.h>
#include <time.h>

static const char *text(cJSON *obj, const char *name)
{
    const char *s = cJSON_GetStringValue(cJSON_GetObjectItem(obj, name));
    return s ? s : "--";
}
static double number(cJSON *obj, const char *name)
{
    return cJSON_GetNumberValue(cJSON_GetObjectItem(obj, name));
}
void duration_text(char *out, size_t cap, unsigned seconds, bool full)
{
    unsigned d = seconds / 86400, h = seconds / 3600 % 24, m = seconds / 60 % 60, s = seconds % 60;
    if (full || d)
        snprintf(out, cap, "%ud%uh%um%us", d, h, m, s);
    else if (h)
        snprintf(out, cap, "%uh%um%us", h, m, s);
    else if (m)
        snprintf(out, cap, "%um%us", m, s);
    else
        snprintf(out, cap, "%us", s);
}
static void unavailable(screen_t *v)
{
    strcpy(v->rows[3], "      NOT AVAILABLE");
}

static void astro_time(char *out, size_t cap, cJSON *event, const char *format, bool round_minute)
{
    double value = number(event, "time");
    struct tm utc;
    if (isfinite(value)) {
        time_t instant = (time_t)value + (round_minute ? 30 : 0);
        if (gmtime_r(&instant, &utc) && strftime(out, cap, format, &utc))
            return;
    }
    snprintf(out, cap, "--:--");
}

static void astro_row(char *line, const char *label, cJSON *event, bool round_minute)
{
    double az = number(event, "azimuth"), el = number(event, "elevation");
    if (!isfinite(az) || !isfinite(el)) {
        snprintf(line, 26, "%-6s --:--   --   --", label);
        return;
    }
    char utc[6];
    astro_time(utc, sizeof utc, event, "%H:%M", round_minute);
    snprintf(line, 30, "%-6.6s %.5s %3d° %3d°", label, utc, (int)lround(az) % 360, (int)lround(el));
}
static void dop(char *out, double value)
{
    if (isfinite(value))
        snprintf(out, 8, "%.1f", value);
    else
        strcpy(out, "--");
}
static void messages(screen_t *v, cJSON *array, unsigned cycle)
{
    // Wrap printable messages, keeping the newest message first.
    int n = 0;
    for (cJSON *a = array ? array->child : NULL; a; a = a->next)
        if (cJSON_IsString(a))
            n += (strlen(a->valuestring) + 24) / 25;
    if (!n)
        return;
    int skip = (cycle % ((n + 6) / 7)) * 7, y = 0;
    for (cJSON *a = array->child; a && y < 7; a = a->next) {
        if (!cJSON_IsString(a))
            continue;
        const char *s = a->valuestring;
        size_t len = strlen(s);
        for (size_t i = 0; i < len && y < 7; i += 25) {
            if (skip) {
                skip--;
                continue;
            }
            snprintf(v->rows[y++], 26, "%.25s", s + i);
        }
    }
}

static void table(screen_t *v, cJSON *a, bool sky, unsigned cycle)
{
    int n = cJSON_GetArraySize(a);
    if (!n) {
        unavailable(v);
        return;
    }
    int first = sky ? 7 * (cycle % ((n + 6) / 7)) : 0;
    if (sky && !v->right[0])
        snprintf(v->right, sizeof v->right, "%d in view", n);
    if (!sky)
        strcpy(v->rows[0], "LAT       LON       ALT M");
    int y = sky ? 0 : 1;
    for (cJSON *item = cJSON_GetArrayItem(a, first); item && y < 7; item = item->next, y++) {
        if (sky) {
            snprintf(v->rows[y], 26, "%.8s%s A:%.0f E:%.0f S:%.0f", text(item, "id"),
                     cJSON_IsTrue(cJSON_GetObjectItem(item, "used")) ? "*" : "",
                     number(item, "azimuth"), number(item, "elevation"), number(item, "snr"));
        } else {
            double lat = number(item, "latitude"), lon = number(item, "longitude"),
                   alt = number(item, "altitude_m");
            int width = snprintf(v->rows[y], 26, "%.6f %.6f %.0f", lat, lon, alt);
            // Preserve all six decimals even when a wide coordinate or altitude
            // would overflow the 25-column OLED. The full record remains in JSON/CSV.
            if (width > 25)
                snprintf(v->rows[y], 26, "%.6f %.6f", lat, lon);
        }
    }
}
#define LINE(i, ...) snprintf(v->rows[i], 26, __VA_ARGS__)
void layout(screen_t *v, int page, cJSON *o, unsigned cycle)
{
    memset(v, 0, sizeof *v);
    if (!o) {
        unavailable(v);
        return;
    }
    double elapsed = number(o, "position_age_s");
    if (isfinite(elapsed))
        snprintf(v->right, sizeof v->right, "%.0fs", elapsed);
    bool retained = cJSON_IsTrue(cJSON_GetObjectItem(o, "position_retained"));
    if (!isfinite(elapsed) && retained)
        snprintf(v->right, sizeof v->right, "LAST FIX");
    if (page >= NAV && page <= ECI && !isfinite(elapsed) && !retained) {
        unavailable(v);
        return;
    }
    switch (page) {
    case TIME_PAGE: {
        const char *iso = text(o, "iso8601");
        snprintf(v->right, sizeof v->right, "%s%s", text(o, "source"),
                 cJSON_IsTrue(cJSON_GetObjectItem(o, "synchronized")) ? " SYNC" : "");
        if (strlen(iso) < 19) {
            unavailable(v);
            return;
        }
        memcpy(v->date, iso, 10);
        memcpy(v->time, iso + 11, 8);
        return;
    }
    case SYSTEM: {
        LINE(0, "ESP32S3 @ %.0fMHz", number(o, "cpu_mhz"));
        unsigned d, h, m, s;
        if (sscanf(text(o, "uptime"), "%ud%uh%um%us", &d, &h, &m, &s) == 4)
            LINE(1, "UP: %ud %uh %02um %02us", d, h, m, s);
        LINE(2, "IP: %.15s [%.3s]", text(o, "ip"), text(o, "wifi"));
        const char *ssid = text(o, "ssid");
        LINE(3, "SSID: %.19s", ssid);
        int y = 4;
        if (strlen(ssid) > 19) {
            LINE(y, "      %.13s", ssid + 19);
            y++;
        }
        if (isfinite(number(o, "battery_v")))
            LINE(y, "BAT: %.3fV", number(o, "battery_v"));
        else
            LINE(y, "BAT: --");
        LINE(y + 1, "VER: %.20s", text(o, "version"));
        return;
    }
    case LOG: {
        int y = 0;
        cJSON *events = cJSON_GetObjectItem(o, "events");
        for (cJSON *entry = events ? events->child : NULL; entry && y < 7; entry = entry->next) {
            if (cJSON_IsString(entry)) {
                LINE(y, "%.25s", entry->valuestring);
                y++;
            }
        }
        return;
    }
    case RADIO:
        messages(v, cJSON_GetObjectItem(o, "messages"), cycle);
        return;
    case RADIO_STAT:
        LINE(0, "%s", text(o, "profile"));
        LINE(1, "RX: %s", text(o, "rx_state"));
        LINE(2, "TX: %s %.0fdBm %.0fmW", text(o, "tx_state"), number(o, "tx_dbm"),
             number(o, "tx_mw"));
        return;
    case SKY:
    case TRACK:
        table(v, cJSON_GetObjectItem(o, page == SKY ? "satellites" : "recent"), page == SKY, cycle);
        return;
    case DETAIL: {
        unsigned baud = (unsigned)number(o, "baud");
        LINE(0, "%u.%03u BPS", baud / 1000, baud % 1000);
        const char *keys[] = {"nmea", "sat", "fix", "pps", "ntp"};
        const char *tags[] = {"[NMEA]", "[SAT]", "[FIX]", "[PPS]", "[NTP]"};
        int y = 0;
        for (int i = 0; i < 5; i++) {
            if (!cJSON_IsTrue(cJSON_GetObjectItem(o, keys[i])))
                continue;
            if (strlen(v->rows[y]) + 1 + strlen(tags[i]) > 25)
                y++;
            if (v->rows[y][0])
                strcat(v->rows[y], " ");
            strcat(v->rows[y], tags[i]);
        }
        y++;
        if (cJSON_GetObjectItem(o, "reference_id"))
            LINE(y, "Precision: %.0f  %.4s", number(o, "precision"), text(o, "reference_id"));
        else
            LINE(y, "Precision: %.0f", number(o, "precision"));
        if (isfinite(number(o, "dispersion_us")))
            LINE(y + 1, "Dispersion: %.0fus", number(o, "dispersion_us"));
        else
            LINE(y + 1, "Dispersion: --");
        LINE(y + 2, "Freq corr: %.0f ppb", number(o, "frequency_ppb"));
        if (isfinite(number(o, "latency_us"))) {
            LINE(y + 3, "NMEA latency: %.0fus", number(o, "latency_us"));
            LINE(y + 4, "Wire delay: %.0fus", number(o, "wire_us"));
        } else
            LINE(y + 3, "NMEA latency: --");
        return;
    }
    case NAV: {
        double lat = number(o, "latitude"), lon = number(o, "longitude");
        LINE(0, "%.6f %c", fabs(lat), lat < 0 ? 'S' : 'N');
        LINE(1, "%.6f %c", fabs(lon), lon < 0 ? 'W' : 'E');
        double altitude = number(o, "altitude_m"), speed = number(o, "km_h");
        double course = fmod(round(number(o, "course")), 360.);
        const char *clock = text(o, "clock");
        // The UTF-8 degree sign occupies two bytes but one display cell.
        int bytes = snprintf(v->rows[6], sizeof v->rows[6], "%.0fm %.0fkm/h %.0f° %.8s", altitude,
                             speed, course, clock);
        if (bytes > 26)
            snprintf(v->rows[6], sizeof v->rows[6], "%.0fm %.0fkm/h %.0f° %.5s", altitude, speed,
                     course, clock);
        return;
    }
    case NAV_STAT: {
        if (!isfinite(elapsed) && !retained && !(number(o, "satellites") > 0)) {
            unavailable(v);
            return;
        }
        LINE(0, "LAST: %s", *v->right ? v->right : "--");
        LINE(2, "SAT: %.0f / %.0f / %.0f", number(o, "satellites"), number(o, "signals"),
             number(o, "used"));
        char hd[8], vd[8];
        dop(hd, number(o, "hdop"));
        dop(vd, number(o, "vdop"));
        LINE(4, "HDOP: %.5s  VDOP: %.5s", hd, vd);
        return;
    }
    case ECI:
    case ECEF:
        if (!isfinite(number(o, "x_km"))) {
            unavailable(v);
            return;
        }
        LINE(0, "X: %+.6f km", number(o, "x_km"));
        LINE(2, "Y: %+.6f km", number(o, "y_km"));
        LINE(4, "Z: %+.6f km", number(o, "z_km"));
        LINE(6, "V: %.0f km/h", number(o, "km_h"));
        return;
    case SUN:
    case MOON: {
        cJSON *current = cJSON_GetObjectItem(o, "now");
        if (!isfinite(number(current, "azimuth"))) {
            unavailable(v);
            return;
        }
        astro_row(v->rows[0], "Now:", current, false);
        astro_row(v->rows[1], "Rise:", cJSON_GetObjectItem(o, "rise"), true);
        astro_row(v->rows[2], "Trans:", cJSON_GetObjectItem(o, "transit"), true);
        astro_row(v->rows[3], "Set:", cJSON_GetObjectItem(o, "set"), true);
        unsigned km = (unsigned)lround(number(current, "distance") / 1000);
        if (km >= 1000000)
            LINE(4, "Distance: %u.%03u.%03u km", km / 1000000, km / 1000 % 1000, km % 1000);
        else
            LINE(4, "Distance: %u.%03u km", km / 1000, km % 1000);
        if (page == MOON) {
            char full[12], next[12];
            astro_time(full, sizeof full, cJSON_GetObjectItem(o, "full"), "%m-%dT%H:%M", true);
            astro_time(next, sizeof next, cJSON_GetObjectItem(o, "new"), "%m-%dT%H:%M", true);
            LINE(5, "Full: %s", full);
            LINE(6, "New:  %s", next);
        }
        return;
    }
    }
}

// Place every glyph at a fixed origin, including the narrow colon and the digit 1.
static void glyph(uint8_t *pixels, int x, int y, const unsigned char *data, int w, int h)
{
    for (int j = 0; j < h; j++)
        for (int i = 0; i < w; i++) {
            if (data[(j / 8) * w + i] & (1 << (j % 8)))
                pixels[((y + j) / 8) * 128 + x + i] |= 1 << ((y + j) % 8);
        }
}
void draw_clock(uint8_t pixels[1024], const screen_t *v)
{
    static const int x[] = {2, 21, 40, 47, 66, 85, 92, 111};
    for (int i = 0; i < 8; i++) {
        int id = v->time[i] - '0';
        if (i == 2 || i == 5)
            glyph(pixels, x[i] - 1, 11, digits[10], 6, 31);
        else if (id >= 0 && id < 10)
            glyph(pixels, x[i], 11, digits[id], 16, 31);
    }
    for (int i = 0; i < 10; i++) {
        int id = v->date[i] == '-' ? 10 : v->date[i] - '0';
        if (id >= 0 && id <= 10)
            glyph(pixels, 10 + i * 11, 47, calendar[id], 9, 14);
    }
}

// Original 9x14 navigation font. A narrower point and space keep 180.000000 W on one line.
void draw_position(uint8_t pixels[1024], const screen_t *v)
{
    for (int row = 0; row < 2; row++) {
        const char *s = v->rows[row];
        int width = 0;
        for (const char *p = s; *p; p++)
            width += *p == '.' ? 5 : *p == ' ' ? 6 : 11;
        int x = (128 - width + 2) / 2;
        for (; *s; s++) {
            if (*s == ' ') {
                x += 6;
                continue;
            }
            if (*s == '.') {
                glyph(pixels, x, 11 + 20 * row, decimal, 3, 14);
                x += 5;
                continue;
            }
            const char *chars = "NSEW", *h = strchr(chars, *s);
            if (!h && (*s < '0' || *s > '9'))
                return;
            if (x < 0 || x + 9 > 128)
                return;
            glyph(pixels, x, 11 + 20 * row, h ? hemisphere[h - chars] : calendar[*s - '0'], 9, 14);
            x += 11;
        }
    }
}
