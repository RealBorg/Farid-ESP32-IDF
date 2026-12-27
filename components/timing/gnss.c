#include "timing.h"
#include "casic.h"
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
// NAV-TIMEUTC reports time variance in range squared (scale 1/c^2).
// Zero is also reported when the receiver has no accuracy estimate.
bool gnss_timeutc(receiver_t *r, const uint8_t *p, size_t len, int64_t tick)
{
    if (p && len == 24 && (p[21] & 7) == 7) {
        double variance = casic_r4(p + 4);
        double sigma = ceil(sqrt(variance) * (1e9 / 299792458.0));
        int64_t day = midnight(casic_u16(p + 14), p[16], p[17]);
        if (variance > 0 && isfinite(sigma) && sigma <= UINT32_MAX &&
            day && p[18] < 24 && p[19] < 60 && p[20] < 60 &&
            casic_u16(p + 12) < 1000) {
            r->timeutc_tick = tick;
            r->timeutc_epoch = day + p[18] * 3600 + p[19] * 60 + p[20];
            // Retain the existing receiver noise floor; the estimate is not
            // an independent measurement of the electrical PPS output.
            r->timeutc_sigma_ns = sigma < 20 ? 20 : (uint32_t)sigma;
            return false;
        }
    }
    r->timeutc_tick = r->timeutc_epoch = 0;
    r->timeutc_sigma_ns = 0;
    if (!r->pps_time_only)
        return false;
    bool changed = r->pulse_map.pairs || !r->pulse_map.pps_invalid;
    r->pulse_map.pairs = 0;
    r->pulse_map.pps_invalid = true;
    r->pps_input_ns = 0;
    return changed;
}

static uint32_t timing_sigma(const receiver_t *r)
{
    // One-shot reports may arrive before or after their NMEA block. Require
    // both a recent UART receipt and a matching/recent advancing UTC label.
    if (!r->timeutc_sigma_ns || llabs(r->date_tick - r->timeutc_tick) > 2500000 ||
        r->date < r->timeutc_epoch || r->date - r->timeutc_epoch > 2)
        return 0;
    return r->timeutc_sigma_ns;
}

