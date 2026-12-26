#include "farid.h"
#include "block.h"
#include "esp_log.h"
#include "cJSON.h"
#include "lwip/inet.h"
#include <fcntl.h>
#include <errno.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#ifndef CONFIG_PATH
#define CONFIG_PATH "/tracks/config.json"
#endif
#ifndef CLOCK_PATH
#define CLOCK_PATH "/tracks/clockstate.json"
#endif
#define KEY cJSON_GetObjectItemCaseSensitive
#ifndef POSITION_PATH
#define POSITION_PATH "/tracks/position.json"
#endif

#ifdef CONFIG_FARID_PPS
#define DEFAULT_PPS 1
#else
#define DEFAULT_PPS 0
#endif
static const settings_t defaults = {.baud = 115200,
                                    .pps = DEFAULT_PPS,
                                    .lora_rx = 1,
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
    if (!fields(net, "ssid psk ip netmask gateway dns ntp_server") ||
        !STR("ntp_server", s->ntp_server) || !STR("ssid", s->ssid) || !STR("psk", s->password) ||
        !STR("ip", ip) || !STR("netmask", mask) || !STR("gateway", gateway) || !STR("dns", dns))
        return false;
#undef STR
    size_t n = strlen(s->password);
    if ((n && n < 8) || (n == 64 && strspn(s->password, "0123456789abcdefABCDEF") != 64))
        return false;
    if (!*ip)
        return true;
    s->dns.ip.type = ESP_IPADDR_TYPE_V4;
    if (esp_netif_str_to_ip4(ip, &s->address.ip) ||
        esp_netif_str_to_ip4(mask, &s->address.netmask) ||
        (*gateway && esp_netif_str_to_ip4(gateway, &s->address.gw)) ||
        (*dns && esp_netif_str_to_ip4(dns, &s->dns.ip.u_addr.ip4)))
        return false;
    uint32_t a = ntohl(s->address.ip.addr), g = ntohl(s->address.gw.addr),
             m = ntohl(s->address.netmask.addr);
    if (!m || (~m & (~m + 1)) || !(a & ~m) || (a & ~m) == ~m || (a >> 28) == 14)
        return false;
    // A blank gateway leaves the default route unset for LAN-only stations.
    return !*gateway || (a != g && (a & m) == (g & m) && (g & ~m) &&
                         (g & ~m) != ~m && (g >> 28) != 14);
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
static calibration_t persisted;

static uint32_t radio_profile(void)
{
    return settings.lora_channel | (settings.lora_bw << 7) | (settings.lora_sf << 9) |
           (settings.lora_cr << 13) | ((uint32_t)settings.lora_netid << 16);
}

void restore_offsets(calibration_t *out)
{
    *out = persisted;
    out->profile = radio_profile();
    if (out->profile != persisted.profile)
        memset(out->entries + RADIO_SLOT, 0, RADIO_PEERS * sizeof(offset_t));
}

static void decode_offsets(cJSON *obj)
{
    if (!cJSON_IsObject(obj))
        return;
    cJSON *baud = KEY(obj, "baud"), *profile = KEY(obj, "profile");
    if (!integer(baud, 0, 115200) || !integer(profile, 0, UINT32_MAX))
        return;
    persisted.baud = baud->valuedouble;
    persisted.profile = profile->valuedouble;
    for (unsigned i = SAT_SLOT; i < CLOCK_COUNT; i++) {
        if (i == IP_SLOT)
            continue;
        char key[24];
        snprintf(key, sizeof key, "ns%u", i);
        cJSON *ns = KEY(obj, key);
        snprintf(key, sizeof key, "peer%u", i);
        cJSON *peer = KEY(obj, key);
        snprintf(key, sizeof key, "floor%u", i);
        cJSON *floor = KEY(obj, key);
        bool radio = i >= RADIO_SLOT;
        int limit = radio ? 20000000 : 150000000;
        if (integer(ns, -limit, limit) && integer(peer, radio ? 1 : 0, radio ? UINT32_MAX : 0) &&
            integer(floor, 0, 10000) &&
            (!floor->valuedouble || floor->valuedouble == (radio ? 5000 : 10000)))
            persisted.entries[i] = (offset_t){.valid = true, .peer = peer->valuedouble,
                .ns = ns->valuedouble, .floor_us = floor->valuedouble};
    }
}

static bool read_home(cJSON *home, settings_t *s)
{
    if (!home)
        return true;
    if (!fields(home, "latitude longitude"))
        return false;
    cJSON *lat = KEY(home, "latitude"), *lon = KEY(home, "longitude");
    if (!cJSON_IsNumber(lat) || !cJSON_IsNumber(lon) || fabs(lat->valuedouble) > 90 ||
        fabs(lon->valuedouble) > 180)
        return false;
    s->home_latitude = lat->valuedouble;
    s->home_longitude = lon->valuedouble;
    s->home_set = s->home_latitude != 0 || s->home_longitude != 0;
    return true;
}

static bool decode(cJSON *root, settings_t *s)
{
    if (!fields(root, "net home gnss lora tracking"))
        return false;
    *s = defaults;
    cJSON *net = KEY(root, "net"), *gnss = KEY(root, "gnss"), *lora = KEY(root, "lora"),
          *track = KEY(root, "tracking");
    if (!network(net, s) || !read_home(KEY(root, "home"), s) ||
        !fields(gnss, "baud pps calibration_us") ||
        !fields(lora, "rx tx channel bw sf cr pwr netid addr beacon ntp_broadcast ntp_listen") ||
        !fields(track, "autosave"))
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
    NUM(lora, "rx", s->lora_rx, 0, 1);
    NUM(lora, "tx", s->lora_tx, 0, 1);
    NUM(lora, "channel", s->lora_channel, 0, 80);
    NUM(lora, "bw", s->lora_bw, 0, 2);
    NUM(lora, "sf", s->lora_sf, 7, 12);
    NUM(lora, "cr", s->lora_cr, 1, 4);
    NUM(lora, "pwr", s->lora_pwr, 10, 22);
    NUM(lora, "netid", s->lora_netid, 0, 255);
    NUM(lora, "addr", s->lora_addr, 0, 65535);
    NUM(lora, "beacon", s->beacon_interval, 0, UINT32_MAX);
    NUM(lora, "ntp_broadcast", s->ntp_broadcast, 0, 3600);
    NUM(lora, "ntp_listen", s->ntp_listen, 0, 1);
    NUM(track, "autosave", s->tracking_autosave, 0, UINT32_MAX);
    return true;
}

static bool decode_clock(cJSON *clock, checkpoint_t *c)
{
    if (!fields(clock, "baud checkpoints delay_us ppb offsets") ||
        cJSON_GetArraySize(clock) != 4 + (KEY(clock, "offsets") != NULL))
        return false;
    NUM(clock, "baud", c->baud, 0, 115200);
    if (c->baud && c->baud < 4800)
        return false;
    NUM(clock, "checkpoints", c->checkpoints, 0, UINT32_MAX);
    NUM(clock, "delay_us", c->delay, -250500, 250500);
    NUM(clock, "ppb", c->ppb, -500000, 500000);
#undef NUM
    return true;
}

static char *read_json(const char *path)
{
    FILE *f = fopen(path, "rb");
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

char *config_read(void)
{
    return read_json(CONFIG_PATH);
}

char *clockstate_read(void)
{
    return read_json(CLOCK_PATH);
}

// The complete document is already in RAM. A short write is a failed save.
static const char *write_json(const char *path, const char *data)
{
    size_t n = strlen(data);
    if (!n || n > CONFIG_LIMIT)
        return "invalid JSON file size";
    char temp[128];
    int name = snprintf(temp, sizeof temp, "%s.tmp", path);
    if (name < 0 || (size_t)name >= sizeof temp)
        return "invalid checkpoint path";
    int fd = open(temp, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (fd < 0)
        return errno == ENOSPC ? "LittleFS full" : "LittleFS open failed";
    ssize_t written = write(fd, data, n);
    int err = written < 0 ? errno : 0;
    bool ok = written == (ssize_t)n && fsync(fd) == 0;
    if (!ok && !err)
        err = errno;
    if (close(fd) != 0) {
        ok = false;
        err = errno;
    }
    // LittleFS commits the rename atomically; the existing checkpoint is
    // left untouched until the replacement has been fully written.
    if (ok && rename(temp, path) == 0)
        return NULL;
    if (ok)
        err = errno;
    unlink(temp);
    return err == ENOSPC ? "LittleFS full" : "LittleFS checkpoint failed";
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

const char *config_write(const char *data)
{
    settings_t s;
    cJSON *root = parse(data);
    bool valid = decode(root, &s);
    cJSON_Delete(root);
    if (!valid)
        return "config.json rejected by firmware; run faridctl check config.json";
    char *old = config_read();
    bool same = old && !strcmp(old, data);
    free(old);
    return same ? NULL : write_json(CONFIG_PATH, data);
}

void load_settings(void)
{
    char *data = config_read();
    cJSON *root = parse(data);
    free(data);
    if (!decode(root, &settings)) {
        settings = defaults;
        ESP_LOGW("config", "Missing or invalid config.json, using receiver defaults");
    }
    cJSON_Delete(root);

    data = clockstate_read();
    root = parse(data);
    free(data);
    checkpoint_t c = {0};
    persisted = (calibration_t){0};
    saved = boot = (checkpoint_t){0};
    if (decode_clock(root, &c)) {
        saved = boot = c;
        if (KEY(root, "offsets"))
            decode_offsets(KEY(root, "offsets"));
        else if (boot.baud && abs(boot.delay) <= 150000) {
            persisted.baud = boot.baud;
            persisted.entries[FIX3_SLOT] = (offset_t){.valid = true, .ns = boot.delay * 1000};
        }
    }
    cJSON_Delete(root);
}

void restore_clock(receiver_t *r)
{
    if (!boot.baud || boot.baud != (uint32_t)r->baud)
        return;
    r->delay = boot.delay;
    r->initial_ppm = boot.ppb / 1000.;
    ESP_LOGI("state", "Restored PPS checkpoint %u", (unsigned)boot.checkpoints);
}

void save_clock(mapping_t m, const calibration_t *offsets)
{
    checkpoint_t c = saved;
    bool changed = false;
    if (m.source == PPS && m.calibrated && m.rate_sigma_ppb <= 10000 &&
        (saved.baud != m.baud || saved.delay != m.latency || saved.ppb != m.ppb)) {
        c = (checkpoint_t){m.baud, saved.checkpoints + 1, m.latency, m.ppb};
        changed = true;
    }
    for (unsigned i = SAT_SLOT; i < CLOCK_COUNT; i++) {
        const offset_t *a = offsets->entries + i, *b = persisted.entries + i;
        if (a->valid != b->valid || (a->valid && (a->peer != b->peer || a->ns != b->ns ||
            a->floor_us != b->floor_us || (i >= RADIO_SLOT ? offsets->profile != persisted.profile
                                                         : offsets->baud != persisted.baud))))
            changed = true;
    }
    if (!changed)
        return;
    // One housekeeping writer. Assemble the entire checkpoint before opening flash.
    static char out[1536];
    int n = snprintf(out, sizeof out,
        "{\"baud\":%lu,\"checkpoints\":%lu,\"delay_us\":%ld,\"ppb\":%ld,"
        "\"offsets\":{\"baud\":%lu,\"profile\":%lu",
        (unsigned long)c.baud, (unsigned long)c.checkpoints, (long)c.delay, (long)c.ppb,
        (unsigned long)offsets->baud, (unsigned long)offsets->profile);
    for (unsigned i = SAT_SLOT; i < CLOCK_COUNT; i++) {
        const offset_t *a = offsets->entries + i;
        if (!a->valid)
            continue;
        if (n < 0 || (size_t)n >= sizeof out)
            return;
        int k = snprintf(out + n, sizeof out - n,
            ",\"ns%u\":%ld,\"peer%u\":%lu,\"floor%u\":%lu", i, (long)a->ns,
            i, (unsigned long)a->peer, i, (unsigned long)a->floor_us);
        if (k < 0)
            return;
        n += k;
    }
    if (n < 0 || (size_t)n > sizeof out - 4)
        return;
    strcpy(out + n, "}}\n");
    if (!write_json(CLOCK_PATH, out)) {
        saved = c;
        persisted = *offsets;
    } else
        ESP_LOGW("state", "Checkpoint failed");
}

bool load_position(position_t *p, int64_t *epoch)
{
    char *data = read_json(POSITION_PATH);
    cJSON *root = parse(data);
    free(data);
    cJSON *lat = KEY(root, "latitude"), *lon = KEY(root, "longitude"),
          *alt = KEY(root, "altitude"), *utc = KEY(root, "utc");
    bool valid = cJSON_IsNumber(lat) && cJSON_IsNumber(lon) &&
                 fabs(lat->valuedouble) <= 90 && fabs(lon->valuedouble) <= 180 &&
                 integer(utc, 0, 4102444800LL);
    if (valid) {
        *p = (position_t){.lat = lat->valuedouble, .lon = lon->valuedouble,
                          .alt = cJSON_IsNumber(alt) && isfinite(alt->valuedouble) ? alt->valuedouble : NAN,
                          .speed = NAN, .course = NAN, .quality = 1};
        *epoch = (int64_t)utc->valuedouble;
    }
    cJSON_Delete(root);
    return valid;
}

bool save_position(position_t p, int64_t epoch)
{
    if (!p.quality || !isfinite(p.lat) || !isfinite(p.lon) || !p.tick)
        return true;
    char data[160], altitude[32] = "null";
    if (isfinite(p.alt))
        snprintf(altitude, sizeof altitude, "%.3f", p.alt);
    int n = snprintf(data, sizeof data,
                     "{\"latitude\":%.8f,\"longitude\":%.8f,\"altitude\":%s,\"utc\":%lld}\n",
                     p.lat, p.lon, altitude, (long long)epoch);
    if (n <= 0 || (size_t)n >= sizeof data)
        return false;
    char *old = read_json(POSITION_PATH);
    bool same = old && !strcmp(data, old);
    free(old);
    return same || write_json(POSITION_PATH, data) == NULL;
}
