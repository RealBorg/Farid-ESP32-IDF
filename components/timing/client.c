#include "ntp_client.h"
#include <math.h>
#include <stdlib.h>
#include <string.h>

int64_t capture_ns(int64_t anchor, uint32_t base, uint32_t per_us, uint32_t count, int64_t now)
{
    // Resolve the nearest wrap using coarse task time, then retain the
    // fractional tick from the hardware event. Drain within half a wrap.
    uint32_t expected = base + (uint32_t)(now - anchor) * per_us;
    int64_t delta = (int32_t)(count - expected);
    int64_t ticks = (now - anchor) * per_us + delta;
    return anchor * 1000 + (ticks / per_us) * 1000 +
           ((ticks % per_us) * 1000 + per_us / 2) / per_us;
}

int64_t interpolate_ns(int64_t a, int64_t b, int64_t epoch, int64_t event)
{
    if (b - a < 950000000 || b - a > 1050000000 || event < a || event > b)
        return 0;
    return epoch + ((event - a) * NTP_NS + (b - a) / 2) / (b - a);
}

static uint32_t get32(const uint8_t *p)
{
    return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
}

static void put32(uint8_t *p, uint32_t v)
{
    for (int i = 3; i >= 0; i--, v >>= 8)
        p[i] = v;
}

void ntp_stamp_ns(uint8_t *p, int64_t ns)
{
    put32(p, ns / NTP_NS + 2208988800LL);
    put32(p + 4, ((uint64_t)(ns % NTP_NS) << 32) / NTP_NS);
}

// Unfold NTP eras over 2020..2156, including a cold start after February 2036.
int64_t ntp_read_ns(const uint8_t *p)
{
    uint32_t sec = get32(p), frac = get32(p + 4);
    if (!sec && !frac)
        return 0;
    return (1577836800LL + (uint32_t)(sec - 3786825600U)) * NTP_NS +
           (((uint64_t)frac * NTP_NS + (1ULL << 31)) >> 32);
}

static bool valid(const uint8_t *p, int mode, uint32_t self)
{
    return (p[0] & 63) == (32 | mode) && p[0] >> 6 != 3 && p[1] >= 1 && p[1] < 15 &&
           !(self && p[1] > 1 && !memcmp(p + 12, &self, 4)) && get32(p + 8) < 16 * 65536 &&
           (int32_t)get32(p + 4) < 16 * 65536 && (int32_t)get32(p + 4) > -65536 &&
           ntp_read_ns(p + 40);
}

// Each peer has a private Kalman state. Treat persistent radio latency and
// upstream dispersion as systematic errors: averaging cannot remove them.
static bool update(ntp_peer_t *s, source_t source, uint32_t ip, const uint8_t *p, int64_t local,
                   int64_t utc, int64_t delay, int64_t expiry)
{
    int64_t tick = local / 1000;
    bool continuous =
        s->fit.tick && s->ip == ip && tick <= s->map.valid_until && s->map.stratum == p[1] + 1;
    int64_t prior = 0;
    bool step = false;
    if (continuous) {
        if (tick <= s->fit.tick)
            return false;
        prior = utc_ns_at(&s->map, tick);
        int64_t error = utc - local % 1000 - prior;
        if (llabs(error) > NTP_NS / 4) {
            // An announced leap is a phase change, not oscillator drift.
            bool leap = (s->map.leap == 1 && llabs(error + NTP_NS) < NTP_NS / 4) ||
                        (s->map.leap == 2 && llabs(error - NTP_NS) < NTP_NS / 4);
            bool confirmed = s->pending_local && local > s->pending_local &&
                llabs((utc - s->pending_utc) - (local - s->pending_local)) <
                    NTP_NS / 4 + (local - s->pending_local) / 1000;
            if (!leap && !confirmed) {
                s->pending_local = local;
                s->pending_utc = utc;
                if (!s->map.holdover)
                    s->map.revision++;
                s->map.holdover = true;
                return false;
            }
            step = true;
        }
    } else if (s->fit.tick && s->ip == ip && tick > s->fit.tick) {
        step = true;
        prior = utc_ns_at(&s->map, tick);
    } else {
        s->fit = (clock_fit_t){0};
    }
    s->pending_local = s->pending_utc = 0;
    // Provisional oscillator random walk in ppm²/s. High-delay network
    // measurements get lower weight. Keep the 1 ms radio bias allowance.
    const double walk = 0.0001;
    double sigma = source == RADIO_TIME ? 10.0 : fmax(1.0, delay / 2000.);
    int64_t offset = utc - local;
    if (step)
        clock_rephase(&s->fit, tick, offset / 1000, (offset % 1000) / 1000., sigma * sigma, walk);
    else
        clock_observe(&s->fit, tick, offset / 1000, (offset % 1000) / 1000., sigma * sigma, walk, 0,
                      2500);
    int64_t root = (int32_t)get32(p + 4) + delay * 65536 / NTP_NS;
    mapping_t next = {.source = source,
                      .raw = offset / 1000,
                      .valid_until = expiry / 1000,
                      .walk = walk,
                      .revision = s->map.revision + (!continuous || step || s->map.holdover),
                      .samples = continuous ? s->map.samples : 0,
                      .upstream = ip,
                      .leap = p[0] >> 6,
                      .stratum = p[1] + 1,
                      .root_delay = root > 0 ? root : 0};
    clock_publish(&next, &s->fit, prior, s->map.ppb);
    if (step) {
        next.step = (utc - local % 1000 - prior) / 1000;
        next.step_tick = tick;
    } else {
        next.step = s->map.step;
        next.step_tick = s->map.step_tick;
    }
    next.reference_utc = next.utc;
    next.observation_ns = utc;
    next.event_ns = local;
    next.uncertainty += (get32(p + 8) * SECOND + 65535) / 65536 + (source == RADIO_TIME ? 1000 : 2);
    s->map = next;
    s->local = local;
    s->utc = utc;
    s->ip = ip;
    return true;
}

