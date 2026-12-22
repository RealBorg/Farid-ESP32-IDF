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
    if (m.source == RADIO_TIME || m.source == IP_TIME)
        return !fresh(m, now) ? "HOLDOVER" : m.source == RADIO_TIME ? "LoRa" : "NTP";
    static const char *names[] = {"WAIT", "NMEA", "NMEA SAT", "GNSS FIX", "PPS"};
    if (m.holdover || (m.source && now - m.tick > 2 * SECOND))
        return "HOLDOVER";
    return names[m.source];
}

bool fresh(mapping_t m, int64_t t)
{
    if (m.source == RADIO_TIME || m.source == IP_TIME)
        return t >= m.tick && t <= m.valid_until;
    return m.source >= SIGNAL && (!m.holdover || m.uncertainty < 100000) && t >= m.tick &&
           t - m.tick <= 2 * SECOND;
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

static double scatter(const series_t *s)
{
    int64_t center = median(s);
    series_t deviations = {0};
    for (unsigned i = 0; i < s->count; i++)
        push(&deviations, llabs(s->samples[i] - center));
    // Median absolute deviation scaled to Gaussian standard deviation.
    return fmax(sqrt(TICK_VAR), MAD_TO_SIGMA * median(&deviations));
}

void calibrate(receiver_t *r, int us, int64_t tick)
{
    push(&r->latency, us);
    r->delay = median(&r->latency);
    r->delay_sigma = scatter(&r->latency);
    r->cal_tick = tick;
}

// For adjacent averages of a random-walking frequency, E[(v2-v1)^2]
// = q*(T1+T2)/3 + R*(1/T1² + (1/T1+1/T2)² + 1/T2²).
// Remove phase measurement noise. Longer intervals resolve smaller walks.
// Keep accumulated evidence across locks, never difference across a gap.
static double observe_walk(receiver_t *r, int64_t tick, int64_t offset, bool restart)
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
            double slope = (offset - b->offset) / span;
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
    double noise = first->count ? fmax(TICK_VAR, first->sum / first->jitter) : TICK_VAR;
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

// Keep fractional phase and the complete prediction covariance, even if
// only frequency is corrected. No update may overwrite the PPS checkpoint.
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

static int64_t fitted(const clock_fit_t *f)
{
    return f->origin + llround(f->phase);
}

void clock_publish(mapping_t *m, const clock_fit_t *f, int64_t prior_ns, int32_t prior_ppb)
{
    int64_t phase = llround(f->phase);
    m->tick = f->tick;
    m->utc = f->tick + f->origin + phase;
    m->fraction_ns = lround((f->phase - phase) * 1000);
    m->ppb = lround(f->rate * 1000);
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
    mapping_t *m = &r->map;
    clock_fit_t *p = &r->pps;
    int64_t edge = r->paired == r->gga_edge && r->paired && tick == r->gga_tick ? r->paired : tick;
    int64_t offset = edge == tick ? raw : r->paired_epoch * SECOND - edge;
    double rate = p->tick ? p->rate : r->initial_ppm;
    double var = p->tick ? p->yy + r->walk * (edge - p->tick) / 1e6 : square(RATE_LIMIT / 3);
    if (reset) {
        record_step(m, tick,
                    offset + tick + llround((tick - edge) * rate / 1e6) - utc_at(*m, tick));
        p->tick = 0;
        r->serial_mode = WAITING;
    }
    // Use pulse-to-pulse increments for stability, independent of GGA lag.
    double noise = observe_walk(r, edge, offset, reset);
    observe(p, edge, offset, noise, r->walk, rate, var);
    r->live = *p;
    predict(&r->live, tick, r->walk);
    r->live.xx += TICK_VAR + r->alignment_variance;
    m->walk = r->walk;
    m->pps_tick = edge;
    m->pps_sigma = bound(sqrt(noise));
    m->holdover = m->nmea_ready = false;
    m->nmea_bias = m->hold_error = m->nmea_error = 0;
    m->serial_rate_sigma = 0;
}

static void serial_reset(receiver_t *r, source_t src)
{
    r->serial_mode = src;
    r->serial.tick = 0;
    r->jitter = (series_t){0};
    r->offsets = (series_t){0};
    r->bias_variance = square(r->bias / 3.);
    r->map.nmea_bias = 0;
    r->map.serial_rate_sigma = 0;
    r->map.nmea_sigma = 0;
}

// A second difference cancels constant phase and rate. Its variance is
// six times the independent timestamp variance for equally spaced samples.
static double serial_noise(receiver_t *r, int64_t raw, int64_t detrended)
{
    int64_t delta = raw - r->prev_offset;
    if (r->offsets.count >= 2)
        push(&r->jitter, llabs(delta - r->prev_delta));
    r->prev_delta = delta;
    r->prev_offset = raw;
    push(&r->offsets, detrended);
    if (!r->jitter.count)
        return fmax(TICK_VAR, r->cal_tick ? square(r->delay_sigma) : r->bias_variance);
    return fmax(TICK_VAR, square(MAD_TO_SIGMA * median(&r->jitter)) / 6);
}

static void fallback(receiver_t *r, int64_t tick, int64_t raw, source_t src)
{
    mapping_t *m = &r->map;
    clock_fit_t *live = &r->live, *f = &r->serial;
    predict(live, tick, r->walk);
    m->holdover = true;
    m->hold_error = bound(3 * sqrt(live->xx));
    m->oscillator_rate_sigma = sigma_ppb(live->yy);
    if (src == COARSE)
        return;

    int64_t slope = rate_adjustment(tick - m->pps_tick, lround(r->pps.rate * 1000));
    double noise = serial_noise(r, raw, raw - slope);
    m->nmea_sigma = bound(sqrt(noise));
    // Prior for the serial path while the independent fit is warming up.
    if (llabs(raw - fitted(live)) <= EPOCH_GATE)
        m->nmea_error = bound(3 * sqrt(r->bias_variance + square(r->delay_sigma) + noise));
    if (r->offsets.count < SERIAL_SAMPLES)
        return;
    int64_t center = median(&r->offsets) + slope;
    double spread = scatter(&r->offsets);
    int64_t prediction = fitted(live);
    if (llabs(raw - center) > 3 * fmax(spread, sqrt(noise)) ||
        llabs(center - prediction) > EPOCH_GATE)
        return;

    bool have_slope = f->tick != 0;
    if (!have_slope) {
        // Gaussian sample median variance is approximately pi*sigma²/(2n).
        // The projection error shared by all observations cannot average away.
        double elapsed = (tick - r->pps.tick) / 1e6;
        double v = phase_var(r->pps.xx, r->pps.xy, r->pps.yy, r->walk, elapsed) +
                   r->alignment_variance + TICK_VAR +
                   MEDIAN_VARIANCE_FACTOR * square(spread) / r->offsets.count;
        int64_t shift = center - fitted(&r->pps) - slope - r->calibration;
        if (v < r->bias_variance && llabs(shift) < EPOCH_GATE) {
            m->nmea_bias = shift;
            r->bias_variance = v;
        }
    }
    // Give the independent serial slope a diffuse prior (one second per
    // second). Otherwise the oscillator prior itself could win the comparison.
    observe(f, tick, raw, noise, r->walk, r->initial_ppm, square(SECOND));
    // Keep uncertainty in absolute delay separate from independent timestamp
    // scatter. The former is a common offset, so it cancels in frequency.
    double shared = r->bias_variance + square(r->delay_sigma);
    double phase_var_nmea = shared + noise + f->xx;
    m->nmea_ready = true;
    m->serial_rate_sigma = sigma_ppb(f->yy);
    m->nmea_residual = fitted(f) - m->nmea_bias - prediction;
    m->nmea_error = bound(3 * sqrt(phase_var_nmea));
    if (llabs(m->nmea_residual) > EPOCH_GATE)
        return;

    bool phase = m->nmea_error < m->hold_error;
    bool rate =
        m->serial_rate_sigma < m->oscillator_rate_sigma && have_slope && fabs(f->rate) < RATE_LIMIT;
    if (phase) {
        // Bounded phase slew. Include the unapplied residual in dispersion.
        double limit = RATE_LIMIT * (tick - m->tick) / 1e6;
        double shift = (f->origin - live->origin) + f->phase - live->phase - m->nmea_bias;
        double move = fmax(-limit, fmin(limit, shift));
        live->phase += move;
        live->xx = fmin(live->xx, square(sqrt(phase_var_nmea) + fabs(shift - move) / 3));
        m->holdover = false;
    }
    if (rate) {
        live->rate = f->rate;
        live->yy = f->yy;
        m->serial_rate = true;
    }
    if (phase && rate)
        live->xy = f->xy;
    else if (rate || phase)
        // The cross-correlation between different fits is unknown. Keeping
        // the Cauchy bound avoids claiming fresh independent rates every second.
        live->xy = sqrt(live->xx * live->yy);
}

void discipline(receiver_t *r, int64_t utc, int64_t tick, source_t src)
{
    mapping_t *m = &r->map;
    if (m->source && tick <= m->tick)
        return;
    int64_t prior_ns = m->source ? utc_ns_at(m, tick) : 0;
    int64_t raw = utc - tick;
    bool step = !m->source || llabs(utc - utc_at(*m, tick)) > EPOCH_GATE;
    m->serial_rate = false;
    if (src == PPS) {
        lock_pps(r, tick, raw, step || m->source != PPS || tick - m->tick > 2500000);
    } else {
        if (src != r->serial_mode || tick - r->serial_tick > 2500000 || (step && !m->pps_tick))
            serial_reset(r, src);
        r->serial_tick = tick;
        m->nmea_ready = false;
        m->nmea_error = 0;
        if (m->pps_tick) {
            fallback(r, tick, raw, src);
        } else {
            if (step)
                record_step(m, tick, utc - utc_at(*m, tick));
            double noise = serial_noise(r, raw, raw);
            m->nmea_sigma = bound(sqrt(noise));
            observe(&r->serial, tick, raw, noise, 0, r->initial_ppm, square(RATE_LIMIT / 3));
            r->live = r->serial;
            r->live.xx += r->bias_variance;
            m->nmea_error = bound(3 * sqrt(r->bias_variance + noise));
        }
    }
    clock_publish(m, &r->live, prior_ns, m->ppb);
    if (src == PPS)
        m->oscillator_rate_sigma = m->rate_sigma_ppb;
    m->source = src;
    m->raw = raw;
    m->calibrated = r->cal_tick != 0;
    m->latency = lround(r->delay);
    m->wire = r->wire;
    if (!m->holdover)
        m->reference_utc = m->utc;
}
