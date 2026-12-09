#include "hub_core.h"

#include "../common/csvlog.h"
#include "../common/log.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <math.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <time.h>
#include <unistd.h>

// Physical limits: values outside these mean a bad reading, not weather.
#define TEMP_MIN_C (-40.0) // SHT40 rated range
#define TEMP_MAX_C 125.0
#define RH_MIN 0.0
#define RH_MAX 100.0
#define SOIL_V_MIN (-0.3) // ADS1115 input limits at a 3.3 V supply
#define SOIL_V_MAX 3.6

// Open (or reopen, repairing a torn tail) one sensor's file and set its
// hub_seq from the last good row. Returns 0 or -1.
static int open_one(struct hub *h, enum sensor_id id)
{
    const char *name = (id == SENSOR_CLIMATE) ? HUB_CLIMATE_FILE : HUB_SOIL_FILE;
    const char *header = (id == SENSOR_CLIMATE) ? HUB_CLIMATE_HEADER : HUB_SOIL_HEADER;
    char path[PATH_MAX];
    char last[CSV_ROW_MAX];
    int n = snprintf(path, sizeof path, "%s/%s", h->dir, name);

    if (n < 0 || (size_t)n >= sizeof path) {
        log_msg(LVL_ERROR, "event=config_error why=path_too_long dir=%s", h->dir);
        return -1;
    }
    h->fd[id] = csvlog_open(path, header, last, sizeof last);
    if (h->fd[id] < 0)
        return -1;

    // Row: recv_time,hub_seq,... ; no data row yet means hub_seq starts at 1.
    const char *comma = strchr(last, ',');
    unsigned long seq = 0;
    if (comma != NULL) {
        char *end;
        errno = 0;
        seq = strtoul(comma + 1, &end, 10);
        if (errno != 0 || *end != ',' || seq > UINT32_MAX) {
            log_msg(LVL_WARN, "event=bad_last_seq file=%s", name);
            seq = 0;
        }
    }
    h->seq[id] = (uint32_t)seq;
    log_msg(LVL_INFO, "event=storage_open file=%s last_seq=%u", name, h->seq[id]);
    return 0;
}

int hub_open(struct hub *h, const char *dir)
{
    *h = (struct hub){ .fd = { -1, -1, -1 } };
    analysis_init(&h->an);

    if (strlen(dir) >= sizeof h->dir) {
        log_msg(LVL_ERROR, "event=config_error why=path_too_long dir=%s", dir);
        return -1;
    }
    strcpy(h->dir, dir);
    if (open_one(h, SENSOR_CLIMATE) != 0 || open_one(h, SENSOR_SOIL) != 0)
        goto fail;
    // Opened first so any torn tail is already cut off before we read.
    analysis_load_csv(&h->an, h->dir, (int64_t)time(NULL));
    return 0;

fail:
    hub_close(h);
    return -1;
}

void hub_close(struct hub *h)
{
    for (int i = 0; i < 3; i++) {
        if (h->fd[i] >= 0)
            close(h->fd[i]);
        h->fd[i] = -1;
    }
}

static int in_range(double v, double lo, double hi)
{
    return isfinite(v) && v >= lo && v <= hi;
}

// Downgrade an OK/PARTIAL record whose values are physically impossible.
static void validate(struct record *r)
{
    if (r->status != REC_OK && r->status != REC_PARTIAL)
        return;
    int ok = (r->sensor_id == SENSOR_CLIMATE)
        ? in_range(r->value[0], TEMP_MIN_C, TEMP_MAX_C) && in_range(r->value[1], RH_MIN, RH_MAX)
        : in_range(r->value[0], SOIL_V_MIN, SOIL_V_MAX);
    if (!ok) {
        log_msg(LVL_WARN, "event=out_of_range sensor=%u src_seq=%u v0=%g v1=%g", r->sensor_id,
                r->src_seq, r->value[0], r->value[1]);
        r->status = REC_OUT_OF_RANGE;
    }
}