bool ip_sample(ntp_peer_t *s, uint32_t ip, uint32_t self, const uint8_t q[48], const uint8_t *p,
               size_t n, int64_t t1, int64_t t4)
{
    if (!ip || ip == self || n != 48 || !valid(p, 4, self) || memcmp(p + 24, q + 40, 8) ||
        t4 <= t1 || t4 - t1 > 2 * NTP_NS)
        return false;
    int64_t rx = ntp_read_ns(p + 32), tx = ntp_read_ns(p + 40);
    if (!rx || tx < rx || tx - rx > t4 - t1)
        return false;
    int64_t rtt = t4 - t1 - (tx - rx);
    return update(s, IP_TIME, ip, p, t1 + (t4 - t1) / 2, rx + (tx - rx) / 2, rtt,
                  t4 + 192 * NTP_NS);
}

// Explicit header, eight preamble symbols, CRC, low-data-rate optimization.
int64_t frame_airtime_us(unsigned sf, unsigned bw, unsigned cr)
{
    int symbol = (1 << sf) * (8 >> bw);
    int divisor = 4 * ((int)sf - (symbol >= 16000 ? 2 : 0));
    int blocks = (8 * RADIO_FRAME - 4 * (int)sf + 44 + divisor - 1) / divisor;
    return symbol * (81 + 4 * blocks * (4 + (int)cr)) / 4;
}

bool broadcast_frame(uint8_t f[RADIO_FRAME], uint32_t ip, uint8_t net, mapping_t m, int64_t tick,
                     int64_t end, int64_t previous, unsigned interval)
{
    if (!interval || !ip || ip == UINT32_MAX || m.source == RADIO_TIME ||
        !strcmp(ntp_reference(&m, tick), "LCL"))
        return false;
    memset(f, 0, RADIO_FRAME);
    f[0] = net;
    f[1] = 123;
    memcpy(f + 2, &ip, 4);
    memset(f + 6, 255, 4);
    uint8_t *p = f + 10;
    p[0] = 37 | (m.leap << 6);
    p[1] = m.source == IP_TIME ? m.stratum : 1;
    p[2] = (uint8_t)ceil(log2(interval));
    p[3] = (uint8_t)ntp_precision;
    put32(p + 4, m.root_delay);
    put32(p + 8, dispersion_fixed(&m, tick));
    if (m.source == IP_TIME)
        memcpy(p + 12, &m.upstream, 4);
    else
        memcpy(p + 12, ntp_reference(&m, tick), 4);
    ntp_stamp_ns(p + 16, (m.reference_utc ? m.reference_utc : m.utc) * 1000);
    if (previous)
        ntp_stamp_ns(p + 24, previous);
    ntp_stamp_ns(p + 40, end);
    return true;
}

