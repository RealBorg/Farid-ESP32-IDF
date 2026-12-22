#include "timing.h"
#include <stdio.h>
#include <assert.h>
#include <math.h>
// A constant 12.000375 ppm rate with 30 ms latency and +/-3 ms UART jitter.
int main(void)
{
    receiver_t r = {.bias = 45000};
    unsigned seed = 2;
    for (int i = 1; i <= 90 * 86400; i++) {
        seed = 1664525u * seed + 1013904223u;
        int64_t tick = i * SECOND;
        int64_t utc = 1700000000LL * SECOND + tick + llround(i * 12.000375) - 30000 +
                      (int)(seed % 6001) - 3000;
        discipline(&r, utc, tick, SIGNAL);
        if (i == 3600 || i % 2592000 == 0)
            printf("%d s, %.9f ppb, %.9g ppb sigma, %d us uncertainty\n", i, r.nmea_map.fit_ppb,
                   1000 * sqrt(r.nmea_map.rate_var), r.nmea_map.uncertainty);
    }
    assert(r.nmea_map.samples == 90 * 86400 && fabs(r.nmea_map.fit_ppb - 12000.375) < 0.01);
}
