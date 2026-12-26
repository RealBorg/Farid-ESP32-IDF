// Port of Farid astronomy.py. Schlyter orbital elements and lunar perturbations.
// https://www.stjarnhimlen.se/comp/ppcomp.html, sections 4 and 9.
#include "astro.h"
#include <math.h>
#include <stdio.h>
#include <time.h>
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
// Meeus, Astronomical Algorithms ch. 49. k is integral at new moon,
// half-integral at full moon. Coefficients below are in 1e-5 days.
static double phase_utc(double k, bool full)
{
    double t = k / 1236.85, t2 = t * t, e = 1 - t * (.002516 + .0000074 * t);
    double s = RAD * (2.5534 + 29.1053567 * k - t2 * (.0000014 + .00000011 * t));
    double m =
        RAD * (201.5643 + 385.81693528 * k + t2 * (.0107582 + .00001238 * t - .000000058 * t2));
    double f =
        RAD * (160.7108 + 390.67050284 * k + t2 * (-.0016118 - .00000227 * t + .000000011 * t2));
    double node = RAD * (124.7746 - 1.56375588 * k + t2 * (.0020672 + .00000215 * t));
    double correction = -(full ? 40614 : 40720) * sin(m) + (full ? 17302 : 17241) * e * sin(s) +
                        (full ? 1614 : 1608) * sin(2 * m) + (full ? 1043 : 1039) * sin(2 * f) +
                        (full ? 734 : 739) * e * sin(m - s) - (full ? 515 : 514) * e * sin(m + s) +
                        (full ? 209 : 208) * e * e * sin(2 * s) - 111 * sin(m - 2 * f) -
                        57 * sin(m + 2 * f) + 56 * e * sin(2 * m + s) - 42 * sin(3 * m) +
                        42 * e * sin(s + 2 * f) + 38 * e * sin(s - 2 * f) -
                        24 * e * sin(2 * m - s) - 17 * sin(node) - 7 * sin(m + 2 * s) +
                        4 * sin(2 * m - 2 * f) + 4 * sin(3 * s) + 3 * sin(m + s - 2 * f) +
                        3 * sin(2 * m + 2 * f) - 3 * sin(m + s + 2 * f) + 3 * sin(m - s + 2 * f) -
                        2 * sin(m - s - 2 * f) - 2 * sin(3 * m + s) + 2 * sin(4 * m);
    static const double terms[][3] = {
        {32.5, 299.77, .107408},   {16.5, 251.88, .016321}, {16.4, 251.83, 26.651886},
        {12.6, 349.42, 36.412478}, {11, 84.66, 18.206239},  {6.2, 141.74, 53.303771},
        {6, 207.14, 2.453732},     {5.6, 154.84, 7.30686},  {4.7, 34.52, 27.261239},
        {4.2, 207.19, .121824},    {4, 291.34, 1.844379},   {3.7, 161.72, 24.198154},
        {3.5, 239.56, 25.513099},  {2.3, 331.55, 3.592518}};
    for (unsigned i = 0; i < sizeof terms / sizeof *terms; i++)
        correction +=
            terms[i][0] * sin(RAD * (terms[i][1] + k * terms[i][2] - (i ? 0 : .009173 * t2)));
    double days =
        10962.59766 + 29.530588861 * k + t2 * (.00015437 - .00000015 * t + .00000000073 * t2);
    return (days + correction * 1e-5) * 86400 - 69.184; // Approximate TT minus UTC
}
static void measurement(cJSON *o, const char *key, double value)
{
    if (isfinite(value))
        cJSON_AddNumberToObject(o, key, value);
    else
        cJSON_AddNullToObject(o, key);
}

static void phases(cJSON *o, double now, daily_t *cache)
{
    for (int i = 0; i < 2; i++) {
        cJSON *phase = cJSON_AddObjectToObject(o, i ? "full" : "new");
        if (!isfinite(now)) {
            cJSON_AddNullToObject(phase, "time");
            continue;
        }
        if (cache->phase[i] <= now || cache->phase[i] > now + 31 * 86400) {
            double fraction = i ? .5 : 0;
            double k = floor((now / 86400. - 10962.59766) / 29.530588861 - fraction) + fraction - 1;
            do {
                cache->phase[i] = phase_utc(k++, i);
            } while (cache->phase[i] <= now);
        }
        cJSON_AddNumberToObject(phase, "time", (time_t)round(cache->phase[i]));
    }
}

