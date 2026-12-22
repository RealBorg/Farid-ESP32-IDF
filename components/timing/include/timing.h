#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#define SECOND 1000000LL
#define SERIAL_SAMPLES 9
typedef enum { WAITING, COARSE, SIGNAL, FIX, PPS, RADIO_TIME, IP_TIME } source_t;

// Value copy for readers. UTC is Unix time, monotonic ticks are microseconds.
typedef struct {
    int64_t utc, tick, raw, step, step_tick;
    int32_t ppb, uncertainty, wire, latency;
    uint32_t baud, revision, pairs, nmea_sigma, pps_sigma, phase_sigma, rate_sigma_ppb;
    source_t source;
    uint32_t upstream, root_delay; // IPv4 bytes in network order, delay in NTP 16.16
    uint8_t stratum, leap;
    int64_t valid_until;
    bool calibrated, holdover, satellite;
    int64_t pps_tick, reference_utc, nmea_residual;
    uint32_t hold_error, nmea_error, serial_rate_sigma, oscillator_rate_sigma;
    double walk;
    int32_t nmea_bias;
    bool nmea_ready, serial_rate;
} mapping_t;
// Two-state clock in us and ppm with phase/rate cross-covariance.
typedef struct {
    double phase, rate, xx, xy, yy;
    int64_t tick, origin;
} clock_fit_t;
typedef struct {
    int64_t samples[SERIAL_SAMPLES];
    unsigned count, next;
} series_t;
// Successive, adjacent PPS intervals on a dyadic time grid.
typedef struct {
    int64_t tick, offset;
    double slope, span, sum, weight, jitter;
    unsigned count;
} stability_t;
typedef struct {
    mapping_t map;
    clock_fit_t pps, serial, live;
    stability_t scales[16];
    unsigned consecutive;
    double initial_ppm, walk, alignment_variance;
    series_t latency, jitter, offsets;
    int64_t serial_tick, prev_offset, prev_delta;
    source_t serial_mode;
    double bias_variance, delay_sigma;
    double delay;
    int64_t edge, previous, signal, paired, paired_epoch, cal_tick;
    int64_t date, date_tick, gga_tick, gga_edge, processed_tick;
    int tod, frac, wire, bias, baud, calibration;
    bool fixed;
} receiver_t;
int64_t capture_us(int64_t origin, uint32_t per_us, uint32_t count, int64_t now);
int64_t utc_at(mapping_t m, int64_t tick);
const char *clock_source(mapping_t m, int64_t now);
bool fresh(mapping_t m, int64_t tick);
void discipline(receiver_t *r, int64_t utc, int64_t tick, source_t source);
void calibrate(receiver_t *r, int us, int64_t tick);
void pulse(receiver_t *r, int64_t tick);
size_t valid_nmea(const char *line, size_t len);
bool sentence(receiver_t *r, const char *line, size_t len, int64_t tick);
extern int ntp_precision;
void measure_precision(int64_t (*read_tick)(void));
const char *ntp_reference(const mapping_t *m, int64_t tick);
// UART1 is configured for one start bit, eight data bits, no parity, one stop.
static inline int64_t wire_us(size_t bytes, unsigned baud)
{
    return bytes * (1 + 8 + 0 + 1) * SECOND / baud;
}
uint32_t dispersion_fixed(const mapping_t *m, int64_t tick);
int64_t dispersion_us(const mapping_t *m, int64_t tick);
#define CLIENTS 16
typedef struct {
    uint32_t ip;
    int64_t tick, rx, tx;
} client_t;
typedef struct {
    client_t clients[CLIENTS];
    uint32_t baud, revision;
} history_t;
typedef struct {
    int64_t rx, tx;
    bool v4;
} exchange_t;
bool reply(history_t *h, uint32_t ip, const uint8_t *request, size_t len, mapping_t m, int64_t tick,
           uint8_t out[48], exchange_t *x);
void transmit(uint8_t out[48], exchange_t x, int64_t now);
void remember(history_t *h, uint32_t ip, exchange_t x, int64_t tick, int64_t sent);
