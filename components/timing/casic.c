#include "casic.h"
#include <string.h>
#include <math.h>
#include <float.h>

// The USB interface can only request these messages, never supply arbitrary
// payloads. NAV and TIM reports use CFG-MSG's output-once rate (0xffff).
static const struct {
    const char *name;
    uint8_t cls, id, len;
} commands[CASIC_COUNT] = {
    [CASIC_VERSION] = {"version", 10, 4, 64},
    [CASIC_RATE] = {"rate", 6, 4, 4},
    [CASIC_PPS] = {"pps", 6, 3, CASIC_TP_BYTES},
    [CASIC_NAV_DOP] = {"nav-dop", 1, 1, 28},
    [CASIC_NAV_CLOCK] = {"nav-clock", 1, 0x11, 64},
    [CASIC_TIM_TP] = {"tim-tp", 2, 0, 24},
    [CASIC_CFG_TMODE] = {"cfg-tmode", 6, 6, CASIC_TMODE_BYTES},
    [CASIC_NAV_SOL] = {"nav-sol", 1, 2, 72},
    [CASIC_NAV_TIMEUTC] = {"nav-timeutc", 1, 0x10, 24}};

casic_query_t casic_query_by_name(const char *name)
{
    if (!strcmp(name, "cfg-tp"))
        return CASIC_PPS; // Keep the existing USB name "pps".
    for (unsigned i = 0; i < CASIC_COUNT; i++)
        if (!strcmp(name, commands[i].name))
            return (casic_query_t)i;
    return CASIC_COUNT;
}

uint32_t casic_u32(const uint8_t *p)
{
    return p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

uint16_t casic_u16(const uint8_t *p)
{
    return p[0] | (uint16_t)p[1] << 8;
}

float casic_r4(const uint8_t *p)
{
    uint32_t bits = casic_u32(p);
    float value;
    memcpy(&value, &bits, sizeof value);
    return value;
}

double casic_r8(const uint8_t *p)
{
    uint64_t bits = casic_u32(p) | (uint64_t)casic_u32(p + 4) << 32;
    double value;
    memcpy(&value, &bits, sizeof value);
    return value;
}

static void put32(uint8_t *p, uint32_t value)
{
    for (unsigned i = 0; i < 4; i++)
        p[i] = value >> (8 * i);
}

static void put_r4(uint8_t *p, float value)
{
    uint32_t bits;
    memcpy(&bits, &value, sizeof bits);
    put32(p, bits);
}

static void put_r8(uint8_t *p, double value)
{
    uint64_t bits;
    memcpy(&bits, &value, sizeof bits);
    put32(p, (uint32_t)bits);
    put32(p + 4, bits >> 32);
}

unsigned casic_tmode_request(const casic_tmode_t *mode, uint8_t out[CASIC_REQUEST_BYTES])
{
    if (!mode || mode->mode > 2 ||
        (mode->mode == 1 && (!mode->duration || !isfinite(mode->limit) ||
                            mode->limit <= 0 || mode->limit > FLT_MAX || (float)mode->limit == 0)) ||
        (mode->mode == 2 && (!isfinite(mode->x) || !isfinite(mode->y) || !isfinite(mode->z) ||
                            (mode->x == 0 && mode->y == 0 && mode->z == 0) ||
                            !isfinite(mode->var) || mode->var < 0 || mode->var > FLT_MAX ||
                            (mode->var > 0 && (float)mode->var == 0))))
        return 0;
    memset(out, 0, CASIC_TMODE_BYTES + 10);
    out[0] = 0xba;
    out[1] = 0xce;
    out[2] = CASIC_TMODE_BYTES;
    out[4] = 6;
    out[5] = 6;
    uint8_t *p = out + 6;
    put32(p, mode->mode);
    if (mode->mode == 2) {
        put_r8(p + 4, mode->x);
        put_r8(p + 12, mode->y);
        put_r8(p + 20, mode->z);
        put_r4(p + 28, (float)mode->var);
    }
    put32(p + 32, mode->mode == 1 ? mode->duration : 300);
    if (mode->mode == 1)
        put_r4(p + 36, (float)mode->limit);
    uint32_t sum = 0;
    for (unsigned i = 2; i < CASIC_TMODE_BYTES + 6; i += 4)
        sum += casic_u32(out + i);
    put32(out + CASIC_TMODE_BYTES + 6, sum);
    return CASIC_TMODE_BYTES + 10;
}

unsigned casic_tp_request(const casic_tp_t *tp, uint8_t out[CASIC_REQUEST_BYTES])
{
    // CASIC reserves timeSource 3; other values outside 0..6 select
    // automatically. Leave the receiver to enforce its own supported ranges.
    if (!tp || !tp->interval || !tp->width || tp->width >= tp->interval ||
        tp->enable > 3 || tp->polar > 1 || tp->time_ref > 1 ||
        tp->time_source == 3 || !isfinite(tp->user_delay) ||
        fabs(tp->user_delay) > FLT_MAX || (tp->user_delay != 0 && (float)tp->user_delay == 0))
        return 0;
    memset(out, 0, CASIC_TP_BYTES + 10);
    out[0] = 0xba;
    out[1] = 0xce;
    out[2] = CASIC_TP_BYTES;
    out[4] = 6;
    out[5] = 3;
    uint8_t *p = out + 6;
    put32(p, tp->interval);
    put32(p + 4, tp->width);
    p[8] = tp->enable;
    p[9] = tp->polar;
    p[10] = tp->time_ref;
    p[11] = tp->time_source;
    put_r4(p + 12, (float)tp->user_delay);
    uint32_t sum = 0;
    for (unsigned i = 2; i < CASIC_TP_BYTES + 6; i += 4)
        sum += casic_u32(out + i);
    put32(out + CASIC_TP_BYTES + 6, sum);
    return CASIC_TP_BYTES + 10;
}

bool casic_is_write(casic_query_t q)
{
    return q == CASIC_SET_TMODE || q == CASIC_SET_TP;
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
        uint32_t sum = casic_u32(out + 2) + casic_u32(out + 6);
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
    bool write = casic_is_write(q);
    if (q == CASIC_SET_TMODE)
        q = CASIC_CFG_TMODE;
    else if (q == CASIC_SET_TP)
        q = CASIC_PPS;
    if ((unsigned)q >= CASIC_COUNT)
        return true;
    bool reply = !write && b[4] == commands[q].cls && b[5] == commands[q].id;
    bool control = b[4] == 5 && len == 4;
    bool target = control && b[6] == commands[q].cls && b[7] == commands[q].id;
    bool cfg_msg = control && casic_oneshot(q) && b[6] == 6 && b[7] == 1;
    bool nack = b[5] == 0 && (target || cfg_msg);
    bool ack = b[5] == 1 && (cfg_msg || (write && target));
    if (!reply && !nack && !ack)
        return true; // Unrelated messages and direct-poll ACKs
    uint32_t sum = 0;
    for (unsigned i = 2; i < len + 6; i += 4)
        sum += casic_u32(b + i);
    // The TMODE overview lists 28 bytes, while its detailed layout specifies 40.
    // Keep a checked 28-byte reply for raw diagnostics, without guessing its layout.
    bool expected_length = len == commands[q].len || (q == CASIC_CFG_TMODE && len == 28);
    if (sum != casic_u32(b + len + 6) || (reply && !expected_length))
        *status = CASIC_INVALID;
    else
        *status = nack ? CASIC_NACK : ack && !write ? CASIC_ACK : CASIC_OK;
    return true;
}
