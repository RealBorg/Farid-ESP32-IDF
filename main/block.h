#pragma once
#include "astro.h"
#include <stddef.h>

typedef struct {
    char id[6];
    int16_t el, az, snr;
    bool used, visible;
} satellite_t;

typedef struct {
    int64_t start, end;
    bool complete, truncated;
    position_t nav;
    struct {
        int fix;
        double pdop, hdop, vdop;
    } GNGSA;
    satellite_t GNGSV[80];
    unsigned count, lines;
    // Keep tokenized fields in the snapshot, without pointers into the UART buffer.
    struct {
        char key[6], fields[251];
        unsigned n;
    } records[12];
} block_t;

void block_add(block_t *b, const char *line, size_t length, int64_t tick, unsigned baud);
void block_finish(block_t *b);
void block_json(const block_t *b, cJSON *o);
void publish_block(const block_t *b, int64_t epoch);
void read_block(block_t *b);
