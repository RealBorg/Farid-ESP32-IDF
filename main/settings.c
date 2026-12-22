#include "farid.h"
#include "esp_log.h"
#include "cJSON.h"
#include "lwip/inet.h"
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#ifndef CONFIG_PATH
#define CONFIG_PATH "/tracks/config.json"
#endif
#define TEMP_PATH CONFIG_PATH ".tmp"
#define KEY cJSON_GetObjectItemCaseSensitive

#ifdef CONFIG_FARID_PPS
#define DEFAULT_PPS 1
#else
#define DEFAULT_PPS 0
#endif
static const settings_t defaults = {.baud = 115200,
                                    .pps = DEFAULT_PPS,
                                    .lora_channel = 18,
                                    .lora_sf = 7,
                                    .lora_cr = 1,
                                    .lora_pwr = 22};
settings_t settings;

static bool fields(cJSON *obj, const char *names)
{
    if (!cJSON_IsObject(obj))
        return false;
    cJSON *item;
    cJSON_ArrayForEach(item, obj)
    {
        const char *key = item->string;
        if (KEY(obj, key) != item || !*key || strchr(key, ' '))
            return false;
        size_t n = strlen(key);
        const char *p = names;
        while (*p && (strncmp(p, key, n) || (p[n] && p[n] != ' '))) {
            p = strchr(p, ' ');
            if (!p)
                return false;
            p++;
        }
        if (!*p)
            return false;
    }
    return true;
}

static bool string(cJSON *obj, const char *key, char *out, size_t cap)
{
    cJSON *v = KEY(obj, key);
    const char *s = v ? cJSON_GetStringValue(v) : "";
    if (!s || strlen(s) >= cap || strpbrk(s, "\r\n"))
        return false;
    strcpy(out, s);
    return true;
}

static bool network(cJSON *net, settings_t *s)
{
    char ip[16], mask[16], gateway[16], dns[16];
#define STR(name, buf) string(net, name, buf, sizeof(buf))
    if (!fields(net, "ssid psk ip netmask gateway dns home_latitude home_longitude") ||
        !STR("ssid", s->ssid) || !STR("psk", s->password) || !STR("ip", ip) ||
        !STR("netmask", mask) || !STR("gateway", gateway) || !STR("dns", dns))
        return false;
#undef STR
    size_t n = strlen(s->password);
    if ((n && n < 8) || (n == 64 && strspn(s->password, "0123456789abcdefABCDEF") != 64))
        return false;
    cJSON *lat = KEY(net, "home_latitude"), *lon = KEY(net, "home_longitude");
    if (lat || lon) {
        if (!cJSON_IsNumber(lat) || !cJSON_IsNumber(lon) || fabs(lat->valuedouble) > 90 ||
            fabs(lon->valuedouble) > 180)
            return false;
        s->home_set = true;
        s->home_latitude = lat->valuedouble;
        s->home_longitude = lon->valuedouble;
    }
    if (!*ip)
        return true;
    s->dns.ip.type = ESP_IPADDR_TYPE_V4;
    if (esp_netif_str_to_ip4(ip, &s->address.ip) ||
        esp_netif_str_to_ip4(mask, &s->address.netmask) ||
        esp_netif_str_to_ip4(gateway, &s->address.gw) ||
        (*dns && esp_netif_str_to_ip4(dns, &s->dns.ip.u_addr.ip4)))
        return false;
    uint32_t a = ntohl(s->address.ip.addr), g = ntohl(s->address.gw.addr),
             m = ntohl(s->address.netmask.addr);
    return m && !(~m & (~m + 1)) && a != g && (a & m) == (g & m) && (a & ~m) && (g & ~m) &&
           (a & ~m) != ~m && (g & ~m) != ~m && (a >> 28) != 14 && (g >> 28) != 14;
}

static bool integer(cJSON *v, double lo, double hi)
{
    return cJSON_IsNumber(v) && v->valuedouble >= lo && v->valuedouble <= hi &&
           trunc(v->valuedouble) == v->valuedouble;
}

typedef struct {
    uint32_t baud, checkpoints;
    int32_t delay, ppb;
} checkpoint_t;
static checkpoint_t saved, boot;
static bool ready;

