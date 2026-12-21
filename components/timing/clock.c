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
    static const char *names[] = {"WAIT", "NMEA", "NMEA SAT", "GNSS FIX", "PPS"};
    if (m.holdover || (m.source && now - m.tick > 2 * SECOND))
        return "HOLDOVER";
    return names[m.source];
}

bool fresh(mapping_t m, int64_t t)
{
    return m.source >= SIGNAL && (!m.holdover || m.uncertainty < 100000) && t >= m.tick &&
           t - m.tick <= 2 * SECOND;
}

static void update(filter_t *f, double z, double noise)
{
    double sum = f->variance + noise;
    f->value += (z - f->value) * (f->variance / sum);
    f->variance *= noise / sum;
}

// Learn the excess GGA delay beyond serialization. A run of consistent
// deviations can supersede an old estimate even if individual points fail gating.
void calibrate(receiver_t *r, int us, int64_t tick)
{
    filter_t *f = &r->delay;
    if (!r->cal_tick) {
        *f = (filter_t){us, 64e6};
        r->delay_noise = 64e6;
    } else {
        double e = us - f->value, s = sqrt(r->delay_noise);
        if (r->run &&
            (tick - r->candidate_tick > 2500000 || e * (r->candidates[0] - f->value) <= 0))
            r->run = 0;
        if (!r->run)
            r->threshold = fmax(4000, 1.5 * s);
        if (fabs(e) > r->threshold) {
            r->candidates[r->run++] = us;
            r->candidate_tick = tick;
        } else
            r->run = 0;
        bool changed = false;
        if (r->run == 5) {
            for (int i = 1; i < 5; i++)
                for (int j = i; j > 0 && r->candidates[j] < r->candidates[j - 1]; j--) {
                    int a = r->candidates[j];
                    r->candidates[j] = r->candidates[j - 1];
                    r->candidates[j - 1] = a;
                }
            int median = r->candidates[2];
            r->run = 0;
            if (fabs(median - f->value) > 1.3 * r->threshold) {
                *f = (filter_t){median, fmax(r->delay_noise, 64e6) / 5};
                changed = true;
            }
        }
        if (!changed) {
            if (fabs(e) > fmax(5000, 3 * s))
                return;
            f->variance += (tick - r->cal_tick) * 0.01 + (r->run >= 2 ? r->delay_noise / 16 : 0);
            update(f, us, r->delay_noise);
            r->delay_noise = fmax(1, (7 * r->delay_noise + e * e) / 8);
        }
    }
    r->cal_tick = tick;
}

// Frequency is ppm (us/s). q is the assumed random walk variance in ppm²/s.
// Integrating the walk gives phase variance q*t³/3, not q*t³.
#define RATE_WALK 0.0004
#define MIN_HOLD_SECONDS 300
#define SERIAL_FLOOR_US 15000

static int bound_us(double us)
{
    return (int)ceil(fmin(1e9, fmax(1, us)));
}

static double coast_error(const mapping_t *a, double seconds)
{
    double rate = a->rate_sigma_ppb / 1000.;
    return a->uncertainty + 3 * seconds * sqrt(rate * rate + RATE_WALK * seconds / 3);
}

static void learn_rate(receiver_t *r, sample_t sample, double interval, bool gated)
{
    sample_t *w = &r->window;
    if (!w->tick)
        *w = sample;
    double span = (sample.tick - w->tick) / 1e6;
    if (span < interval)
        return;
    double ppm = (sample.offset - w->offset) / span;
    double variance = fmax(.0025, (sample.noise + w->noise) / (span * span));
    if (fabs(ppm) <= 500 && (!gated || variance < r->rate.variance)) {
        update(&r->rate, ppm, variance);
        w->tick = 0;
    } else if (fabs(ppm) > 500)
        w->tick = 0;
}

