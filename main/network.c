#include "policy.h"
#include "clock_report.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include <stdatomic.h>
#include "farid.h"
#include "observations.h"
#include "gnss_http.h"
#include "pages.h"
#include "esp_event.h"
#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "esp_wifi_default.h"
#include "freertos/task.h"
#include "lwip/sockets.h"
#include <inttypes.h>
#include <stdio.h>
#include <string.h>

static void serve(void *arg)
{
    static history_t history;
    uint8_t input[512], output[48];
    struct sockaddr_in local = {
        .sin_family = AF_INET, .sin_port = htons(123), .sin_addr.s_addr = htonl(INADDR_ANY)};
    for (;;) {
        int fd = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
        if (fd >= 0 && bind(fd, (struct sockaddr *)&local, sizeof local) == 0) {
            memset(&history, 0, sizeof history);
            for (;;) {
                struct sockaddr_in peer;
                socklen_t len = sizeof peer;
                int n = recvfrom(fd, input, sizeof input, 0, (struct sockaddr *)&peer, &len);
                int64_t tick = esp_timer_get_time();
                if (n < 0)
                    break;
                mapping_t m = snapshot();
                exchange_t x;
                if (!reply(&history, peer.sin_addr.s_addr, input, n, m, tick, output, &x))
                    continue;
                transmit(output, x, utc_at(m, esp_timer_get_time()));
                if (sendto(fd, output, sizeof output, 0, (struct sockaddr *)&peer, len) ==
                    sizeof output)
                    remember(&history, peer.sin_addr.s_addr, x, tick,
                             utc_at(m, esp_timer_get_time()));
            }
        }
        if (fd >= 0)
            close(fd);
        ESP_LOGW("ntp", "reopening UDP listener");
        vTaskDelay(pdMS_TO_TICKS(1000));
    }
}
static bool send_report(void *req, const char *data, size_t len)
{
    return httpd_resp_send_chunk(req, data, len) == ESP_OK;
}

static esp_err_t status(httpd_req_t *req)
{
    // One httpd task serves this synchronous handler. Copy before any I/O.
    static clock_bank_t report;
    mapping_t m = clock_snapshot(&report, NULL);
    int64_t now = report.now;
    char body[1536], epoch[32] = "null", dispersion[32] = "null";
    const mapping_t *pps = &report.clocks[PPS_SLOT], *serial = &report.clocks[serial_slot(&report)];
    mapping_t adjusted = serving_clock(&report, serial_slot(&report));
    snprintf(dispersion, sizeof dispersion, "%" PRId64, dispersion_us(&m, now));
    if (m.source)
        snprintf(epoch, sizeof epoch, "%" PRId64, utc_at(m, now));
    esp_ip4_addr_t ref = {.addr = m.upstream};
    char peer[16] = "";
    if (m.upstream)
        snprintf(peer, sizeof peer, IPSTR, IP2STR(&ref));
    int n = snprintf(
        body, sizeof body,
        "{\"ntp_client_status\":\"%s\",\"source\":\"%s\",\"reference_id\":\"%s\",\"ntp_available\":true,\"synchronized\":%s,"
        "\"upstream\":\"%s\",\"stratum\":%u,\"utc_us\":%s,\"age_us\":%" PRId64 ","
        "\"frequency_ppb\":%" PRId32 ",\"uncertainty_us\":%" PRId32 ",\"pps_pairs\":%" PRIu32 ","
        "\"gps_baud\":%" PRIu32 ",\"wire_delay_us\":%" PRId32 ",\"latency_calibrated\":%s,"
        "\"effective_latency_us\":%" PRId32 ",\"phase_resets\":%" PRIu32
        ",\"raw_offset_us\":%" PRId64 ",\"last_step_us\":%" PRId64 ","
        "\"last_step_tick_us\":%" PRId64 ",\"sample_tick_us\":%" PRId64 ","
        "\"nmea_sigma_us\":%" PRIu32 ",\"pps_sigma_us\":%" PRIu32 ","
        "\"precision\":%d,\"dispersion_us\":%s,\"phase_sigma_us\":%" PRIu32
        ",\"frequency_sigma_ppb\":%" PRIu32 ",\"pps_age_us\":%" PRId64
        ",\"nmea_baseline_us\":%" PRId64 ",\"rate_walk_ppm2_s\":%.6g",
        ip_client_status(), clock_source(m, now), ntp_reference(&m, now),
        !strcmp(ntp_reference(&m, now), "LCL") ? "false" : "true", peer,
        (unsigned)(!strcmp(ntp_reference(&m, now), "LCL") ? 16
                   : m.stratum                            ? m.stratum
                                                          : 1),
        epoch, m.source ? now - m.tick : INT64_C(-1), m.ppb, m.uncertainty, pps->pairs,
        serial->baud, serial->wire, adjusted.calibrated ? "true" : "false",
        serial->wire + adjusted.applied_ns / 1000 + settings.calibration, m.revision, m.raw, m.step,
        m.step_tick, m.tick, serial->nmea_sigma, pps->pps_sigma, ntp_precision, dispersion,
        m.phase_sigma, m.rate_sigma_ppb, pps->pps_tick ? now - pps->pps_tick : INT64_C(-1),
        serial->baseline_us, pps->walk);
    if (n < 0 || (size_t)n >= sizeof body)
        return httpd_resp_send_500(req);
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    if (!send_report(req, body, n) || !clock_report(&report, send_report, req))
        return ESP_FAIL;
    return httpd_resp_send_chunk(req, NULL, 0);
}
// The IDF event loop owns link state and all stop/start/reconnect decisions.
static ESP_EVENT_DEFINE_BASE(HOME_EVENT);
static atomic_int active, policy;
static bool auto_stopped;
static atomic_int distance = -1;
static bool connected, connecting;
static atomic_bool network_ready;
typedef struct { enum link_mode mode; QueueHandle_t reply; } link_request_t;
static esp_netif_t *ap;

