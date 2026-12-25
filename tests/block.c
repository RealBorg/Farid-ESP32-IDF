#include "block.h"
#include "timing.h"
#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <string.h>

static block_t b;
static const char *sample[] = {
    "$GNGGA,123402.000,1230.00000,N,04515.00000,E,1,08,1.2,238.4,M,45.3,M,,*45",
    "$GNGLL,1230.00000,N,04515.00000,E,123402.000,A,A*44",
    "$GNGSA,A,3,12,13,19,24,32,,,,,,,,2.0,1.2,1.6,1*39",
    "$GNGSA,A,3,26,35,,,,,,,,,,,2.0,1.2,1.6,4*30",
    "$GNGSA,A,3,88,,,,,,,,,,,,2.0,1.2,1.6,2*34",
    "$GPGSV,3,1,10,06,28,058,,11,34,098,,12,63,070,25,13,73,063,27,0*61",
    "$GPGSV,3,2,10,19,09,047,15,24,30,154,23,25,65,291,,28,23,311,,0*61",
    "$GPGSV,3,3,10,29,32,214,,32,32,274,21,0*6B",
    "$BDGSV,1,1,02,26,45,112,21,35,41,062,24,0*73",
    "$GLGSV,2,1,06,74,33,037,24,73,36,051,,75,69,067,,69,71,070,,0*7A",
    "$GLGSV,2,2,06,88,55,086,22,87,18,027,,0*72",
    "$GNRMC,123402.000,A,1230.00000,N,04515.00000,E,1.28,276.42,211226,,,A,V*03",
    "$GNVTG,276.42,T,,M,1.28,N,2.36,K,A*2A",
    "$GNZDA,123402.000,21,12,2026,00,00*48",
    "$GPTXT,01,01,01,ANTENNA OPEN*25"
};