bool radio_sample(ntp_peer_t *s, uint32_t self, uint8_t net, const uint8_t *f, size_t n, int64_t rx)
{
    if (n != RADIO_FRAME || f[0] != net || f[1] != 123 || get32(f + 6) != UINT32_MAX ||
        !get32(f + 2) || f[2] >= 224 || !valid(f + 10, 5, self))
        return false;
    uint32_t ip;
    memcpy(&ip, f + 2, 4);
    if (ip == self)
        return false;
    const uint8_t *p = f + 10;
    int64_t tx = ntp_read_ns(p + 40), prev = ntp_read_ns(p + 24);
    if (p[2] > 12)
        return false;
    int64_t interval = NTP_NS << p[2];
    if (s->ip == ip && rx <= s->previous_rx)
        return false;
    // RFC 9769 section 4. A missing broadcast breaks the pair. Re-prime
    // with the current packet, never pair an old edge with a new origin.
    bool paired = s->ip == ip && s->previous_rx && prev && rx > s->previous_rx &&
                  rx - s->previous_rx <= interval * 2 &&
                  llabs(prev - s->previous_tx) < NTP_NS / 4 &&
                  llabs((tx - prev) - (rx - s->previous_rx)) <
                      NTP_NS / 4 + (rx - s->previous_rx) / 1000;
    // The correction dates the previous frame: use its reference metadata,
    // not the metadata of the packet carrying the correction.
    if (paired && (p[1] != s->previous_header[1] || memcmp(p + 12, s->previous_header + 12, 4)))
        paired = false;
    bool ok = paired && update(s, RADIO_TIME, ip, s->previous_header, s->previous_rx, prev, 0, rx + 2 * interval);
    s->ip = ip;
    bool sender = p[1] == 1 && !memcmp(p + 12, "PPS", 4) && get32(p + 8) <= 65;
    if (ok)
        s->map.pps_sender = sender && s->previous_pps_sender;
    s->previous_pps_sender = sender;
    if (ok && s->previous_pps_ns) {
        s->map.pps_comparison = true;
        s->map.rx_minus_tx_ns = s->previous_pps_ns - prev;
    }
    s->previous_pps_ns = 0;
    s->previous_rx = rx;
    s->previous_tx = tx;
    memcpy(s->previous_header, p, sizeof s->previous_header);
    return ok;
}

const char *clock_kind(const mapping_t *m)
{
    if (!m->source)
        return "none";
    static const char *names[] = {"none", "NMEA_RTC", "NMEA_SAT", "NMEA_2D", "NMEA_3D",
                                  "NMEA_PPS", "lora", "ntp"};
    return names[m->source];
}

uint64_t root_distance_us(const mapping_t *m, int64_t tick)
{
    if (!fresh(*m, tick))
        return UINT64_MAX;
    return dispersion_us(m, tick) + (m->root_delay * SECOND + 131071) / 131072;
}

// Retain the incumbent unless another live clock improves distance by 10%.
// Rank independent peers within the LoRa group as well as across transports.
static unsigned best(const clock_bank_t *b, unsigned start, unsigned incumbent)
{
    unsigned winner = start;
    uint64_t score = UINT64_MAX, current = UINT64_MAX;
    for (unsigned i = start; i < CLOCK_COUNT; i++) {
        const mapping_t *m = &b->clocks[i];
        if (!m->source)
            continue;
        mapping_t candidate = serving_clock(b, i);
        uint64_t d = root_distance_us(&candidate, b->now);
        if (i == incumbent)
            current = d;
        if (d < score ||
            (d == UINT64_MAX && score == UINT64_MAX && m->tick > b->clocks[winner].tick)) {
            winner = i;
            score = d;
        }
    }
    if (current != UINT64_MAX && score >= current - current / 10)
        return incumbent;
    return winner;
}

void select_clocks(clock_bank_t *bank, int64_t now)
{
    bank->ranked_at = bank->now = now;
    bank->radio = best(bank, RADIO_SLOT, bank->radio);
    bank->selected = best(bank, PPS_SLOT, bank->selected);
    if (bank->selected >= RADIO_SLOT)
        bank->radio = bank->selected;
}

