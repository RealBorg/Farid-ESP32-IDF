#include "casic.h"
#include <string.h>

// The USB interface can only request these messages, never supply arbitrary
// payloads. NAV and TIM reports use CFG-MSG's output-once rate (0xffff).
static const struct {
    const char *name;
    uint8_t cls, id, len;
} commands[CASIC_COUNT] = {
    [CASIC_VERSION] = {"version", 10, 4, 64},
    [CASIC_RATE] = {"rate", 6, 4, 4},
    [CASIC_PPS] = {"pps", 6, 3, 16},
    [CASIC_NAV_DOP] = {"nav-dop", 1, 1, 28},
    [CASIC_NAV_CLOCK] = {"nav-clock", 1, 0x11, 64},
    [CASIC_TIM_TP] = {"tim-tp", 2, 0, 24},
    [CASIC_CFG_TMODE] = {"cfg-tmode", 6, 6, 40}};

casic_query_t casic_query_by_name(const char *name)
{
    for (unsigned i = 0; i < CASIC_COUNT; i++)
        if (!strcmp(name, commands[i].name))
            return (casic_query_t)i;
    return CASIC_COUNT;
}

static uint32_t word(const uint8_t *p)
{
    return p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

bool casic_oneshot(casic_query_t q)
{
    return (unsigned)q < CASIC_COUNT && (commands[q].cls == 1 || commands[q].cls == 2);
}

unsigned casic_request(casic_query_t q, uint8_t out[CASIC_REQUEST_BYTES])
{
    if ((unsigned)q >= CASIC_COUNT)
        return 0;
    if (casic_oneshot(q)) {
        // The L76K rejects direct NAV/TIM polls. Request one report only;
        // do not set a periodic rate or save receiver configuration.
        const uint8_t frame[10] = {0xba, 0xce, 4, 0, 6, 1,
                                   commands[q].cls, commands[q].id, 0xff, 0xff};
        memcpy(out, frame, sizeof frame);
        uint32_t sum = word(out + 2) + word(out + 6);
        for (unsigned i = 0; i < 4; i++)
            out[10 + i] = sum >> (8 * i);
        return 14;
    }
    const uint8_t frame[] = {
        0xba, 0xce, 0, 0, commands[q].cls, commands[q].id, 0, 0, commands[q].cls, commands[q].id};
    memcpy(out, frame, sizeof frame);
    return sizeof frame;
}

bool casic_feed(casic_parser_t *p, uint8_t byte, casic_query_t q, casic_status_t *status)
{
    *status = CASIC_MORE;
    uint8_t *b = p->bytes;
    if (p->used == 1 && byte != 0xce)
        p->used = 0;
    if (!p->used && byte != 0xba)
        return false;
    b[p->used++] = byte;
    if (p->used < 4)
        return true;
    unsigned len = b[2] + 256U * b[3];
    if (len > sizeof p->bytes - 10 || len % 4) {
        p->used = 0;
        return byte != '$';
    }
    if (p->used < len + 10)
        return true;
    p->used = 0;
    if ((unsigned)q >= CASIC_COUNT)
        return true;
    bool reply = b[4] == commands[q].cls && b[5] == commands[q].id;
    bool control = b[4] == 5 && len == 4;
    bool target = control && b[6] == commands[q].cls && b[7] == commands[q].id;
    bool cfg_msg = control && casic_oneshot(q) && b[6] == 6 && b[7] == 1;
    bool nack = b[5] == 0 && (target || cfg_msg);
    bool ack = b[5] == 1 && cfg_msg;
    if (!reply && !nack && !ack)
        return true; // Unrelated messages and direct-poll ACKs
    uint32_t sum = 0;
    for (unsigned i = 2; i < len + 6; i += 4)
        sum += word(b + i);
    // The TMODE overview lists 28 bytes, while its detailed layout specifies 40.
    // Keep a checked 28-byte reply for raw diagnostics, without guessing its layout.
    bool expected_length = len == commands[q].len || (q == CASIC_CFG_TMODE && len == 28);
    if (sum != word(b + len + 6) || (reply && !expected_length))
        *status = CASIC_INVALID;
    else
        *status = nack ? CASIC_NACK : ack ? CASIC_ACK : CASIC_OK;
    return true;
}
