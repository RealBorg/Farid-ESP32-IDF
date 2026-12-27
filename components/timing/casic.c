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

static const casic_field_t tp_fields[] = {
    {"interval",   0, CASIC_U4, 1, UINT32_MAX},
    {"width",      4, CASIC_U4, 1, UINT32_MAX},
    {"enable",     8, CASIC_U1, 0, 3},
    {"polar",      9, CASIC_U1, 0, 1},
    {"timeRef",   10, CASIC_U1, 0, 1},
    {"timeSource",11, CASIC_U1, 0, UINT8_MAX},
    {"userDelay", 12, CASIC_R4, -FLT_MAX, FLT_MAX},
};

static const casic_field_t tmode_fields[] = {
    {"mode",          0, CASIC_U4, 0, 2},
    {"fixedPosX",     4, CASIC_R8, -DBL_MAX, DBL_MAX},
    {"fixedPosY",    12, CASIC_R8, -DBL_MAX, DBL_MAX},
    {"fixedPosZ",    20, CASIC_R8, -DBL_MAX, DBL_MAX},
    {"fixedPosVar",  28, CASIC_R4, 0, FLT_MAX},
    {"svinMinDur",   32, CASIC_U4, 0, UINT32_MAX},
    {"svinVarLimit", 36, CASIC_R4, 0, FLT_MAX},
};

static const casic_config_t configs[] = {
    {CASIC_PPS, CASIC_SET_TP, CASIC_TP_BYTES, sizeof tp_fields / sizeof *tp_fields, 2, tp_fields},
    {CASIC_CFG_TMODE, CASIC_SET_TMODE, CASIC_TMODE_BYTES,
     sizeof tmode_fields / sizeof *tmode_fields, 0, tmode_fields},
};

const casic_config_t *casic_config(casic_query_t q)
{
    for (unsigned i = 0; i < sizeof configs / sizeof *configs; i++)
        if (q == configs[i].query || q == configs[i].write)
            return &configs[i];
    return NULL;
}

static unsigned field_size(casic_field_type_t type)
{
    return type == CASIC_U1 ? 1 : type == CASIC_R8 ? 8 : 4;
}

double casic_field_value(const casic_field_t *f, const uint8_t *payload)
{
    const uint8_t *p = payload + f->offset;
    switch (f->type) {
    case CASIC_U1: return p[0];
    case CASIC_U4: return casic_u32(p);
    case CASIC_R4: return casic_r4(p);
    case CASIC_R8: return casic_r8(p);
    }
    return NAN;
}

bool casic_config_field(const casic_config_t *cfg, unsigned index, double value,
                       uint8_t patch[CASIC_PAYLOAD_BYTES])
{
    if (!cfg || index >= cfg->count)
        return false;
    const casic_field_t *f = &cfg->fields[index];
    if (!isfinite(value) || value < f->min || value > f->max)
        return false;
    if (cfg->query == CASIC_PPS && f->offset == 11 && value == 3)
        return false; // Reserved timeSource, but leave existing values untouched.
    uint8_t *p = patch + f->offset;
    switch (f->type) {
    case CASIC_U1:
    case CASIC_U4:
        // Check integrality before conversion, with the wire range bounded above.
        if (value != (uint32_t)value)
            return false;
        if (f->type == CASIC_U1)
            p[0] = (uint8_t)value;
        else
            put32(p, (uint32_t)value);
        return true;
    case CASIC_R4:
        if (value != 0 && (float)value == 0)
            return false;
        put_r4(p, (float)value);
        return true;
    case CASIC_R8:
        put_r8(p, value);
        return true;
    }
    return false;
}

bool casic_config_apply(const casic_config_t *cfg, uint8_t *payload, size_t length,
                       const uint8_t patch[CASIC_PAYLOAD_BYTES], uint32_t mask)
{
    if (!cfg || length != cfg->length || !mask || cfg->count > 32 ||
        (cfg->count < 32 && (mask >> cfg->count)))
        return false;
    for (unsigned i = 0; i < cfg->count; i++)
        if (mask & (1U << i)) {
            const casic_field_t *f = &cfg->fields[i];
            memcpy(payload + f->offset, patch + f->offset, field_size(f->type));
        }
    // Validate related pulse fields only when one of them was changed.
    // Other settings, including an inactive timing mode's data, are untouched.
    if (cfg->query == CASIC_PPS && (mask & 3)) {
        uint32_t interval = casic_u32(payload), width = casic_u32(payload + 4);
        if (!width || width >= interval)
            return false;
    }
    return true;
}

unsigned casic_config_request(const casic_config_t *cfg, const uint8_t *payload, size_t length,
                              uint8_t out[CASIC_REQUEST_BYTES])
{
    if (!cfg || length != cfg->length || length + 10 > CASIC_REQUEST_BYTES)
        return 0;
    out[0] = 0xba;
    out[1] = 0xce;
    out[2] = length;
    out[3] = 0;
    out[4] = commands[cfg->query].cls;
    out[5] = commands[cfg->query].id;
    memcpy(out + 6, payload, length);
    uint32_t sum = 0;
    for (unsigned i = 2; i < length + 6; i += 4)
        sum += casic_u32(out + i);
    put32(out + length + 6, sum);
    return length + 10;
}

bool casic_is_write(casic_query_t q)
{
    const casic_config_t *cfg = casic_config(q);
    return cfg && q == cfg->write;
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
    if (write)
        q = casic_config(q)->query;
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
