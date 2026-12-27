#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#define SECOND 1000000LL
#define SERIAL_SAMPLES 9
typedef enum { WAITING, COARSE, SIGNAL, FIX2, FIX, PPS, RADIO_TIME, IP_TIME } source_t;

// Value copy for readers. UTC is Unix time, monotonic ticks are microseconds.
typedef struct {
    int64_t utc, tick, raw, step, step_tick;
    int32_t ppb, uncertainty, wire, latency;
    uint32_t baud, revision, pairs, nmea_sigma, pps_sigma, phase_sigma, rate_sigma_ppb;
    source_t source;
    uint32_t upstream, root_delay; // IPv4 bytes in network order, delay in NTP 16.16
    uint8_t stratum, leap;
    int64_t valid_until;
    // Signed correction applied at the last observation, independent of epoch.
    int64_t phase_correction_ns, rx_minus_tx_ns;
    bool pps_comparison, pps_sender;
    int64_t observation_ns, event_ns; // raw UTC and local midpoint or matched edge
    int32_t applied_ns;
    int32_t frequency_adjustment_ppb;
    int16_t fraction_ns;
    double phase_var, phase_rate_cov, rate_var, fit_ppb;
    uint32_t samples;
    bool calibrated, satellite, pps_invalid, holdover;
    uint32_t pps_input_ns; // receiver-only observation sigma, before capture error
    int64_t pps_tick, reference_utc, baseline_us;
    uint32_t nmea_error;
    double walk;
} mapping_t;
// Two-state clock in us and ppm with phase/rate cross-covariance.
typedef struct {
    double phase, rate, xx, xy, yy;
    int64_t tick, origin;
} clock_fit_t;
void clock_observe(clock_fit_t *f, int64_t tick, int64_t offset, double fraction_us, double noise,
                   double q, double seed, double seed_var);
void clock_publish(mapping_t *m, const clock_fit_t *fit, int64_t prior_ns, int32_t prior_ppb);
int64_t utc_ns_at(const mapping_t *m, int64_t tick);
double predicted_sigma_us(const mapping_t *m, int64_t tick);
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
    clock_fit_t fit;
    series_t jitter, offsets, ticks;
    int64_t start, prev_offset, prev_delta, pending_tick, pending_raw;
} serial_clock_t;
typedef struct {
    serial_clock_t serial[PPS - COARSE]; // indexed by source - COARSE
    mapping_t pulse_map;
    clock_fit_t pps;
    stability_t scales[16];
    unsigned consecutive;
    double initial_ppm, walk, alignment_variance;
    series_t latency;
    double delay;
    int64_t edge, previous, signal, paired, paired_epoch, cal_tick;
    int64_t date, date_tick, gga_tick, gga_edge, processed_tick, processed_epoch;
    int64_t edge_ns, previous_ns, gga_edge_ns, paired_ns;
    int tod, date_tod, frac, wire, bias, baud, calibration;
    bool fixed, nmea_3d, pps_time_only;
    // A validated CASIC UTC solution can qualify PPS without a position fix.
    int64_t timeutc_tick, timeutc_epoch;
    uint32_t timeutc_sigma_ns;
    unsigned dimension;
    uint32_t pps_input_ns, capture_quantum_ns;
} receiver_t;
int64_t capture_us(int64_t origin, uint32_t per_us, uint32_t count, int64_t now);
int64_t utc_at(mapping_t m, int64_t tick);
const char *clock_source(mapping_t m, int64_t now);
bool fresh(mapping_t m, int64_t tick);
void discipline(receiver_t *r, int64_t utc, int64_t tick, source_t source);
void calibrate(receiver_t *r, int us, int64_t tick);
void pulse(receiver_t *r, int64_t tick);
void pulse_ns(receiver_t *r, int64_t ns);
// RTC elapsed time is not measured by the calibrated running oscillator.
mapping_t standby_clock(mapping_t m, int64_t before, int64_t after, unsigned rtc_error_ppm);
void clock_rephase(clock_fit_t *f, int64_t tick, int64_t offset, double fraction_us,
                   double noise, double q);
size_t valid_nmea(const char *line, size_t len);
unsigned nmea_fields(const char *line, size_t len, char buf[251], const char *fields[32]);
bool sentence(receiver_t *r, const char *line, size_t len, int64_t tick);
// Ingest a checksum-verified NAV-TIMEUTC payload, or NULL to invalidate it.
// Returns true if an already qualified/pairing timing-only PPS was withdrawn.
bool gnss_timeutc(receiver_t *r, const uint8_t *payload, size_t len, int64_t tick);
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
