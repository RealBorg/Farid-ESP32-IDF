#include "controls.h"
#include <assert.h>
#include <string.h>

int main(void)
{
    button_t b = {0};
    assert(button_event(&b, true, 0) == NONE);
    assert(button_event(&b, false, 3000) == NONE);
    assert(button_event(&b, true, 5000) == NONE);
    assert(button_event(&b, true, 30000) == NONE);
    assert(button_event(&b, false, 505000) == NONE);
    assert(button_event(&b, false, 530000) == CLICK);
    assert(button_event(&b, true, 600000) == NONE);
    assert(button_event(&b, true, 630000) == NONE);
    assert(button_event(&b, true, 1100000) == NONE);
    assert(button_event(&b, true, 1100001) == HOLD);
    assert(button_event(&b, true, 2100000) == NONE);
    assert(button_event(&b, false, 2200000) == NONE);
    assert(button_event(&b, false, 2300000) == NONE);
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
