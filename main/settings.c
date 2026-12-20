#include "farid.h"
#include "esp_log.h"
#include "nvs_flash.h"
#include <stdlib.h>
#include <math.h>

#ifdef CONFIG_FARID_PPS
#define DEFAULT_PPS 1
#else
#define DEFAULT_PPS 0
#endif
settings_t settings = {.baud = 115200, .pps = DEFAULT_PPS};

static bool read_home(nvs_handle_t h, settings_t *s)
{
    char lat[32] = {0}, lon[32] = {0}, *end;
    size_t n = sizeof lat, m = sizeof lon;
    esp_err_t a = nvs_get_str(h, "home_latitude", lat, &n);
    esp_err_t b = nvs_get_str(h, "home_longitude", lon, &m);
    if (a == ESP_ERR_NVS_NOT_FOUND && b == ESP_ERR_NVS_NOT_FOUND)
        return true;
    if (a || b)
        return false;
    if (!*lat && !*lon)
        return true;
    s->home_latitude = strtod(lat, &end);
    if (end == lat || *end || !(fabs(s->home_latitude) <= 90))
        return false;
    s->home_longitude = strtod(lon, &end);
    if (end == lon || *end || !(fabs(s->home_longitude) <= 180))
        return false;
    s->home_set = true;
    return true;
}

static bool read_config(nvs_handle_t h, settings_t *s)
{
    char ip[16], mask[16], gateway[16], dns[16];
    size_t len;
#define READ_STR(key, buf)                                                                         \
    do {                                                                                           \
        len = sizeof(buf);                                                                         \
        if (nvs_get_str(h, key, buf, &len) != ESP_OK)                                              \
            return false;                                                                          \
    } while (0)
    READ_STR("ssid", s->ssid);
    READ_STR("password", s->password);
    READ_STR("ip", ip);
    READ_STR("netmask", mask);
    READ_STR("gateway", gateway);
    READ_STR("dns", dns);
#undef READ_STR
    if (nvs_get_u32(h, "gps_baud", &s->baud) || s->baud < 4800 || s->baud > 115200 ||
        nvs_get_u8(h, "pps", &s->pps) || s->pps > 1 ||
        nvs_get_i32(h, "calibration_us", &s->calibration) || s->calibration < -250000 ||
        s->calibration > 250000)
        return false;
    if (!read_home(h, s))
        note("Invalid HOME ignored");
    if (!ip[0])
        return true;
    s->dns.ip.type = ESP_IPADDR_TYPE_V4;
    return esp_netif_str_to_ip4(ip, &s->address.ip) == ESP_OK && s->address.ip.addr &&
           esp_netif_str_to_ip4(mask, &s->address.netmask) == ESP_OK && s->address.netmask.addr &&
           esp_netif_str_to_ip4(gateway, &s->address.gw) == ESP_OK &&
           (!dns[0] || esp_netif_str_to_ip4(dns, &s->dns.ip.u_addr.ip4) == ESP_OK);
}

void load_settings(void)
{
    settings_t s = {0};
    nvs_handle_t h;
    esp_err_t err = nvs_flash_init_partition("farid_cfg");
    if (!err)
        err = nvs_open_from_partition("farid_cfg", "farid", NVS_READONLY, &h);
    if (!err) {
        bool ok = read_config(h, &s);
        nvs_close(h);
        if (ok) {
            settings = s;
            return;
        }
        err = ESP_ERR_INVALID_ARG;
    }
    ESP_LOGW("config", "farid_cfg: %s, using receiver defaults", esp_err_to_name(err));
}

// A saved estimate seeds the filters. Only fresh PPS can narrow the bias bound.
typedef struct {
    uint32_t baud, checkpoints;
    int32_t delay, ppb;
} checkpoint_t;
static checkpoint_t saved;
static nvs_handle_t state;
static bool ready;

void restore_clock(receiver_t *r)
{
    esp_err_t err = nvs_flash_init_partition("farid_state");
    if (!err)
        err = nvs_open_from_partition("farid_state", "farid", NVS_READWRITE, &state);
    if (err) {
        ESP_LOGW("state", "Persistence disabled: %s", esp_err_to_name(err));
        return;
    }
    ready = true;
    checkpoint_t c;
    size_t size = sizeof c;
    err = nvs_get_blob(state, "clock_v1", &c, &size);
    if (err || size != sizeof c || c.baud != r->baud || c.delay < -250500 || c.delay > 250500 ||
        c.ppb < -500000 || c.ppb > 500000)
        return;
    saved = c;
    r->delay.value = c.delay;
    r->rate.value = c.ppb / 1000.;
    ESP_LOGI("state", "Restored PPS checkpoint %u", (unsigned)c.checkpoints);
}

void save_clock(mapping_t m)
{
    if (!ready || m.source != PPS || !m.calibrated || m.rate_sigma_ppb > 10000 ||
        (saved.baud && saved.delay == m.latency && saved.ppb == m.ppb))
        return;
    checkpoint_t c = {m.baud, saved.checkpoints + 1, m.latency, m.ppb};
    esp_err_t err = nvs_set_blob(state, "clock_v1", &c, sizeof c);
    if (!err)
        err = nvs_commit(state);
    if (!err)
        saved = c;
    else
        ESP_LOGW("state", "Checkpoint failed: %s", esp_err_to_name(err));
}
