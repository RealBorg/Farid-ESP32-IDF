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

int64_t utc_at(mapping_t m, int64_t tick)
{
    int64_t d = tick - m.tick;
    return m.utc + d + d / 1000000000 * m.ppb + d % 1000000000 * m.ppb / 1000000000;
}
bool fresh(mapping_t m, int64_t t)
{
    return m.source >= SIGNAL && t >= m.tick && t - m.tick <= 2 * SECOND;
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
void discipline(receiver_t *r, int64_t utc, int64_t tick, source_t src)
{
    mapping_t *m = &r->map;
    if (m->source && tick <= m->tick)
        return;
    bool pps = src == PPS;
    int64_t raw = utc - tick, prior = utc_at(*m, tick), err = utc - prior;
    bool reset = !m->source || llabs(err) > 250000;
    bool change = pps != (m->source == PPS) || (src == COARSE) != (m->source == COARSE);
    double dt = m->source ? (tick - m->tick) / 1e6 : 0;
    sample_t *last = &r->last[pps];
    double noise = last->noise ? last->noise : (pps ? 9e6 : 1e6);
    if (!reset && last->tick && tick - last->tick <= 2500000) {
        double diff = (raw - last->offset) - (tick - last->tick) * m->ppb / 1e9;
        noise = fmax(1, (7 * noise + diff * diff / 2) / 8);
    }
    *last = (sample_t){tick, raw, noise};
    filter_t *rate = &r->rate;
    if (!m->source)
        rate->variance = 2500;
    rate->variance += 0.0004 * dt;
    sample_t *w = &r->window;
    if (reset || change || dt > 2.5 || src == COARSE)
        w->tick = 0;
    if (src != COARSE) {
        if (!w->tick)
            *w = *last;
        double span = (tick - w->tick) / 1e6;
        if (span >= 60) {
            double ppm = (raw - w->offset) / span;
            if (fabs(ppm) <= 500)
                update(rate, ppm, fmax(.0025, (noise + w->noise) / (span * span)));
            w->tick = 0;
        }
    }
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
    double bias = r->bias;
    if (r->cal_tick) {
        double v = r->delay.variance;
        if (r->run)
            v = fmax(v, pow((r->candidates[r->run - 1] - r->delay.value) / 3, 2));
        bias = 3 * sqrt(v + 0.01 * (tick - r->cal_tick));
    }
    m->uncertainty = (int)ceil(fmax(1, 3 * sqrt(r->phase.variance) + (pps ? 0 : bias)));
    m->phase_sigma = ceil(sqrt(r->phase.variance));
    m->rate_sigma_ppb = ceil(sqrt(rate->variance) * 1000);
    m->nmea_sigma = ceil(sqrt(r->last[0].noise));
    m->pps_sigma = ceil(sqrt(r->last[1].noise));
    m->tick = tick;
    m->source = src;
    m->ppb = lround(rate->value * 1000);
    m->raw = raw;
    m->calibrated = r->cal_tick != 0;
    m->latency = lround(r->delay.value);
    m->wire = r->wire;
}
