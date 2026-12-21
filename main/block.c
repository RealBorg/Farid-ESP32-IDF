#include "block.h"
#include "policy.h"
#include "timing.h"
#include <ctype.h>
#include <stdio.h>

static int system_id(const char *key)
{
    if (!strncmp(key, "gp", 2)) return 1;
    if (!strncmp(key, "gl", 2)) return 2;
    if (!strncmp(key, "ga", 2)) return 3;
    if (!strncmp(key, "bd", 2) || !strncmp(key, "gb", 2)) return 4;
    if (!strncmp(key, "gq", 2)) return 5;
    if (!strncmp(key, "gi", 2)) return 6;
    return 0;
}

static double value(const char *s)
{
    char *end;
    double v = strtod(s, &end);
    return end != s && !*end && isfinite(v) ? v : NAN;
}

static unsigned unpack(const block_t *b, unsigned i, const char **f)
{
    unsigned n = b->records[i].n;
    f[0] = b->records[i].key;
    f[1] = b->records[i].fields;
    for (unsigned j = 2; j < n; j++)
        f[j] = f[j-1] + strlen(f[j-1]) + 1;
    return n;
}

// The UART owner has already validated the checksum and framing.
void block_add(block_t *b, const char *line, size_t length, int64_t tick, unsigned baud)
{
    if (length < 10 || length > 250 || !baud) return;
    if (!memcmp(line, "$GNGGA,", 7)) {
        memset(b, 0, sizeof *b);
        b->start = tick - wire_us(length, baud);
        b->nav.tick = tick;
        b->vdop = NAN;
    }
    if (!b->nav.tick || b->complete) return;
    b->end = tick;
    b->complete = !memcmp(line, "$GPTXT,", 7);
    if (b->lines == 40) {
        b->truncated = true;
        return;
    }
    const char *star = memchr(line + 7, '*', length - 7);
    if (!star) return;
    unsigned i = b->lines++;
    for (int j = 0; j < 5; j++)
        b->records[i].key[j] = tolower((unsigned char)line[j+1]);
    char *p = b->records[i].fields;
    unsigned n = 2;
    for (const char *s = line + 7; s < star; s++) {
        if (*s == ',') {
            if (n == 32) { b->lines--; b->truncated = true; return; }
            n++;
            *p++ = 0;
        } else *p++ = *s;
    }
    *p = 0;
    b->records[i].n = n;
    const char *f[32];
    unpack(b, i, f);
    const char *type = f[0] + 2;
    position_t *a = &b->nav;
    if (!strcmp(f[0], "gngga") && n >= 10) {
        a->lat = nmea_degrees(f[2], f[3], true);
        a->lon = nmea_degrees(f[4], f[5], false);
        a->alt = value(f[9]);
        a->sats = atoi(f[7]);
        a->hdop = value(f[8]);
        if (strlen(f[6]) == 1 && *f[6] >= '1' && *f[6] <= '5' &&
            isfinite(a->lat) && isfinite(a->lon) && isfinite(a->alt))
            a->quality = *f[6] - '0';
    } else if (!strcmp(type, "rmc") && n >= 9 && !strcmp(f[2], "A")) {
        a->speed = atof(f[7]) * 1.852;
        a->course = atof(f[8]);
    } else if (!strcmp(type, "gsa") && n >= 18 && !strcmp(f[2], "3") && value(f[17]) > 0) {
        b->vdop = value(f[17]);
    } else if (!strcmp(type, "gsv")) {
        for (unsigned j = 4; j + 3 < n; j += 4) {
            if (!*f[j]) continue;
            if (b->count == 80) { b->truncated = true; break; }
            satellite_t *s = &b->sky[b->count++];
            snprintf(s->id, sizeof s->id, "%.2s%.5s", line + 1, f[j]);
            s->system = system_id(f[0]);
            s->prn = atoi(f[j]);
            s->el = atoi(f[j+1]);
            s->az = atoi(f[j+2]);
            s->snr = atoi(f[j+3]);
        }
    }
}

static int strongest(const void *a, const void *b)
{
    const satellite_t *x = a, *y = b;
    if (x->snr == y->snr) return strcmp(x->id, y->id);
    return x->snr > y->snr ? -1 : 1;
}

