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
    assert(!fresh(r.serial[COARSE - COARSE].map, 0));
    assert(!feed(&r, "GNZDA,000000,31,02,2026", 1));
    assert(!feed(&r, "GNRMC,000000,V,,,,,,,290225,,,N", 1));
    assert(!sentence(&r, "$GPGSV,1,1,01,01,44,132,27,1*00",
                     strlen("$GPGSV,1,1,01,01,44,132,27,1*00"), 1));
    assert(feed(&r, "GNRMC,000000,V,,,,,,,010120,,,N", 1000));
    assert(feed(&r, "GNGGA,000001.000,,,,,0,00,99.9,,,,,,", 2000));
    assert(!r.serial[COARSE - COARSE].map.source);
    assert(feed(&r, "GNRMC,000001,V,,,,,,,010120,,,N", 3000));
    assert(r.serial[COARSE - COARSE].map.source == COARSE && !fresh(r.serial[COARSE - COARSE].map, 3000));
    assert(feed(&r, "GNGGA,000002.000,,,,,0,00,99.9,,,,,,", 1002000));
    assert(feed(&r, "GPGSV,1,1,01,01,44,132,27,1", 1002500));
    assert(feed(&r, "GNZDA,000002,01,01,2020", 1003000));
    assert(r.serial[SIGNAL - COARSE].map.source == SIGNAL && r.serial[SIGNAL - COARSE].map.wire == 43750);
    assert(r.serial[SIGNAL - COARSE].map.utc == 1577836802LL * SECOND + 43750);
    assert(fresh(r.serial[SIGNAL - COARSE].map, 3002000) && !fresh(r.serial[SIGNAL - COARSE].map, 3002001));
    assert(feed(&r, "GNGGA,000003.000,,,,,1,05,1.0,,,,,,", 2002000));
    assert(feed(&r, "GPGSV,1,1,01,01,44,132,,1", 2002500));
    assert(feed(&r, "GNZDA,000003,01,01,2020", 2003000));
    assert(!strcmp(ntp_reference(&r.serial[COARSE - COARSE].map, 2003000), "LCL") && r.serial[COARSE - COARSE].map.tick == 2002000);
    assert(feed(&r, "GNGGA,000019.000,,,,,0,00,99.9,,,,,,", 18002000));
    assert(feed(&r, "GNZDA,000019,01,01,2020", 18003000));
    assert(!fresh(r.serial[COARSE - COARSE].map, 18004000));
}
static void serial_classes(void)
{
    receiver_t r = {.baud = 115200, .bias = 45000};
    for (int i = 1; i <= 8; i++) {
        char line[128];
        int k = (i - 1) % 4;
        int64_t tick = i * SECOND + 20000;
        snprintf(line, sizeof line, "GNGGA,0000%02d.000,4800,N,01600,E,%d,08,1.0,12,M,,M,,", i, k >= 2);
        assert(feed(&r, line, tick));
        if (k >= 2) {
            snprintf(line, sizeof line, "GNGSA,A,%d,12,13,19,24,32,,,,,,,,2.0,1.2,1.6,1", k);
            assert(feed(&r, line, tick + 1000));
        }
        if (k)
            assert(feed(&r, "GPGSV,1,1,01,01,44,132,27,1", tick + 2000));
        snprintf(line, sizeof line, "GNZDA,0000%02d,29,02,2024", i);
        assert(feed(&r, line, tick + 3000));
        for (int j = 0; j < 4; j++) {
            mapping_t m = r.serial[j].map;
            assert(fresh(m, tick) == (j == k && k != 0));
            if (i == 8)
                assert(m.samples == 2 && m.baseline_us == 4 * SECOND);
        }
    }
}

