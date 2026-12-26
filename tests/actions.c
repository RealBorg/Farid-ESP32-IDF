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
    assert(menu_items(items, false, false, true) == 7);
    assert(items[0] == BEACON && items[1] == AP_ON && items[2] == STA_ON && items[6] == BACK);
    assert(menu_items(items, true, false, true) == 7 && items[1] == STA_ON && items[2] == WIFI_OFF);
    assert(menu_items(items, false, true, true) == 7 && items[1] == AP_ON && items[2] == WIFI_OFF);
    assert(menu_items(items, false, false, false) == 6 && items[1] == STA_ON);
    assert(menu_items(items, false, true, false) == 6 && items[1] == WIFI_OFF);
    char text[80];
    assert(beacon_text(text, sizeof text, 1797899946123456LL, 48.168466, 16.372174));
    assert(!strcmp(text, "§2026-12-22T00:39:06.123456Z 48.168466N 16.372174E"));
    assert(beacon_text(text, sizeof text, 1797899946000001LL, -2.5, -179.99999));
    assert(strstr(text, ".000001Z 2.500000S 179.999990W"));
    assert(!beacon_text(text, sizeof text, 0, 0, 0));
    assert(carrier_word(18) == 0x36400000 && carrier_word(80) == 930u << 20);
    assert(!long_symbols(10, 0) && long_symbols(11, 0) && long_symbols(12, 1) &&
           !long_symbols(12, 2));
    track_buffer_t ram = {.data = ring};
    int64_t sec = 1700000000;
    for (unsigned day = 0; day < 31; day++) {
        for (unsigned i = 0; i < CAPACITY; i++, sec += INTERVAL)
            buffer_record(&ram, (point_t){sec, -89.1234567, -179.1111111, 12345.6}, sec);
        unsigned n = buffer_copy(&ram, copy);
        assert(n == 1440 && append_track(path, copy, n));
        buffer_saved(&ram, ram.next);
        assert(!ram.count && !buffer_copy(&ram, copy));
        buffer_record(&ram, (point_t){sec - 1, 1, 2, 3}, sec - 1);
        assert(!ram.count && append_track(path, copy, 0));
    }
    struct stat st;
    assert(stat(path, &st) == 0 && st.st_size < 12 * 1024 * 1024);
    printf("31 days of CSV: %ld bytes\n", (long)st.st_size);
    buffer_record(&ram, (point_t){sec, 1, 2, 3}, sec);
    assert(buffer_copy(&ram, copy) == 1 && copy[0].sec == sec);
    assert(export_track(path, copy, 1, count_rows, NULL) && rows == 31 * CAPACITY + 2);
    assert(!append_track("/dev/null/invalid", copy, 1) && ram.count == 1);
    unsigned end = ram.next;
    buffer_record(&ram, (point_t){sec + INTERVAL, 4, 5, 6}, sec + INTERVAL);
    assert(append_track(path, copy, 1));
    buffer_saved(&ram, end);
    assert(buffer_copy(&ram, copy) == 1 && copy[0].sec == sec + INTERVAL);
    rows = 0;
    assert(export_track(path, copy, 1, count_rows, NULL) && rows == 31 * CAPACITY + 3);
    assert(clear_track(path) && clear_track(path));
    // Removing only the saved file does not touch the pending ring;
    // a virtual export still sees the pending point and one CSV header.
    assert(buffer_copy(&ram, copy) == 1 && copy[0].sec == sec + INTERVAL);
    rows = 0;
    assert(export_track(path, copy, 1, count_rows, NULL) && rows == 2);
    rows = 0;
    assert(export_track(path, copy, 0, count_rows, NULL) && rows == 1);
    for (unsigned i = 2; i <= CAPACITY + 1; i++)
        buffer_record(&ram, (point_t){sec + i * INTERVAL, 1, 2, 3}, sec + i * INTERVAL);
    assert(buffer_copy(&ram, copy) == CAPACITY && copy[0].sec == sec + 2 * INTERVAL);
    track_buffer_t stepped = {.data = ring};
    buffer_record(&stepped, (point_t){10000, 1, 2, 3}, 100);
    buffer_record(&stepped, (point_t){6401, 1, 2, 3}, 160);
    assert(stepped.count == 2);
    puts("FARID actions and CSV tests passed");
}
