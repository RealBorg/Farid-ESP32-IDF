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

// Fit rate only between measurements of the same peer. Keep the local
// timestamp of the actual observation, including the one-frame LoRa lag.
static bool update(ntp_peer_t *s, source_t source, uint32_t ip, const uint8_t *p, int64_t local,
                   int64_t utc, int64_t delay, int64_t expiry)
{
    int64_t dt = local - s->local;
    int32_t rate = 0;
    uint32_t revision = s->map.revision;
    bool continuous = s->local && s->ip == ip && local / 1000 <= s->map.valid_until;
    if (continuous) {
        if (dt <= 0 || utc <= s->utc)
            return false;
        int64_t error = utc - s->utc - dt;
        if (llabs(error) > NTP_NS / 4)
            return false;
        rate = s->map.ppb;
        double observed = (double)error * NTP_NS / dt;
        if (fabs(observed) <= 500000)
            rate = lround(s->map.pairs < 2 ? observed : 0.75 * rate + 0.25 * observed);
    } else
        revision++;
    int64_t root = (int32_t)get32(p + 4) + delay * 65536 / NTP_NS;
    int32_t uncertainty =
        (get32(p + 8) * SECOND + 65535) / 65536 + (source == RADIO_TIME ? 1000 : 2);
    s->map = (mapping_t){.source = source,
                         .tick = local / 1000,
                         .utc = (utc - local % 1000 + 500) / 1000,
                         .reference_utc = utc / 1000,
                         .valid_until = expiry / 1000,
                         .ppb = rate,
                         .revision = revision,
                         .pairs = continuous ? s->map.pairs + 1 : 1,
                         .rate_sigma_ppb = 50000,
                         .upstream = ip,
                         .leap = p[0] >> 6,
                         .stratum = p[1] + 1,
                         .root_delay = root > 0 ? root : 0,
                         .uncertainty = uncertainty};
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
    if (!rx || tx < rx || tx - rx > t4 - t1 + 1000000)
        return false;
    int64_t rtt = t4 - t1 - (tx - rx);
    return update(s, IP_TIME, ip, p, t1 + (t4 - t1) / 2, rx + (tx - rx) / 2, rtt > 0 ? rtt : 0,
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
    if (s->ip == ip && tx <= s->previous_tx && rx - s->previous_rx <= 2 * interval)
        return false;
    // RFC 9769 section 4. A missing broadcast breaks the pair. Re-prime
    // with the current packet, never pair an old edge with a new origin.
    bool paired = s->ip == ip && s->previous_rx && prev && rx > s->previous_rx &&
                  rx - s->previous_rx <= interval * 2 &&
                  llabs(prev - s->previous_tx) < NTP_NS / 4 &&
                  llabs((tx - prev) - (rx - s->previous_rx)) < NTP_NS / 4;
    bool ok = paired && update(s, RADIO_TIME, ip, p, s->previous_rx, prev, 0, rx + 2 * interval);
    s->ip = ip;
    s->previous_rx = rx;
    s->previous_tx = tx;
    return ok;
}

mapping_t select_time(const mapping_t *gnss, const mapping_t *radio, const mapping_t *ip,
                      int64_t now)
{
    if (strcmp(ntp_reference(gnss, now), "LCL"))
        return *gnss;
    if (fresh(*radio, now))
        return *radio;
    if (fresh(*ip, now))
        return *ip;
    // Keep reporting local holdover from the most recent anchor after expiry.
    const mapping_t *last = radio->tick > gnss->tick ? radio : gnss;
    return ip->tick > last->tick ? *ip : *last;
}
