#pragma once
#include "esp_netif.h"
#include "ntp_client.h"

typedef struct {
    char ssid[33], password[65];
    char ntp_server[128];
    uint32_t ntp_broadcast;
    uint8_t ntp_listen, lora_rx, lora_tx;
    esp_netif_ip_info_t address;
    esp_netif_dns_info_t dns;
    bool home_set;
    double home_latitude, home_longitude;
    uint32_t baud;
    int32_t calibration;
    uint8_t pps;
    uint32_t beacon_interval, tracking_autosave;
    uint8_t lora_channel, lora_bw, lora_sf, lora_cr, lora_pwr, lora_netid;
    uint16_t lora_addr;
} settings_t;

extern settings_t settings; // Immutable after startup.
void load_settings(void);
void restore_clock(receiver_t *r);
typedef struct {
    uint32_t baud, profile;
    offset_t entries[CLOCK_COUNT];
} calibration_t;
void restore_offsets(calibration_t *out);
void save_clock(mapping_t m, const calibration_t *offsets);

#define CONFIG_LIMIT 4096
char *config_read(void);
// NULL on success, otherwise a static diagnostic safe for USB.
const char *config_write(const char *data);
char *clockstate_read(void);
