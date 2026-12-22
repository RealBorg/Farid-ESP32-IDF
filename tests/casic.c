#include "casic.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

static casic_status_t feed(casic_parser_t *p, const uint8_t *frame, unsigned n, casic_query_t q)
{
    casic_status_t status = CASIC_MORE;
    for (unsigned i = 0; i < n; i++) {
        assert(status == CASIC_MORE);
        assert(casic_feed(p, frame[i], q, &status));
    }
    return status;
}
int main(void)
{
    const uint8_t queries[][10] = {
        {0xba, 0xce, 0, 0, 10, 4, 0, 0, 10, 4},
        {0xba, 0xce, 0, 0, 6, 4, 0, 0, 6, 4},
        {0xba, 0xce, 0, 0, 6, 3, 0, 0, 6, 3},
    };
    uint8_t buf[10];
    for (int q = 0; q < CASIC_COUNT; q++)
        assert(casic_request(q, buf) && !memcmp(buf, queries[q], 10));
    assert(!casic_request(CASIC_COUNT, buf));
    casic_parser_t p = {0};
    casic_status_t st;
    assert(!casic_feed(&p, '$', CASIC_RATE, &st));
    uint8_t rate[] = {0xba, 0xce, 4, 0, 6, 4, 0xe8, 3, 0, 0, 0xec, 3, 6, 4};
    assert(feed(&p, rate, 4, CASIC_RATE) == CASIC_MORE);
    assert(feed(&p, rate + 4, 10, CASIC_RATE) == CASIC_OK);
    assert(feed(&p, rate, 14, CASIC_PPS) == CASIC_MORE);
    rate[13] ^= 1;
    assert(feed(&p, rate, 14, CASIC_RATE) == CASIC_INVALID);
    uint8_t nack[] = {0xba, 0xce, 4, 0, 5, 0, 6, 3, 0, 0, 10, 3, 5, 0};
    assert(feed(&p, nack, 14, CASIC_PPS) == CASIC_NACK);
    assert(feed(&p, nack, 14, CASIC_RATE) == CASIC_MORE);
    uint8_t ver[74] = {0xba, 0xce, 64, 0, 10, 4, '$', '\n'};
    ver[70] = 64 + '$';
    ver[71] = '\n';
    ver[72] = 10;
    ver[73] = 4;
    assert(feed(&p, ver, 74, CASIC_VERSION) == CASIC_OK);
    assert(!casic_feed(&p, '$', CASIC_VERSION, &st));
    uint8_t bad[] = {0xba, 0xce, 0xff, 0xff};
    assert(feed(&p, bad, 4, CASIC_RATE) == CASIC_MORE && !p.used);
    uint8_t tp[26] = {0xba, 0xce, 16, 0, 6, 3, 0x40, 0x42, 15, 0,    0xa0, 0x86, 1,
                      0,    3,    0,  0, 0, 0, 0,    0,    0,  0xf3, 0xc8, 0x16, 3};
    assert(feed(&p, tp, sizeof tp, CASIC_PPS) == CASIC_OK);
    puts("FARID CASIC tests passed");
}