void block_finish(block_t *b)
{
    for (unsigned i = 0; i < b->lines; i++) {
        const char *f[32];
        unsigned n = unpack(b, i, f);
        if (strcmp(f[0]+2, "gsa") || n < 15 || atoi(f[2]) < 2) continue;
        int system = n > 18 && *f[18] ? atoi(f[18]) : system_id(f[0]);
        for (unsigned j = 3; j <= 14; j++) {
            int id = atoi(f[j]);
            if (!id) continue;
            for (unsigned k = 0; k < b->count; k++) {
                satellite_t *s = &b->sky[k];
                if (id == s->prn && (!system || s->system == system)) s->used = true;
            }
        }
    }
    qsort(b->sky, b->count, sizeof b->sky[0], strongest);
}

static void number(cJSON *o, const char *key, double v)
{
    if (isfinite(v)) cJSON_AddNumberToObject(o, key, v);
    else cJSON_AddNullToObject(o, key);
}

static void fields(cJSON *o, const char **f, unsigned n, const char *const *names)
{
    for (unsigned j = 1; j < n && names[j-1]; j++) {
        const char *key = names[j-1];
        if (!*key) continue;
        if (*key == '#') cJSON_AddStringToObject(o, key+1, f[j]);
        else if (!strcmp(key, "latitude") || !strcmp(key, "longitude"))
            number(o, key, j+1 < n ? nmea_degrees(f[j], f[j+1], key[1] == 'a') : NAN);
        else number(o, key, value(f[j]));
    }
}

void block_json(const block_t *b, cJSON *root)
{
    if (!b->lines) return;
    number(root, "block_start_us", b->start);
    number(root, "block_end_us", b->end);
    number(root, "block_duration_us", b->end - b->start);
    cJSON_AddBoolToObject(root, "complete", b->complete);
    cJSON_AddBoolToObject(root, "truncated", b->truncated);
    for (unsigned i = 0; i < b->lines; i++) {
        const char *f[32];
        unsigned n = unpack(b, i, f);
        const char *type = f[0]+2;
        cJSON *o;
        if (!strcmp(type,"gsa") || !strcmp(type,"gsv")) {
            cJSON *a = cJSON_GetObjectItemCaseSensitive(root, f[0]);
            if (!a) a = cJSON_AddArrayToObject(root, f[0]);
            o = cJSON_CreateObject();
            if (!cJSON_AddItemToArray(a, o)) { cJSON_Delete(o); return; }
        } else {
            if (cJSON_GetObjectItemCaseSensitive(root, f[0])) continue;
            o = cJSON_AddObjectToObject(root, f[0]);
        }
        if (!o) return;
#define F(...) fields(o, f, n, (const char *[]){__VA_ARGS__, NULL})
        if (!strcmp(type,"gga"))
            F("time","latitude","","longitude","","quality","satellites","hdop","altitude",
              "#altitude_unit","geoid_separation","#geoid_unit","dgps_age","#station");
        else if (!strcmp(type,"gll"))
            F("latitude","","longitude","","time","#status","#mode");
        else if (!strcmp(type,"rmc"))
            F("time","#status","latitude","","longitude","","speed_knots","course","#date",
              "variation","#direction","#mode","#navigation_status");
        else if (!strcmp(type,"vtg"))
            F("true_course","","magnetic_course","","speed_knots","","speed_kmh","","#mode");
        else if (!strcmp(type,"zda"))
            F("time","day","month","year","zone_hours","zone_minutes");
        else if (!strcmp(type,"txt"))
            F("total","index","type","#text");
        else if (!strcmp(type,"gsa")) {
            F("#mode","fix_type","","","","","","","","","","","","","pdop","hdop","vdop","system_id");
            cJSON *a = cJSON_AddArrayToObject(o,"satellites");
            for (unsigned j = 3; j <= 14 && j < n; j++)
                if (*f[j]) cJSON_AddItemToArray(a, cJSON_CreateNumber(atoi(f[j])));
        } else if (!strcmp(type,"gsv")) {
            F("total","index","in_view");
            cJSON *a = cJSON_AddArrayToObject(o,"satellites");
            for (unsigned j = 4; j+3 < n; j += 4) {
                cJSON *s = cJSON_CreateObject();
                if (!cJSON_AddItemToArray(a,s)) { cJSON_Delete(s); return; }
                number(s,"id",value(f[j]));
                number(s,"elevation",value(f[j+1]));
                number(s,"azimuth",value(f[j+2]));
                number(s,"snr",value(f[j+3]));
            }
            if (n >= 5 && n % 4 == 1) number(o,"signal_id",value(f[n-1]));
        } else {
            cJSON *a = cJSON_AddArrayToObject(o,"fields");
            for (unsigned j = 1; j < n; j++) cJSON_AddItemToArray(a,cJSON_CreateString(f[j]));
        }
#undef F
    }
}