// Project each observation onto the same frequency slope before taking the
// median. Keep all absolute UTC arithmetic integral, even after months of uptime.
static int64_t median9(const int64_t *v)
{
    int64_t sorted[SERIAL_SAMPLES];
    for (int i = 0; i < SERIAL_SAMPLES; i++) {
        int j = i;
        while (j && sorted[j - 1] > v[i]) {
            sorted[j] = sorted[j - 1];
            j--;
        }
        sorted[j] = v[i];
    }
    return sorted[SERIAL_SAMPLES / 2];
}

static void fallback(receiver_t *r, int64_t utc, int64_t tick, source_t src)
{
    mapping_t *m = &r->map;
    const mapping_t *a = &r->anchor;
    double age = (tick - m->pps_tick) / 1e6;
    double span = (tick - a->tick) / 1e6;
    int64_t prediction = utc_at(*a, tick);
    m->hold_error = bound_us(coast_error(a, span));
    m->utc = prediction;
    m->uncertainty = m->hold_error;
    m->holdover = true;
    m->nmea_ready = false;
    m->nmea_error = 0;
    // Reset on gaps and fix changes. PPS-calibrated GGA latency can differ
    // substantially from no-fix output latency.
    if (src != r->serial_mode || tick - r->serial_tick > 2500000) {
        r->serial_mode = src;
        r->serial_count = r->serial_index = 0;
        r->window.tick = 0;
        r->bias_ready = false;
        m->nmea_bias = 0;
    }
    r->serial_tick = tick;
    if (src == COARSE)
        return;
    // Store offsets relative to the original PPS rate, independent of any
    // subsequent serial steering. Never learn away a manual calibration.
    int64_t d = tick - m->pps_tick;
    int32_t ppb = lround(r->pps_rate.value * 1000);
    int64_t slope = rate_adjustment(d, ppb);
    int64_t offset = utc - tick - slope;
    r->serial[r->serial_index] = offset;
    r->serial_index = (r->serial_index + 1) % SERIAL_SAMPLES;
    if (r->serial_count < SERIAL_SAMPLES && ++r->serial_count < SERIAL_SAMPLES)
        return;
    int64_t median = median9(r->serial), dev[SERIAL_SAMPLES];
    for (int i = 0; i < SERIAL_SAMPLES; i++)
        dev[i] = llabs(r->serial[i] - median);
    double scatter = 1.4826 * median9(dev);
    int64_t filtered = median + tick + slope;
    int64_t residual = filtered - prediction;
    // One early comparison per uninterrupted mode, only while PPS prediction
    // is still precise. Freeze the result so drift cannot become "latency".
    if (!r->bias_ready && age <= 30 && m->hold_error < 5000 && scatter < 5000 &&
        llabs(residual - r->calibration) < 100000) {
        m->nmea_bias = residual - r->calibration;
        r->bias_error = bound_us(m->hold_error + 3 * scatter);
        r->bias_ready = true;
    }
    residual -= m->nmea_bias;
    m->nmea_residual = residual;
    m->nmea_ready = true;
    // Delay changes are systematic: more sentences cannot average them away.
    double systematic =
        r->bias_ready ? SERIAL_FLOOR_US + r->bias_error : fmax(r->bias, SERIAL_FLOOR_US);
    m->nmea_error = bound_us(systematic + 3 * scatter + 4 * sqrt(r->rate.variance));
    // Reject epoch slips and bursts with an inconsistent latest observation.
    if (age < MIN_HOLD_SECONDS || llabs(residual) > 250000 ||
        llabs(offset - median) > fmax(5000, 4 * scatter) || m->nmea_error >= m->hold_error) {
        r->window.tick = 0;
        return;
    }
    // Require a better independent rate estimate too. Include possible
    // systematic errors at BOTH endpoints in the slope uncertainty.
    sample_t z = {tick, median + slope - m->nmea_bias, pow(m->nmea_error / 3., 2)};
    learn_rate(r, z, MIN_HOLD_SECONDS, true);
    // Limit phase steering to 500 us per 1 Hz observation. Account for the
    // unapplied part of a correction without exceeding the coasting bound.
    int64_t move = residual > 500 ? 500 : residual < -500 ? -500 : residual;
    m->utc += move;
    m->uncertainty = bound_us(fmin(m->hold_error, m->nmea_error + llabs(residual - move)));
    m->reference_utc = m->utc;
    m->holdover = false;
}

