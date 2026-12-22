#include "menu.h"
#include "beacon.h"
#include "track_file.h"
#include <assert.h>
#include <string.h>
#include <sys/stat.h>

static point_t ring[CAPACITY], copy[CAPACITY];
static unsigned rows;
static bool count_rows(void *ctx, const char *data, size_t n)
{
    (void)ctx;
    for (size_t i = 0; i < n; i++)
        rows += data[i] == '\n';
    return true;
}

int main(int argc, char **argv)
{
    assert(argc == 2);
    const char *path = argv[1];
    enum action items[8];
    assert(menu_items(items, false, false) == 7);
    assert(items[0] == BEACON && items[1] == AP_ON && items[2] == STA_ON && items[6] == BACK);
    assert(menu_items(items, true, false) == 7 && items[1] == STA_ON && items[2] == WIFI_OFF);
    assert(menu_items(items, false, true) == 7 && items[1] == AP_ON && items[2] == WIFI_OFF);
    char text[80];
    assert(beacon_text(text, sizeof text, 1797899946123456LL, 48.168466, 16.372174));
    assert(!strcmp(text, "§2026-12-22T00:39:06.123456Z 48.168466N 16.372174E"));
    assert(beacon_text(text, sizeof text, 1797899946000001LL, -2.5, -179.99999));
    assert(strstr(text, ".000001Z 2.500000S 179.999990W"));
    assert(!beacon_text(text, sizeof text, 0, 0, 0));
    assert(carrier_word(18) == 0x36400000 && carrier_word(80) == 930u << 20);
    assert(!long_symbols(10, 0) && long_symbols(11, 0) && long_symbols(12, 1) &&
           !long_symbols(12, 2));
    unsigned points = 0, saved = 0;
    for (unsigned day = 0; day < 31; day++) {
        for (unsigned i = 0; i < CAPACITY; i++) {
            ring[points % CAPACITY] =
                (point_t){1700000000LL + points * 60, -89.1234567, -179.1111111, 12345.6};
            points++;
        }
        unsigned n = copy_pending(copy, ring, points, saved);
        assert(n == 1440 && append_track(path, copy, n));
        saved = points;
        assert(!copy_pending(copy, ring, points, saved) && append_track(path, copy, 0));
    }
    struct stat st;
    assert(stat(path, &st) == 0 && st.st_size < 12 * 1024 * 1024);
    printf("31 days of CSV: %ld bytes\n", (long)st.st_size);
    ring[points++ % CAPACITY] = (point_t){1800000000, 1, 2, 3};
    assert(copy_pending(copy, ring, points, saved) == 1 && copy[0].sec == 1800000000);
    assert(export_track(path, copy, 1, count_rows, NULL) && rows == points + 1);
    assert(clear_track(path) && clear_track(path));
    rows = 0;
    assert(export_track(path, copy, 0, count_rows, NULL) && rows == 1);
    assert(copy_pending(copy, ring, points, 0) == CAPACITY && copy[CAPACITY - 1].sec == 1800000000);
    puts("FARID actions and CSV tests passed");
}