static void configured_uart(void)
{
    receiver_t r = {.baud = 115200, .calibration = -1200};
    assert(feed(&r, "GNGGA,000002.000,,,,,0,00,99.9,,,,,,", 1002000));
    assert(feed(&r, "GNZDA,000002,01,01,2020", 1003000));
    assert(r.serial[COARSE - COARSE].map.wire == 3645);
    assert(r.serial[COARSE - COARSE].map.utc == 1577836802LL * SECOND + 3645 - 1200);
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
        assert(feed(&r, "GNGSA,A,3,12,13,19,24,32,,,,,,,,2.0,1.2,1.6,1", edge + 85000));
        snprintf(buf, sizeof buf, "GNZDA,00000%d,29,02,2024", i);
        assert(feed(&r, buf, edge + 300000));
        assert(feed(&r, buf, edge + 310000));
        assert(r.pulse_map.samples == (i < 3 ? 0 : i == 3 ? 1 : 2));
        if (i == 3)
            assert(r.pulse_map.calibrated && r.pulse_map.pairs == 3);
    }
    assert(r.pulse_map.pairs == 0 && r.pulse_map.calibrated);
    assert(llabs(utc_at(r.pulse_map, 6 * SECOND) - 1709164805LL * SECOND) < 500);
}

static bool timeutc(receiver_t *r, int sec, unsigned valid, float variance, int64_t tick)
{
    uint8_t payload[24] = {0};
    uint32_t bits;
    memcpy(&bits, &variance, sizeof bits);
    for (unsigned i = 0; i < 4; i++)
        payload[4 + i] = bits >> (8 * i);
    payload[14] = 2026 & 255;
    payload[15] = 2026 >> 8;
    payload[16] = 12;
    payload[17] = 27;
    payload[18] = 17;
    payload[19] = 9;
    payload[20] = sec;
    payload[21] = valid;
    return gnss_timeutc(r, payload, sizeof payload, tick);
}

static void timing_block(receiver_t *r, int sec, int64_t edge, bool capture)
{
    char line[128];
    if (capture)
        pulse(r, edge);
    snprintf(line, sizeof line, "GNGGA,1709%02d.000,,,,,0,00,25.5,,,,,,", sec);
    assert(feed(r, line, edge + 80000));
    snprintf(line, sizeof line, "GNRMC,1709%02d.000,V,,,,,,,271226,,,N,V", sec);
    assert(feed(r, line, edge + 100000));
}

static void timing_only(void)
{
    receiver_t r = {.baud = 115200};
    pulse(&r, SECOND);
    // NAV-TIMEUTC from the prior block may be received after its NMEA date.
    for (int i = 1; i <= 3; i++) {
        int64_t edge = (i + 1) * SECOND;
        assert(!timeutc(&r, i - 1, 7, 109.18837f, edge - 100000));
        timing_block(&r, i, edge, true);
        assert(!r.nmea_3d && r.pps_time_only);
        assert(r.pulse_map.pairs == (unsigned)i);
        assert(fresh(r.pulse_map, edge + 100000) == (i == 3));
    }
    assert(r.pulse_map.source == PPS && r.pulse_map.pps_input_ns == 35);
    assert(!fresh(r.serial[COARSE - COARSE].map, 4100000));

    // The L76K's expired leap correction (valid=3) is not valid UTC.
    assert(timeutc(&r, 3, 3, 109.18837f, 4200000));
    assert(!fresh(r.pulse_map, 4200000) && !r.pulse_map.pairs);
    timing_block(&r, 4, 5 * SECOND, true);
    assert(!r.pulse_map.pairs);
    assert(!timeutc(&r, 5, 7, 0, 6 * SECOND));
    timing_block(&r, 5, 6 * SECOND, true);
    assert(!r.pulse_map.pairs); // zero variance is unavailable, not perfect

    // A valid but contradictory calendar label cannot date pulses.
    assert(!timeutc(&r, 0, 7, 109.18837f, 7 * SECOND));
    timing_block(&r, 6, 7 * SECOND, true);
    assert(!r.pulse_map.pairs);
    assert(!timeutc(&r, 7, 7, 109.18837f, 8 * SECOND - 100000));
    timing_block(&r, 7, 8 * SECOND, true);
    assert(r.pulse_map.pairs == 1);
    timing_block(&r, 8, 9 * SECOND, true);
    assert(r.pulse_map.pairs == 2);
    // After 2.5 s without a fresh report, do not acquire a clock.
    timing_block(&r, 10, 11 * SECOND, true);
    assert(!r.pulse_map.pairs && !fresh(r.pulse_map, 11100000));

    for (int i = 11; i <= 14; i++) {
        int64_t edge = (i + 1) * SECOND;
        assert(!timeutc(&r, i, 7, 109.18837f, edge - 10000));
        timing_block(&r, i, edge, true);
    }
    assert(fresh(r.pulse_map, 15100000) && r.pulse_map.pairs == 3);
    timing_block(&r, 15, 16 * SECOND, false);
    assert(!fresh(r.pulse_map, 16100000) && !r.pulse_map.pairs);
}

