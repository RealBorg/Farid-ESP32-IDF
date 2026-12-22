#include "timing.h"
#include <math.h>
#include <stdlib.h>
#include <string.h>

static int digits(const char *s, int n)
{
    int v = 0;
    for (int i = 0; i < n; i++) {
        if (s[i] < '0' || s[i] > '9')
            return -1;
        v = v * 10 + s[i] - '0';
    }
    return v;
}
// Gregorian calendar for the supported 2020..2099 range. No libc timezone.
static int64_t midnight(int y, int m, int d)
{
    static const int days[] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    if (y < 2020 || y > 2099 || m < 1 || m > 12 || d < 1)
        return 0;
    int count = 18262;
    for (int i = 2020; i < y; i++)
        count += 365 + (i % 4 == 0);
    for (int i = 1; i <= m; i++) {
        int limit = days[i - 1] + (i == 2 && y % 4 == 0);
        if (i == m)
            return d <= limit ? (int64_t)(count + d - 1) * 86400 : 0;
        count += limit;
    }
    return 0;
}
void pulse(receiver_t *r, int64_t t)
{
    int64_t dt = t - r->edge;
    if (t <= r->edge)
        return;
    r->previous = dt >= 950000 && dt <= 1050000 ? r->edge : 0;
    r->edge = t;
}
static void pair_time(receiver_t *r)
{
    if (!r->date || !r->gga_tick || r->date % 86400 != r->tod ||
        llabs(r->date_tick - r->gga_tick) > 2500000)
        return;
    int64_t tick = r->gga_tick;
    // RMC and ZDA can both match a coasting block with an unchanged anchor.
    if (tick <= r->processed_tick)
        return;
    r->processed_tick = tick;
    bool signal = r->signal >= tick && r->signal - tick <= 2500000;
    source_t src = r->fixed ? FIX : signal ? SIGNAL : COARSE;
    // Treat solution quality as a provisional noise model, not proof of
    // UTC validity. A stale GSA cannot qualify a later block.
    unsigned fix = r->fixed ? r->dimension : 0;
    r->pps_input_ns = fix == 3 ? 10 : fix == 2 ? 1000000 : signal ? 10000000 : 0;
    if (!r->pps_input_ns)
        r->pulse_map.pps_invalid = true;
    int64_t utc = r->date * SECOND + r->frac + r->wire + r->serial_delay + r->calibration;
    int64_t edge = r->gga_edge, lag = tick - edge;
    int64_t extra = lag - r->wire - r->frac;
    // Do not assign a buffered sentence to a newer pulse during date parsing.
    if (edge && r->pps_input_ns && r->frac <= 10000 && lag >= 0 && lag <= 950000 &&
        llabs(extra) <= 250000) {
        int64_t dt = edge - r->paired;
        if (r->date == r->paired_epoch + 1 && dt >= 950000 && dt <= 1050000) {
            if (r->pulse_map.pairs < 3)
                r->pulse_map.pairs++;
        } else
            r->pulse_map.pairs = 1;
        r->paired_epoch = r->date;
        r->paired = edge;
        if (r->pulse_map.pairs == 3) {
            int64_t corr = lag * r->pulse_map.ppb / 1000000000;
            if (fix == 3)
                calibrate(r, extra + corr, tick);
            discipline(r, r->date * SECOND + lag + corr, tick, PPS);
        }
    } else
        r->pulse_map.pairs = 0;
    r->nmea_map.satellite = signal;
    // A dated GGA can feed both estimators. GSV evidence gates only
    // the serial observations. Retain the last anchor over signal loss.
    if (signal || !r->nmea_map.source)
        discipline(r, utc, tick, signal ? src : COARSE);
}
static int hexval(char c)
{
    if (c >= '0' && c <= '9')
        return c - '0';
    if (c >= 'A' && c <= 'F')
        return c - 'A' + 10;
    if (c >= 'a' && c <= 'f')
        return c - 'a' + 10;
    return -1;
}
size_t valid_nmea(const char *line, size_t len)
{
    if (len < 12 || len > 250 || line[0] != '$' || line[6] != ',')
        return false;
    size_t n = len;
    while (n && (line[n - 1] == '\r' || line[n - 1] == '\n'))
        n--;
    if (n < 10 || line[n - 3] != '*')
        return false;
    unsigned sum = 0;
    for (size_t i = 1; i < n - 3; i++) {
        if (line[i] < 32 || line[i] > 126 || line[i] == '*')
            return false;
        sum ^= line[i];
    }
    if (hexval(line[n - 2]) != (int)(sum >> 4) || hexval(line[n - 1]) != (int)(sum & 15))
        return false;
    return n;
}
bool sentence(receiver_t *r, const char *line, size_t len, int64_t tick)
{
    size_t n = valid_nmea(line, len);
    if (!n)
        return false;
    char buf[251], *fields[32];
    int count = 1;
    memcpy(buf, line, n - 3);
    buf[n - 3] = 0;
    fields[0] = buf;
    for (char *p = buf; *p; p++)
        if (*p == ',') {
            if (count == 32)
                return false;
            *p = 0;
            fields[count++] = p + 1;
        }
    char *type = buf + 3;
    if (!strcmp(buf, "$GNGSA")) {
        if (count < 18 || strlen(fields[2]) != 1 || fields[2][0] < '1' || fields[2][0] > '3')
            return false;
        unsigned fix = fields[2][0] - '0';
        if (fix > r->dimension)
            r->dimension = fix;
        return true;
    }
    if (!strcmp(type, "GSV")) {
        for (int i = 7; i < count; i += 4) {
            int size = strlen(fields[i]);
            if (size && size <= 2 && digits(fields[i], size) > 0)
                r->signal = tick;
        }
        return true;
    }
    const char *t = fields[1];
    if (strlen(t) < 6)
        return false;
    int h = digits(t, 2), m = digits(t + 2, 2), s = digits(t + 4, 2);
    if (h < 0 || m < 0 || s < 0 || h >= 24 || m >= 60 || s >= 60)
        return false;
    int frac = 0, scale = 100000;
    if (t[6]) {
        if (t[6] != '.' || !t[7])
            return false;
        for (int i = 7; t[i]; i++) {
            if (t[i] < '0' || t[i] > '9')
                return false;
            frac += (t[i] - '0') * scale;
            scale /= 10;
        }
    }
    int tod = h * 3600 + m * 60 + s;
    if (!strcmp(buf, "$GNGGA") && count >= 9) {
        if (strlen(fields[6]) != 1 || digits(fields[6], 1) < 0)
            return false;
        r->dimension = 0;
        r->signal = 0; // GSV belongs to this GGA..TXT block only.
        r->tod = tod;
        r->frac = frac;
        r->fixed = fields[6][0] >= '1' && fields[6][0] <= '5';
        r->gga_tick = tick;
        r->wire = wire_us(len, r->baud ? r->baud : 9600);
        r->gga_edge = !r->previous ? 0 : tick < r->edge ? r->previous : r->edge;
    } else {
        int64_t day = 0;
        if (!strcmp(type, "RMC") && count >= 10 && strlen(fields[9]) == 6 &&
            digits(fields[9], 6) >= 0 && (!strcmp(fields[2], "A") || !strcmp(fields[2], "V"))) {
            const char *d = fields[9];
            day = midnight(2000 + digits(d + 4, 2), digits(d + 2, 2), digits(d, 2));
        } else if (!strcmp(type, "ZDA") && count >= 5 && strlen(fields[2]) == 2 &&
                   strlen(fields[3]) == 2 && strlen(fields[4]) == 4) {
            day = midnight(digits(fields[4], 4), digits(fields[3], 2), digits(fields[2], 2));
        }
        if (!day)
            return false;
        r->date = day + tod;
        r->date_tick = tick;
    }
    pair_time(r);
    return true;
}
