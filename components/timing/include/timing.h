#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#define SECOND 1000000LL
#define SERIAL_SAMPLES 9
typedef enum { WAITING, COARSE, SIGNAL, FIX, PPS } source_t;

// Value copy for readers. UTC is Unix time, monotonic ticks are microseconds.
typedef struct {
    int64_t utc, tick, raw, step, step_tick;
    int32_t ppb, uncertainty, wire, latency;
    uint32_t baud, revision, pairs, nmea_sigma, pps_sigma, phase_sigma, rate_sigma_ppb;
    source_t source;
    bool calibrated, holdover;
    int64_t pps_tick, reference_utc, nmea_residual;
    uint32_t hold_error, nmea_error;
    int32_t nmea_bias;
    bool nmea_ready;
} mapping_t;
typedef struct {
    double value, variance;
} filter_t;
typedef struct {
    int64_t tick, offset;
    double noise;
} sample_t;
typedef struct {
    mapping_t map;
    // Last discipline point. Observing a sentence must not restart holdover.
    mapping_t anchor;
    filter_t pps_rate;
    int64_t serial[SERIAL_SAMPLES], serial_tick;
    unsigned serial_count, serial_index;
    source_t serial_mode;
    bool bias_ready;
    int bias_error;
    filter_t phase, rate, delay;
    sample_t last[2], window;
    int64_t edge, previous, signal, paired, paired_epoch, cal_tick;
    int64_t date, date_tick, gga_tick, gga_edge;
    int tod, frac, wire, bias, baud, calibration;
    bool fixed;
    double delay_noise;
    int candidates[5], run;
    int64_t candidate_tick;
    double threshold;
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
#define NTP_PRECISION (-15)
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