static void concurrent(void)
{
    receiver_t r = {.bias = 45000, .baud = 115200};
    for (int i = 1; i <= 30; i++) {
        int64_t edge = i * SECOND;
        if (i < 10 || i >= 20)
            pulse(&r, edge);
        char buf[128];
        snprintf(buf, sizeof buf, "GNGGA,0000%02d.000,4800,N,01600,E,1,08,1.0,12,M,,M,,", i);
        assert(feed(&r, buf, edge + 80000));
        assert(feed(&r, "GNGSA,A,3,12,13,19,24,32,,,,,,,,2.0,1.2,1.6,1", edge + 85000));
        assert(feed(&r, "GPGSV,1,1,01,01,44,132,27,1", edge + 90000));
        snprintf(buf, sizeof buf, "GNZDA,0000%02d,29,02,2024", i);
        assert(feed(&r, buf, edge + 100000));
        assert(feed(&r, buf, edge + 110000));
        assert(r.serial[FIX - COARSE].map.samples == (unsigned)i && r.serial[FIX - COARSE].map.baseline_us == (i - 1) * SECOND);
        assert(r.serial[FIX - COARSE].map.latency == 0 && r.serial[FIX - COARSE].map.source == FIX);
        if (i == 16)
            assert(!fresh(r.pulse_map, edge) && fresh(r.serial[FIX - COARSE].map, edge + 100000));
    }
    assert(r.pulse_map.revision == 2 && r.serial[FIX - COARSE].map.revision == 1);
    assert(r.pulse_map.latency > 70000 && r.serial[FIX - COARSE].map.utc - r.pulse_map.utc < -70000);
}
static void quality(void)
{
    receiver_t r = {.bias = 45000, .baud = 115200};
    pulse(&r, SECOND);
    for (int i = 1; i <= 9; i++) {
        int64_t edge = (i + 1) * SECOND;
        pulse(&r, edge);
        char buf[128];
        snprintf(buf, sizeof buf, "GNGGA,00000%d.000,4800,N,01600,E,%d,08,1.0,12,M,,M,,", i,
                 i >= 4 && i <= 6);
        assert(feed(&r, buf, edge + 80000));
        if (i == 4 || i == 6)
            assert(feed(&r, "GNGSA,A,2,12,13,19,24,32,,,,,,,,2.0,1.2,1.6,1", edge + 82000));
        if (i == 5)
            assert(feed(&r, "GNGSA,A,3,12,13,19,24,32,,,,,,,,2.0,1.2,1.6,1", edge + 82000));
        if (i != 8)
            assert(feed(&r, "GPGSV,1,1,01,01,44,132,27,1", edge + 85000));
        snprintf(buf, sizeof buf, "GNZDA,00000%d,29,02,2024", i);
        assert(feed(&r, buf, edge + 90000));
        assert(!r.pulse_map.samples); // only one isolated 3D observation
    }
    assert(r.serial[COARSE-COARSE].map.samples == 1);
    assert(r.serial[SIGNAL-COARSE].map.samples == 5);
    assert(r.serial[FIX2-COARSE].map.samples == 2);
    assert(r.serial[FIX-COARSE].map.samples == 1);
    assert(!fresh(r.serial[FIX-COARSE].map, 10*SECOND));
    // A weak pulse has much less influence on phase than a strong one.
    receiver_t a = {.pps_input_ns = 10}, b;
    for (int i = 1; i <= 10; i++)
        discipline(&a, 1700000000LL * SECOND + i * SECOND, i * SECOND, PPS);
    b = a;
    b.pps_input_ns = 10000000;
    discipline(&a, 1700000011LL * SECOND + 100, 11 * SECOND, PPS);
    discipline(&b, 1700000011LL * SECOND + 100, 11 * SECOND, PPS);
    assert(llabs(b.pulse_map.phase_correction_ns) < llabs(a.pulse_map.phase_correction_ns));
}
static void filter(void)
{
    receiver_t r = {.bias = 45000};
    for (int i = 1; i <= 1800; i++) {
        discipline(&r, (1700000000LL + i) * SECOND + i * 12, i * SECOND, SIGNAL);
        if (i == 1)
            assert(r.serial[SIGNAL - COARSE].map.uncertainty >= 45000);
    }
    assert(abs(r.serial[SIGNAL - COARSE].map.ppb - 12000) < 1000);
    assert(r.serial[SIGNAL - COARSE].map.uncertainty >= 45000 && r.serial[SIGNAL - COARSE].map.uncertainty < 46000);
    for (int i = 1; i <= 100; i++)
        calibrate(&r, 30000, i * SECOND);
    calibrate(&r, -50000, 101 * SECOND);
    assert(r.delay == 30000);
    for (int i = 102; i < 107; i++)
        calibrate(&r, 10000, i * SECOND);
    assert(r.delay == 10000);
}
static void discontinuity(void)
{
    receiver_t r = {.bias = 45000};
    int64_t start = 1797766271LL * SECOND;
    discipline(&r, start - 938817, SECOND, SIGNAL);
    discipline(&r, start + SECOND, 2 * SECOND, SIGNAL);
    assert(r.serial[SIGNAL - COARSE].map.step == 938817 && r.serial[SIGNAL - COARSE].map.revision == 2);
    discipline(&r, start + 2 * SECOND, 3 * SECOND, SIGNAL);
    assert(r.serial[SIGNAL - COARSE].map.step_tick == 2 * SECOND && r.serial[SIGNAL - COARSE].map.step == 938817);
    assert(utc_at(r.serial[SIGNAL - COARSE].map, 3 * SECOND) == start + 2 * SECOND);
}

