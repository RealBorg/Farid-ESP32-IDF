#include "block.h"
#include "policy.h"
#include "timing.h"
#include <stdio.h>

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

// Normalize both the GSA list and GSV observations to the same key.
// GSA may precede GSV. Entries without an observation are removed at publication.
static satellite_t *satellite(block_t *b, const char *prefix, const char *prn)
{
    size_t digits = strspn(prn, "0123456789");
    if (!digits || digits > 3 || prn[digits] || !atoi(prn))
        return NULL;
    char id[6];
    unsigned number = (unsigned)atoi(prn);
    snprintf(id, sizeof id, "%.2s%02u", prefix, number % 1000);
    for (unsigned i = 0; i < b->count; i++)
        if (!strcmp(b->GNGSV[i].id, id))
            return &b->GNGSV[i];
    if (b->count == 80) {
        b->truncated = true;
        return NULL;
    }
    satellite_t *s = &b->GNGSV[b->count++];
    strcpy(s->id, id);
    return s;
}

static void solution(block_t *b, const char **f, unsigned n)
{
    if (n < 18 || strlen(f[2]) != 1 || *f[2] < '1' || *f[2] > '3')
        return;
    int fix = *f[2] - '0';
    // The receiver normally repeats identical DOPs for every constellation.
    if (fix > b->GNGSA.fix) {
        b->GNGSA.fix = fix;
        b->GNGSA.pdop = value(f[15]);
        b->GNGSA.hdop = value(f[16]);
        b->GNGSA.vdop = value(f[17]);
    }
    if (fix < 2 || n < 19)
        return;
    const char *system = f[n - 1];
    const char *prefix = !strcmp(system, "1") ? "GP" : !strcmp(system, "2") ? "GL" :
                         !strcmp(system, "4") ? "BD" : NULL;
    if (!prefix)
        return;
    for (unsigned j = 3; j <= 14; j++) {
        satellite_t *s = satellite(b, prefix, f[j]);
        if (s)
            s->used = true;
    }
}

static int measurement(const char *field, int maximum)
{
    double v = value(field);
    return v >= 0 && v <= maximum ? (int)v : -1;
}

static void observations(block_t *b, const char *prefix, const char **f, unsigned n)
{
    for (unsigned j = 4; j + 3 < n; j += 4) {
        satellite_t *s = satellite(b, prefix, f[j]);
        if (!s)
            continue;
        int snr = measurement(f[j+3], 99);
        if (s->visible && snr <= s->snr)
            continue;
        s->visible = true;
        s->el = measurement(f[j+1], 90);
        s->az = measurement(f[j+2], 359);
        s->snr = snr;
    }
}

