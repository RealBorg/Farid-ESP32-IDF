#pragma once
#include "settings.h"
#include "timing.h"
void receiver_start(void);
mapping_t snapshot(void);
void network_start(void);
void display_start(void);
void stream_init(void);
void stream_start(void);
void incoming(const char *line, size_t len, int64_t tick);
void station_ip(uint32_t ip);
void note(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
uint32_t uart_count(void);
uint32_t nmea_count(void);
