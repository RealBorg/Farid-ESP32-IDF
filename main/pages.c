#include "farid_version.h"
#include "tx_power.h"
#include "screen.h"
#include "farid.h"
#include "pages.h"
#include "block.h"
#include "esp_timer.h"
#include "esp_system.h"
#include "esp_wifi.h"
#include "esp_random.h"
#include "esp_log.h"
#include "esp_heap_caps.h"
#include <stdatomic.h>
#include <math.h>
#include <time.h>
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdarg.h>

const char *titles[PAGES] = {"TIME",      "TIME STAT", "SYS STAT",  "SYS LOG",   "LORA",
                             "LORA STAT", "NAV",       "NAV ECEF",  "NAV ECI",   "NAV STAT",
                             "NAV SKY",   "NAV TRACK", "ASTRO SUN", "ASTRO MOON"};
static const char *paths[] = {"time",      "time_stat", "sys_stat",  "sys_log",    "lora",
                              "lora_stat", "nav",       "nav_ecef",  "nav_eci",    "nav_stat",
                              "nav_sky",   "nav_track", "astro_sun", "astro_moon", "gnss"};
static atomic_uint station;
static portMUX_TYPE guard = portMUX_INITIALIZER_UNLOCKED;
static char logbook[7][64];
static unsigned entries;
void note(const char *fmt, ...)
{
    char line[64] = {0};
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof line, fmt, ap);
    va_end(ap);
    portENTER_CRITICAL(&guard);
    memcpy(logbook[entries++ % 7], line, sizeof line);
    portEXIT_CRITICAL(&guard);
    ESP_LOGI("farid", "%s", line);
}
bool station_ready(void)
{
    return atomic_load(&station) != 0;
}
uint32_t local_address(void)
{
    return settings.address.ip.addr ? settings.address.ip.addr : atomic_load(&station);
}
void station_ip(uint32_t ip)
{
    station = ip;
}
#define NUM(key, value) cJSON_AddNumberToObject(o, key, value)
#define STR(key, value) cJSON_AddStringToObject(o, key, value)
cJSON *page_data(int page, daily_t cache[2])
{
    cJSON *o = cJSON_CreateObject();
    if (!o)
        return NULL;
    activity_t activity;
    mapping_t m = receiver_status(&activity);
    int64_t now = esp_timer_get_time();
    position_t p;
    switch (page) {
    case TIME_PAGE:
    case DETAIL: {
        STR("source", clock_source(m, now));
        STR("reference_id", ntp_reference(&m, now));
        NUM("stratum", !strcmp(ntp_reference(&m, now), "LCL") ? 16 : m.stratum ? m.stratum : 1);
        if (m.upstream) {
            esp_ip4_addr_t ref = {.addr = m.upstream};
            char peer[16];
            snprintf(peer, sizeof peer, IPSTR, IP2STR(&ref));
            STR("upstream", peer);
        }
        cJSON_AddBoolToObject(o, "synchronized", strcmp(ntp_reference(&m, now), "LCL") != 0);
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
        cJSON_AddBoolToObject(o, "ntp_available", atomic_load(&station) != 0);
        if (page == DETAIL) {
            mapping_t local = gnss_snapshot();
            mapping_t serial = nmea_snapshot();
            NUM("baud", serial.baud);
            cJSON_AddBoolToObject(o, "nmea", activity.nmea && now - activity.nmea <= 2 * SECOND);
            cJSON_AddBoolToObject(o, "sat", activity.signal && now - activity.signal <= 2 * SECOND);
            cJSON_AddBoolToObject(o, "fix", activity.fix && now - activity.fix <= 2 * SECOND);
            cJSON_AddBoolToObject(o, "pps", local.source == PPS && fresh(local, now));
            cJSON_AddBoolToObject(o, "ntp", atomic_load(&station) != 0);
            NUM("precision", ntp_precision);
            NUM("dispersion_us", dispersion_us(&m, now));
            NUM("frequency_ppb", m.ppb);
            if (serial.wire) {
                NUM("wire_us", serial.wire);
                NUM("latency_us", serial.wire + serial.applied_ns / 1000 + settings.calibration);
            }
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
        wifi_mode_t mode = WIFI_MODE_NULL;
        if (wifi_enabled())
            esp_wifi_get_mode(&mode);
        STR("wifi", mode == WIFI_MODE_NULL ? "OFF"
                    : mode == WIFI_MODE_AP ? "AP"
                    : a.addr               ? "STA"
                                           : "N/C");
        char ssid[33];
        snprintf(ssid, sizeof ssid, "%s", settings.ssid);
        for (char *q = ssid; *q; q++)
            if ((unsigned char)*q < 32)
                *q = ' ';
        STR("ssid", ssid);
        STR("version", FARID_VERSION);
        if (meters >= 0)
            NUM("home_m", meters);
        char uptime[24];
        duration_text(uptime, sizeof uptime, now / SECOND, true);
        STR("uptime", uptime);
        NUM("heap_free", esp_get_free_heap_size());
        NUM("internal_free", heap_caps_get_free_size(MALLOC_CAP_INTERNAL));
        NUM("psram_free", heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
        STR("board", BOARD_NAME);
        STR("cpu", "ESP32-S3");
        STR("idf", esp_get_idf_version());
        NUM("reset_reason", esp_reset_reason());
        break;
    }
    case LOG: {
        cJSON *a = cJSON_AddArrayToObject(o, "events");
        portENTER_CRITICAL(&guard);
        unsigned end = entries;
        portEXIT_CRITICAL(&guard);
        for (unsigned i = 0; i < 7; i++) {
            char line[64] = {0};
            portENTER_CRITICAL(&guard);
            if (i < end)
                memcpy(line, logbook[(end - 1 - i) % 7], sizeof line);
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
    default:
        navigation(page, o, &p);
        if (page == SKY || page == TRACK)
            break;
        if (page == SUN || page == MOON) {
            coordinates(page, o, p, m.source ? utc_at(m, now) / 1e6 : NAN, cache);
            break;
        }
        if (!p.quality)
            break;
        if (page == NAV || page == GNSS) {
            NUM("latitude", p.lat);
            NUM("longitude", p.lon);
            NUM("altitude_m", p.alt);
            NUM("km_h", p.speed);
            NUM("course", p.course);
            if (page == NAV && m.source) {
                time_t sec = utc_at(m, now) / SECOND;
                struct tm t;
                char clock[9];
                gmtime_r(&sec, &t);
                strftime(clock, sizeof clock, "%H:%M:%S", &t);
                STR("clock", clock);
            }
        } else if (page != NAV_STAT && m.source && isfinite(p.alt))
            coordinates(page, o, p, utc_at(m, now) / 1e6, cache);
    }
    return o;
}

_Static_assert(sizeof paths / sizeof paths[0] == GNSS + 1, "route count");
static char token[33];
static esp_err_t send_message(httpd_req_t *req)
{
    char key[33], action[16] = "message";
    if (!settings.lora_tx ||
        httpd_req_get_hdr_value_str(req, "X-Farid-Token", key, sizeof key) != ESP_OK ||
        strcmp(key, token) ||
        (httpd_req_get_hdr_value_len(req, "X-Farid-Action") &&
         httpd_req_get_hdr_value_str(req, "X-Farid-Action", action, sizeof action) != ESP_OK))
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid form");
    bool text_beacon = !strcmp(action, "text-beacon"), ntp_beacon = !strcmp(action, "ntp-beacon");
    char body[250], address[6] = "0", network[4], power[3];
    if ((!text_beacon && !ntp_beacon && strcmp(action, "message")) ||
        httpd_req_get_hdr_value_str(req, "X-Network", network, sizeof network) != ESP_OK ||
        httpd_req_get_hdr_value_str(req, "X-Power", power, sizeof power) != ESP_OK ||
        !network[0] || network[strspn(network, "0123456789")] || atoi(network) > 255 ||
        !power[0] || power[strspn(power, "0123456789")] || radio_drive(atoi(power)) < -9 ||
        (!ntp_beacon &&
         (httpd_req_get_hdr_value_str(req, "X-Address", address, sizeof address) != ESP_OK ||
          !address[0] || address[strspn(address, "0123456789")] || atoi(address) > 65535)))
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid form");
    unsigned addr = atoi(address), net = atoi(network);
    int dbm = atoi(power);
    if (text_beacon || ntp_beacon) {
        if (req->content_len)
            return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid beacon request");
        bool ok = text_beacon ? radio_send_beacon(addr, net, dbm) : send_ntp_beacon(net, dbm);
        if (!ok)
            httpd_resp_set_status(req, "409 Conflict");
        return httpd_resp_sendstr(req, text_beacon
            ? (ok ? "Text beacon queued" : "No fresh fix/time or radio busy")
            : (ok ? "NTP beacon queued" : "No valid IP/clock, interval too short or radio busy"));
    }
    if (!req->content_len || req->content_len >= sizeof body)
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid form");
    size_t n = 0;
    while (n < req->content_len) {
        int got = httpd_req_recv(req, body + n, req->content_len - n);
        if (got <= 0)
            return ESP_FAIL;
        n += got;
    }
    body[n] = 0;
    bool ok = strlen(body) == n && radio_send(body, addr, net, dbm);
    if (!ok)
        httpd_resp_set_status(req, "409 Conflict");
    return httpd_resp_sendstr(req, ok ? "Queued" : "Unavailable, busy or invalid message");
}
// Text responses are inserted with textContent, including untrusted radio messages.
// The clock sends the same seven SSD1306 pixel rows used by the physical screen.
static esp_err_t face(httpd_req_t *req, int page, daily_t cache[2])
{
    cJSON *obj = page_data(page, cache);
    if (!obj)
        return httpd_resp_send_500(req);
    screen_t v;
    layout(&v, page, obj, esp_timer_get_time() / 3000000);
    cJSON_Delete(obj);
    httpd_resp_set_type(req, "text/plain; charset=utf-8");
    char body[256];
    if (page == NAV && v.rows[0][0])
        httpd_resp_set_hdr(req, "X-Position", "1");
    if ((page == ECI || page == ECEF) && v.rows[0][0] == 'X')
        httpd_resp_set_hdr(req, "X-Vector", "1");
    if (v.time[0]) {
        static uint8_t pixels[1024]; // Only the HTTP task uses this buffer.
        memset(pixels, 0, sizeof pixels);
        draw_clock(pixels, &v);
        snprintf(body, sizeof body, "%s\n%s %s UTC\n", v.right, v.date, v.time);
        httpd_resp_set_hdr(req, "X-Clock", "1");
        if (httpd_resp_sendstr_chunk(req, body) != ESP_OK)
            return ESP_FAIL;
        const char hex[] = "0123456789abcdef";
        for (int i = 128; i < 1024; i += 128) {
            for (int j = 0; j < 128; j++) {
                body[2 * j] = hex[pixels[i + j] >> 4];
                body[2 * j + 1] = hex[pixels[i + j] & 15];
            }
            if (httpd_resp_send_chunk(req, body, sizeof body) != ESP_OK)
                return ESP_FAIL;
        }
        return httpd_resp_send_chunk(req, NULL, 0);
    }
    int n = snprintf(body, sizeof body, "%s\n", v.right);
    for (int i = 0; i < 7; i++)
        n += snprintf(body + n, sizeof body - n, "%s\n", v.rows[i]);
    return httpd_resp_send(req, body, n);
}
static esp_err_t get(httpd_req_t *req)
{
    char path[40];
    size_t len = strcspn(req->uri + 1, "?");
    if (len >= sizeof path)
        return httpd_resp_send_404(req);
    memcpy(path, req->uri + 1, len);
    path[len] = 0;
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    if (!strcmp(path, "nav_track.csv") || !strcmp(path, "nav_track.cvs") ||
        !strcmp(path, "track.csv"))
        return track_csv(req);
    bool json = len > 5 && !strcmp(path + len - 5, ".json");
    if (json)
        path[len - 5] = 0;
    bool form = !strcmp(path, "lora_send") && !json;
    int page = 0;
    if (path[0] && !form) {
        for (; page <= GNSS; page++)
            if (!strcmp(path, paths[page]))
                break;
        if (page > GNSS || (!json && page >= PAGES))
            return httpd_resp_send_404(req);
    }
    static daily_t cache[2];
    if (!json && !form && !strcmp(req->uri + 1 + len, "?screen"))
        return face(req, page, cache);
    if (json) {
        cJSON *obj = page == NAV ? nav_response() : page_data(page, cache);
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
    CHUNK(
        "<!doctype html><html lang=en><head><meta charset=utf-8><meta name=viewport "
        "content='width=device-width,initial-scale=1'>"
        "<title>FARID</title><style>"
        "body{margin:5vh auto;padding:0 "
        "4vw;max-width:44rem;background:#0d1419;color:#dbfaf2;font:16px/1.5 monospace}"
        "nav,footer{display:flex;flex-wrap:wrap;gap:.45em "
        "1em;font-size:.88rem}a{color:#90c9c0;text-decoration:none}"
        "a:hover,a[aria-current]{color:white;text-decoration:underline;text-underline-offset:.25em}"
        "main{margin:1.6rem 0;background:#030909;border:1px solid "
        "#43716d;font-size:min(3.35vw,1.58rem)}"
        "header{display:flex;justify-content:space-between;font-weight:bold;background:#b9f4e3;"
        "color:#0b211f;padding:.12em .65em}"
        "pre{margin:0;padding:.6em 1em;line-height:1.68;min-height:11.76em;font-family:inherit}"
        "pre strong{display:block;font:normal 1.8em/1.7 monospace;text-align:center}"
        "canvas{width:100%;image-rendering:pixelated;vertical-align:top}input,button{padding:.6em;"
        "margin:.4em}</style></head><body><nav>");
    char line[512];
    for (int i = 0; i < PAGES; i++) {
        snprintf(line, sizeof line, "<a href='/%s'%s>%s</a>", paths[i],
                 !form && i == page ? " aria-current=page" : "", titles[i]);
        CHUNK(line);
    }
    CHUNK("<a href=/lora_send>Send LoRa</a></nav>");
    if (form) {
        snprintf(
            line, sizeof line,
            "<h1>Send LoRa</h1><p>%d MHz · unencrypted · attach antenna before sending</p><form "
            "id=f>",
            850 + settings.lora_channel);
        CHUNK(line);
        if (settings.lora_tx)
            CHUNK("<fieldset>");
        else
            CHUNK("<p>Transmission disabled. Set lora.tx to 1 in config.json and reboot.</p>"
                  "<fieldset disabled>");
        snprintf(line, sizeof line,
                 "<label>Address<input type=number min=0 max=65535 value=%d id=a "
                 "required></label><label>Net "
                 "ID<input type=number min=0 max=255 value=%d id=n required></label><br>"
                 "<label>TX power (dBm) <input type=number min=4 max=%d value=%d id=p "
                 "required></label> <output id=w></output><br>"
                 "Message<input id=m required maxlength=249 pattern='[ "
                 "-~]+'><button type=submit>Send</button>",
                 settings.lora_addr, settings.lora_netid, MAX_TX_DBM, settings.lora_pwr);
        CHUNK(line);
        CHUNK("<p>Both beacons use Net ID and TX power above. "
              "NTP uses the device IPv4 address instead of Address.</p>"
              "<button type=button id=tb>Send text beacon</button>"
              "<button type=button id=nb>Send ntp beacon</button>"
              "</fieldset></form><output id=result></output>");
        if (settings.lora_tx) {
            CHUNK("<script>p.oninput=()=>w.textContent=(10**(p.value/10)).toFixed(1)+' mW "
                  "nominal';p.oninput();async function send(action,body=''){"
                  "const ntp=action==='ntp-beacon';"
                  "if((!ntp&&!a.reportValidity())||!n.reportValidity()||!p.reportValidity())return;"
                  "const headers={'X-Farid-Token':'");
            CHUNK(token);
            CHUNK("','X-Farid-Action':action,'X-Network':n.value,'X-Power':p.value};"
                  "if(!ntp)headers['X-Address']=a.value;"
                  "try{result.textContent=await(await fetch('/lora_send',{method:'POST',headers,body})).text()}"
                  "catch{result.textContent='Connection lost'}}"
                  "f.onsubmit=e=>{e.preventDefault();send('message',m.value)};"
                  "tb.onclick=()=>send('text-beacon');nb.onclick=()=>send('ntp-beacon');"
                  "</script>");
        }
    } else {
        snprintf(line, sizeof line,
                 "<main><header>%s<span id=badge></span></header>"
                 "<pre id=rows>Loading...</pre><canvas hidden width=128 height=56></canvas></main>"
                 "<footer><a href='/%s.json'>JSON</a>",
                 page == TIME_PAGE ? "UTC" : titles[page], paths[page]);
        CHUNK(line);
        CHUNK("<a href=/gnss.json>GNSS</a>");
        if (page == TRACK)
            CHUNK("<a href=/nav_track.csv>Download CSV</a>");
        CHUNK(
            "</footer><script>"
            "const c=document.querySelector('canvas'),ctx=c.getContext('2d'),"
            "rows=document.querySelector('pre'),badge=document.querySelector('#badge');"
            "async function refresh(){let wait=1500;try{"
            "const r=await fetch('?screen');if(!r.ok)throw Error();"
            "const [status,...data]=(await r.text()).split('\\n');badge.textContent=status;"
            "c.hidden=!r.headers.has('X-Clock');rows.hidden=!c.hidden;"
            "if(r.headers.has('X-Vector')){const xyz=document.createElement('strong');"
            "xyz.style.font='1.45em/2 "
            "monospace';xyz.textContent=[data[0],data[2],data[4]].join('\\n');"
            "rows.replaceChildren(xyz,data[6])}else "
            "if(r.headers.has('X-Position')){const "
            "big=document.createElement('strong');big.textContent=data[0]+'\\n'+data[1];rows."
            "replaceChildren(big,data[6])}else if(c.hidden){rows.textContent=data.join('\\n')}else{"
            "wait=1000;c.setAttribute('aria-label',data[0]);const bitmap=data[1];"
            "ctx.clearRect(0,0,128,56);ctx.fillStyle='#dbfaf2';"
            "for(let i=0;i<896;i++){const b=parseInt(bitmap.slice(2*i,2*i+2),16);"
            "for(let j=0;j<8;j++)if(b&(1<<j))ctx.fillRect(i%128,8*(i>>7)+j,1,1)}}"
            "}catch{badge.textContent='OFFLINE';c.hidden=true;rows.hidden=false;rows.textContent="
            "'Connection lost'}"
            "setTimeout(refresh,wait)}refresh()</script>");
    }
    CHUNK("</body></html>");
    return httpd_resp_send_chunk(req, NULL, 0);
}
void pages_register(httpd_handle_t http)
{
    if (settings.lora_tx) {
        for (int i = 0; i < 4; i++)
            snprintf(token + 8 * i, 9, "%08x", (unsigned)esp_random());
        httpd_uri_t post = {.uri = "/lora_send", .method = HTTP_POST, .handler = send_message};
        ESP_ERROR_CHECK(httpd_register_uri_handler(http, &post));
    }
    httpd_uri_t clear = {.uri = "/nav_track.csv", .method = HTTP_DELETE, .handler = track_delete};
    ESP_ERROR_CHECK(httpd_register_uri_handler(http, &clear));
    httpd_uri_t all = {.uri = "/*", .method = HTTP_GET, .handler = get};
    ESP_ERROR_CHECK(httpd_register_uri_handler(http, &all));
}