enum link_mode network_mode(void)
{
    return active;
}
enum link_mode network_policy(void)
{
    return policy;
}
bool ap_available(void)
{
    return ap != NULL;
}

bool wifi_enabled(void)
{
    return active != LINK_OFF;
}

// Each caller owns its completion mailbox. The event loop is the sole
// owner of the transitions; concurrent OLED/USB requests cannot steal ACKs.
bool network_select(enum link_mode mode)
{
    if (!network_ready)
        return mode == LINK_OFF;
    if (mode == LINK_AP && !ap_available())
        return false;
    StaticQueue_t storage;
    bool result;
    QueueHandle_t reply = xQueueCreateStatic(1, sizeof result, (uint8_t *)&result, &storage);
    link_request_t request = {mode, reply};
    if (esp_event_post(HOME_EVENT, 1, &request, sizeof request, pdMS_TO_TICKS(500)) != ESP_OK) {
        vQueueDelete(reply);
        return false;
    }
    // Accepted requests must finish before the stack-owned reply is destroyed.
    bool ok = false;
    xQueueReceive(reply, &ok, portMAX_DELAY);
    vQueueDelete(reply);
    return ok;
}

static bool switch_to(enum link_mode mode)
{
    if (active == (int)mode)
        return true;
    if (active != LINK_OFF && esp_wifi_stop() != ESP_OK)
        return false;
    active = LINK_OFF;
    connected = connecting = false;
    station_ip(0);
    distance = -1;
    if (mode == LINK_OFF)
        return true;
    wifi_config_t cfg = {0};
    bool access = mode == LINK_AP;
    if (access) {
        memcpy(cfg.ap.ssid, settings.ssid, sizeof cfg.ap.ssid);
        cfg.ap.ssid_len = strlen(settings.ssid);
        memcpy(cfg.ap.password, settings.password, sizeof cfg.ap.password);
        cfg.ap.authmode = WIFI_AUTH_WPA2_PSK;
        cfg.ap.max_connection = 4;
        cfg.ap.channel = 1;
    } else {
        memcpy(cfg.sta.ssid, settings.ssid, sizeof cfg.sta.ssid);
        memcpy(cfg.sta.password, settings.password, sizeof cfg.sta.password);
    }
    if (esp_wifi_set_mode(access ? WIFI_MODE_AP : WIFI_MODE_STA) ||
        esp_wifi_set_config(access ? WIFI_IF_AP : WIFI_IF_STA, &cfg) || esp_wifi_start())
        return false;
    active = mode;
    if (!access)
        ESP_ERROR_CHECK_WITHOUT_ABORT(esp_wifi_set_ps(WIFI_PS_NONE));
    return true;
}

int home_distance(void)
{
    return distance;
}

void network_poll(void)
{
    if (settings.home_set && policy == LINK_AUTO)
        ESP_ERROR_CHECK_WITHOUT_ABORT(esp_event_post(HOME_EVENT, 0, NULL, 0, 0));
}

