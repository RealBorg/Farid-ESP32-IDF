#pragma once
#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>

typedef enum {
    CASIC_VERSION, CASIC_RATE, CASIC_PPS, CASIC_NAV_DOP, CASIC_NAV_CLOCK, CASIC_TIM_TP,
    CASIC_CFG_TMODE, CASIC_NAV_SOL, CASIC_NAV_TIMEUTC, CASIC_COUNT,
    CASIC_SET_TMODE, CASIC_SET_TP // Internal writes, not USB query names.
} casic_query_t;
typedef enum { CASIC_MORE, CASIC_OK, CASIC_NACK, CASIC_INVALID, CASIC_ACK } casic_status_t;
#define CASIC_REQUEST_BYTES 50
#define CASIC_PAYLOAD_BYTES 72
#define CASIC_TMODE_BYTES 40
#define CASIC_TP_BYTES 16
typedef struct {
    uint8_t bytes[CASIC_PAYLOAD_BYTES + 10];
    unsigned used;
} casic_parser_t;

casic_query_t casic_query_by_name(const char *name);
bool casic_oneshot(casic_query_t query);
bool casic_is_write(casic_query_t query);
// Number of bytes to send (10 for a direct poll, 14 for CFG-MSG output once).
unsigned casic_request(casic_query_t query, uint8_t out[CASIC_REQUEST_BYTES]);
// True consumes a binary byte. Otherwise pass it to the NMEA parser.
// A complete response remains in bytes until the next binary header.
bool casic_feed(casic_parser_t *p, uint8_t byte, casic_query_t query, casic_status_t *status);

// Wire data is little endian; the doubles in CFG-TMODE and NAV-SOL need not
// be naturally aligned. Decode without unaligned loads or aliasing.
uint16_t casic_u16(const uint8_t *p);
uint32_t casic_u32(const uint8_t *p);
float casic_r4(const uint8_t *p);
double casic_r8(const uint8_t *p);

// A writable configuration has one schema shared by GET and partial POST.
// Unspecified fields are copied as raw bytes, not decoded and re-encoded.
typedef enum { CASIC_U1, CASIC_U4, CASIC_R4, CASIC_R8 } casic_field_type_t;
typedef struct {
    const char *name;
    uint8_t offset;
    casic_field_type_t type;
    double min, max;
} casic_field_t;

typedef struct {
    casic_query_t query, write;
    unsigned length, count, ack_field;
    const casic_field_t *fields;
} casic_config_t;

const casic_config_t *casic_config(casic_query_t query);
double casic_field_value(const casic_field_t *field, const uint8_t *payload);
// Encode a single supplied field into a patch buffer; reject invalid values.
bool casic_config_field(const casic_config_t *cfg, unsigned index, double value,
                       uint8_t patch[CASIC_PAYLOAD_BYTES]);
// Overlay only the supplied fields (mask of schema indices) on a fresh block.
bool casic_config_apply(const casic_config_t *cfg, uint8_t *payload, size_t length,
                       const uint8_t patch[CASIC_PAYLOAD_BYTES], uint32_t mask);
// Frame a complete, already patched block for a whitelisted CFG message.
unsigned casic_config_request(const casic_config_t *cfg, const uint8_t *payload, size_t length,
                              uint8_t out[CASIC_REQUEST_BYTES]);
