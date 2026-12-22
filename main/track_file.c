#include "track_file.h"
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <unistd.h>

static const char header[] = "unix,latitude,longitude,altitude_m\r\n";

unsigned copy_pending(point_t *copy, const point_t *ring, unsigned points, unsigned saved)
{
    unsigned n = points - saved;
    if (n > CAPACITY)
        n = CAPACITY;
    for (unsigned i = 0; i < n; i++)
        copy[i] = ring[(points - n + i) % CAPACITY];
    return n;
}

static int csv_row(char *line, point_t p)
{
    int n = snprintf(line, 100, "%lld,%.7f,%.7f,%.2f\r\n", (long long)p.sec, p.lat, p.lon, p.alt);
    return n > 0 && n < 100 ? n : -1;
}

bool append_track(const char *path, const point_t *copy, unsigned n)
{
    if (!n)
        return true;
    bool ok;
    int fd = open(path, O_WRONLY | O_APPEND | O_CREAT, 0600);
    off_t start = fd < 0 ? -1 : lseek(fd, 0, SEEK_END);
    ok = start >= 0;
    if (start == 0)
        ok = write(fd, header, sizeof header - 1) == sizeof header - 1;
    for (unsigned i = 0; ok && i < n; i++) {
        char line[100];
        int len = csv_row(line, copy[i]);
        ok = len > 0 && write(fd, line, len) == len;
    }
    if (fd >= 0) {
        ok = ok && fsync(fd) == 0;
        if (!ok && start >= 0)
            (void)ftruncate(fd, start);
        if (close(fd))
            ok = false;
    }
    return ok;
}

bool clear_track(const char *path)
{
    return !unlink(path) || errno == ENOENT;
}

bool export_track(const char *path, const point_t *copy, unsigned n, csv_sink_t send, void *ctx)
{
    FILE *f = path ? fopen(path, "r") : NULL;
    if (path && !f && errno != ENOENT)
        return false;
    bool empty = true, ok = true;
    if (f) {
        char buf[2048];
        size_t len;
        while (ok && (len = fread(buf, 1, sizeof buf, f))) {
            empty = false;
            ok = send(ctx, buf, len);
        }
        if (ferror(f))
            ok = false;
        fclose(f);
    }
    if (empty && ok)
        ok = send(ctx, header, sizeof header - 1);
    for (unsigned i = 0; i < n && ok; i++) {
        char line[100];
        int len = csv_row(line, copy[i]);
        ok = len > 0 && send(ctx, line, len);
    }
    return ok;
}