// The UART owner has already validated the checksum and framing.
void block_add(block_t *b, const char *line, size_t length, int64_t tick, unsigned baud)
{
    if (length < 10 || length > 250 || !baud) return;
    if (!memcmp(line, "$GNGGA,", 7)) {
        memset(b, 0, sizeof *b);
        b->start = tick - wire_us(length, baud);
        b->nav.tick = tick;
        b->GNGSA.pdop = b->GNGSA.hdop = b->GNGSA.vdop = NAN;
    }
    if (!b->nav.tick || b->complete) return;
    b->end = tick;
    b->complete = !memcmp(line, "$GPTXT,", 7);
    const char *star = memchr(line + 7, '*', length - 7);
    if (!star) return;
    char key[6] = {0}, fields[251];
    memcpy(key, line + 1, 5);
    const char *f[32] = {key, fields};
    unsigned n = 2;
    char *p = fields;
    for (const char *s = line + 7; s < star; s++) {
        if (*s == ',') {
            if (n == 32) { b->truncated = true; return; }
            *p++ = 0;
            f[n++] = p;
        } else *p++ = *s;
    }
    *p++ = 0;
    const char *type = key + 2;
    if (!strcmp(type, "GSA")) {
        solution(b, f, n);
        return;
    }
    if (!strcmp(type, "GSV")) {
        observations(b, line + 1, f, n);
        return;
    }
    if (b->lines == sizeof b->records / sizeof b->records[0]) {
        b->truncated = true;
        return;
    }
    unsigned i = b->lines++;
    memcpy(b->records[i].key, key, sizeof key);
    memcpy(b->records[i].fields, fields, p - fields);
    b->records[i].n = n;
    position_t *a = &b->nav;
    if (!strcmp(f[0], "GNGGA") && n >= 10) {
        a->lat = nmea_degrees(f[2], f[3], true);
        a->lon = nmea_degrees(f[4], f[5], false);
        a->alt = value(f[9]);
        a->sats = atoi(f[7]);
        a->hdop = value(f[8]);
        if (strlen(f[6]) == 1 && *f[6] >= '1' && *f[6] <= '5' &&
            isfinite(a->lat) && isfinite(a->lon)) {
            b->position_valid = true;
            if (isfinite(a->alt))
                a->quality = *f[6] - '0';
        }
    } else if (!strcmp(type, "RMC") && n >= 9 && !strcmp(f[2], "A")) {
        double speed = value(f[7]), course = value(f[8]);
        b->speed_valid = isfinite(speed) && speed >= 0;
        b->course_valid = isfinite(course) && course >= 0 && course <= 360;
        a->speed = b->speed_valid ? speed * 1.852 : 0;
        a->course = b->course_valid ? course : 0;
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
    unsigned visible = 0;
    for (unsigned i = 0; i < b->count; i++)
        if (b->GNGSV[i].visible)
            b->GNGSV[visible++] = b->GNGSV[i];
    b->count = visible;
    qsort(b->GNGSV, b->count, sizeof b->GNGSV[0], strongest);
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
    cJSON *sky = cJSON_AddObjectToObject(root, "GNGSV");
    if (!sky) return;
    for (unsigned i = 0; i < b->count; i++) {
        const satellite_t *s = &b->GNGSV[i];
        cJSON *sat = cJSON_AddObjectToObject(sky, s->id);
        if (!sat) return;
        number(sat, "elevation", s->el < 0 ? NAN : s->el);
        number(sat, "azimuth", s->az < 0 ? NAN : s->az);
        number(sat, "snr", s->snr < 0 ? NAN : s->snr);
        number(sat, "used", s->used ? 1 : 0);
    }
    if (b->GNGSA.fix) {
        cJSON *gsa = cJSON_AddObjectToObject(root, "GNGSA");
        if (!gsa) return;
        number(gsa, "fix", b->GNGSA.fix);
        number(gsa, "pdop", b->GNGSA.pdop);
        number(gsa, "hdop", b->GNGSA.hdop);
        number(gsa, "vdop", b->GNGSA.vdop);
    }
    for (unsigned i = 0; i < b->lines; i++) {
        const char *f[32];
        unsigned n = unpack(b, i, f);
        const char *type = f[0]+2;
        if (cJSON_GetObjectItemCaseSensitive(root, f[0])) continue;
        cJSON *o = cJSON_AddObjectToObject(root, f[0]);
        if (!o) return;
#define F(...) fields(o, f, n, (const char *[]){__VA_ARGS__, NULL})
        if (!strcmp(type,"GGA"))
            F("time","latitude","","longitude","","quality","satellites","hdop","altitude",
              "#altitude_unit","geoid_separation","#geoid_unit","dgps_age","#station");
        else if (!strcmp(type,"GLL"))
            F("latitude","","longitude","","time","#status","#mode");
        else if (!strcmp(type,"RMC"))
            F("time","#status","latitude","","longitude","","speed_knots","course","#date",
              "variation","#direction","#mode","#navigation_status");
        else if (!strcmp(type,"VTG"))
            F("true_course","","magnetic_course","","speed_knots","","speed_kmh","","#mode");
        else if (!strcmp(type,"ZDA"))
            F("time","day","month","year","zone_hours","zone_minutes");
        else if (!strcmp(type,"TXT"))
            F("total","index","type","#text");
        else {
            cJSON *a = cJSON_AddArrayToObject(o,"fields");
            for (unsigned j = 1; j < n; j++) cJSON_AddItemToArray(a,cJSON_CreateString(f[j]));
        }
#undef F
    }
}

void nav_update(nav_state_t *s, const block_t *b, int64_t epoch)
{
    s->tick = b->nav.tick;
    s->visible = b->count;
    s->received = 0;
    for (unsigned i = 0; i < b->count; i++)
        s->received += b->GNGSV[i].snr > 0;
    s->fix = b->position_valid ? b->GNGSA.fix : 0;
    if (s->fix < 2)
        return;
    s->position = b->nav;
    if (!b->speed_valid)
        s->position.speed = NAN;
    if (!b->course_valid)
        s->position.course = NAN;
    s->epoch = epoch;
    s->used = b->nav.sats > 0 ? b->nav.sats : 0;
    s->hdop = b->GNGSA.hdop > 0 ? b->GNGSA.hdop : b->nav.hdop;
    s->pdop = b->GNGSA.pdop;
    s->vdop = b->GNGSA.vdop;
}

cJSON *nav_json(const nav_state_t *s, int64_t now, int64_t utc)
{
    cJSON *o = cJSON_CreateObject();
    if (!o)
        return NULL;
    const position_t *p = &s->position;
    bool recent = s->tick && now >= s->tick && now - s->tick <= 3 * SECOND;
    int fix = recent ? s->fix : 0;
    cJSON_AddStringToObject(o, "source", "NMEA");
    number(o, "latitude", p->tick ? p->lat : NAN);
    number(o, "longitude", p->tick ? p->lon : NAN);
    number(o, "altitude", p->tick ? p->alt : NAN);
    number(o, "velocity", p->tick ? p->speed / 3.6 : NAN);
    number(o, "course", p->tick ? p->course : NAN);
    number(o, "time", utc ? (double)utc : NAN);
    cJSON_AddStringToObject(o, "fix", fix == 3 ? "3D" : fix == 2 ? "2D" : "NONE");
    number(o, "fix_time", s->epoch ? (double)s->epoch : NAN);
    number(o, "satellites", recent ? s->visible : 0);
    number(o, "satellites_received", recent ? s->received : 0);
    number(o, "satellites_used", fix >= 2 ? s->used : 0);
    number(o, "hdop", fix >= 2 && s->hdop > 0 ? s->hdop : NAN);
    number(o, "pdop", fix >= 2 && s->pdop > 0 ? s->pdop : NAN);
    number(o, "vdop", fix >= 2 && s->vdop > 0 ? s->vdop : NAN);
    if (cJSON_GetArraySize(o) == 15)
        return o;
    cJSON_Delete(o);
    return NULL;
}
