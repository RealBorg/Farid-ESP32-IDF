#include "policy.h"
#include "controls.h"
#include <assert.h>
#include <string.h>

int main(void)
{
    button_t b = {0};
    assert(button_event(&b, true, 0, false) == NONE);
    assert(button_event(&b, false, 3000, false) == NONE);
    assert(button_event(&b, true, 5000, false) == NONE);
    assert(button_event(&b, true, 30000, false) == NONE);
    assert(button_event(&b, false, 505000, false) == NONE);
    assert(button_event(&b, false, 530000, false) == CLICK);
    assert(button_event(&b, true, 600000, false) == NONE);
    assert(button_event(&b, true, 630000, false) == NONE);
    assert(button_event(&b, true, 1100000, false) == NONE);
    assert(button_event(&b, true, 1100001, false) == HOLD);
    assert(button_event(&b, true, 2100000, false) == NONE);
    assert(button_event(&b, false, 2200000, false) == NONE);
    assert(button_event(&b, false, 2300000, false) == NONE);
    for (int hold = 0; hold <= 1; hold++) {
        button_t asleep = {0};
        assert(button_event(&asleep, true, 0, true) == NONE);
        assert(button_event(&asleep, true, 30000, true) == WAKE);
        int t = hold ? 1200000 : 75000;
        assert(button_event(&asleep, true, t, false) == NONE);
        assert(button_event(&asleep, false, t + 10000, false) == NONE);
        assert(button_event(&asleep, false, t + 40000, false) == NONE);
    }
    assert(profile_mhz(4099) == 80 && idle_seconds(4099) == 30);
    assert(profile_mhz(4100) == 160 && idle_seconds(4100) == 300);
    assert(profile_mhz(4101) == 160 && idle_seconds(4101) == 300);
    assert(!expired(29999999, 30, false));
    assert(expired(30000000, 30, false));
    assert(!expired(300000000, 300, true));
    assert(expired(300000000, 300, false));
    assert(nmea_degrees("4830.000", "S", true) == -48.5);
    assert(nmea_degrees("01615.00", "E", false) == 16.25);
    assert(isnan(nmea_degrees("4860.00", "N", true)));
    assert(isnan(nmea_degrees("4800.00", "", true)));
    assert(isnan(nmea_degrees("xxx", "W", false)));
    assert(isnan(nmea_degrees("18000.1", "E", false)));
    assert(locate(false, 0) == UNKNOWN);
    assert(locate(true, 100) == HOME);
    assert(locate(true, 100.001) == AWAY);
    assert(fabs(distance_m(0, 0, 0, .001) - 111.195) < .001);
    assert(distance_m(0, 179.9999, 0, -179.9999) < 23);
    assert(want_wifi(AWAY, true, true));
    assert(!want_wifi(AWAY, true, false));
    assert(!want_wifi(AWAY, false, false));
    assert(!want_wifi(UNKNOWN, false, false));
    assert(want_wifi(UNKNOWN, true, false));
    assert(want_wifi(HOME, false, false));
    assert(want_wifi(HOME, true, false));
    assert(next_baud(115200, 115200) == 9600);
    assert(next_baud(9600, 9600) == 115200);
    assert(next_baud(38400, 38400) == 9600);
    assert(next_baud(38400, 9600) == 115200);
    assert(next_baud(38400, 115200) == 38400);
    char line[80];
    pcas(line, sizeof line, "PCAS01,5");
    assert(!strcmp(line, "$PCAS01,5*19\r\n"));
    pcas(line, sizeof line, "PCAS02,1000");
    assert(!strcmp(line, "$PCAS02,1000*2E\r\n"));
    pcas(line, sizeof line, "PCAS03,1,1,1,1,1,1,1,1,0,0,,,0,0");
    assert(!strcmp(line, "$PCAS03,1,1,1,1,1,1,1,1,0,0,,,0,0*02\r\n"));
    pcas(line, sizeof line, "PCAS04,7");
    assert(!strcmp(line, "$PCAS04,7*1E\r\n"));
    puts("FARID controls tests passed");
}