static void independent(void)
{
    receiver_t r = {.bias = 45000}, reference = {.bias = 45000};
    int64_t epoch = 1700000000LL * SECOND;
    // 90 days of hourly observations. The serial phase bias and changes
    // between signal and fix must not leak into either frequency estimate.
    for (int i = 0; i <= 2160; i++) {
        int64_t tick = (1 + 3600LL * i) * SECOND;
        int64_t serial = epoch + tick + 12LL * i * 3600 + ((i % 3) - 1) * 1200;
        discipline(&r, serial - 30000, tick, SIGNAL);
        discipline(&reference, serial, tick, SIGNAL);
        if (i < 30)
            discipline(&r, epoch + tick + 5LL * i * 3600, tick, PPS);
        assert(r.serial[SIGNAL - COARSE].map.ppb == reference.serial[SIGNAL - COARSE].map.ppb);
        assert(r.serial[SIGNAL - COARSE].map.utc == reference.serial[SIGNAL - COARSE].map.utc - 30000);
    }
    assert(r.serial[SIGNAL - COARSE].map.samples == 2161 && r.serial[SIGNAL - COARSE].map.baseline_us == 90LL * 86400 * SECOND);
    assert(abs(r.serial[SIGNAL - COARSE].map.ppb - 12000) <= 1 && r.serial[SIGNAL - COARSE].map.rate_sigma_ppb <= 2);
    assert(r.serial[SIGNAL - COARSE].map.uncertainty >= 45000 && r.pulse_map.samples == 30);
    assert(r.pulse_map.pps_tick == (1 + 3600LL * 29) * SECOND);
    mapping_t last = r.serial[SIGNAL - COARSE].map;
    discipline(&r, epoch + last.tick + SECOND, last.tick + SECOND, PPS);
    assert(!memcmp(&last, &r.serial[SIGNAL - COARSE].map, sizeof last));
    discipline(&r, last.utc + 2 * SECOND, last.tick + SECOND, SIGNAL);
    assert(r.serial[SIGNAL - COARSE].map.samples == 1 && r.serial[SIGNAL - COARSE].map.baseline_us == 0);
}
static receiver_t training(bool variable)
{
    receiver_t r = {.bias = 45000};
    double elapsed = 0, rate = 12;
    for (int i = 1; i <= 900; i++) {
        if (variable)
            rate += sin(i * .1) * 0.01;
        elapsed += rate;
        discipline(&r, (1700000000LL + i) * SECOND + llround(elapsed), i * SECOND, PPS);
    }
    return r;
}

