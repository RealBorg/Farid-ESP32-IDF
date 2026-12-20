#include "screen.h"
#include "fonts.h"
#include <stdio.h>
#include <string.h>
#include <math.h>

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
    int first = sky ? 6 * (cycle % ((n + 5) / 6)) : 0;
    if (sky && !v->right[0])
        snprintf(v->right, sizeof v->right, "%d in view", n);
    strcpy(v->rows[0], sky ? "ID          A    E    S" : "UTC    LAT     LON  ALT M");
    int y = 1;
    for (cJSON *item = cJSON_GetArrayItem(a, first); item && y < 7; item = item->next, y++) {
        if (sky) {
            snprintf(v->rows[y], 26, "%-8.8s %4.0f %4.0f %4.0f", text(item, "id"),
                     number(item, "azimuth"), number(item, "elevation"), number(item, "snr"));
        } else {
            unsigned minute = (unsigned)(number(item, "utc") / 60) % 1440;
            double lat = number(item, "latitude"), lon = number(item, "longitude"),
                   alt = number(item, "altitude_m");
            int width = snprintf(v->rows[y], 26, "%02u%02u %+.3f%+.3f %.0f", minute / 60,
                                 minute % 60, lat, lon, alt);
            if (width > 25)
                snprintf(v->rows[y], 26, "%02u%02u %+.2f%+.2f %.0f", minute / 60, minute % 60, lat,
                         lon, alt);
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
        duration_text(v->right, sizeof v->right, (unsigned)elapsed, false);
    if (page >= NAV && page <= NAV_STAT && !isfinite(elapsed)) {
        unavailable(v);
        return;
    }
    switch (page) {
    case TIME_PAGE: {
        const char *iso = text(o, "iso8601");
        snprintf(v->right, sizeof v->right, "%s%s", text(o, "source"),
                 cJSON_IsTrue(cJSON_GetObjectItem(o, "ntp_available")) ? " SYNC" : "");
        if (strlen(iso) < 19) {
            unavailable(v);
            return;
        }
        memcpy(v->date, iso, 10);
        memcpy(v->time, iso + 11, 8);
        return;
    }
    case SYSTEM: {
        LINE(0, "IP  %s", text(o, "ip"));
        LINE(1, "UP  %.21s", text(o, "uptime"));
        if (isfinite(number(o, "battery_v")))
            LINE(2, "BAT %.3f V", number(o, "battery_v"));
        else
            LINE(2, "BAT --");
        LINE(3, "CPU %.0f MHz  OLED %.0fs", number(o, "cpu_mhz"), number(o, "display_timeout_s"));
        LINE(4, "WiFi %s", text(o, "wifi"));
        if (isfinite(number(o, "home_m")))
            LINE(5, "HOME %.0f m", number(o, "home_m"));
        LINE(6, "Free %.0f KiB", number(o, "heap_free") / 1024);
        return;
    }
    case RADIO:
    case LOG:
        messages(v, cJSON_GetObjectItem(o, page == RADIO ? "messages" : "events"), cycle);
        return;
    case RADIO_STAT:
        LINE(0, "%s", text(o, "profile"));
        LINE(1, "%s   TX %s", cJSON_IsTrue(cJSON_GetObjectItem(o, "online")) ? "Online" : "Offline",
             cJSON_IsTrue(cJSON_GetObjectItem(o, "tx_enabled")) ? "on" : "off");
        LINE(2, "RX %.0f  TX %.0f", number(o, "rx"), number(o, "tx"));
        LINE(3, "Errors %.0f", number(o, "errors"));
        if (isfinite(number(o, "rssi"))) {
            LINE(4, "RSSI %.1f dBm", number(o, "rssi"));
            LINE(5, "SNR %.2f dB", number(o, "snr"));
        }
        return;
    case SKY:
    case TRACK:
        table(v, cJSON_GetObjectItem(o, page == SKY ? "satellites" : "recent"), page == SKY, cycle);
        return;
    case DETAIL:
        LINE(0, "%s", text(o, "source"));
        LINE(1, "UART %.0f baud", number(o, "baud"));
        LINE(2, "NMEA %.0f", number(o, "NMEA"));
        LINE(3, "PPS pairs %.0f", number(o, "PPS pairs"));
        LINE(4, "Uncertainty %.0f us", number(o, "error us"));
        LINE(5, "Frequency %.0f ppb", number(o, "rate ppb"));
        return;
    case NAV:
    case ECEF:
    case ECI:
    case NAV_STAT:
        LINE(0, "%s", cJSON_IsTrue(cJSON_GetObjectItem(o, "live")) ? "LIVE" : "LAST POSITION");
        LINE(1, "SAT %.0f view / %.0f used", number(o, "satellites"), number(o, "used"));
        if (page == NAV) {
            LINE(2, "Latitude  %+.6f", number(o, "latitude"));
            LINE(3, "Longitude %+.6f", number(o, "longitude"));
            LINE(4, "Altitude  %.1f m", number(o, "altitude_m"));
            LINE(5, "Speed     %.1f km/h", number(o, "km_h"));
            LINE(6, "Course    %.1f deg", number(o, "course"));
        } else if (page == NAV_STAT) {
            LINE(2, "Fix %.0f  HDOP %.2f", number(o, "fix"), number(o, "hdop"));
            LINE(3, "UART %.0f baud", number(o, "gps_baud"));
            LINE(4, "NMEA %.0f", number(o, "valid_nmea"));
            LINE(5, "Dropped %.0f", number(o, "queue_drops"));
            LINE(6, "TCP clients %.0f", number(o, "tcp_clients"));
        } else if (isfinite(number(o, "x_km"))) {
            LINE(2, "X  %+.6f km", number(o, "x_km"));
            LINE(3, "Y  %+.6f km", number(o, "y_km"));
            LINE(4, "Z  %+.6f km", number(o, "z_km"));
        } else
            unavailable(v);
        return;
    case SUN:
    case MOON:
        if (!isfinite(number(o, "azimuth_deg"))) {
            unavailable(v);
            return;
        }
        LINE(0, "Azimuth   %.2f deg", number(o, "azimuth_deg"));
        LINE(1, "Elevation %.2f deg", number(o, "elevation_deg"));
        LINE(2, "Distance  %.0f km", number(o, "distance_km"));
        LINE(4, "Rise      %s UTC", text(o, "rise_utc"));
        LINE(5, "Transit   %s UTC", text(o, "transit_utc"));
        LINE(6, "Set       %s UTC", text(o, "set_utc"));
        return;
    case BOARD:
        LINE(0, "%s", text(o, "board"));
        LINE(1, "%s %.0f MHz", text(o, "cpu"), number(o, "cpu_mhz"));
        LINE(2, "IDF %.20s", text(o, "idf"));
        LINE(3, "Reset reason %.0f", number(o, "reset_reason"));
        return;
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
