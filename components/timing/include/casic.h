#pragma once
#include <stdbool.h>
#include <stdint.h>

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

typedef struct {
    uint32_t mode;
    double x, y, z, var;
    uint32_t duration;
    double limit;
} casic_tmode_t;

// Validate and encode a complete 40-byte CFG-TMODE write, including checksum.
unsigned casic_tmode_request(const casic_tmode_t *mode, uint8_t out[CASIC_REQUEST_BYTES]);

typedef struct {
    uint32_t interval, width;
    uint8_t enable, polar, time_ref, time_source;
    double user_delay;
} casic_tp_t;

// Validate and encode a complete 16-byte CFG-TP write, including checksum.
unsigned casic_tp_request(const casic_tp_t *tp, uint8_t out[CASIC_REQUEST_BYTES]);
