#pragma once
#include "esp_http_server.h"
#include <stdint.h>

void observations_init(void);
void observations_temperature(void);
void observations_rate(uint32_t ticks_per_us);
void observations_register(httpd_handle_t http);
// Task context only. kind must have static storage.
void observe(unsigned slot, const char *kind, int64_t local, int64_t utc, uint32_t ticks,
             uint32_t peer);
