#include "timing.h"
#include <math.h>
#include <stdlib.h>

// Resolve a wrapping 32-bit capture against the nearest monotonic epoch.
// The caller drains the queue well within half a counter period.
int64_t capture_us(int64_t origin, uint32_t per_us, uint32_t count, int64_t now)
{
    uint32_t expected = (uint32_t)(now - origin) * per_us;
    int64_t delta = (int32_t)(count - expected);
    return now + llround((double)delta / per_us);
}

static int64_t rate_adjustment(int64_t d, int32_t ppb)
{
    return d / 1000000000 * ppb + d % 1000000000 * ppb / 1000000000;
}

int64_t utc_at(mapping_t m, int64_t tick)
{
    int64_t d = tick - m.tick;
    return m.utc + d + rate_adjustment(d, m.ppb);
}
const char *clock_source(mapping_t m, int64_t now)
{
    if (m.holdover)
        return "HOLDOVER";
    if (m.source == RADIO_TIME || m.source == IP_TIME)
        return !fresh(m, now) ? "HOLDOVER" : m.source == RADIO_TIME ? "LoRa" : "NTP";
    static const char *names[] = {"WAIT", "NMEA_RTC", "NMEA_SAT", "NMEA_2D", "NMEA_3D", "NMEA_PPS"};
    if (m.pps_invalid || (m.source && now - m.tick > 2 * SECOND) ||
        (m.source >= SIGNAL && m.source < PPS && !m.satellite))
        return "HOLDOVER";
    return names[m.source];
}

bool fresh(mapping_t m, int64_t t)
{
    if (m.holdover)
        return false;
    if (m.source == RADIO_TIME || m.source == IP_TIME)
        return t >= m.tick && t <= m.valid_until;
    return !m.pps_invalid && (m.source == PPS || (m.source >= SIGNAL && m.satellite)) &&
           t >= m.tick && t - m.tick <= 2 * SECOND;
}

// Quantization variance of a timestamp with one-microsecond resolution.
// Compare at published precision so ties cannot flip clock sources.
#define TICK_VAR (1.0 / 12)
#define MAD_TO_SIGMA 1.4826022185
#define MEDIAN_VARIANCE_FACTOR 1.5707963267948966
#define RATE_LIMIT 500.0
#define EPOCH_GATE (SECOND / 4)

static int bound(double us)
{
    return (int)ceil(fmin(1e9, fmax(1, us)));
}

static double square(double x)
{
    return x * x;
}

static void push(series_t *s, int64_t v)
{
    s->samples[s->next] = v;
    s->next = (s->next + 1) % SERIAL_SAMPLES;
    if (s->count < SERIAL_SAMPLES)
        s->count++;
}

static int64_t median(const series_t *s)
{
    int64_t sorted[SERIAL_SAMPLES];
    for (unsigned i = 0; i < s->count; i++) {
        unsigned j = i;
        while (j && sorted[j - 1] > s->samples[i]) {
            sorted[j] = sorted[j - 1];
            j--;
        }
        sorted[j] = s->samples[i];
    }
    return sorted[s->count / 2];
}

void calibrate(receiver_t *r, int us, int64_t tick)
{
    push(&r->latency, us);
    r->delay = median(&r->latency);
    r->cal_tick = tick;
}