// Exclusive classes: the newest serial sample identifies the current class.
unsigned serial_slot(const clock_bank_t *b)
{
    unsigned slot = RTC_SLOT;
    for (unsigned i = SAT_SLOT; i < IP_SLOT; i++)
        if (b->clocks[i].tick > b->clocks[slot].tick)
            slot = i;
    return slot;
}

unsigned local_slot(const clock_bank_t *b, int64_t now)
{
    unsigned slot = serial_slot(b);
    const mapping_t *p = &b->clocks[PPS_SLOT];
    if (fresh(*p, now))
        return PPS_SLOT;
    return slot;
}

// Interleaved LoRa frames date the previous edge. Keep its independent
// IP comparison even if another NTP poll arrives before the follow-up.
void capture_ip_reference(clock_bank_t *b, unsigned slot, int64_t edge)
{
    if (slot < RADIO_SLOT || slot >= CLOCK_COUNT)
        return;
    unsigned i = slot - RADIO_SLOT;
    const mapping_t *ip = &b->clocks[IP_SLOT];
    int64_t t = edge / 1000;
    b->ip_at_rx[i].edge = 0;
    if (ip->samples < 3 || !fresh(*ip, t) || t - ip->tick > 65 * SECOND ||
        root_distance_us(ip, t) > 5000)
        return;
    b->ip_at_rx[i].edge = edge;
    b->ip_at_rx[i].utc = utc_ns_at(ip, t) + edge % 1000;
    b->ip_at_rx[i].poll = ip->tick;
    b->ip_at_rx[i].peer = ip->upstream;
}

// Learn from uncorrected observations only. Never feed an offset into its own fit.
void learn_offset(clock_bank_t *b, unsigned slot, int64_t now, int manual_us)
{
    if (slot >= CLOCK_COUNT || slot < SAT_SLOT || slot == IP_SLOT)
        return;
    mapping_t *m = &b->clocks[slot];
    learner_t *l = &b->offsets[slot];
    bool radio = slot >= RADIO_SLOT;
    if (!fresh(*m, now))
        return;
    if (radio && l->value.peer != m->upstream)
        *l = (learner_t){.value.peer = m->upstream};
    const mapping_t *pps = &b->clocks[PPS_SLOT], *ip = &b->clocks[IP_SLOT];
    int64_t error, ref;
    source_t training;
    unsigned floor_us = 0;
    if (radio && m->pps_comparison && m->pps_sender) {
        error = m->rx_minus_tx_ns;
        ref = m->event_ns;
        training = PPS;
    } else if (!radio && pps->source == PPS && !pps->holdover && pps->pps_tick &&
               m->tick >= pps->tick && m->tick - pps->tick <= 30 * SECOND &&
               dispersion_us(pps, m->tick) <= 1000) {
        // Includes brief PPS holdover across quality transitions.
        error = utc_ns_at(pps, m->tick) - (m->raw + m->tick - manual_us) * 1000;
        ref = m->tick;
        training = PPS;
    } else {
        // At most one comparison per independent IP poll. Never downgrade
        // a PPS calibration to a network calibration.
        if (l->value.valid && !l->value.floor_us)
            return;
        if (radio) {
            unsigned i = slot - RADIO_SLOT;
            if (!m->pps_sender || !m->event_ns || b->ip_at_rx[i].edge != m->event_ns ||
                b->ip_at_rx[i].peer == m->upstream)
                return;
            error = b->ip_at_rx[i].utc - m->observation_ns;
            ref = b->ip_at_rx[i].poll;
        } else {
            if (!fresh(*ip, now) || ip->samples < 3 || ip->tick > m->tick ||
                m->tick - ip->tick > 65 * SECOND || root_distance_us(ip, m->tick) > 10000)
                return;
            error = utc_ns_at(ip, m->tick) - (m->raw + m->tick - manual_us) * 1000;
            ref = ip->tick;
        }
        training = IP_TIME;
        floor_us = radio ? 5000 : 10000;
    }
    if (l->training != training) {
        l->training = training;
        l->count = 0;
        l->last_reference = 0;
    }
    if (ref <= l->last_reference || llabs(error) > (radio ? 20000000 : 150000000))
        return;
    l->last_reference = ref;
    unsigned i = l->count++;
    while (i && l->batch[i-1] > error) {
        l->batch[i] = l->batch[i-1];
        i--;
    }
    l->batch[i] = (int32_t)error;
    if (l->count < 9)
        return;
    l->count = 0;
    int32_t median = l->batch[4];
    // Require a compact central seven. Apply a deadband to avoid chasing jitter.
    if (l->batch[7] - l->batch[1] > (radio ? 2000000 : 20000000))
        return;
    if (l->value.valid && floor_us == l->value.floor_us &&
        llabs((int64_t)median - l->value.ns) < (radio ? 1000 : 250000))
        return;
    l->value = (offset_t){.valid = true, .peer = m->upstream, .ns = median,
                          .floor_us = floor_us};
    b->ranked_at = 0;
}