static bool decode(cJSON *root, settings_t *s, checkpoint_t *c)
{
    if (!fields(root, "net gnss lora tracking clock"))
        return false;
    *s = defaults;
    cJSON *net = KEY(root, "net"), *gnss = KEY(root, "gnss"), *lora = KEY(root, "lora"),
          *track = KEY(root, "tracking"), *clock = KEY(root, "clock");
    if (!network(net, s) || !fields(gnss, "baud pps calibration_us") ||
        !fields(lora, "channel bw sf cr pwr netid addr beacon") || !fields(track, "autosave"))
        return false;
#define NUM(obj, key, dst, lo, hi)                                                                 \
    do {                                                                                           \
        cJSON *v = KEY(obj, key);                                                                  \
        if (v) {                                                                                   \
            if (!integer(v, lo, hi))                                                               \
                return false;                                                                      \
            dst = v->valuedouble;                                                                  \
        }                                                                                          \
    } while (0)
    NUM(gnss, "baud", s->baud, 4800, 115200);
    NUM(gnss, "pps", s->pps, 0, 1);
    NUM(gnss, "calibration_us", s->calibration, -250000, 250000);
    NUM(lora, "channel", s->lora_channel, 0, 80);
    NUM(lora, "bw", s->lora_bw, 0, 2);
    NUM(lora, "sf", s->lora_sf, 7, 12);
    NUM(lora, "cr", s->lora_cr, 1, 4);
    NUM(lora, "pwr", s->lora_pwr, 10, 22);
    NUM(lora, "netid", s->lora_netid, 0, 255);
    NUM(lora, "addr", s->lora_addr, 0, 65535);
    NUM(lora, "beacon", s->beacon_interval, 0, UINT32_MAX);
    NUM(track, "autosave", s->tracking_autosave, 0, UINT32_MAX);
    if (clock) {
        if (!fields(clock, "baud checkpoints delay_us ppb") || cJSON_GetArraySize(clock) != 4)
            return false;
        NUM(clock, "baud", c->baud, 4800, 115200);
        NUM(clock, "checkpoints", c->checkpoints, 0, UINT32_MAX);
        NUM(clock, "delay_us", c->delay, -250500, 250500);
        NUM(clock, "ppb", c->ppb, -500000, 500000);
    }
#undef NUM
    return true;
}

char *config_read(void)
{
    FILE *f = fopen(CONFIG_PATH, "rb");
    if (!f)
        return NULL;
    char *data = malloc(CONFIG_LIMIT + 1);
    if (data) {
        size_t n = fread(data, 1, CONFIG_LIMIT + 1, f);
        if (!n || n > CONFIG_LIMIT || ferror(f) || memchr(data, 0, n)) {
            free(data);
            data = NULL;
        } else
            data[n] = 0;
    }
    fclose(f);
    return data;
}

static bool replace_config(const char *data)
{
    size_t n = strlen(data);
    if (n > CONFIG_LIMIT)
        return false;
    FILE *f = fopen(TEMP_PATH, "wb");
    if (!f)
        return false;
    bool ok = fwrite(data, 1, n, f) == n && !fflush(f) && !fsync(fileno(f));
    if (fclose(f) || !ok || rename(TEMP_PATH, CONFIG_PATH)) {
        unlink(TEMP_PATH);
        return false;
    }
    return true;
}

// Bound nesting before passing external input to the recursive cJSON parser.
static cJSON *parse(const char *data)
{
    if (!data || strstr(data, "\\u0000"))
        return NULL;
    int depth = 0;
    bool quoted = false;
    for (const char *p = data; *p; ++p) {
        if (quoted && *p == '\\' && p[1])
            ++p;
        else if (*p == '"')
            quoted = !quoted;
        else if (!quoted && (*p == '[' || (*p == '{' && ++depth > 2)))
            return NULL;
        else if (!quoted && *p == '}')
            --depth;
    }
    return cJSON_ParseWithOpts(data, NULL, true);
}

// Writes run under the housekeeping mutex. A pending upload belongs to the next boot.
bool config_write(const char *data)
{
    settings_t s;
    checkpoint_t c = {0};
    cJSON *root = parse(data);
    bool ok = decode(root, &s, &c) && replace_config(data);
    cJSON_Delete(root);
    if (ok)
        ready = false;
    return ok;
}

void load_settings(void)
{
    char *data = config_read();
    cJSON *root = parse(data);
    free(data);
    ready = decode(root, &settings, &saved);
    boot = ready ? saved : (checkpoint_t){0};
    cJSON_Delete(root);
    if (!ready) {
        settings = defaults;
        ESP_LOGW("config", "Missing or invalid config.json, using receiver defaults");
    }
}

void restore_clock(receiver_t *r)
{
    if (!boot.baud || boot.baud != (uint32_t)r->baud)
        return;
    r->delay = boot.delay;
    r->initial_ppm = boot.ppb / 1000.;
    ESP_LOGI("state", "Restored PPS checkpoint %u", (unsigned)boot.checkpoints);
}

void save_clock(mapping_t m)
{
    if (!ready || m.source != PPS || !m.calibrated || m.rate_sigma_ppb > 10000 ||
        (saved.baud && saved.delay == m.latency && saved.ppb == m.ppb))
        return;
    checkpoint_t c = {m.baud, saved.checkpoints + 1, m.latency, m.ppb};
    char *data = config_read();
    cJSON *root = parse(data);
    free(data);
    cJSON_DeleteItemFromObjectCaseSensitive(root, "clock");
    cJSON *clock = root ? cJSON_AddObjectToObject(root, "clock") : NULL;
    if (clock && cJSON_AddNumberToObject(clock, "baud", c.baud) &&
        cJSON_AddNumberToObject(clock, "checkpoints", c.checkpoints) &&
        cJSON_AddNumberToObject(clock, "delay_us", c.delay) &&
        cJSON_AddNumberToObject(clock, "ppb", c.ppb)) {
        char *out = cJSON_Print(root);
        if (out && replace_config(out))
            saved = c;
        else
            ESP_LOGW("state", "Checkpoint failed");
        cJSON_free(out);
    }
    cJSON_Delete(root);
}