// For adjacent averages of a random-walking frequency, E[(v2-v1)^2]
// = q*(T1+T2)/3 + R*(1/T1² + (1/T1+1/T2)² + 1/T2²).
// Remove phase measurement noise. Longer intervals resolve smaller walks.
// Keep accumulated evidence across locks, never difference across a gap.
static double observe_walk(receiver_t *r, int64_t tick, int64_t offset, double tick_var, bool restart)
{
    if (restart)
        r->consecutive = 0;
    unsigned n = r->consecutive++;
    for (unsigned i = 0; i < sizeof r->scales / sizeof *r->scales; i++) {
        if (n % (1U << i))
            break;
        stability_t *b = r->scales + i;
        if (!n) {
            b->span = 0;
        } else {
            double span = (tick - b->tick) / 1e6;
            double slope = (offset - b->offset) / (1000. * span);
            if (b->span) {
                double k = (span + b->span) / 3;
                b->jitter +=
                    (square(1 / span) + square(1 / b->span) + square(1 / span + 1 / b->span));
                b->sum += square(slope - b->slope);
                b->weight += k;
                b->count++;
            }
            b->slope = slope;
            b->span = span;
        }
        b->tick = tick;
        b->offset = offset;
    }
    // The shortest interval provides an upper estimate of white edge
    // noise. Retain the largest statistically resolved excess across scales,
    // plus the sampling limit from the longest supported baseline.
    stability_t *first = r->scales;
    double noise = first->count ? fmax(tick_var, first->sum / first->jitter) : tick_var;
    double resolved = 0, limit = 0;
    for (unsigned i = 0; i < sizeof r->scales / sizeof *r->scales; i++) {
        stability_t *b = r->scales + i;
        if (!b->count || (i && b->count < 2))
            break;
        double white = noise * b->jitter;
        double sampling = white * sqrt(2. / b->count);
        limit = sampling / b->weight;
        if (b->sum > white + 3 * sampling)
            resolved = fmax(resolved, (b->sum - white) / b->weight);
    }
    // Until the first complete triple, use the resolution of one nominal
    // one-second PPS interval. Zero observed intervals do not mean zero drift.
    r->walk = first->count ? fmax(limit, resolved) : 9 * noise;
    return noise;
}

// Propagate oscillator covariance. q is ppm²/s, t in seconds.
static double phase_var(double xx, double xy, double yy, double q, double t)
{
    return xx + t * (2 * xy + t * (yy + q * t / 3));
}

// Project a copy of the edge fit without moving its observation anchor.
static void predict(clock_fit_t *f, int64_t tick, double q)
{
    double t = (tick - f->tick) / 1e6;
    f->phase += f->rate * t;
    f->xx = phase_var(f->xx, f->xy, f->yy, q, t);
    f->xy += t * (f->yy + q * t / 2);
    f->yy += q * t;
    f->tick = tick;
}

// Keep Unix time out of floating point. A constant serial path delay is
// indistinguishable from phase and deliberately excluded from rate noise.
void clock_observe(clock_fit_t *f, int64_t tick, int64_t offset, double fraction_us, double noise,
                   double q, double seed, double seed_var)
{
    if (!f->tick) {
        *f = (clock_fit_t){.tick = tick,
                           .origin = offset,
                           .phase = fraction_us,
                           .rate = seed,
                           .xx = noise,
                           .yy = seed_var};
        return;
    }
    double t = (tick - f->tick) / 1e6;
    double prev_xx = f->xx, prev_xy = f->xy;
    double xx = phase_var(f->xx, f->xy, f->yy, q, t);
    double xy = f->xy + t * (f->yy + q * t / 2);
    double prev_yy = f->yy;
    double innovation = (offset - f->origin) + fraction_us - (f->phase + f->rate * t);
    double sum = xx + noise;
    f->phase = fraction_us - noise * innovation / sum;
    f->origin = offset;
    f->tick = tick;
    f->rate = fmax(-RATE_LIMIT, fmin(RATE_LIMIT, f->rate + xy * innovation / sum));
    f->xx = xx * noise / sum;
    f->xy = xy * noise / sum;
    // Joseph form avoids subtracting two almost equal variances after
    // the first observation of a slope with a diffuse prior.
    double k = xy / sum;
    f->yy = fmax(0, square(1 - k * t) * prev_yy + square(k) * (prev_xx + noise) -
                        2 * k * (1 - k * t) * prev_xy + q * t * (1 - k * t + square(k * t) / 3));
}

// A phase discontinuity is not a frequency observation. Re-anchor the
// phase and retain the frequency estimate and its propagated covariance.
void clock_rephase(clock_fit_t *f, int64_t tick, int64_t offset, double fraction_us,
                   double noise, double q)
{
    double dt = fmax(0, (tick - f->tick) / 1e6);
    *f = (clock_fit_t){.tick = tick, .origin = offset, .phase = fraction_us,
                       .rate = f->rate, .xx = noise, .yy = f->yy + q * dt};
}

