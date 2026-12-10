// Hub record handling with no sockets: check a received message, validate its
// values, stamp receive time and a per-sensor sequence number, and append it
// as one CSV row to that sensor's file.
#ifndef ORCHID_HUB_CORE_H
#define ORCHID_HUB_CORE_H

#include "../analysis/analysis.h"
#include "../common/record.h"

#include <limits.h>
#include <stddef.h>
#include <stdint.h>
#include <time.h>

#define HUB_CLIMATE_FILE "climate.csv"
#define HUB_SOIL_FILE "soil.csv"
#define HUB_STATUS_FILE "status.json"
#define HUB_SNAPSHOT_MAX 4096 // bytes of JSON; a bigger snapshot is a bug, not data

#define HUB_CLIMATE_HEADER "recv_time_utc,hub_seq,src_seq,status,temp_c,rh_pct,raw_t,raw_rh,crc32"
#define HUB_SOIL_HEADER "recv_time_utc,hub_seq,src_seq,status,raw_median,volts,n_ok,crc32"

// The newest stored record of one sensor, for the status snapshot.
struct hub_latest {
    struct timespec at; // receive time; zero = nothing stored since hub_open
    uint8_t status; // enum record_status
    double value[2];
};

struct hub {
    int fd[3]; // indexed by enum sensor_id; [0] unused; -1 = reopen before next write
    uint32_t seq[3]; // last hub_seq written per sensor
    char dir[PATH_MAX];
    struct analysis an; // fed every good record; seeded from the files by hub_open
    struct hub_latest latest[3]; // indexed by enum sensor_id
};

// Open (creating if needed) the per-sensor CSV files in dir, cutting off any
// row torn by a crash, and continue hub_seq from each file's last good row.
// Then seed h->an (default calibration) from the last 7 days of those files;
// a load error only costs history and is logged.
// Returns 0, or -1 with nothing left open.
int hub_open(struct hub *h, const char *dir);

void hub_close(struct hub *h);

// Results of hub_handle_msg.
#define HUB_WRITTEN 0
#define HUB_REJECTED (-1) // bad record: logged and dropped
#define HUB_STORE_FAILED (-2) // good record, but the append failed (logged)

int hub_handle_msg(struct hub *h, const void *buf, size_t len);

// Write dir/status.json for the LAN page: res (computed at unix time
// analysis_at), each sensor's newest stored record, h->an.dropped, and the
// soil calibration and watering threshold (so the page converts history the
// same way the analysis does).
// The JSON goes to status.json.tmp, which is then renamed over status.json, so
// a reader sees the old file or the new one, never part of one. Nothing is
// fsynced: the file is rebuilt every few seconds, is meant for tmpfs, and is
// not part of crash-consistent storage (mechanism D).
// Returns 0, or -1 with errno set and *why naming the failed step. Logs
// nothing: the caller rate-limits the warning.
int hub_write_snapshot(const struct hub *h, const struct analysis_result *res,
                       int64_t analysis_at, const char *dir, const char **why);

#endif