static void adaptive(void)
{
    receiver_t calm = training(false), variable = training(true);
    assert(variable.walk > calm.walk && calm.walk > 0);

    mapping_t anchor = calm.pulse_map;
    double t = 1800;
    double expected =
        calm.pps.xx + 1. / 12 + 2 * t * calm.pps.xy + t * t * (calm.pps.yy + t * calm.walk / 3);
    double sigma = predicted_sigma_us(&anchor, anchor.tick + 1800 * SECOND);
    assert(fabs(sigma * sigma - expected) < 1e-6);
    for (int i = 901; i <= 2700; i++) {
        int64_t utc = (1700000000LL + i) * SECOND + 12 * i;
        discipline(&calm, utc + (i == 2700 ? 100000 : 0), i * SECOND, SIGNAL);
        discipline(&variable, utc + (i % 3 - 1) * 5000, i * SECOND, SIGNAL);
    }
    assert(calm.pulse_map.samples == 900 && calm.pulse_map.tick == anchor.tick);
    assert(calm.serial[SIGNAL - COARSE].map.nmea_sigma < variable.serial[SIGNAL - COARSE].map.nmea_sigma);
    assert(llabs(calm.serial[SIGNAL - COARSE].map.utc - utc_at(anchor, 2700 * SECOND)) < 10);
}

static void edge_timing(void)
{
    receiver_t a = {.bias = 45000}, b = {.bias = 45000, .alignment_variance = 100};
    for (int i = 1; i <= 200; i++) {
        int64_t edge = i * (SECOND - 7), utc = (1700000000LL + i) * SECOND;
        a.paired = a.gga_edge = b.paired = b.gga_edge = edge;
        a.paired_epoch = b.paired_epoch = utc / SECOND;
        a.gga_tick = edge + 20000;
        b.gga_tick = edge + 20000 + 10000 * (i % 3);
        discipline(&a, utc + a.gga_tick - edge, a.gga_tick, PPS);
        discipline(&b, utc + b.gga_tick - edge, b.gga_tick, PPS);
        assert(a.walk == b.walk && a.pulse_map.ppb == b.pulse_map.ppb);
        assert(a.pulse_map.pps_tick == edge && b.pulse_map.pps_tick == edge);
    }
    assert(abs(a.pulse_map.ppb - 7000) < 2 && b.pulse_map.uncertainty > a.pulse_map.uncertainty);
}