mapping_t standby_clock(mapping_t m, int64_t before, int64_t after, unsigned rtc_error_ppm)
{
    if (!m.source || before < m.tick || after < before)
        return (mapping_t){0};
    int64_t ns = utc_ns_at(&m, before);
    double slept = (after - before) / 1e6;
    m.uncertainty = bound(dispersion_us(&m, before) + (double)rtc_error_ppm * slept);
    m.utc = (ns + 500) / 1000 + after - before;
    m.fraction_ns = ns - ((ns + 500) / 1000) * 1000;
    m.tick = after;
    m.holdover = true;
    m.satellite = false;
    m.pps_invalid = true;
    m.pps_tick = m.valid_until = 0;
    m.nmea_error = 0;
    // Phase uncertainty is re-anchored, frequency uncertainty is retained.
    m.phase_var = square(m.uncertainty / 3.);
    m.phase_rate_cov = 0;
    m.phase_sigma = bound(sqrt(m.phase_var));
    m.leap = 0;
    m.revision++;
    return m;
}

static void observe(clock_fit_t *f, int64_t tick, int64_t offset, double noise, double q,
                    double seed, double seed_var)
{
    clock_observe(f, tick, offset, 0, noise, q, seed, seed_var);
}

// Keep the large integer epoch separate from the fractional filter phase.
int64_t utc_ns_at(const mapping_t *m, int64_t tick)
{
    int64_t dt = tick - m->tick;
    return (m->utc + dt) * 1000 + m->fraction_ns + dt / SECOND * m->ppb +
           dt % SECOND * m->ppb / SECOND;
}

double predicted_sigma_us(const mapping_t *m, int64_t tick)
{
    double t = fmax(0, (tick - m->tick) / 1e6);
    return sqrt(fmax(0, phase_var(m->phase_var, m->phase_rate_cov, m->rate_var, m->walk, t)));
}

static uint32_t sigma_ppb(double var)
{
    return bound(1000 * sqrt(var));
}

void clock_publish(mapping_t *m, const clock_fit_t *f, int64_t prior_ns, int32_t prior_ppb)
{
    int64_t phase = llround(f->phase);
    m->tick = f->tick;
    m->utc = f->tick + f->origin + phase;
    m->fraction_ns = lround((f->phase - phase) * 1000);
    m->fit_ppb = f->rate * 1000;
    m->ppb = lround(m->fit_ppb);
    m->phase_var = f->xx;
    m->phase_rate_cov = f->xy;
    m->rate_var = f->yy;
    m->phase_sigma = bound(sqrt(f->xx));
    m->rate_sigma_ppb = sigma_ppb(f->yy);
    m->uncertainty = bound(3 * sqrt(f->xx));
    if (prior_ns) {
        m->phase_correction_ns = utc_ns_at(m, m->tick) - prior_ns;
        m->frequency_adjustment_ppb = m->ppb - prior_ppb;
    }
    m->samples++;
}

static void record_step(mapping_t *m, int64_t tick, int64_t error)
{
    m->step = m->source ? error : 0;
    m->step_tick = m->source ? tick : 0;
    m->revision++;
}

static void lock_pps(receiver_t *r, int64_t tick, int64_t raw, bool reset)
{
    mapping_t *m = &r->pulse_map;
    clock_fit_t *p = &r->pps;
    int64_t edge = r->paired == r->gga_edge && r->paired && tick == r->gga_tick ? r->paired : tick;
    int64_t offset = edge == tick ? raw : r->paired_epoch * SECOND - edge;
    int64_t fraction_ns = edge != tick && r->paired_ns ? edge * 1000 - r->paired_ns : 0;
    double tick_var = r->capture_quantum_ns ? square(r->capture_quantum_ns / 1000.) / 12 : TICK_VAR;
    if (edge <= p->tick)
        return;
    double rate = p->tick ? p->rate : r->initial_ppm;
    double var = p->tick ? p->yy + r->walk * (edge - p->tick) / 1e6 : square(RATE_LIMIT / 3);
    int64_t prior = m->source ? utc_ns_at(m, tick) : 0;
    if (reset) {
        record_step(m, tick,
                    offset + tick + llround((tick - edge) * rate / 1e6) - utc_at(*m, tick));
        p->tick = 0;
    }
    // Estimate oscillator wander from precise edges only. Including weak
    // fixes here would turn receiver phase noise into persistent drift.
    double input = r->pps_input_ns / 1000.;
    double noise = tick_var;
    if (input <= 1)
        noise = observe_walk(r, edge, offset * 1000 + fraction_ns, tick_var, reset);
    else {
        r->consecutive = 0;
        if (!r->walk)
            r->walk = 9 * TICK_VAR;
    }
    noise += square(input);
    clock_observe(p, edge, offset, fraction_ns / 1000., noise, r->walk, rate, var);
    // Publish at GGA time for track association. Keep the fit at the edge.
    clock_fit_t projected = *p;
    predict(&projected, tick, r->walk);
    projected.xx += TICK_VAR + r->alignment_variance;
    clock_publish(m, &projected, prior, m->ppb);
    m->pps_input_ns = r->pps_input_ns;
    m->pps_invalid = false;
    m->holdover = false;
    // The classification may include persistent time bias. Do not let
    // repeated weak observations average away the advertised error floor.
    if (m->uncertainty < 3 * input)
        m->uncertainty = bound(3 * input);
    m->walk = r->walk;
    m->pps_tick = edge;
    m->pps_sigma = bound(sqrt(noise));
    m->calibrated = r->cal_tick != 0 && input <= 1;
    m->latency = lround(r->delay);
}

