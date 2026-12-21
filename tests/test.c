#include "timing.h"
#include <assert.h>
#include <stdlib.h>
#include <math.h>
#include <stdio.h>
#include <string.h>

static bool feed(receiver_t *r, const char *s, int64_t t)
{
    char line[256];
    unsigned check = 0;
    for (const char *p = s; *p; p++)
        check ^= *p;
    int len = snprintf(line, sizeof line, "$%s*%02X\r\n", s, check);
    assert(len > 0 && len < 256);
    return sentence(r, line, len, t);
}
static void acquisition(void)
{
    receiver_t r = {.bias = 45000};
    assert(!fresh(r.map, 0));
    assert(!feed(&r, "GNZDA,000000,31,02,2026", 1));
    assert(!feed(&r, "GNRMC,000000,V,,,,,,,290225,,,N", 1));
    assert(!sentence(&r, "$GPGSV,1,1,01,01,44,132,27,1*00",
                     strlen("$GPGSV,1,1,01,01,44,132,27,1*00"), 1));
    assert(feed(&r, "GNRMC,000000,V,,,,,,,010120,,,N", 1000));
    assert(feed(&r, "GNGGA,000001.000,,,,,0,00,99.9,,,,,,", 2000));
    assert(!r.map.source);
    assert(feed(&r, "GNRMC,000001,V,,,,,,,010120,,,N", 3000));
    assert(r.map.source == COARSE && !fresh(r.map, 3000));
    assert(feed(&r, "GPGSV,1,1,01,01,44,132,27,1", 4000));
    assert(feed(&r, "GNGGA,000002.000,,,,,0,00,99.9,,,,,,", 1002000));
    assert(feed(&r, "GNZDA,000002,01,01,2020", 1003000));
    assert(r.map.source == SIGNAL && r.map.wire == 43750);
    assert(r.map.utc == 1577836802LL * SECOND + 43750);
    assert(fresh(r.map, 3002000) && !fresh(r.map, 3002001));
    assert(feed(&r, "GNGGA,000019.000,,,,,0,00,99.9,,,,,,", 18002000));
    assert(feed(&r, "GNZDA,000019,01,01,2020", 18003000));
    assert(!fresh(r.map, 18004000));
}
static void configured_uart(void)
{
    receiver_t r = {.baud = 115200, .calibration = -1200};
    assert(feed(&r, "GNGGA,000002.000,,,,,0,00,99.9,,,,,,", 1002000));
    assert(feed(&r, "GNZDA,000002,01,01,2020", 1003000));
    assert(r.map.wire == 3645);
    assert(r.map.utc == 1577836802LL * SECOND + 3645 - 1200);
}
static void lock(void)
{
    receiver_t r = {.bias = 45000};
    pulse(&r, SECOND);
    for (int i = 1; i <= 5; i++) {
        int64_t edge = (i + 1) * SECOND;
        char buf[128];
        if (i < 5)
            pulse(&r, edge);
        snprintf(buf, sizeof buf, "GNGGA,00000%d.000,4800,N,01600,E,1,08,1.0,12,M,,M,,", i);
        assert(feed(&r, buf, edge + 80000));
        snprintf(buf, sizeof buf, "GNZDA,00000%d,29,02,2024", i);
        assert(feed(&r, buf, edge + 300000));
        assert(r.map.source == (i == 3 || i == 4 ? PPS : FIX));
        if (i == 3)
            assert(r.map.calibrated && r.map.pairs == 3);
    }
    assert(r.map.pairs == 0 && r.map.calibrated);
    assert(llabs(utc_at(r.map, 6 * SECOND) - (1709164805LL * SECOND)) < 500);
}
static void filter(void)
{
    receiver_t r = {.bias = 45000};
    for (int i = 1; i <= 1800; i++) {
        discipline(&r, (1700000000LL + i) * SECOND + i * 12, i * SECOND, SIGNAL);
        if (i == 1)
            assert(r.map.uncertainty == 48000);
    }
    assert(abs(r.map.ppb - 12000) < 1000);
    assert(r.map.uncertainty >= 45000 && r.map.uncertainty < 46000);
    for (int i = 1; i <= 100; i++)
        calibrate(&r, 30000, i * SECOND);
    calibrate(&r, -50000, 101 * SECOND);
    assert(r.delay.value == 30000);
    for (int i = 102; i < 107; i++)
        calibrate(&r, 10000, i * SECOND);
    assert(r.delay.value == 10000);
}
static void discontinuity(void)
{
    receiver_t r = {.bias = 45000};
    int64_t start = 1797766271LL * SECOND;
    discipline(&r, start - 938817, SECOND, SIGNAL);
    discipline(&r, start + SECOND, 2 * SECOND, SIGNAL);
    assert(r.map.step == 938817 && r.map.revision == 2);
    discipline(&r, start + 2 * SECOND, 3 * SECOND, SIGNAL);
    assert(r.map.step_tick == 2 * SECOND && r.map.step == 938817);
    assert(utc_at(r.map, 3 * SECOND) == start + 2 * SECOND);
}