static void leap_and_standby(void)
{
    receiver_t r = {.baud = 115200, .bias = 45000, .capture_quantum_ns = 13};
    // A positive leap uses 23:59:60, followed by a repeated Unix second.
    const char *labels[] = {"235956", "235957", "235958", "235959", "235960",
                            "000000", "000001", "000002", "000003"};
    for (unsigned i = 0; i < sizeof labels / sizeof *labels; i++) {
        int64_t edge = (i + 1) * SECOND;
        pulse_ns(&r, edge * 1000 - 7250 * i);
        char line[128];
        snprintf(line, sizeof line, "GNGGA,%s.000,4800,N,01600,E,1,08,1.0,12,M,,M,,", labels[i]);
        assert(feed(&r, line, edge + 80000));
        assert(feed(&r, "GNGSA,A,3,12,13,19,24,32,,,,,,,,2.0,1.2,1.6,1", edge + 85000));
        snprintf(line, sizeof line, "GNZDA,%s,%s", labels[i], i < 5 ? "30,06,2024" : "01,07,2024");
        assert(feed(&r, line, edge + 100000));
        if (i == 4)
            assert(fresh(r.pulse_map, edge + 100000) && r.pulse_map.leap == 1);
        if (i == 5 || i == 6)
            assert(!fresh(r.pulse_map, edge + 100000) && r.pulse_map.pps_invalid);
        if (i >= 7)
            assert(fresh(r.pulse_map, edge + 100000) && r.pulse_map.leap == 0);
    }
    assert(r.pulse_map.pairs == 3 && r.pulse_map.revision == 2);
    assert(r.pulse_map.pps_tick == 9 * SECOND - 58);
    assert(r.paired_ns == 9 * SECOND * 1000 - 58000);
    mapping_t m = r.pulse_map;
    int64_t before = 10 * SECOND, after = before + 3600 * SECOND;
    mapping_t coast = standby_clock(m, before, after, 10000);
    assert(coast.source == PPS && coast.holdover && !fresh(coast, after));
    assert(utc_ns_at(&coast, after) == utc_ns_at(&m, before) + (after - before) * 1000);
    assert(coast.ppb == m.ppb && coast.rate_var == m.rate_var && coast.uncertainty >= 36000000);
    assert(!standby_clock((mapping_t){0}, before, after, 10000).source);
    // A phase reset must not relearn oscillator rate from scratch.
    receiver_t serial = {.bias = 45000};
    for (int i = 1; i <= 3600; i++)
        discipline(&serial, 1700000000LL * SECOND + i * (SECOND + 12), i * SECOND, SIGNAL);
    double rate = serial.serial[SIGNAL - COARSE].fit.rate;
    double var = serial.serial[SIGNAL - COARSE].fit.yy;
    discipline(&serial, 1700000000LL * SECOND + 3601 * (SECOND + 12) - SECOND,
               3601 * SECOND, SIGNAL);
    assert(serial.serial[SIGNAL - COARSE].fit.rate == rate &&
           serial.serial[SIGNAL - COARSE].fit.yy == var);
}

static int64_t fake_timer(void)
{
    static int64_t calls;
    return ++calls / 4;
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
    measure_precision(fake_timer);
    assert(ntp_precision == -20);
    assert(reply(&h, 1, q, 48, (mapping_t){0}, 100, p, &x));
    assert(p[1] == 16 && (p[0] >> 6) == 3 && !memcmp(p + 12, "LCL", 4));
    assert(reply(&h, 1, q, 48, m, 2000101, p, &x));
    assert(p[1] == 16 && !memcmp(p + 12, "LCL", 4));
    mapping_t serial = m;
    serial.source = FIX;
    serial.satellite = true;
    serial.nmea_error = 500;
    assert(reply(&h, 1, q, 48, serial, 100, p, &x));
    assert(p[1] == 1 && !memcmp(p + 12, "NMEA", 4) && p[11] == 33);
    serial.satellite = false;
    assert(reply(&h, 1, q, 48, serial, 100, p, &x));
    assert(p[1] == 16 && p[11] == 66);
    assert(reply(&h, 1, q, 48, m, 100, first, &x));
    assert((int8_t)first[3] == ntp_precision);
    assert(dispersion_us(&m, 100) == 1007);
    assert(dispersion_fixed(&m, 100) == first[11]);
    assert(dispersion_fixed(&m, 100 + SECOND) == 66);
    m.rate_sigma_ppb = 5000;
    assert(dispersion_fixed(&m, 100 + SECOND) == 67);
    m.walk = 900;
    assert(dispersion_fixed(&m, 100 + SECOND) > 67);
    m.rate_sigma_ppb = 0;
    m.walk = 0;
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
    serial_classes();
    configured_uart();
    lock();
    quality();
    timing_only();
    filter();
    discontinuity();
    concurrent();
    independent();
    adaptive();
    edge_timing();
    leap_and_standby();
    packets();
    puts("FARID timing tests passed");
}