// "2026-10-28T18:00:00.123Z", same shape as log lines.
static void format_time(char *buf, size_t cap, struct timespec ts)
{
    struct tm tm;

    if (gmtime_r(&ts.tv_sec, &tm) == NULL) {
        ts = (struct timespec){ 0 };
        gmtime_r(&ts.tv_sec, &tm);
    }
    size_t n = strftime(buf, cap, "%Y-%m-%dT%H:%M:%S", &tm);
    snprintf(buf + n, cap - n, ".%03ldZ", ts.tv_nsec / 1000000);
}

// Fill row with the CSV fields (no CRC) for r. Returns snprintf's result.
static int format_row(char *row, size_t cap, const char *when, uint32_t hub_seq,
                      const struct record *r)
{
    const char *st = record_status_name(r->status);
    int has_values = (r->status != REC_IO_ERR && r->status != REC_CRC_ERR);

    if (r->sensor_id == SENSOR_CLIMATE) {
        if (r->status == REC_IO_ERR)
            return snprintf(row, cap, "%s,%u,%u,%s,,,,", when, hub_seq, r->src_seq, st);
        if (!has_values) // CRC_ERR: raw words are kept for diagnosis
            return snprintf(row, cap, "%s,%u,%u,%s,,,0x%04X,0x%04X", when, hub_seq, r->src_seq,
                            st, r->raw[0], r->raw[1]);
        return snprintf(row, cap, "%s,%u,%u,%s,%.2f,%.2f,0x%04X,0x%04X", when, hub_seq,
                        r->src_seq, st, r->value[0], r->value[1], r->raw[0], r->raw[1]);
    }
    if (!has_values)
        return snprintf(row, cap, "%s,%u,%u,%s,,,%u", when, hub_seq, r->src_seq, st, r->n_ok);
    return snprintf(row, cap, "%s,%u,%u,%s,%d,%.4f,%u", when, hub_seq, r->src_seq, st,
                    (int16_t)r->raw[0], r->value[0], r->n_ok);
}

int hub_handle_msg(struct hub *h, const void *buf, size_t len)
{
    struct record r;
    struct timespec now = { 0 };
    char when[32];
    char row[CSV_ROW_MAX];
    const char *why = record_check(buf, len, &r);

    if (why != NULL) {
        log_msg(LVL_WARN, "event=record_rejected why=%s len=%zu", why, len);
        return HUB_REJECTED;
    }
    validate(&r);
    // One clock read: the CSV row and the analysis see the same receive time.
    if (clock_gettime(CLOCK_REALTIME, &now) != 0)
        now = (struct timespec){ 0 };
    format_time(when, sizeof when, now);

    uint32_t seq = h->seq[r.sensor_id] + 1;
    int n = format_row(row, sizeof row, when, seq, &r);
    if (n < 0 || (size_t)n >= sizeof row) {
        log_msg(LVL_ERROR, "event=row_format_failed sensor=%u", r.sensor_id);
        return HUB_STORE_FAILED;
    }
    // A file closed after a failed append is reopened here, which cuts off any
    // half-written row so this one starts on its own line.
    if (h->fd[r.sensor_id] < 0 && open_one(h, r.sensor_id) != 0)
        return HUB_STORE_FAILED;
    if (csvlog_append(h->fd[r.sensor_id], row) != 0) {
        close(h->fd[r.sensor_id]);
        h->fd[r.sensor_id] = -1;
        return HUB_STORE_FAILED;
    }
    h->seq[r.sensor_id] = seq;
    h->latest[r.sensor_id] =
        (struct hub_latest){ .at = now, .status = r.status, .value = { r.value[0], r.value[1] } };
    // Only stored readings are analyzed, so a restart rebuilds the same state.
    if (r.status == REC_OK || r.status == REC_PARTIAL) {
        if (r.sensor_id == SENSOR_CLIMATE)
            analysis_add_climate(&h->an, now.tv_sec, r.value[0], r.value[1]);
        else
            analysis_add_soil(&h->an, now.tv_sec, r.value[0]);
    }
    return HUB_WRITTEN;
}