static void holdover(void)
{
    receiver_t r = {.bias = 45000};
    const int64_t epoch = 1797766271LL * SECOND;
    // A cold NMEA-only estimate may be quite wrong. A validated PPS pair
    // must establish phase immediately and not inherit that rate estimate.
    for (int i = 1; i <= 180; i++)
        discipline(&r, epoch + i * SECOND + 14000 + 45 * i, i * SECOND, SIGNAL);
    assert(r.map.ppb > 10000);
    for (int i = 181; i <= 900; i++) {
        discipline(&r, epoch + i * SECOND + 12 * i, i * SECOND, PPS);
        if (i == 181)
            assert(r.map.utc == epoch + i * SECOND + 12 * i && !r.map.ppb);
    }
    mapping_t locked = r.map;
    assert(abs(locked.ppb - 12000) < 100);
    assert(locked.rate_sigma_ppb < 500);
    uint8_t q[48] = {35}, out[48], first[48];
    history_t history = {0};
    exchange_t x;
    assert(reply(&history, 1, q, 48, locked, locked.tick, first, &x));
    int64_t tick = 0;
    int previous = 0, handoff = 0;
    for (int i = 1; i <= 10800; i++) {
        tick = locked.tick + i * SECOND;
        int64_t predicted = utc_at(locked, tick);
        int bias = 14000 + (i == 3 || i == 500 ? 1000000 : 0);
        // Actual oscillator shifts by 2 ppm after the first minute.
        int drift = i > 60 ? (i - 60) * 2 : 0;
        discipline(&r, predicted + bias + drift, tick, SIGNAL);
        assert(r.map.revision == locked.revision);
        if (i == 12) {
            assert(!strcmp(clock_source(r.map, tick), "HOLDOVER"));
            assert(r.map.nmea_ready && r.map.nmea_bias == 14000 && !r.map.nmea_residual);
            assert(reply(&history, 1, q, 48, r.map, tick, out, &x));
            assert(!memcmp(out + 12, "HOLD", 4) && !memcmp(out + 16, first + 16, 8));
        }
        if (!r.map.holdover) {
            assert(r.map.nmea_ready && r.map.hold_error > r.map.nmea_error);
            if (!handoff) {
                handoff = i;
                assert(i > 300 && i < 10800);
                assert(llabs(r.map.utc - predicted) <= 500);
            }
        }
        if (!handoff) {
            assert(r.map.utc == predicted && r.map.ppb == locked.ppb);
            assert(r.map.uncertainty >= previous);
            previous = r.map.uncertainty;
        }
    }
    assert(handoff && llabs(r.map.utc - utc_at(locked, tick) - 21480) < 500);
    assert(r.map.ppb > locked.ppb && r.map.ppb < locked.ppb + 2500);
    assert(fabs(r.pps_rate.value - locked.ppb / 1000.) < .001);
    int64_t correct = epoch + tick + SECOND;
    discipline(&r, correct, tick + SECOND, PPS);
    assert(r.map.utc == correct && r.map.revision == locked.revision + 1);
    assert(!r.map.nmea_ready && !r.map.holdover && !r.map.nmea_bias);
    assert(r.map.ppb == locked.ppb);
}