static void events(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    if (base == HOME_EVENT && id == 1) {
        link_request_t request = *(link_request_t *)data;
        enum link_mode next = request.mode;
        if (next == LINK_OFF)
            auto_stopped = policy == LINK_AUTO && active == LINK_OFF;
        enum link_mode desired = next == LINK_AUTO ? (auto_stopped ? LINK_OFF : LINK_STA) : next;
        bool ok = switch_to(desired);
        policy = ok ? (int)next : active;
        xQueueSend(request.reply, &ok, 0);
        return;
    }
    if (active == LINK_AP) {
        if (base == WIFI_EVENT && id == WIFI_EVENT_AP_START) {
            // Recheck on every start, including return from standby.
            esp_netif_dhcp_status_t status;
            if (esp_netif_dhcps_get_status(ap, &status) == ESP_OK &&
                status != ESP_NETIF_DHCP_STARTED)
                ESP_ERROR_CHECK_WITHOUT_ABORT(esp_netif_dhcps_start(ap));
            esp_netif_ip_info_t info;
            if (esp_netif_get_ip_info(ap, &info) == ESP_OK)
                station_ip(info.ip.addr);
        }
        return;
    }
    if (policy == LINK_OFF || (active == LINK_OFF && base != HOME_EVENT))
        return;
    if (base == IP_EVENT) {
        ip_event_got_ip_t *ip = data;
        station_ip(ip->ip_info.ip.addr);
        ESP_LOGI("wifi", "http://" IPSTR "/time_stat.json", IP2STR(&ip->ip_info.ip));
        return;
    }
    if (base == WIFI_EVENT) {
        if (id == WIFI_EVENT_STA_CONNECTED) {
            connected = true;
            if (settings.address.ip.addr)
                station_ip(settings.address.ip.addr);
            connecting = false;
            return;
        }
        if (id != WIFI_EVENT_STA_START && id != WIFI_EVENT_STA_DISCONNECTED)
            return;
        connected = connecting = false;
        station_ip(0);
    }
    position_t p;
    bool enabled = active == LINK_STA;
    bool valid = policy == LINK_AUTO && settings.home_set && current_position(&p);
    double meters =
        valid ? distance_m(p.lat, p.lon, settings.home_latitude, settings.home_longitude) : -1;
    distance = valid ? (int)lround(meters) : -1;
    bool run = want_wifi(locate(valid, meters), enabled, connected);
    if (run != enabled) {
        if (switch_to(run ? LINK_STA : LINK_OFF))
            note("Wi-Fi %s at %.0f m", run ? "on" : "off", meters);
    } else if (run && !connected && !connecting) {
        connecting = ESP_ERROR_CHECK_WITHOUT_ABORT(esp_wifi_connect()) == ESP_OK;
    }
}
void network_start(void)
{
    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    esp_netif_t *sta = esp_netif_create_default_wifi_sta();
    ESP_ERROR_CHECK(sta ? ESP_OK : ESP_FAIL);
    if (settings.address.ip.addr) {
        ESP_ERROR_CHECK(esp_netif_dhcpc_stop(sta));
        ESP_ERROR_CHECK(esp_netif_set_ip_info(sta, &settings.address));
        if (settings.dns.ip.u_addr.ip4.addr)
            ESP_ERROR_CHECK(esp_netif_set_dns_info(sta, ESP_NETIF_DNS_MAIN, &settings.dns));
    }
    if (settings.address.ip.addr && strlen(settings.password) >= 8) {
        // The device keeps its station address. Only clients obtain leases.
        ap = esp_netif_create_default_wifi_ap();
        ESP_ERROR_CHECK(ap ? ESP_OK : ESP_ERR_NO_MEM);
        esp_netif_ip_info_t info = settings.address;
        info.gw = info.ip;
        esp_err_t err = esp_netif_dhcps_stop(ap);
        if (err != ESP_ERR_ESP_NETIF_DHCP_ALREADY_STOPPED)
            ESP_ERROR_CHECK(err);
        ESP_ERROR_CHECK(esp_netif_set_ip_info(ap, &info));
        ESP_ERROR_CHECK(esp_netif_dhcps_start(ap));
    }
    wifi_init_config_t init = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&init));
    ESP_ERROR_CHECK(esp_wifi_set_storage(WIFI_STORAGE_RAM));
    ESP_ERROR_CHECK(esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, events, NULL));
    ESP_ERROR_CHECK(esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, events, NULL));
    ESP_ERROR_CHECK(esp_event_handler_register(HOME_EVENT, 0, events, NULL));
    ESP_ERROR_CHECK(esp_event_handler_register(HOME_EVENT, 1, events, NULL));
    network_ready = true;
    ip_client_start();
    if (!network_select(LINK_AUTO))
        note("Wi-Fi start failed");
    ESP_ERROR_CHECK(xTaskCreatePinnedToCore(serve, "ntp", 6144, NULL, 16, NULL, 1) == pdPASS
                        ? ESP_OK
                        : ESP_ERR_NO_MEM);
    httpd_handle_t http;
    httpd_config_t config = HTTPD_DEFAULT_CONFIG();
    config.max_uri_handlers = 16;
    config.stack_size = 12288;
    config.max_open_sockets = 3;
    config.lru_purge_enable = true;
    config.uri_match_fn = httpd_uri_match_wildcard;
    ESP_ERROR_CHECK(httpd_start(&http, &config));
    httpd_uri_t uri = {.uri = "/time_stat.json", .method = HTTP_GET, .handler = status};
    ESP_ERROR_CHECK(httpd_register_uri_handler(http, &uri));
    observations_register(http);
    gnss_http_register(http); // Register exact routes before pages' GET wildcard.
    pages_register(http);
    stream_start();
}
