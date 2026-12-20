#pragma once
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>

typedef struct {
    int64_t change, down;
    bool raw, stable, held;
} button_t;
enum gesture { NONE, CLICK, HOLD, WAKE };
static inline enum gesture button_event(button_t *b, bool pushed, int64_t now, bool asleep)
{
    if (b->raw != pushed) {
        b->raw = pushed;
        b->change = now;
    }
    if (b->raw != b->stable && now - b->change >= 25000) {
        b->stable = b->raw;
        if (b->stable) {
            b->down = b->change;
            b->held = asleep;
            if (asleep)
                return WAKE; // Consume both hold and release for this press.
        } else if (!b->held)
            return b->change - b->down > 500000 ? HOLD : CLICK;
    }
    if (b->stable && b->raw && !b->held && now - b->down > 500000) {
        b->held = true;
        return HOLD;
    }
    return NONE;
}

static inline unsigned next_baud(unsigned configured, unsigned current)
{
    if (current == 9600)
        return 115200;
    if (current == 115200 && configured != 115200)
        return configured;
    return 9600;
}
static inline int pcas(char *line, size_t cap, const char *body)
{
    unsigned sum = 0;
    for (const char *p = body; *p; p++)
        sum ^= *p;
    return snprintf(line, cap, "$%s*%02X\r\n", body, sum);
}
