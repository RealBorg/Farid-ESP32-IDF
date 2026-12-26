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

static unsigned response(uint8_t *b, uint8_t cls, uint8_t id, unsigned len)
{
    memset(b, 0, len + 10);
    b[0] = 0xba; b[1] = 0xce; b[2] = len; b[4] = cls; b[5] = id;
    // A nonzero payload word exercises the checksum as well as the header.
    if (len)
        b[6] = 42;
    uint32_t sum = len + ((uint32_t)cls << 16) + ((uint32_t)id << 24) + (len ? 42 : 0);
    for (unsigned i = 0; i < 4; i++)
        b[len + 6 + i] = sum >> (8 * i);
    return len + 10;
}

int main(void)
{
    const uint8_t queries[][10] = {
        {0xba, 0xce, 0, 0, 10, 4, 0, 0, 10, 4},
        {0xba, 0xce, 0, 0, 6, 4, 0, 0, 6, 4},
        {0xba, 0xce, 0, 0, 6, 3, 0, 0, 6, 3},
        {0xba, 0xce, 0, 0, 1, 1, 0, 0, 1, 1},
        {0xba, 0xce, 0, 0, 1, 0x11, 0, 0, 1, 0x11},
        {0xba, 0xce, 0, 0, 2, 0, 0, 0, 2, 0},
        {0xba, 0xce, 0, 0, 6, 6, 0, 0, 6, 6},
    };
    const char *names[] = {"version", "rate", "pps", "nav-dop", "nav-clock", "tim-tp", "cfg-tmode"};
    uint8_t buf[10];
    for (int q = 0; q < CASIC_COUNT; q++) {
        assert(casic_query_by_name(names[q]) == (casic_query_t)q);
        assert(casic_request(q, buf) && !memcmp(buf, queries[q], 10));
    }
    assert(casic_query_by_name("set") == CASIC_COUNT);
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
    const unsigned lengths[] = {28, 64, 24, 40};
    for (unsigned q = CASIC_NAV_DOP; q < CASIC_COUNT; q++) {
        uint8_t reply[74];
        unsigned len = lengths[q - CASIC_NAV_DOP];
        unsigned n = response(reply, queries[q][4], queries[q][5], len);
        assert(feed(&p, reply, 5, q) == CASIC_MORE);
        assert(feed(&p, reply + 5, n - 5, q) == CASIC_OK);
        assert(!memcmp(p.bytes + 6, reply + 6, len));
        assert(feed(&p, reply, n, CASIC_RATE) == CASIC_MORE);
        reply[n - 1] ^= 1;
        assert(feed(&p, reply, n, q) == CASIC_INVALID);
        n = response(reply, queries[q][4], queries[q][5], len - 4);
        assert(feed(&p, reply, n, q) == CASIC_INVALID);
        uint8_t reject[] = {0xba, 0xce, 4, 0, 5, 0, queries[q][4], queries[q][5], 0, 0,
                            4 + queries[q][4], queries[q][5], 5, 0};
        assert(feed(&p, reject, sizeof reject, q) == CASIC_NACK);
        assert(!casic_feed(&p, '$', q, &st));
    }
    uint8_t short_tmode[38];
    assert(response(short_tmode, 6, 6, 28) == sizeof short_tmode);
    assert(feed(&p, short_tmode, sizeof short_tmode, CASIC_CFG_TMODE) == CASIC_OK);
    assert(feed(&p, short_tmode, sizeof short_tmode, CASIC_TIM_TP) == CASIC_MORE);
    puts("FARID CASIC tests passed");
}
