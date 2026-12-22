#include "casic.h"
#include <string.h>

// The USB interface can only poll these three messages, never supply a payload.
static const struct {
    uint8_t cls, id, len;
} commands[CASIC_COUNT] = {
    [CASIC_VERSION] = {10, 4, 64}, [CASIC_RATE] = {6, 4, 4}, [CASIC_PPS] = {6, 3, 16}};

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
    if (sum != word(b + len + 6) || (reply && len != commands[q].len))
        *status = CASIC_INVALID;
    else
        *status = nack ? CASIC_NACK : CASIC_OK;
    return true;
}
