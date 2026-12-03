#include "hub_core.h"

#include "../common/csvlog.h"
#include "../common/log.h"

#include <errno.h>
#include <limits.h>
#include <math.h>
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
    // Only stored readings are analyzed, so a restart rebuilds the same state.
    if (r.status == REC_OK || r.status == REC_PARTIAL) {
        if (r.sensor_id == SENSOR_CLIMATE)
            analysis_add_climate(&h->an, now.tv_sec, r.value[0], r.value[1]);
        else
            analysis_add_soil(&h->an, now.tv_sec, r.value[0]);
    }
    return HUB_WRITTEN;
}
