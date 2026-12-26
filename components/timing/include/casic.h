#pragma once
#include <stdbool.h>
#include <stdint.h>

typedef enum {
    CASIC_VERSION, CASIC_RATE, CASIC_PPS, CASIC_NAV_DOP, CASIC_NAV_CLOCK, CASIC_TIM_TP,
    CASIC_CFG_TMODE, CASIC_COUNT
} casic_query_t;
typedef enum { CASIC_MORE, CASIC_OK, CASIC_NACK, CASIC_INVALID } casic_status_t;
typedef struct {
    uint8_t bytes[74]; // 64-byte MON-VER or NAV-CLOCK plus framing
    unsigned used;
} casic_parser_t;

casic_query_t casic_query_by_name(const char *name);
bool casic_request(casic_query_t query, uint8_t out[10]);
// True consumes a binary byte. Otherwise pass it to the NMEA parser.
// A complete response remains in bytes until the next binary header.
bool casic_feed(casic_parser_t *p, uint8_t byte, casic_query_t query, casic_status_t *status);