void pulse_ns(receiver_t *r, int64_t ns)
{
    int64_t t = (ns + 500) / 1000;
    int64_t dt = t - r->edge;
    if (t <= r->edge)
        return;
    r->previous = dt >= 950000 && dt <= 1050000 ? r->edge : 0;
    r->previous_ns = r->previous ? r->edge_ns : 0;
    r->edge = t;
    r->edge_ns = ns;
}
void pulse(receiver_t *r, int64_t t)
{
    pulse_ns(r, t * 1000);
}
static void pair_time(receiver_t *r)
{
    if (!r->date || !r->gga_tick || r->date_tod != r->tod ||
        r->date_tick < r->gga_tick || r->date_tick - r->gga_tick > 2500000)
        return;
    int64_t tick = r->gga_tick;
    // RMC and ZDA can both match a coasting block with an unchanged anchor.
    if (tick <= r->processed_tick)
        return;
    r->processed_tick = tick;
    r->processed_epoch = r->date;
    bool signal = r->signal >= tick && r->signal - tick <= 2500000;
    unsigned fix = r->fixed ? r->dimension : 0;
    source_t src = fix == 3 ? FIX : fix == 2 ? FIX2 : signal ? SIGNAL : COARSE;
    // A previous class retains its fit, but cannot keep serving stale quality.
    for (unsigned i = 0; i < PPS - COARSE; i++)
        r->serial[i].map.satellite = false;
    // The usual positioning path remains unchanged. In a timing-only fix,
    // a fresh NAV-TIMEUTC solution can instead qualify the dated PPS.
    r->nmea_3d = fix == 3;
    uint32_t sigma = r->nmea_3d ? 20 : timing_sigma(r);
    bool time_only = !r->nmea_3d && sigma != 0;
    if (r->pps_time_only != time_only) {
        // Requalify after changing the timing evidence / position constraint.
        r->pulse_map.pairs = 0;
        r->pulse_map.pps_invalid = true;
    }
    r->pps_time_only = time_only;
    r->pps_input_ns = sigma;
    if (!sigma)
        r->pulse_map.pps_invalid = true;
    int64_t utc = r->date * SECOND + r->frac + r->wire + r->calibration;
    int64_t edge = r->gga_edge, lag = tick - edge;
    int64_t extra = lag - r->wire - r->frac;
    // Do not assign a buffered sentence to a newer pulse during date parsing.
    if (edge && r->pps_input_ns && r->frac <= 10000 && lag >= 0 && lag <= 950000 &&
        llabs(extra) <= 250000) {
        int64_t dt = edge - r->paired;
        if (r->pulse_map.pairs && r->date == r->paired_epoch + 1 && dt >= 950000 && dt <= 1050000) {
            if (r->pulse_map.pairs < 3)
                r->pulse_map.pairs++;
        } else {
            r->pulse_map.pairs = 1;
            r->pulse_map.pps_invalid = true;
            r->pulse_map.holdover = true;
        }
        r->paired_epoch = r->date;
        r->paired = edge;
        r->paired_ns = r->gga_edge_ns;
        if (r->pulse_map.pairs == 3) {
            int64_t corr = lag * r->pulse_map.ppb / 1000000000;
            calibrate(r, extra + corr, tick);
            discipline(r, r->date * SECOND + lag + corr, tick, PPS);
            r->pulse_map.leap = r->tod == 86400 ? 1 : 0;
        }
    } else {
        r->pulse_map.pairs = 0;
        r->pulse_map.pps_invalid = true;
    }
    // A single contradictory satellite label must not become a fresh fallback
    // while PPS is requalifying. Confirm a new epoch on another observation.
    serial_clock_t *serial = &r->serial[src - COARSE];
    mapping_t *m = &serial->map;
    if (src != COARSE && m->source && llabs(utc - utc_at(*m, tick)) > SECOND / 4) {
        int64_t raw = utc - tick;
        int64_t dt = tick - serial->pending_tick;
        if (!serial->pending_tick || dt <= 0 || dt > 30 * SECOND ||
            llabs(raw - serial->pending_raw - (dt / 1000000000 * m->ppb + dt % 1000000000 * m->ppb / 1000000000)) > SECOND / 4) {
            serial->pending_tick = tick;
            serial->pending_raw = raw;
            r->processed_epoch = 0;
            return;
        }
    }
    serial->pending_tick = 0;
    discipline(r, utc, tick, src);
    serial->map.leap = r->tod == 86400 ? 1 : 0;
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
unsigned nmea_fields(const char *line, size_t len, char buf[251], const char *fields[32])
{
    size_t n = valid_nmea(line, len);
    if (!n)
        return 0;
    unsigned count = 1;
    memcpy(buf, line, n - 3);
    buf[n - 3] = 0;
    fields[0] = buf;
    for (char *p = buf; *p; p++)
        if (*p == ',') {
            if (count == 32)
                return 0;
            *p = 0;
            fields[count++] = p + 1;
        }
    return count;
}

bool sentence(receiver_t *r, const char *line, size_t len, int64_t tick)
{
    char buf[251];
    const char *fields[32];
    unsigned count = nmea_fields(line, len, buf, fields);
    if (count < 2)
        return false;
    const char *type = buf + 3;
    if (!strcmp(buf, "$GNGSA")) {
        if (count < 18 || strlen(fields[2]) != 1 || fields[2][0] < '1' || fields[2][0] > '3')
            return false;
        unsigned fix = fields[2][0] - '0';
        if (fix > r->dimension)
            r->dimension = fix;
        return true;
    }
    if (!strcmp(type, "GSV")) {
        for (unsigned i = 7; i < count; i += 4) {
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
    if (h < 0 || m < 0 || s < 0 || h >= 24 || m >= 60 || (s >= 60 && !(s == 60 && h == 23 && m == 59)))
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
        r->gga_edge_ns = !r->previous ? 0 : tick < r->edge ? r->previous_ns : r->edge_ns;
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
        r->date_tod = tod;
        r->date_tick = tick;
    }
    pair_time(r);
    return true;
}
