#include "casic.h"
#include <string.h>

// The USB interface can only poll these messages, never supply a payload.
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

bool casic_request(casic_query_t q, uint8_t out[10])
{
    if ((unsigned)q >= CASIC_COUNT)
        return false;
    const uint8_t frame[] = {
        0xba, 0xce, 0, 0, commands[q].cls, commands[q].id, 0, 0, commands[q].cls, commands[q].id};
    memcpy(out, frame, sizeof frame);
    return true;
}

static uint32_t word(const uint8_t *p)
{
    return p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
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
    bool nack =
        b[4] == 5 && b[5] == 0 && len == 4 && b[6] == commands[q].cls && b[7] == commands[q].id;
    if (!reply && !nack)
        return true; // ACKs and unrelated messages
    uint32_t sum = 0;
    for (unsigned i = 2; i < len + 6; i += 4)
        sum += word(b + i);
    // The TMODE overview lists 28 bytes, while its detailed layout specifies 40.
    // Keep a checked 28-byte reply for raw diagnostics, without guessing its layout.
    bool expected_length = len == commands[q].len || (q == CASIC_CFG_TMODE && len == 28);
    if (sum != word(b + len + 6) || (reply && !expected_length))
        *status = CASIC_INVALID;
    else
        *status = nack ? CASIC_NACK : CASIC_OK;
    return true;
}
