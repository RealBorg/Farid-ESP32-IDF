// Port of Farid astronomy.py. Schlyter orbital elements and lunar perturbations.
// https://www.stjarnhimlen.se/comp/ppcomp.html, sections 4 and 9.
#include "pages.h"
#include <math.h>
#include <stdio.h>
#define RAD (3.141592653589793 / 180.)
#define A 6378.137
typedef struct {
    double x, y, z;
} vector;
static vector rotate(vector v, double t)
{
    return (vector){v.x * cos(t) - v.y * sin(t), v.x * sin(t) + v.y * cos(t), v.z};
}
static double orbit(double m, double e, double a, double *r)
{
    double u = m + e * sin(m);
    for (int i = 0; i < 4; i++)
        u -= (u - e * sin(u) - m) / (1 - e * cos(u));
    double x = a * (cos(u) - e), y = a * sqrt(1 - e * e) * sin(u);
    *r = hypot(x, y);
    return atan2(y, x);
}
static vector body(bool moon, double d)
{
    double ms = (356.0470 + .9856002585 * d) * RAD, ws = (282.9404 + .0000470935 * d) * RAD,
           ob = (23.4393 - .0000003563 * d) * RAD, r, lon, lat = 0;
    if (!moon)
        lon = orbit(ms, .016709 - .000000001151 * d, 149597870.7, &r) + ws;
    else {
        double node = (125.1228 - .0529538083 * d) * RAD, w = (318.0634 + .1643573223 * d) * RAD,
               m = (115.3654 + 13.0649929509 * d) * RAD, v = orbit(m, .0549, 60.2666, &r) + w,
               inc = 5.1454 * RAD, D = m + w + node - ms - ws, B = m + w;
        lon = node + atan2(sin(v) * cos(inc), cos(v));
        lat = asin(sin(v) * sin(inc));
        lon +=
            RAD * (-1.274 * sin(m - 2 * D) + .658 * sin(2 * D) - .186 * sin(ms) -
                   .059 * sin(2 * m - 2 * D) - .057 * sin(m - 2 * D + ms) + .053 * sin(m + 2 * D) +
                   .046 * sin(2 * D - ms) + .041 * sin(m - ms) - .035 * sin(D) -
                   .031 * sin(m + ms) - .015 * sin(2 * B - 2 * D) + .011 * sin(m - 4 * D));
        lat += RAD * (-.173 * sin(B - 2 * D) - .055 * sin(m - B - 2 * D) -
                      .046 * sin(m + B - 2 * D) + .033 * sin(B + 2 * D) + .017 * sin(2 * m + B));
        r = (r - .58 * cos(m - 2 * D) - .46 * cos(2 * D)) * A;
    }
    double y = r * cos(lat) * sin(lon), z = r * sin(lat);
    return (vector){r * cos(lat) * cos(lon), y * cos(ob) - z * sin(ob), y * sin(ob) + z * cos(ob)};
}
typedef struct {
    double east, north, up, q, dist, alt;
} horizontal_t;
static double sidereal(double day)
{
    double t = (day - .5) / 36525;
    return (99.967794686855 + 360.98564736629 * day + .000387933 * t * t - t * t * t / 38710000) *
           RAD;
}
static horizontal_t horizontal(bool moon, double day, vector fixed, double lat, double lon)
{
    vector v = rotate(body(moon, day + 1), -sidereal(day));
    v.x -= fixed.x;
    v.y -= fixed.y;
    v.z -= fixed.z;
    double q = v.x * cos(lon) + v.y * sin(lon), east = -v.x * sin(lon) + v.y * cos(lon);
    double north = -q * sin(lat) + v.z * cos(lat), up = q * cos(lat) + v.z * sin(lat);
    double plane = hypot(east, north);
    return (horizontal_t){east, north, up, q, hypot(plane, up), atan2(up, plane)};
}
static double limb(horizontal_t a, bool moon)
{
    return a.alt + 34. / 60 * RAD + asin((moon ? 1737.4 : 695700) / a.dist);
}
static void events(bool moon, double day, vector fixed, double lat, double lon, int result[3])
{
    for (int i = 0; i < 3; i++)
        result[i] = -1;
    horizontal_t prev = horizontal(moon, day, fixed, lat, lon);
    for (int end = 900; end <= 86400; end += 900) {
        horizontal_t cur = horizontal(moon, day + end / 86400., fixed, lat, lon);
        double a = limb(prev, moon), b = limb(cur, moon);
        bool crossed[] = {a <= 0 && b > 0,
                          prev.east >= 0 && cur.east < 0 && (cur.q > 0 || prev.q > 0),
                          a >= 0 && b < 0};
        for (int i = 0; i < 3; i++) {
            if (!crossed[i] || result[i] >= 0)
                continue;
            int lo = end - 900, hi = end;
            while (hi - lo > 1) {
                int mid = (lo + hi) / 2;
                horizontal_t x = horizontal(moon, day + mid / 86400., fixed, lat, lon);
                if (i == 1 ? x.east < 0 : (i == 0 ? limb(x, moon) > 0 : limb(x, moon) < 0))
                    hi = mid;
                else
                    lo = mid;
            }
            result[i] = lo;
        }
        prev = cur;
    }
}
// Each caller (display or HTTP) owns its cache, so no lock spans the ephemeris calculation.
void coordinates(int page, cJSON *o, position_t p, double unix_s, daily_t *cache)
{
    double lat = p.lat * RAD, lon = p.lon * RAD, h = p.alt / 1000, e2 = .00669437999014;
    double n = A / sqrt(1 - e2 * sin(lat) * sin(lat));
    vector fixed = {(n + h) * cos(lat) * cos(lon), (n + h) * cos(lat) * sin(lon),
                    (n * (1 - e2) + h) * sin(lat)};
    double day = unix_s / 86400 - 10957;
    double theta = sidereal(day);
    if (page == ECEF || page == ECI) {
        vector v = page == ECI ? rotate(fixed, theta) : fixed;
        cJSON_AddNumberToObject(o, "x_km", v.x);
        cJSON_AddNumberToObject(o, "y_km", v.y);
        cJSON_AddNumberToObject(o, "z_km", v.z);
    } else {
        bool moon = page == MOON;
        horizontal_t a = horizontal(moon, day, fixed, lat, lon);
        cJSON_AddNumberToObject(o, "azimuth_deg", fmod(360 + atan2(a.east, a.north) / RAD, 360));
        cJSON_AddNumberToObject(o, "elevation_deg", a.alt / RAD);
        cJSON_AddNumberToObject(o, "distance_km", a.dist);
        daily_t *d = cache + moon;
        if (!d->valid || d->day != floor(day) || fabs(d->lat - p.lat) >= .02 ||
            fabs(d->lon - p.lon) >= .02 || fabs(d->alt - p.alt) >= 100) {
            *d = (daily_t){
                .valid = true, .day = floor(day), .lat = p.lat, .lon = p.lon, .alt = p.alt};
            events(moon, d->day, fixed, lat, lon, d->seconds);
        }
        const char *names[] = {"rise_utc", "transit_utc", "set_utc"};
        for (int i = 0; i < 3; i++) {
            if (d->seconds[i] < 0)
                cJSON_AddNullToObject(o, names[i]);
            else {
                char value[16];
                int minutes = (d->seconds[i] + 30) / 60;
                if (minutes >= 1440)
                    minutes = 1439;
                snprintf(value, sizeof value, "%02d:%02d", minutes / 60, minutes % 60);
                cJSON_AddStringToObject(o, names[i], value);
            }
        }
    }
}