// Serial delay contributes phase bias, but a constant delay cancels in
// frequency. Use a constant-rate Kalman fit over the whole observation
// span. Keep only the last nine observations for the current phase.
static void serial_sample(receiver_t *r, serial_clock_t *s, int64_t tick, int64_t raw, bool reset)
{
    mapping_t *m = &s->map;
    int64_t prior = m->source ? utc_ns_at(m, tick) : 0;
    if (reset) {
        record_step(m, tick, raw + tick - utc_at(*m, tick));
        if (s->fit.tick)
            clock_rephase(&s->fit, tick, raw, 0, fmax(square(r->bias / 3.), 1e6), 0);
        s->start = tick;
        m->samples = 0;
    }
    if (reset || tick - m->tick > 2500000) {
        s->offsets = s->ticks = s->jitter = (series_t){0};
        s->prev_offset = raw;
    }
    // A second difference cancels constant phase and rate. Its variance
    // is six times the independent timestamp variance at equal spacing.
    int64_t delta = raw - s->prev_offset;
    if (s->offsets.count >= 2)
        push(&s->jitter, llabs(delta - s->prev_delta));
    s->prev_delta = delta;
    s->prev_offset = raw;
    push(&s->offsets, raw);
    push(&s->ticks, tick);
    double bias = square(r->bias / 3.);
    double noise = s->jitter.count ? square(MAD_TO_SIGMA * median(&s->jitter)) / 6 : bias;
    noise = fmax(TICK_VAR, noise);
    m->nmea_sigma = bound(sqrt(noise));
    // Limit the leverage of unusually quiet windows on the long-term slope.
    if (s->fit.tick != tick)
        observe(&s->fit, tick, raw, fmax(noise, 1e6), 0, 0, square(RATE_LIMIT / 3));
    clock_fit_t current = s->fit;
    series_t projected = {0};
    for (unsigned i = 0; i < s->offsets.count; i++)
        push(&projected,
             s->offsets.samples[i] + llround((tick - s->ticks.samples[i]) * current.rate / 1e6));
    current.origin = median(&projected);
    current.phase = 0;
    double span =
        (tick - s->ticks.samples[s->ticks.count < SERIAL_SAMPLES ? 0 : s->ticks.next]) / 1e6;
    current.xx =
        bias + MEDIAN_VARIANCE_FACTOR * noise / projected.count + square(span) * current.yy;
    current.xy = 0;
    clock_publish(m, &current, prior, m->ppb);
    m->baseline_us = tick - s->start;
    m->nmea_error = bound(3 * sqrt(bias + noise + square(span) * current.yy));
    m->latency = 0;
}

void discipline(receiver_t *r, int64_t utc, int64_t tick, source_t src)
{
    if (src < COARSE || src > PPS)
        return;
    mapping_t *m = src == PPS ? &r->pulse_map : &r->serial[src - COARSE].map;
    if (m->source && tick <= m->tick)
        return;
    int64_t raw = utc - tick;
    bool step = !m->source || llabs(utc - utc_at(*m, tick)) > EPOCH_GATE;
    if (src == PPS) {
        lock_pps(r, tick, raw, step || tick - m->tick > 2500000);
        if (m->tick != tick)
            return;
    } else {
        serial_sample(r, &r->serial[src - COARSE], tick, raw, step);
        m->satellite = src != COARSE;
    }
    m->source = src;
    m->raw = raw;
    m->wire = r->wire;
    m->baud = r->baud;
    m->reference_utc = m->utc;
}