// Snapshot JSON is built in a fixed buffer. Any overflow fails the whole
// snapshot instead of writing a cut-off file.
struct jbuf {
    char s[HUB_SNAPSHOT_MAX];
    size_t len;
    int overflow;
};

__attribute__((format(printf, 2, 3))) static void jb_printf(struct jbuf *b, const char *fmt, ...)
{
    va_list ap;

    if (b->overflow)
        return;
    va_start(ap, fmt);
    int n = vsnprintf(b->s + b->len, sizeof b->s - b->len, fmt, ap);
    va_end(ap);
    if (n < 0 || (size_t)n >= sizeof b->s - b->len) {
        b->overflow = 1;
        return;
    }
    b->len += (size_t)n;
}

// `"key":`, preceded by a comma unless it opens an object.
static void jb_key(struct jbuf *b, const char *key)
{
    if (b->len > 0 && b->s[b->len - 1] != '{')
        jb_printf(b, ",");
    jb_printf(b, "\"%s\":", key);
}

// A JSON string, or null for s == NULL.
static void jb_str(struct jbuf *b, const char *key, const char *s)
{
    jb_key(b, key);
    if (s == NULL) {
        jb_printf(b, "null");
        return;
    }
    jb_printf(b, "\"");
    for (const unsigned char *p = (const unsigned char *)s; *p != '\0'; p++) {
        if (*p == '"' || *p == '\\')
            jb_printf(b, "\\%c", *p);
        else if (*p == '\n')
            jb_printf(b, "\\n");
        else if (*p < 0x20)
            jb_printf(b, "\\u%04x", *p);
        else
            jb_printf(b, "%c", *p);
    }
    jb_printf(b, "\"");
}

// A number with prec decimals; NaN and infinities become null.
static void jb_num(struct jbuf *b, const char *key, double v, int prec)
{
    jb_key(b, key);
    if (isfinite(v))
        jb_printf(b, "%.*f", prec, v);
    else
        jb_printf(b, "null");
}

static void jb_bool(struct jbuf *b, const char *key, unsigned v)
{
    jb_key(b, key);
    jb_printf(b, v ? "true" : "false");
}

// A UTC time string from unix seconds, or null for 0.
static void jb_time(struct jbuf *b, const char *key, int64_t t)
{
    char when[32];

    if (t == 0) {
        jb_str(b, key, NULL);
        return;
    }
    format_time(when, sizeof when, (struct timespec){ .tv_sec = (time_t)t });
    jb_str(b, key, when);
}

// One sensor's newest stored record. Values are null unless the record is
// OK or PARTIAL, just as in the CSV files.
static void snapshot_sensor(struct jbuf *b, const struct hub *h, enum sensor_id id)
{
    const struct hub_latest *l = &h->latest[id];
    int seen = l->at.tv_sec != 0 || l->at.tv_nsec != 0;
    int good = seen && (l->status == REC_OK || l->status == REC_PARTIAL);
    char when[32];

    jb_key(b, id == SENSOR_CLIMATE ? "climate" : "soil");
    jb_printf(b, "{");
    if (seen)
        format_time(when, sizeof when, l->at);
    jb_str(b, "at", seen ? when : NULL);
    jb_key(b, "hub_seq");
    jb_printf(b, "%u", h->seq[id]);
    jb_str(b, "status", seen ? record_status_name(l->status) : NULL);
    if (id == SENSOR_CLIMATE) {
        jb_num(b, "temp_c", good ? l->value[0] : NAN, 2);
        jb_num(b, "rh_pct", good ? l->value[1] : NAN, 2);
    } else {
        jb_num(b, "volts", good ? l->value[0] : NAN, 4);
        jb_num(b, "moisture_pct", good ? analysis_moisture(&h->an, l->value[0]) : NAN, 1);
    }
    jb_printf(b, "}");
}