mapping_t serving_clock(const clock_bank_t *b, unsigned slot)
{
    mapping_t m = b->clocks[slot];
    const offset_t *offset = &b->offsets[slot].value;
    if (offset->valid && m.source && offset->peer == m.upstream &&
        ((slot >= SAT_SLOT && slot < IP_SLOT) || slot >= RADIO_SLOT)) {
        m.applied_ns = offset->ns;
        m.uncertainty += offset->floor_us;
        if (m.nmea_error)
            m.nmea_error += offset->floor_us;
        m.calibrated = true;
    } else if (slot == b->correction_slot && slot >= SAT_SLOT && slot < IP_SLOT)
        m.applied_ns = b->nmea_correction_us * 1000;
    if (!m.applied_ns)
        return m;
    int64_t ns = (int64_t)m.fraction_ns + m.applied_ns;
    int32_t us = (ns + (ns >= 0 ? 500 : -500)) / 1000;
    m.utc += us;
    m.reference_utc += us;
    m.fraction_ns = ns - 1000 * us;
    return m;
}

// Called by producers and periodic housekeeping, never by a reader.
void maintain_clocks(clock_bank_t *b, int64_t now)
{
    unsigned mask = 0;
    for (unsigned i = 0; i < CLOCK_COUNT; i++)
        if (fresh(b->clocks[i], now))
            mask |= 1U << i;
    unsigned serial = serial_slot(b);
    const mapping_t *p = &b->clocks[PPS_SLOT], *s = &b->clocks[serial];
    unsigned old = b->selected;
    bool changed = serial != b->correction_slot;
    bool new_serial = !changed && s->revision != b->serial_revision;
    if (changed)
        b->nmea_correction_us = 0;
    b->correction_slot = serial;
    if (!b->ranked_at || p->pps_input_ns != b->pulse_sigma_ns ||
        now - b->ranked_at >= 60 * SECOND || mask != b->live_mask ||
        (!mask && !b->clocks[b->selected].source && b->clocks[serial].source))
        select_clocks(b, now);
    // With no reference, coast on the incumbent instead of jumping to
    // an unrelated stale mapping merely because it has a newer tick.
    if (!mask && b->clocks[old].source)
        b->selected = old;
    if (mask)
        b->standby = (mapping_t){0};
    bool loss = (b->live_mask & (1U << PPS_SLOT)) && !(mask & (1U << PPS_SLOT));
    bool handoff = old == PPS_SLOT && b->selected == serial;
    if (new_serial || (fresh(*p, now) && b->selected != serial))
        b->nmea_correction_us = 0;
    // Align once at handoff, then freeze. Never bridge an epoch slip,
    // a stale PPS anchor, or a discontinuity of the serial clock.
    if ((handoff || (loss && !b->nmea_correction_us)) && !new_serial && fresh(*s, now) &&
        p->source == PPS && !p->holdover && now >= p->tick && now - p->tick <= 4 * SECOND) {
        int64_t delta = utc_at(*p, now) - utc_at(*s, now);
        b->nmea_correction_us = llabs(delta) < SECOND / 4 ? (int32_t)delta : 0;
    }
    if (b->offsets[serial].value.valid)
        b->nmea_correction_us = 0;
    b->serial_revision = s->revision;
    b->pulse_sigma_ns = p->pps_input_ns;
    b->live_mask = mask;
}

mapping_t selected_clock(const clock_bank_t *b)
{
    if (!b->live_mask && b->standby.source)
        return b->standby;
    return serving_clock(b, b->selected);
}
