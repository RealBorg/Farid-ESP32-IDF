#pragma once
#include "esp_netif.h"
#include "timing.h"

typedef struct {
    char ssid[33], password[65];
    esp_netif_ip_info_t address;
    esp_netif_dns_info_t dns;
    bool home_set;
    double home_latitude, home_longitude;
    uint32_t baud;
    int32_t calibration;
    uint8_t pps;
} settings_t;

extern settings_t settings; // Immutable after startup.
void load_settings(void);
void restore_clock(receiver_t *r);
void save_clock(mapping_t m);