int hub_write_snapshot(const struct hub *h, const struct analysis_result *res,
                       int64_t analysis_at, const char *dir, const char **why)
{
    static struct jbuf b; // 4 KiB: kept off the stack; the hub is single-threaded
    char path[PATH_MAX], tmp[PATH_MAX];
    struct timespec now = { 0 };
    char when[32];
    int fd = -1;
    int rc, err;

    *why = NULL;
    int n1 = snprintf(path, sizeof path, "%s/%s", dir, HUB_STATUS_FILE);
    int n2 = snprintf(tmp, sizeof tmp, "%s/%s.tmp", dir, HUB_STATUS_FILE);
    if (n1 < 0 || (size_t)n1 >= sizeof path || n2 < 0 || (size_t)n2 >= sizeof tmp) {
        *why = "path_too_long";
        errno = ENAMETOOLONG;
        return -1;
    }

    b.len = 0;
    b.overflow = 0;
    if (clock_gettime(CLOCK_REALTIME, &now) != 0)
        now = (struct timespec){ 0 };
    format_time(when, sizeof when, now);
    jb_printf(&b, "{");
    jb_str(&b, "generated_at", when);
    jb_key(&b, "analysis");
    jb_printf(&b, "{");
    jb_time(&b, "at", analysis_at);
    jb_str(&b, "state", analysis_state_name(res->state));
    jb_num(&b, "moisture_pct", res->moisture_pct, 1);
    jb_num(&b, "vpd_kpa", res->vpd_kpa, 2);
    jb_num(&b, "k", res->k, 3);
    jb_num(&b, "days_until_dry", res->days_until_dry, 1);
    jb_time(&b, "last_watered", res->last_watered);
    jb_bool(&b, "soil_stale", res->soil_stale);
    jb_bool(&b, "climate_stale", res->climate_stale);
    jb_bool(&b, "soil_only", res->soil_only);
    jb_str(&b, "reason", res->reason);
    jb_printf(&b, "}");
    snapshot_sensor(&b, h, SENSOR_SOIL);
    snapshot_sensor(&b, h, SENSOR_CLIMATE);
    jb_key(&b, "dropped");
    jb_printf(&b, "%u", h->an.dropped);
    // The UI converts its history to moisture % with the hub's own calibration.
    jb_key(&b, "config");
    jb_printf(&b, "{");
    jb_num(&b, "v_wet", h->an.v_wet, 3);
    jb_num(&b, "v_dry", h->an.v_dry, 3);
    jb_num(&b, "water_at_pct", WATER_AT_PCT, 1);
    jb_printf(&b, "}");
    jb_printf(&b, "}\n");
    if (b.overflow) {
        *why = "too_big";
        errno = EOVERFLOW;
        return -1;
    }

    fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (fd < 0) {
        *why = "open";
        goto fail;
    }
    for (size_t off = 0; off < b.len;) {
        ssize_t w = write(fd, b.s + off, b.len - off);
        if (w < 0 && errno == EINTR)
            continue;
        if (w <= 0) {
            if (w == 0)
                errno = EIO;
            *why = "write";
            goto fail;
        }
        off += (size_t)w;
    }
    rc = close(fd);
    fd = -1;
    if (rc != 0) {
        *why = "close";
        goto fail;
    }
    if (rename(tmp, path) != 0) {
        *why = "rename";
        goto fail;
    }
    return 0;

fail:
    err = errno;
    if (fd >= 0)
        close(fd);
    // Best effort: after a failed open there is usually no tmp file to remove.
    // The caller reports the step that failed; this one is not separately logged.
    unlink(tmp);
    errno = err;
    return -1;
}