void discipline(receiver_t *r, int64_t utc, int64_t tick, source_t src)
{
    mapping_t *m = &r->map;
    if (m->source && tick <= m->tick)
        return;
    bool pps = src == PPS;
    bool entering = pps && m->source != PPS;
    bool change = pps != (m->source == PPS) || (src == COARSE) != (m->source == COARSE);
    int64_t raw = utc - tick, prior = utc_at(*m, tick), err = utc - prior;
    double dt = m->source ? (tick - m->tick) / 1e6 : 0;
    bool reset = !m->source || llabs(err) > 250000 || entering;
    sample_t *last = &r->last[pps];
    double noise = last->noise ? last->noise : (pps ? 9e6 : 1e6);
    if (!reset && last->tick && tick - last->tick <= 2500000 &&
        llabs(raw - last->offset) <= 250000) {
        double diff = (raw - last->offset) - (tick - last->tick) * m->ppb / 1e9;
        noise = fmax(1, (7 * noise + diff * diff / 2) / 8);
    }
    *last = (sample_t){tick, raw, noise};
    filter_t *rate = &r->rate;
    if (!m->source) {
        rate->variance = 2500;
        r->pps_rate = *rate;
    }
    if (entering) {
        *rate = r->pps_rate;
        if (m->pps_tick)
            rate->variance += RATE_WALK * (m->tick - m->pps_tick) / 1e6;
    }
    rate->variance += RATE_WALK * dt;
    if (change || dt > 2.5 || src == COARSE)
        r->window.tick = 0;
    if (!pps && m->pps_tick) {
        // This path precedes reset handling, including for whole-second errors.
        fallback(r, utc, tick, src);
        m->phase_sigma = (m->uncertainty + 2) / 3;
    } else {
        if (reset)
            r->window.tick = 0;
        if (src != COARSE)
            learn_rate(r, *last, 60, false);
        if (reset) {
            m->step = m->source ? err : 0;
            m->step_tick = m->source ? tick : 0;
            m->revision++;
            r->phase = (filter_t){0, noise};
            m->utc = utc;
        } else {
            r->phase.variance += dt * (1e6 / 36) + rate->variance * dt * dt;
            if (change)
                r->phase.variance += pow(m->uncertainty / 3., 2);
            update(&r->phase, err, noise);
            int64_t correction = llround(r->phase.value);
            m->utc = prior + correction;
            r->phase.value -= correction;
        }
        m->uncertainty = bound_us(3 * sqrt(r->phase.variance) + (pps ? 0 : r->bias));
        m->phase_sigma = ceil(sqrt(r->phase.variance));
        m->reference_utc = m->utc;
        if (pps) {
            r->pps_rate = *rate;
            m->pps_tick = tick;
            m->holdover = m->nmea_ready = false;
            m->nmea_bias = m->hold_error = m->nmea_error = 0;
            r->serial_mode = WAITING;
        }
    }
    m->rate_sigma_ppb = ceil(sqrt(rate->variance) * 1000);
    m->nmea_sigma = r->last[0].tick ? bound_us(sqrt(r->last[0].noise)) : 0;
    m->pps_sigma = r->last[1].tick ? bound_us(sqrt(r->last[1].noise)) : 0;
    m->tick = tick;
    m->source = src;
    m->ppb = lround(rate->value * 1000);
    m->raw = raw;
    m->calibrated = r->cal_tick != 0;
    m->latency = lround(r->delay.value);
    m->wire = r->wire;
    if (!m->holdover)
        r->anchor = *m;
}
