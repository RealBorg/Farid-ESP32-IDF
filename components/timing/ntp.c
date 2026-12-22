#include "timing.h"
#include <string.h>
#include <math.h>
#include <stdlib.h>

static void u32(uint8_t *p, uint32_t v)
{
    p[0] = v >> 24;
    p[1] = v >> 16;
    p[2] = v >> 8;
    p[3] = v;
}
static void stamp(uint8_t *p, int64_t us)
{
    u32(p, us / SECOND + 2208988800ULL);
    u32(p + 4, ((uint64_t)(us % SECOND) << 32) / SECOND);
}
int ntp_precision;

void measure_precision(int64_t (*read_tick)(void))
{
    int64_t last = read_tick(), best = SECOND;
    for (int i = 0; i < 4096; i++) {
        int64_t now = read_tick();
        if (now > last && now - last < best)
            best = now - last;
        last = now;
    }
    ntp_precision = (int)lround(log2(best / 1e6));
}

const char *ntp_reference(const mapping_t *m, int64_t tick)
{
    if ((m->source == RADIO_TIME || m->source == IP_TIME) && fresh(*m, tick))
        return m->source == RADIO_TIME ? "LoRa" : "NTP";
    if (m->source && tick >= m->tick && tick - m->tick <= 2 * SECOND) {
        if (m->source == PPS)
            return "PPS";
        if (m->satellite)
            return "NMEA";
    }
    return "LCL";
}

// Round up and saturate the unsigned NTP 16.16 field on long outages.
uint32_t dispersion_fixed(const mapping_t *m, int64_t tick)
{
    if (!m->source)
        return UINT32_MAX;
    double seconds = fmax(0, (tick - m->tick) / 1e6);
    double sigma = m->rate_sigma_ppb / 1000.;
    // Upper-bound phase/rate cross-correlation during the packet interval.
    double dispersion =
        m->uncertainty + ceil(3 * seconds * sqrt(sigma * sigma + m->walk * seconds / 3));
    if (m->satellite && m->source != PPS && tick >= m->tick && tick - m->tick <= 2 * SECOND &&
        m->nmea_error && (!m->nmea_ready || llabs(m->nmea_residual) <= SECOND / 4))
        dispersion = fmin(dispersion, m->nmea_error);
    return (uint32_t)fmin(UINT32_MAX, ceil(dispersion * 65536 / SECOND));
}
int64_t dispersion_us(const mapping_t *m, int64_t tick)
{
    return (dispersion_fixed(m, tick) * SECOND + 32768) / 65536;
}
// One outstanding response per IP, independent of the client's source port.
bool reply(history_t *h, uint32_t ip, const uint8_t *q, size_t len, mapping_t m, int64_t tick,
           uint8_t out[48], exchange_t *x)
{
    if (len < 48 || (q[0] & 7) != 3)
        return false;
    unsigned v = (q[0] >> 3) & 7;
    if (v != 3 && v != 4)
        return false;
    if (h->revision != m.revision) {
        memset(h, 0, sizeof *h);
        h->revision = m.revision;
    }
    memset(out, 0, 48);
    const char *ref = ntp_reference(&m, tick);
    bool local = !strcmp(ref, "LCL");
    bool remote = !local && (m.source == RADIO_TIME || m.source == IP_TIME);
    out[0] = (local ? 0xc0 : remote ? m.leap << 6 : 0) | (v << 3) | 4;
    out[1] = local ? 16 : remote ? m.stratum : 1;
    out[2] = 4;
    out[3] = (uint8_t)ntp_precision;
    u32(out + 8, dispersion_fixed(&m, tick));
    if (remote) {
        u32(out + 4, m.root_delay);
        memcpy(out + 12, &m.upstream, 4);
    } else
        memcpy(out + 12, ref, 4);
    if (m.source)
        stamp(out + 16, m.reference_utc ? m.reference_utc : m.utc);
    *x = (exchange_t){.rx = utc_at(m, tick), .v4 = v == 4};
    if (x->v4)
        for (int i = 0; i < CLIENTS; i++) {
            client_t *c = &h->clients[i];
            if (!c->rx || c->ip != ip)
                continue;
            uint8_t cookie[8];
            stamp(cookie, c->rx);
            if (tick >= c->tick && tick - c->tick <= 2048 * SECOND && !memcmp(q + 24, cookie, 8) &&
                memcmp(q + 32, q + 40, 8))
                x->tx = c->tx;
            while (x->rx == c->rx || x->rx == c->tx)
                x->rx++;
            *c = (client_t){0};
            break;
        }
    memcpy(out + 24, q + (x->tx ? 32 : 40), 8);
    stamp(out + 32, x->rx);
    return true;
}
void transmit(uint8_t out[48], exchange_t x, int64_t now)
{
    stamp(out + 40, x.tx ? x.tx : now > x.rx ? now : x.rx + 1);
}
void remember(history_t *h, uint32_t ip, exchange_t x, int64_t tick, int64_t sent)
{
    if (!x.v4)
        return;
    client_t *slot = h->clients;
    for (int i = 1; i < CLIENTS; i++)
        if (h->clients[i].tick < slot->tick)
            slot = h->clients + i;
    *slot = (client_t){ip, tick, x.rx, sent > x.rx ? sent : x.rx + 1};
}
