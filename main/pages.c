#include "farid.h"
#include "pages.h"
#include "esp_timer.h"
#include "esp_system.h"
#include "esp_random.h"
#include "esp_log.h"
#include "esp_heap_caps.h"
#include <stdatomic.h>
#include <time.h>
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdarg.h>

const char *titles[PAGES] = {"TIME",     "TIME STAT", "SYS STAT",  "SYS STAT 2", "SYS LOG",
                             "LORA",     "LORA STAT", "NAV",       "NAV ECEF",   "NAV ECI",
                             "NAV STAT", "NAV SKY",   "NAV TRACK", "ASTRO SUN",  "ASTRO MOON"};
static const char *paths[] = {"time",     "time_stat", "sys_stat",  "sys_stat_2", "sys_log",
                              "lora",     "lora_stat", "nav",       "nav_ecef",   "nav_eci",
                              "nav_stat", "nav_sky",   "nav_track", "astro_sun",  "astro_moon",
                              "gnss",     "sys_perf",  "crash"};
static atomic_uint station;
static portMUX_TYPE guard = portMUX_INITIALIZER_UNLOCKED;
static char logbook[12][64];
static unsigned entries;
void note(const char *fmt, ...)
{
    char line[64] = {0};
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof line, fmt, ap);
    va_end(ap);
    portENTER_CRITICAL(&guard);
    memcpy(logbook[entries++ % 12], line, sizeof line);
    portEXIT_CRITICAL(&guard);
    ESP_LOGI("farid", "%s", line);
}
void station_ip(uint32_t ip)
{
    station = ip;
    esp_ip4_addr_t a = {.addr = ip};
    if (ip)
        note("IP " IPSTR, IP2STR(&a));
    else
        note("Wi-Fi connecting");
}
#define NUM(key, value) cJSON_AddNumberToObject(o, key, value)
#define STR(key, value) cJSON_AddStringToObject(o, key, value)
cJSON *page_data(int page, daily_t cache[2])
{
    cJSON *o = cJSON_CreateObject();
    if (!o)
        return NULL;
    mapping_t m = snapshot();
    int64_t now = esp_timer_get_time();
    static const char *sources[] = {"WAIT", "NMEA", "NMEA SAT", "GNSS FIX", "PPS"};
    position_t p;
    switch (page) {
    case TIME_PAGE:
    case DETAIL: {
        STR("source", m.source && now - m.tick > 2 * SECOND ? "HOLDOVER" : sources[m.source]);
        if (m.source) {
            int64_t us = utc_at(m, now);
            time_t sec = us / SECOND;
            char iso[40];
            struct tm t;
            gmtime_r(&sec, &t);
            strftime(iso, sizeof iso, "%Y-%m-%dT%H:%M:%SZ", &t);
            STR("iso8601", iso);
            NUM("time", sec);
            NUM("microsecond", us % SECOND);
        }
        cJSON_AddBoolToObject(o, "ntp_available", fresh(m, now));
        if (page == DETAIL) {
            NUM("baud", m.baud);
            NUM("NMEA", nmea_count());
            NUM("PPS pairs", m.pairs);
            NUM("error us", m.uncertainty);
            NUM("rate ppb", m.ppb);
        }
        break;
    }
    case SYSTEM: {
        esp_ip4_addr_t a = {.addr = atomic_load(&station)};
        char ip[16];
        snprintf(ip, sizeof ip, IPSTR, IP2STR(&a));
        STR("ip", a.addr ? ip : "offline");
        int mv = battery_mv(), meters = home_distance();
        if (mv)
            NUM("battery_v", mv / 1000.);
        else
            cJSON_AddNullToObject(o, "battery_v");
        NUM("cpu_mhz", cpu_mhz());
        NUM("display_timeout_s", display_timeout());
        STR("wifi", wifi_enabled() ? "STA" : "off");
        if (meters >= 0)
            NUM("home_m", meters);
        NUM("uptime_s", now / SECOND);
        NUM("heap_free", esp_get_free_heap_size());
        NUM("internal_free", heap_caps_get_free_size(MALLOC_CAP_INTERNAL));
        NUM("psram_free", heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
        break;
    }
    case BOARD:
        STR("board", "Heltec V4.3");
        STR("cpu", "ESP32-S3");
        STR("idf", esp_get_idf_version());
        NUM("cpu_mhz", cpu_mhz());
        NUM("reset_reason", esp_reset_reason());
        break;
    case LOG: {
        cJSON *a = cJSON_AddArrayToObject(o, "events");
        for (unsigned i = 0; i < 12; i++) {
            char line[64] = {0};
            portENTER_CRITICAL(&guard);
            if (i < entries)
                memcpy(line, logbook[(entries - 1 - i) % 12], sizeof line);
            portEXIT_CRITICAL(&guard);
            if (*line)
                cJSON_AddItemToArray(a, cJSON_CreateString(line));
        }
        break;
    }
    case RADIO:
    case RADIO_STAT:
        radio_data(o, page == RADIO_STAT);
        break;
    case CRASH:
        NUM("reset_reason", esp_reset_reason());
        break;
    case PERF:
        NUM("min_heap", esp_get_minimum_free_heap_size());
        NUM("uptime_s", now / SECOND);
        navigation(page, o, &p);
        break;
    default:
        navigation(page, o, &p);
        if (page == SKY || page == TRACK)
            break;
        NUM("fix", p.quality);
        if (page != SUN && page != MOON)
            NUM("satellites", p.sats);
        if (page == NAV_STAT || page == GNSS)
            NUM("hdop", p.hdop);
        if (!p.quality)
            break;
        if (page == NAV || page == GNSS) {
            NUM("latitude", p.lat);
            NUM("longitude", p.lon);
            NUM("altitude_m", p.alt);
            NUM("km_h", p.speed);
            NUM("course", p.course);
        } else if (page != NAV_STAT && m.source)
            coordinates(page, o, p, utc_at(m, now) / 1e6, cache);
    }
    return o;
}

_Static_assert(sizeof paths / sizeof paths[0] == CRASH + 1, "route count");
#ifdef CONFIG_FARID_LORA_TX
static char token[33];
static esp_err_t send_message(httpd_req_t *req)
{
    char body[250], key[33], address[6], network[4];
    if (!req->content_len || req->content_len >= sizeof body ||
        httpd_req_get_hdr_value_str(req, "X-Farid-Token", key, sizeof key) != ESP_OK ||
        strcmp(key, token) ||
        httpd_req_get_hdr_value_str(req, "X-Address", address, sizeof address) != ESP_OK ||
        httpd_req_get_hdr_value_str(req, "X-Network", network, sizeof network) != ESP_OK ||
        !address[0] || !network[0] || address[strspn(address, "0123456789")] ||
        network[strspn(network, "0123456789")] || atoi(address) > 65535 || atoi(network) > 255)
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid form");
    size_t n = 0;
    while (n < req->content_len) {
        int got = httpd_req_recv(req, body + n, req->content_len - n);
        if (got <= 0)
            return ESP_FAIL;
        n += got;
    }
    body[n] = 0;
    bool ok = strlen(body) == n && radio_send(body, atoi(address), atoi(network));
    if (!ok)
        httpd_resp_set_status(req, "409 Conflict");
    return httpd_resp_sendstr(req, ok ? "Queued" : "Unavailable, busy or invalid message");
}
#endif
static esp_err_t get(httpd_req_t *req)
{
    char path[40];
    size_t len = strcspn(req->uri + 1, "?");
    if (len >= sizeof path)
        return httpd_resp_send_404(req);
    memcpy(path, req->uri + 1, len);
    path[len] = 0;
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    if (!strcmp(path, "nav_track.csv") || !strcmp(path, "nav_track.cvs"))
        return track_csv(req);
    bool json = len > 5 && !strcmp(path + len - 5, ".json");
    if (json)
        path[len - 5] = 0;
    bool form = !strcmp(path, "lora_send") && !json;
    int page = 0;
    if (path[0] && !form) {
        for (; page <= CRASH; page++)
            if (!strcmp(path, paths[page]))
                break;
        if (page > CRASH || (!json && page >= PAGES))
            return httpd_resp_send_404(req);
    }
    if (json) {
        static daily_t cache[2];
        cJSON *obj = page_data(page, cache);
        char *data = obj ? cJSON_PrintUnformatted(obj) : NULL;
        cJSON_Delete(obj);
        if (!data)
            return httpd_resp_send_500(req);
        httpd_resp_set_type(req, "application/json");
        esp_err_t err = httpd_resp_sendstr(req, data);
        cJSON_free(data);
        return err;
    }
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    httpd_resp_set_hdr(req, "X-Frame-Options", "DENY");
#define CHUNK(s)                                                                                   \
    do {                                                                                           \
        if (httpd_resp_sendstr_chunk(req, s) != ESP_OK)                                            \
            return ESP_FAIL;                                                                       \
    } while (0)
    CHUNK("<!doctype html><meta charset=utf-8><meta name=viewport content='width=device-width, "
          "initial-scale=1'><title>FARID</title>"
          "<style>body{background:#0b1520;color:#e1edf5;font:16px/1.6 "
          "monospace;max-width:62em;margin:4vh "
          "auto;padding:1em}nav{display:flex;flex-wrap:wrap;gap:.45em "
          "1em}a{color:#74d7ce}pre{white-space:pre-wrap;overflow-wrap:anywhere}input,button{"
          "padding:.6em;margin:.4em}</style><nav>");
    char line[180];
    for (int i = 0; i < PAGES; i++) {
        snprintf(line, sizeof line, "<a href='/%s'>%s</a>", paths[i], titles[i]);
        CHUNK(line);
    }
    CHUNK("<a href=/lora_send>Send LoRa</a><a href=/gnss.json>GNSS</a><a "
          "href=/sys_perf.json>Performance</a><a href=/crash.json>Reset</a></nav>");
    if (form) {
#ifndef CONFIG_FARID_LORA_TX
        CHUNK("<p>Transmission disabled. Enable LoRa sends under FARID in menuconfig.</p>");
#else
        CHUNK("<h1>Send LoRa</h1><p>868 MHz · unencrypted · attach antenna before sending</p>"
              "<form id=f>Address<input type=number min=0 max=65535 value=0 id=a required>Net "
              "ID<input type=number min=0 max=255 value=0 id=n required><br>"
              "Message<input id=m required maxlength=249 pattern='[ "
              "-~]+'><button>Send</button></form><output id=result></output>"
              "<script>f.onsubmit=async e=>{e.preventDefault();result.textContent=await(await "
              "fetch('/lora_send',{method:'POST',headers:{'X-Farid-Token':'");
        CHUNK(token);
        CHUNK("','X-Address':a.value,'X-Network':n.value},body:m.value})).text()}</script>");
#endif
    } else {
        snprintf(line, sizeof line, "<h1>%s</h1><a id=data href='/%s.json'>JSON</a>", titles[page],
                 paths[page]);
        CHUNK(line);
        if (page == TRACK)
            CHUNK(" <a href=/nav_track.csv>Download CSV</a>");
        CHUNK(
            "<pre id=view>Loading…</pre><script>async function refresh(){try{const r=await "
            "fetch(document.getElementById('data').href);"
            "const obj=await "
            "r.json();view.textContent=Object.entries(obj).map(([k,v])=>k.padEnd(24)+' "
            "'+(Array.isArray(v)?'\\n'+v.map(x=>typeof "
            "x==='string'?x:JSON.stringify(x)).join('\\n'):v)).join('\\n')}"
            "catch{view.textContent='Connection lost'}setTimeout(refresh,2000)}refresh()</script>");
    }
    return httpd_resp_send_chunk(req, NULL, 0);
}
void pages_register(httpd_handle_t http)
{
#ifdef CONFIG_FARID_LORA_TX
    for (int i = 0; i < 4; i++)
        snprintf(token + 8 * i, 9, "%08x", (unsigned)esp_random());
    httpd_uri_t post = {.uri = "/lora_send", .method = HTTP_POST, .handler = send_message};
    ESP_ERROR_CHECK(httpd_register_uri_handler(http, &post));
#endif
    httpd_uri_t all = {.uri = "/*", .method = HTTP_GET, .handler = get};
    ESP_ERROR_CHECK(httpd_register_uri_handler(http, &all));
}
