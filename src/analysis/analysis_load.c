// Seed the analysis engine from the hub's CSV files (see hub_core.h for the
// column order). Runs at every hub start, so history survives any restart.
#include "analysis.h"

#include "../common/csvlog.h"
#include "../common/log.h"
#include "../hub/hub_core.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define LOAD_WINDOW_S (ANALYSIS_HOURS * 3600LL)
// Enough tail to hold 7 days of climate rows (one per 30 s) at the longest row length.
#define LOAD_TAIL_BYTES ((off_t)7 * 2880 * CSV_ROW_MAX)
#define MAX_FIELDS 10

// Parse "2026-10-28T18:00:00.123Z" to unix seconds. Returns 0 or -1.
static int parse_time(const char *s, int64_t *out)
{
    struct tm tm = { 0 };
    const char *end = strptime(s, "%Y-%m-%dT%H:%M:%S", &tm);

    if (end == NULL || (*end != '.' && *end != 'Z'))
        return -1;
    time_t t = timegm(&tm);
    if (t == (time_t)-1)
        return -1;
    *out = (int64_t)t;
    return 0;
}

static int parse_double(const char *s, double *out)
{
    char *end;

    if (*s == '\0')
        return -1;
    errno = 0;
    *out = strtod(s, &end);
    return (errno != 0 || *end != '\0') ? -1 : 0;
}

// Feed one row (no '\n') if it is good and recent. Returns 1 if fed, else 0.
static int feed_row(struct analysis *a, enum sensor_id id, char *row, size_t len, int64_t now)
{
    char *f[MAX_FIELDS];
    int nf = 0;
    int64_t t;
    double v0, v1;

    if (!csvlog_row_ok(row, len))
        return 0; // header, or a row damaged before the hub's last repair
    row[len] = '\0';
    for (char *p = row; nf < MAX_FIELDS;) {
        f[nf++] = p;
        p = strchr(p, ',');
        if (p == NULL)
            break;
        *p++ = '\0';
    }
    // climate: time,hub_seq,src_seq,status,temp_c,rh_pct,raw_t,raw_rh,crc
    // soil:    time,hub_seq,src_seq,status,raw_median,volts,n_ok,crc
    if (nf != (id == SENSOR_CLIMATE ? 9 : 8))
        return 0;
    if (strcmp(f[3], "OK") != 0 && strcmp(f[3], "PARTIAL") != 0)
        return 0;
    if (parse_time(f[0], &t) != 0 || t < now - LOAD_WINDOW_S || t > now + 3600)
        return 0;
    if (id == SENSOR_CLIMATE) {
        if (parse_double(f[4], &v0) != 0 || parse_double(f[5], &v1) != 0)
            return 0;
        analysis_add_climate(a, t, v0, v1);
    } else {
        if (parse_double(f[5], &v0) != 0)
            return 0;
        analysis_add_soil(a, t, v0);
    }
    return 1;
}

// Returns rows fed (>= 0), or -1 on a read error.
static int load_one(struct analysis *a, const char *dir, enum sensor_id id, int64_t now)
{
    const char *name = (id == SENSOR_CLIMATE) ? HUB_CLIMATE_FILE : HUB_SOIL_FILE;
    char path[PATH_MAX];
    char chunk[8192];
    char line[CSV_ROW_MAX + 1];
    size_t ll = 0;
    int skipping, fed = 0;
    struct stat st;
    int n = snprintf(path, sizeof path, "%s/%s", dir, name);

    if (n < 0 || (size_t)n >= sizeof path) {
        log_msg(LVL_WARN, "event=analysis_load_failed file=%s why=path_too_long", name);
        return -1;
    }
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        if (errno == ENOENT)
            return 0;
        log_msg(LVL_WARN, "event=analysis_load_failed file=%s err=%s", name, strerror(errno));
        return -1;
    }
    if (fstat(fd, &st) != 0) {
        log_msg(LVL_WARN, "event=analysis_load_failed file=%s err=%s", name, strerror(errno));
        goto fail;
    }
    off_t off = (st.st_size > LOAD_TAIL_BYTES) ? st.st_size - LOAD_TAIL_BYTES : 0;
    if (off > 0 && lseek(fd, off, SEEK_SET) < 0) {
        log_msg(LVL_WARN, "event=analysis_load_failed file=%s err=%s", name, strerror(errno));
        goto fail;
    }
    skipping = (off > 0); // started mid-file: the first line is partial

    for (;;) {
        ssize_t got = read(fd, chunk, sizeof chunk);
        if (got < 0) {
            if (errno == EINTR)
                continue;
            log_msg(LVL_WARN, "event=analysis_load_failed file=%s err=%s", name,
                    strerror(errno));
            goto fail;
        }
        if (got == 0)
            break;
        for (ssize_t i = 0; i < got; i++) {
            char c = chunk[i];
            if (c == '\n') {
                if (!skipping)
                    fed += feed_row(a, id, line, ll, now);
                skipping = 0;
                ll = 0;
            } else if (!skipping) {
                if (ll < CSV_ROW_MAX)
                    line[ll++] = c;
                else
                    skipping = 1; // overlong: not a row we wrote
            }
        }
    }
    // A last line without '\n' was torn by a crash: it is never fed.
    close(fd);
    return fed;

fail:
    close(fd);
    return -1;
}

int analysis_load_csv(struct analysis *a, const char *dir, int64_t now)
{
    int soil = load_one(a, dir, SENSOR_SOIL, now);
    int climate = load_one(a, dir, SENSOR_CLIMATE, now);

    log_msg(LVL_INFO, "event=analysis_loaded soil_rows=%d climate_rows=%d", soil < 0 ? 0 : soil,
            climate < 0 ? 0 : climate);
    return (soil < 0 || climate < 0) ? -1 : 0;
}