static void weak_holdover(void)
{
    receiver_t r = {.bias = 45000};
    const int64_t epoch = 1797766271LL * SECOND;
    discipline(&r, epoch, SECOND, PPS);
    for (int i = 1; i <= 360; i++) {
        int64_t t = (i + 1) * SECOND;
        discipline(&r, epoch + i * SECOND + 20000, t, SIGNAL);
        if (i < 300) {
            assert(r.map.holdover && r.map.utc == epoch + i * SECOND);
            if (i == 290)
                assert(r.map.nmea_error < r.map.hold_error);
        }
    }
    assert(!r.map.holdover);
    for (int i = 361; i <= 400; i++)
        discipline(&r, epoch + i * SECOND + SECOND, (i + 1) * SECOND, SIGNAL);
    assert(r.map.holdover && r.map.revision == 1);
    assert(r.map.nmea_residual > 900000);
    discipline(&r, epoch + 401 * SECOND, 402 * SECOND, COARSE);
    assert(!r.map.nmea_ready && !fresh(r.map, r.map.tick));
    discipline(&r, epoch + 500 * SECOND, 501 * SECOND, FIX);
    assert(!r.map.nmea_ready && r.map.holdover);
}

static void noisy_fallback(void)
{
    receiver_t r = {.bias = 45000};
    const int64_t epoch = 1797766271LL * SECOND;
    discipline(&r, epoch, SECOND, PPS);
    // A long gap alone cannot justify an observation. A nine-point window
    // with 20 ms dispersion must lose to this clock even after five minutes.
    for (int i = 1; i <= 360; i++) {
        int64_t t = (i + 1) * SECOND;
        discipline(&r, epoch + i * SECOND + (i % 3 - 1) * 20000, t, SIGNAL);
        assert(r.map.holdover && r.map.utc == epoch + i * SECOND);
    }
    assert(r.map.nmea_error > r.map.hold_error && r.map.nmea_ready);
    assert(!fresh(r.map, r.map.tick + 3 * SECOND));
    assert(!strcmp(clock_source(r.map, r.map.tick), "HOLDOVER"));
    discipline(&r, epoch + 361 * SECOND, 362 * SECOND, FIX);
    assert(!r.map.nmea_ready && r.map.holdover);
}
static void packets(void)
{
    history_t h = {0};
    exchange_t x;
    uint8_t q[48] = {35}, p[48], first[48];
    mapping_t m = {.source = PPS,
                   .tick = 100,
                   .utc = 1700000000LL * SECOND,
                   .revision = 1,
                   .uncertainty = 1000};
    memcpy(q + 40, "clientTX", 8);
    assert(!reply(&h, 1, q, 47, m, 100, p, &x));
    assert(!reply(&h, 1, q, 48, m, 2000101, p, &x));
    assert(reply(&h, 1, q, 48, m, 100, first, &x));
    assert((int8_t)first[3] == NTP_PRECISION);
    assert(dispersion_us(&m, 100) == 1007);
    assert(dispersion_fixed(&m, 100) == first[11]);
    assert(dispersion_fixed(&m, 100 + SECOND) == 67);
    transmit(first, x, m.utc + 50);
    assert(first[0] == 36 && first[1] == 1 && first[11] == 66 && !memcmp(first + 12, "PPS", 4));
    assert(!memcmp(first + 24, "clientTX", 8));
    assert(!memcmp(first + 32, "\xe8\xfe\x6f\x80\0\0\0\0", 8));
    remember(&h, 1, x, 100, m.utc + 100);
    memcpy(q + 24, first + 32, 8);
    memcpy(q + 32, "clientRX", 8);
    assert(reply(&h, 2, q, 48, m, 150, p, &x) && !x.tx);
    assert(reply(&h, 1, q, 48, m, 200, p, &x) && x.tx == m.utc + 100);
    assert(!memcmp(p + 24, "clientRX", 8));
    assert(reply(&h, 1, q, 48, m, 210, p, &x) && !x.tx);
    remember(&h, 1, x, 210, m.utc + 150);
    memcpy(q + 24, p + 32, 8);
    m.revision++;
    m.utc += SECOND;
    assert(reply(&h, 1, q, 48, m, 220, p, &x) && !x.tx);
    q[0] = 27;
    assert(reply(&h, 1, q, 48, m, 230, p, &x) && !x.v4);
    q[0] = 36;
    assert(!reply(&h, 1, q, 48, m, 240, p, &x));
}
int main(void)
{
    for (int64_t t = 53687090; t < 200 * SECOND; t += 53687091) {
        uint32_t count = (uint32_t)(t * 80);
        assert(capture_us(321, 80, count, t + 321 + 12345) == t + 321);
    }
    acquisition();
    configured_uart();
    lock();
    filter();
    discontinuity();
    holdover();
    weak_holdover();
    noisy_fallback();
    packets();
    puts("FARID timing tests passed");
}
