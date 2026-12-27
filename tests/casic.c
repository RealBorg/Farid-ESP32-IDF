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
    const uint8_t queries[][CASIC_REQUEST_BYTES] = {
        {0xba, 0xce, 0, 0, 10, 4, 0, 0, 10, 4},
        {0xba, 0xce, 0, 0, 6, 4, 0, 0, 6, 4},
        {0xba, 0xce, 0, 0, 6, 3, 0, 0, 6, 3},
        {0xba, 0xce, 4, 0, 6, 1, 1, 1, 0xff, 0xff, 5, 1, 5, 1},
        {0xba, 0xce, 4, 0, 6, 1, 1, 0x11, 0xff, 0xff, 5, 0x11, 5, 1},
        {0xba, 0xce, 4, 0, 6, 1, 2, 0, 0xff, 0xff, 6, 0, 5, 1},
        {0xba, 0xce, 0, 0, 6, 6, 0, 0, 6, 6},
        {0xba, 0xce, 4, 0, 6, 1, 1, 2, 0xff, 0xff, 5, 2, 5, 1},
        {0xba, 0xce, 4, 0, 6, 1, 1, 0x10, 0xff, 0xff, 5, 0x10, 5, 1},
    };
    const char *names[] = {"version", "rate", "pps", "nav-dop", "nav-clock", "tim-tp", "cfg-tmode", "nav-sol", "nav-timeutc"};
    const unsigned request_lengths[] = {10, 10, 10, 14, 14, 14, 10, 14, 14};
    uint8_t buf[CASIC_REQUEST_BYTES];
    for (int q = 0; q < CASIC_COUNT; q++) {
        assert(casic_query_by_name(names[q]) == (casic_query_t)q);
        assert(casic_request(q, buf) == request_lengths[q]);
        assert(!memcmp(buf, queries[q], request_lengths[q]));
        assert(casic_oneshot(q) == (request_lengths[q] == 14));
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
    const uint8_t msg_ack[] = {0xba, 0xce, 4, 0, 5, 1, 6, 1, 0, 0, 10, 1, 5, 1};
    const uint8_t msg_nack[] = {0xba, 0xce, 4, 0, 5, 0, 6, 1, 0, 0, 10, 1, 5, 0};
    assert(feed(&p, msg_ack, sizeof msg_ack, CASIC_CFG_TMODE) == CASIC_MORE);
    assert(feed(&p, msg_nack, sizeof msg_nack, CASIC_CFG_TMODE) == CASIC_MORE);
    const unsigned lengths[] = {28, 64, 24, 40, 72, 24};
    for (unsigned q = CASIC_NAV_DOP; q < CASIC_COUNT; q++) {
        uint8_t reply[CASIC_PAYLOAD_BYTES + 10];
        unsigned len = lengths[q - CASIC_NAV_DOP];
        unsigned off = casic_oneshot(q) ? 6 : 4;
        uint8_t cls = queries[q][off], id = queries[q][off + 1];
        if (casic_oneshot(q)) {
            // CFG-MSG ACK is not data; expect a subsequent report with the requested ID.
            assert(feed(&p, msg_ack, sizeof msg_ack, q) == CASIC_ACK);
            assert(feed(&p, nack, sizeof nack, q) == CASIC_MORE);
            assert(!casic_feed(&p, '$', q, &st));
            unsigned unused = response(reply, 6, 1, 4);
            assert(feed(&p, reply, unused, q) == CASIC_MORE);
        }
        unsigned n = response(reply, cls, id, len);
        assert(feed(&p, reply, 5, q) == CASIC_MORE);
        assert(feed(&p, reply + 5, n - 5, q) == CASIC_OK);
        assert(!memcmp(p.bytes + 6, reply + 6, len));
        assert(feed(&p, reply, n, CASIC_RATE) == CASIC_MORE);
        reply[n - 1] ^= 1;
        assert(feed(&p, reply, n, q) == CASIC_INVALID);
        n = response(reply, cls, id, len - 4);
        assert(feed(&p, reply, n, q) == CASIC_INVALID);
        uint8_t reject[] = {0xba, 0xce, 4, 0, 5, 0, cls, id, 0, 0, 4 + cls, id, 5, 0};
        assert(feed(&p, reject, sizeof reject, q) == CASIC_NACK);
        if (casic_oneshot(q)) {
            assert(feed(&p, msg_nack, sizeof msg_nack, q) == CASIC_NACK);
            uint8_t damaged[sizeof msg_ack];
            memcpy(damaged, msg_ack, sizeof damaged);
            damaged[sizeof damaged - 1] ^= 1;
            assert(feed(&p, damaged, sizeof damaged, q) == CASIC_INVALID);
        }
        assert(!casic_feed(&p, '$', q, &st));
    }
    uint8_t short_tmode[38];
    assert(response(short_tmode, 6, 6, 28) == sizeof short_tmode);
    assert(feed(&p, short_tmode, sizeof short_tmode, CASIC_CFG_TMODE) == CASIC_OK);
    assert(feed(&p, short_tmode, sizeof short_tmode, CASIC_TIM_TP) == CASIC_MORE);
    // Exact bytes from Python struct.pack("<I3dfIf", ...) and CASIC checksum.
    const uint8_t expected[] = {
        0xba, 0xce, 0x28, 0, 6, 6, 1, 0, 0, 0,
        0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
        0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
        0x2c, 1, 0, 0, 0, 0, 0x80, 0x3f, 0x55, 1, 0x86, 0x45
    };
    const casic_config_t *tm = casic_config(CASIC_CFG_TMODE);
    assert(tm && tm->length == 40 && tm->write == CASIC_SET_TMODE);
    uint8_t block[CASIC_PAYLOAD_BYTES] = {0}, patch[CASIC_PAYLOAD_BYTES] = {0};
    assert(casic_config_field(tm, 0, 1, patch));
    assert(casic_config_field(tm, 5, 300, patch));
    assert(casic_config_field(tm, 6, 1, patch));
    assert(casic_config_apply(tm, block, 40, patch, 0x61));
    assert(casic_config_request(tm, block, 40, buf) == sizeof expected);
    assert(!memcmp(buf, expected, sizeof expected));
    // Set fixed coordinates independently of mode. Preserve survey settings.
    assert(casic_config_field(tm, 1, 4000000.125, patch));
    assert(casic_config_field(tm, 2, -1234567.25, patch));
    assert(casic_config_field(tm, 3, 4876543.5, patch));
    assert(casic_config_field(tm, 4, 0.25, patch));
    assert(casic_config_apply(tm, block, 40, patch, 0x1e));
    assert(casic_config_request(tm, block, 40, buf) == 50);
    assert(casic_u32(buf + 6) == 1);
    assert(casic_r8(buf + 10) == 4000000.125 && casic_r8(buf + 18) == -1234567.25 &&
           casic_r8(buf + 26) == 4876543.5);
    assert(casic_r4(buf + 34) == 0.25 && casic_u32(buf + 38) == 300 &&
           casic_r4(buf + 42) == 1);
    uint8_t before[CASIC_PAYLOAD_BYTES];
    memcpy(before, block, 40);
    assert(casic_config_field(tm, 0, 0, patch));
    assert(casic_config_apply(tm, block, 40, patch, 1));
    assert(casic_u32(block) == 0 && !memcmp(block + 4, before + 4, 36));
    assert(!casic_config_field(tm, 4, -1, patch));
    assert(!casic_config_field(tm, 0, 3, patch));
    assert(!casic_config_apply(tm, block, 28, patch, 1));
    assert(!casic_config_request(tm, block, 28, buf));
    uint8_t ack_tmode[] = {0xba, 0xce, 4, 0, 5, 1, 6, 6, 0, 0, 10, 6, 5, 1};
    const uint8_t nack_tmode[] = {0xba, 0xce, 4, 0, 5, 0, 6, 6, 0, 0, 10, 6, 5, 0};
    uint8_t data_tmode[50];
    response(data_tmode, 6, 6, 40);
    assert(feed(&p, data_tmode, sizeof data_tmode, CASIC_SET_TMODE) == CASIC_MORE);
    assert(feed(&p, msg_ack, sizeof msg_ack, CASIC_SET_TMODE) == CASIC_MORE);
    assert(feed(&p, ack_tmode, sizeof ack_tmode, CASIC_CFG_TMODE) == CASIC_MORE);
    assert(feed(&p, ack_tmode, sizeof ack_tmode, CASIC_SET_TMODE) == CASIC_OK);
    assert(feed(&p, nack_tmode, sizeof nack_tmode, CASIC_SET_TMODE) == CASIC_NACK);
    ack_tmode[13] ^= 1;
    assert(feed(&p, ack_tmode, sizeof ack_tmode, CASIC_SET_TMODE) == CASIC_INVALID);
    // A real L76K configuration: 1 Hz, 100 ms, fix-only, GPS preferred.
    const uint8_t expected_tp[] = {
        0xba, 0xce, 0x10, 0, 6, 3,
        0x40, 0x42, 0x0f, 0, 0xa0, 0x86, 1, 0, 3, 0, 1, 5, 0, 0, 0, 0,
        0xf3, 0xc8, 0x17, 8
    };
    const casic_config_t *tp_cfg = casic_config(CASIC_PPS);
    assert(tp_cfg && tp_cfg->length == 16 && tp_cfg->write == CASIC_SET_TP);
    assert(casic_query_by_name("cfg-tp") == CASIC_PPS);
    memcpy(block, expected_tp + 6, 16);
    assert(casic_config_request(tp_cfg, block, 16, buf) == sizeof expected_tp);
    assert(!memcmp(buf, expected_tp, sizeof expected_tp));
    assert(feed(&p, buf, sizeof expected_tp, CASIC_PPS) == CASIC_OK);
    // Single-field change affects exactly one wire byte, not the other settings.
    assert(casic_config_field(tp_cfg, 2, 2, patch));
    assert(casic_config_apply(tp_cfg, block, 16, patch, 1U << 2));
    assert(block[8] == 2 && !memcmp(block, expected_tp + 6, 8) &&
           !memcmp(block + 9, expected_tp + 15, 7));
    assert(casic_config_request(tp_cfg, block, 16, buf) == 26);
    assert(feed(&p, buf, 26, CASIC_PPS) == CASIC_OK);
    assert(casic_config_field(tp_cfg, 6, -0.000000125, patch));
    assert(casic_config_apply(tp_cfg, block, 16, patch, 1U << 6));
    assert(casic_r4(block + 12) == (float)-0.000000125);
    for (unsigned enable = 0; enable < 4; enable++)
        assert(casic_config_field(tp_cfg, 2, enable, patch));
    assert(!casic_config_field(tp_cfg, 2, 4, patch));
    assert(!casic_config_field(tp_cfg, 2, 2.5, patch));
    assert(!casic_config_field(tp_cfg, 1, 0, patch));
    assert(casic_config_field(tp_cfg, 1, 1000000, patch));
    assert(!casic_config_apply(tp_cfg, block, 16, patch, 1U << 1));
    assert(!casic_config_field(tp_cfg, 5, 3, patch));
    assert(casic_config_field(tp_cfg, 5, 7, patch));
    // Existing unknown/reserved code is not overwritten or revalidated.
    block[11] = 3;
    assert(casic_config_field(tp_cfg, 2, 3, patch));
    memcpy(before, block, 16);
    assert(casic_config_apply(tp_cfg, block, 16, patch, 1U << 2));
    assert(block[8] == 3 && !memcmp(block, before, 8) && !memcmp(block + 9, before + 9, 7));
    const uint8_t ack_tp[] = {0xba, 0xce, 4, 0, 5, 1, 6, 3, 0, 0, 10, 3, 5, 1};
    assert(casic_is_write(CASIC_SET_TP) && casic_is_write(CASIC_SET_TMODE) && !casic_is_write(CASIC_PPS));
    assert(!casic_request(CASIC_SET_TP, buf));
    assert(feed(&p, expected_tp, sizeof expected_tp, CASIC_SET_TP) == CASIC_MORE);
    assert(feed(&p, msg_ack, sizeof msg_ack, CASIC_SET_TP) == CASIC_MORE);
    assert(feed(&p, nack_tmode, sizeof nack_tmode, CASIC_SET_TP) == CASIC_MORE);
    assert(feed(&p, ack_tp, sizeof ack_tp, CASIC_PPS) == CASIC_MORE);
    assert(feed(&p, ack_tp, sizeof ack_tp, CASIC_SET_TMODE) == CASIC_MORE);
    assert(feed(&p, ack_tp, sizeof ack_tp, CASIC_SET_TP) == CASIC_OK);
    assert(feed(&p, nack, sizeof nack, CASIC_SET_TP) == CASIC_NACK);
    uint8_t damaged_tp[sizeof ack_tp];
    memcpy(damaged_tp, ack_tp, sizeof damaged_tp);
    damaged_tp[13] ^= 1;
    assert(feed(&p, damaged_tp, sizeof damaged_tp, CASIC_SET_TP) == CASIC_INVALID);
    puts("FARID CASIC tests passed");
}