static cJSON *event(cJSON *o, const char *key, double time, double az, double el)
{
    cJSON *e = cJSON_AddObjectToObject(o, key);
    measurement(e, "time", time);
    measurement(e, "azimuth", az);
    measurement(e, "elevation", el);
    return e;
}

// Each caller (display or HTTP) owns its cache, so no lock spans the ephemeris calculation.
void coordinates(int page, cJSON *o, position_t p, double unix_s, daily_t *cache)
{
    bool astro = page == SUN || page == MOON;
    bool clock = isfinite(unix_s);
    bool observer = p.quality && isfinite(p.lat) && isfinite(p.lon) && isfinite(p.alt);
    bool available = clock && observer;
    double lat = p.lat * RAD, lon = p.lon * RAD, h = p.alt / 1000, e2 = .00669437999014;
    double n = A / sqrt(1 - e2 * sin(lat) * sin(lat));
    vector fixed = {(n + h) * cos(lat) * cos(lon), (n + h) * cos(lat) * sin(lon),
                    (n * (1 - e2) + h) * sin(lat)};
    double day = unix_s / 86400 - 10957;
    if (!astro) {
        double theta = sidereal(day);
        vector v = page == ECI ? rotate(fixed, theta) : fixed;
        // Rotation of the Earth adds eastward velocity in the inertial frame.
        double east = p.speed * sin(p.course * RAD), north = p.speed * cos(p.course * RAD);
        if (page == ECI)
            east += 3600 * 7.292115e-5 * hypot(fixed.x, fixed.y);
        cJSON_AddNumberToObject(o, "km_h", hypot(east, north));
        cJSON_AddNumberToObject(o, "x_km", v.x);
        cJSON_AddNumberToObject(o, "y_km", v.y);
        cJSON_AddNumberToObject(o, "z_km", v.z);
        return;
    }

    bool moon = page == MOON;
    measurement(o, "latitude", p.quality ? p.lat : NAN);
    measurement(o, "longitude", p.quality ? p.lon : NAN);
    measurement(o, "altitude", p.quality ? p.alt : NAN);

    double az = NAN, el = NAN, distance = NAN;
    daily_t *d = cache + moon;
    if (available) {
        horizontal_t a = horizontal(moon, day, fixed, lat, lon);
        az = fmod(360 + atan2(a.east, a.north) / RAD, 360);
        el = a.alt / RAD;
        distance = a.dist * 1000; // Orbital calculations use km; the API uses m.
        if (!d->valid || d->day != floor(day) || fabs(d->lat - p.lat) >= .02 ||
            fabs(d->lon - p.lon) >= .02 || fabs(d->alt - p.alt) >= 100) {
            *d = (daily_t){
                .valid = true, .day = floor(day), .lat = p.lat, .lon = p.lon, .alt = p.alt};
            events(moon, d->day, fixed, lat, lon, d->seconds);
            for (int i = 0; i < 3; i++)
                if (d->seconds[i] >= 0) {
                    horizontal_t x =
                        horizontal(moon, d->day + d->seconds[i] / 86400., fixed, lat, lon);
                    d->az[i] = fmod(360 + atan2(x.east, x.north) / RAD, 360);
                    d->el[i] = x.alt / RAD;
                }
        }
    }

    cJSON *current = event(o, "now", clock ? (double)(time_t)unix_s : NAN, az, el);
    measurement(current, "distance", distance);
    const char *names[] = {"rise", "transit", "set"};
    for (int i = 0; i < 3; i++) {
        bool valid = available && d->seconds[i] >= 0;
        double time = valid ? (d->day + 10957) * 86400 + d->seconds[i] : NAN;
        event(o, names[i], time, valid ? d->az[i] : NAN, valid ? d->el[i] : NAN);
    }
    if (moon)
        phases(o, unix_s, d);
}
