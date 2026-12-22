#include "clock_report.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

static bool send_text(void *ctx, const char *s, size_t n)
{
    return fwrite(s, 1, n, ctx) == n;
}

static void report(clock_bank_t *b, int64_t now)
{
    select_clocks(b, now);
    printf("{\"precision\":-20");
    assert(clock_report(b, send_text, stdout));
    puts("");
}

int main(void)
{
    clock_bank_t b = {0};
    report(&b, SECOND);
    mapping_t g = {.tick = SECOND,
                   .utc = 1800000000LL * SECOND,
                   .source = PPS,
                   .uncertainty = 12,
                   .fraction_ns = 125,
                   .ppb = 100,
                   .phase_var = 4,
                   .rate_var = 1};
    b.clocks[GNSS_SLOT] = g;
    for (unsigned i = IP_SLOT; i < CLOCK_COUNT; i++) {
        mapping_t m = g;
        m.source = i == IP_SLOT ? IP_TIME : RADIO_TIME;
        m.valid_until = 60 * SECOND;
        m.stratum = 2;
        uint8_t ip[] = {192, 168, 1, 100 + i};
        memcpy(&m.upstream, ip, 4);
        m.uncertainty = i * 1000;
        m.utc += i;
        m.ppb += i;
        m.pps_comparison = i != IP_SLOT;
        m.rx_minus_tx_ns = 827;
        b.clocks[i] = m;
    }
    report(&b, 2 * SECOND);
    report(&b, 61 * SECOND);
}
