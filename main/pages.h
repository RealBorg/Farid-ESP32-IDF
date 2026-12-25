#pragma once
#include <stdbool.h>
#include "esp_http_server.h"
#include "astro.h"
#include <stdint.h>
extern const char *titles[PAGES];
void pages_register(httpd_handle_t http);
cJSON *page_data(int page, daily_t cache[2]);
void navigation(int page, cJSON *obj, position_t *pos);
esp_err_t track_csv(httpd_req_t *req);
void radio_start(void);
void radio_data(cJSON *obj, bool stats);
bool radio_send(const char *text, unsigned addr, unsigned net, int dbm);
bool current_position(position_t *out);
void tracks_init(void);
void tracks_poll(void);
bool tracks_save(void);
void track_record(position_t nav, int64_t sec);
void track_status(cJSON *o);
esp_err_t track_delete(httpd_req_t *req);
void tracks_quiesce(void);
void tracks_resume(void);
bool tracks_flush_locked(void);
