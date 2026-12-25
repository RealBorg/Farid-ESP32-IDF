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
    bool complete, truncated, position_valid, speed_valid, course_valid;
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

// Stable public navigation snapshot, separate from the display model.
typedef struct {
    position_t position;
    int64_t epoch, tick;
    unsigned visible, received, used;
    int fix;
    double hdop, pdop, vdop;
} nav_state_t;
void nav_update(nav_state_t *state, const block_t *block, int64_t epoch);
cJSON *nav_json(const nav_state_t *state, int64_t now, int64_t utc);
cJSON *nav_response(void);

void block_add(block_t *b, const char *line, size_t length, int64_t tick, unsigned baud);
void block_finish(block_t *b);
void block_json(const block_t *b, cJSON *o);
void publish_block(const block_t *b, int64_t epoch);
void read_block(block_t *b);
bool load_position(position_t *p, int64_t *epoch);
bool save_position(position_t p, int64_t epoch);
bool checkpoint_position(void);
void navigation_pause(void);