int main(void)
{
    receiver_t r = {.baud = 115200, .bias = 45000};
    for (unsigned i = 0; i < sizeof sample / sizeof *sample; i++) {
        char line[256];
        int n = snprintf(line, sizeof line, "%s\r\n", sample[i]);
        assert(valid_nmea(line, n));
        int64_t tick = SECOND + 7000 * i;
        block_add(&b, line, n, tick, r.baud);
        sentence(&r, line, n, tick);
    }
    block_finish(&b);
    assert(!strcmp(ntp_reference(&r.serial[FIX - COARSE].map, b.end), "NMEA"));
    assert(b.complete && b.count == 18 && !b.truncated);
    assert(b.start == SECOND - (int64_t)(strlen(sample[0])+2)*10000000/115200);
    assert(b.end == SECOND + 98000);
    assert(!strcmp(b.GNGSV[0].id, "GP13") && b.GNGSV[0].snr == 27);
    int used = 0;
    for (unsigned i = 0; i < b.count; i++) {
        if (i) assert(b.GNGSV[i-1].snr >= b.GNGSV[i].snr);
        used += b.GNGSV[i].used;
    }
    assert(used == 8);
    cJSON *o = cJSON_CreateObject();
    block_json(&b, o);
    const char *keys[] = {"GNGGA", "GNGLL", "GNGSA", "GNGSV", "GNRMC", "GNVTG", "GNZDA", "GPTXT"};
    for (unsigned i = 0; i < sizeof keys / sizeof *keys; i++)
        assert(cJSON_IsObject(cJSON_GetObjectItemCaseSensitive(o, keys[i])));
    assert(!cJSON_GetObjectItemCaseSensitive(o, "gngga"));
    cJSON *gga = cJSON_GetObjectItemCaseSensitive(o, "GNGGA");
    assert(fabs(cJSON_GetObjectItem(gga, "latitude")->valuedouble - 12.5) < 1e-8);
    assert(fabs(cJSON_GetObjectItem(gga, "longitude")->valuedouble - 45.25) < 1e-8);
    const char *stored[] = {"GNGGA", "GNGLL", "GNRMC", "GNVTG", "GNZDA", "GPTXT"};
    assert(b.lines == sizeof stored / sizeof *stored);
    for (unsigned i = 0; i < b.lines; i++)
        assert(!strcmp(b.records[i].key, stored[i]));
    assert(b.GNGSA.fix == 3);
    cJSON *sky = cJSON_GetObjectItemCaseSensitive(o, "GNGSV");
    assert(cJSON_IsObject(sky) && cJSON_GetArraySize(sky) == 18);
    assert(!cJSON_GetObjectItem(o, "gpgsv") && !cJSON_GetObjectItem(o, "bdgsv") &&
           !cJSON_GetObjectItem(o, "glgsv"));
    cJSON *gp = cJSON_GetObjectItemCaseSensitive(sky, "GP12");
    cJSON *gl = cJSON_GetObjectItemCaseSensitive(sky, "GL88");
    cJSON *bd = cJSON_GetObjectItemCaseSensitive(sky, "BD26");
    assert(cJSON_GetObjectItem(gp, "elevation")->valueint == 63);
    assert(cJSON_GetObjectItem(gp, "azimuth")->valueint == 70);
    assert(cJSON_GetObjectItem(gp, "snr")->valueint == 25);
    assert(cJSON_GetObjectItem(gl, "elevation")->valueint == 55);
    assert(cJSON_GetObjectItem(gl, "azimuth")->valueint == 86);
    assert(cJSON_GetObjectItem(gl, "snr")->valueint == 22);
    assert(cJSON_GetObjectItem(gp, "used")->valueint == 1);
    assert(cJSON_GetObjectItem(gl, "used")->valueint == 1);
    assert(cJSON_GetObjectItem(bd, "used")->valueint == 1);
    cJSON *weak = cJSON_GetObjectItemCaseSensitive(sky, "GP06");
    assert(cJSON_IsNull(cJSON_GetObjectItem(weak, "snr")));
    assert(cJSON_GetObjectItem(weak, "used")->valueint == 0);
    cJSON *gsa = cJSON_GetObjectItemCaseSensitive(o, "GNGSA");
    assert(cJSON_IsObject(gsa) && cJSON_GetArraySize(gsa) == 4);
    assert(cJSON_GetObjectItem(gsa, "fix")->valueint == 3);
    assert(cJSON_GetObjectItem(gsa, "pdop")->valuedouble == 2.0);
    assert(cJSON_GetObjectItem(gsa, "hdop")->valuedouble == 1.2);
    assert(cJSON_GetObjectItem(gsa, "vdop")->valuedouble == 1.6);
    char *data = cJSON_PrintUnformatted(o);
    cJSON *copy = cJSON_Parse(data);
    assert(copy);
    cJSON_Delete(copy);
    cJSON_free(data);
    cJSON_Delete(o);
    nav_state_t state = {0};
    cJSON *api = nav_json(&state, 1, 0);
    assert(api && cJSON_IsNull(cJSON_GetObjectItem(api,"time")));
    assert(cJSON_IsNull(cJSON_GetObjectItem(api,"latitude")));
    cJSON_Delete(api);
    nav_update(&state, &b, 1798204214);
    api = nav_json(&state, b.end, 1798204215);
    assert(cJSON_GetArraySize(api) == 15);
    assert(!strcmp(cJSON_GetObjectItem(api,"fix")->valuestring, "3D"));
    assert(cJSON_GetObjectItem(api,"satellites")->valueint == 18);
    assert(cJSON_GetObjectItem(api,"satellites_received")->valueint == 9);
    assert(cJSON_GetObjectItem(api,"satellites_used")->valueint == 8);
    assert(fabs(cJSON_GetObjectItem(api,"velocity")->valuedouble - 1.28*1852/3600) < 1e-8);
    cJSON_Delete(api);
    b.GNGSA.fix = 2;
    b.nav.alt = NAN;
    nav_update(&state, &b, 1798204216);
    api = nav_json(&state, b.end, 1798204216);
    assert(!strcmp(cJSON_GetObjectItem(api,"fix")->valuestring, "2D"));
    assert(cJSON_IsNull(cJSON_GetObjectItem(api,"altitude")));
    cJSON_Delete(api);
    b.position_valid = false;
    nav_update(&state, &b, 1798204217);
    api = nav_json(&state, b.end, 1798204217);
    assert(cJSON_GetObjectItem(api,"fix_time")->valueint == 1798204216);
    assert(cJSON_GetObjectItem(api,"time")->valueint == 1798204217);
    assert(!strcmp(cJSON_GetObjectItem(api,"fix")->valuestring, "NONE"));
    assert(cJSON_IsNull(cJSON_GetObjectItem(api,"hdop")));
    cJSON_Delete(api);
    const char south[] = "$GNGGA,123403.000,1230.00000,S,04515.00000,W,1,08,1.2,238.4,M,45.3,M,,*4B";
    block_add(&b, south, strlen(south), 2*SECOND, 9600);
    block_finish(&b);
    assert(!b.complete && !b.count && b.nav.lat < 0 && b.nav.lon < 0);
    // Same PRN on two systems, GSA after GSV, multiple signals on GP12.
    const char *extra[] = {
        "$GLGSV,1,1,01,12,30,220,18,0*41",
        "$GPGSV,1,1,01,12,34,170,00,0*56",
        sample[2], sample[5]
    };
    for (unsigned i = 0; i < 4; i++)
        block_add(&b, extra[i], strlen(extra[i]), 2*SECOND + i, 9600);
    block_finish(&b);
    assert(b.count == 5);
    assert(!strcmp(b.GNGSV[1].id, "GP12") && b.GNGSV[1].used && b.GNGSV[1].snr == 25);
    assert(!strcmp(b.GNGSV[2].id, "GL12") && !b.GNGSV[2].used);
    // Invalid checksum must not replace the current block.
    const char bad[] = "$GNGGA,123403.000,1230.00000,S,04515.00000,W,1,08,1.2,238.4,M,45.3,M,,*00";
    int64_t tick = b.nav.tick;
    block_add(&b, bad, strlen(bad), 3 * SECOND, 9600);
    assert(b.nav.tick == tick);
    nav_state_t saved = {.position = {.quality = 1, .lat = 48, .lon = 16, .alt = NAN},
                         .epoch = 1798204216};
    api = nav_json(&saved, 1, 0);
    assert(!strcmp(cJSON_GetObjectItem(api,"fix")->valuestring, "NONE"));
    assert(cJSON_GetObjectItem(api,"latitude")->valuedouble == 48.);
    cJSON_Delete(api);
    puts("FARID block tests passed");
}
