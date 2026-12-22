#pragma once
#include <stdbool.h>

enum action { BEACON, AP_ON, STA_ON, WIFI_OFF, SAVE_TRACK, STANDBY, POWER_OFF, BACK };

static inline int menu_items(enum action *items, bool ap, bool sta, bool allow_ap)
{
    int n = 0;
    items[n++] = BEACON;
    if (allow_ap && !ap)
        items[n++] = AP_ON;
    if (!sta)
        items[n++] = STA_ON;
    if (ap || sta)
        items[n++] = WIFI_OFF;
    items[n++] = SAVE_TRACK;
    items[n++] = STANDBY;
    items[n++] = POWER_OFF;
    items[n++] = BACK;
    return n;
}
