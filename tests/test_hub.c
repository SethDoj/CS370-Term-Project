// Unit tests for src/hub/hub_core.c: routing, sequence stamping, validation,
// rejection, and SOCK_SEQPACKET message boundaries.
#include "../src/common/csvlog.h"
#include "../src/common/log.h"
#include "../src/common/record.h"
#include "../src/hub/hub_core.h"

#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

static int failures;

#define CHECK(cond)                                                        \
    do {                                                                   \
        if (!(cond)) {                                                     \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
            failures++;                                                    \
        }                                                                  \
    } while (0)

static size_t slurp(const char *path, char *buf, size_t cap)
{
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    ssize_t n = (fd < 0) ? -1 : read(fd, buf, cap - 1);

    if (fd >= 0)
        close(fd);
    if (n < 0)
        n = 0;
    buf[n] = '\0';
    return (size_t)n;
}

// Return a pointer to line idx (0 = header) of buf, or NULL.
static const char *line_at(const char *buf, int idx)
{
    for (; idx > 0 && buf; idx--) {
        buf = strchr(buf, '\n');
        if (buf)
            buf++;
    }
    return (buf && *buf) ? buf : NULL;
}

static size_t line_len(const char *l)
{
    const char *nl = strchr(l, '\n');
    return nl ? (size_t)(nl - l + 1) : strlen(l);
}

// The text after the timestamp and before the CRC: ",hub_seq,...,last".
static int body_is(const char *l, const char *want)
{
    const char *c = strchr(l, ',');
    size_t len = line_len(l);

    // Strip ",XXXXXXXX\n".
    return c && len > 10 && (size_t)(l + len - 10 - c) == strlen(want) &&
           memcmp(c, want, strlen(want)) == 0;
}

static struct record climate(uint32_t seq, enum record_status st, double t, double rh)
{
    struct record r = { .sensor_id = SENSOR_CLIMATE, .status = (uint8_t)st, .src_seq = seq };

    r.value[0] = t;
    r.value[1] = rh;
    r.raw[0] = 0x6666;
    r.raw[1] = 0x8000;
    record_seal(&r);
    return r;
}

static struct record soil(uint32_t seq, enum record_status st, int16_t code, double v, int n)
{
    struct record r = { .sensor_id = SENSOR_SOIL, .status = (uint8_t)st, .src_seq = seq };

    r.raw[0] = (uint16_t)code;
    r.value[0] = v;
    r.n_ok = (uint8_t)n;
    record_seal(&r);
    return r;
}

int main(void)
{
    char dir[] = "/tmp/orchid-test-hub-XXXXXX";
    char cpath[sizeof dir + 16], spath[sizeof dir + 16];
    char buf[4096];
    struct hub h;
    struct record r;
    int null_fd = open("/dev/null", O_WRONLY | O_CLOEXEC);

    log_init(null_fd, "test");
    if (mkdtemp(dir) == NULL) {
        perror("mkdtemp");
        return 1;
    }
    snprintf(cpath, sizeof cpath, "%s/%s", dir, HUB_CLIMATE_FILE);
    snprintf(spath, sizeof spath, "%s/%s", dir, HUB_SOIL_FILE);

    CHECK(hub_open(&h, dir) == 0);

    r = climate(1, REC_OK, 25.0, 56.5);
    CHECK(hub_handle_msg(&h, &r, sizeof r) == HUB_WRITTEN);
    r = soil(1, REC_OK, 13250, 1.65625, 16);
    CHECK(hub_handle_msg(&h, &r, sizeof r) == HUB_WRITTEN);
    r = climate(2, REC_CRC_ERR, 0, 0);
    CHECK(hub_handle_msg(&h, &r, sizeof r) == HUB_WRITTEN);
    // src_seq 3 lost in transit; hub_seq still counts only what it wrote.
    r = climate(4, REC_IO_ERR, 0, 0);
    CHECK(hub_handle_msg(&h, &r, sizeof r) == HUB_WRITTEN);
    r = climate(5, REC_OK, 25.0, NAN);
    CHECK(hub_handle_msg(&h, &r, sizeof r) == HUB_WRITTEN);
    r = soil(2, REC_PARTIAL, 13000, 1.625, 9);
    CHECK(hub_handle_msg(&h, &r, sizeof r) == HUB_WRITTEN);
    r = soil(3, REC_IO_ERR, 0, 0, 0);
    CHECK(hub_handle_msg(&h, &r, sizeof r) == HUB_WRITTEN);
    r = soil(4, REC_OK, 32767, 9.0, 16); // impossible voltage
    CHECK(hub_handle_msg(&h, &r, sizeof r) == HUB_WRITTEN);

    // Corrupt or wrong-sized messages are rejected and not written.
    r = climate(6, REC_OK, 25.0, 56.5);
    ((unsigned char *)&r)[10] ^= 0x40;
    CHECK(hub_handle_msg(&h, &r, sizeof r) == HUB_REJECTED);
    CHECK(hub_handle_msg(&h, &r, 3) == HUB_REJECTED);

    hub_close(&h);

    slurp(cpath, buf, sizeof buf);
    const char *l;
    CHECK((l = line_at(buf, 0)) && strncmp(l, HUB_CLIMATE_HEADER "\n", line_len(l)) == 0);
    CHECK((l = line_at(buf, 1)) && body_is(l, ",1,1,OK,25.00,56.50,0x6666,0x8000"));
    CHECK((l = line_at(buf, 2)) && body_is(l, ",2,2,CRC_ERR,,,0x6666,0x8000"));
    CHECK((l = line_at(buf, 3)) && body_is(l, ",3,4,IO_ERR,,,,"));
    CHECK((l = line_at(buf, 4)) && body_is(l, ",4,5,OUT_OF_RANGE,25.00,nan,0x6666,0x8000"));
    CHECK(line_at(buf, 5) == NULL);
    for (int i = 1; i <= 4; i++)
        CHECK((l = line_at(buf, i)) && csvlog_row_ok(l, line_len(l)));
    // Timestamp shape: 2026-10-28T18:00:00.123Z
    CHECK((l = line_at(buf, 1)) && l[10] == 'T' && l[23] == 'Z' && l[24] == ',');

    slurp(spath, buf, sizeof buf);
    CHECK((l = line_at(buf, 0)) && strncmp(l, HUB_SOIL_HEADER "\n", line_len(l)) == 0);
    CHECK((l = line_at(buf, 1)) && body_is(l, ",1,1,OK,13250,1.6562,16"));
    CHECK((l = line_at(buf, 2)) && body_is(l, ",2,2,PARTIAL,13000,1.6250,9"));
    CHECK((l = line_at(buf, 3)) && body_is(l, ",3,3,IO_ERR,,,0"));
    CHECK((l = line_at(buf, 4)) && body_is(l, ",4,4,OUT_OF_RANGE,32767,9.0000,16"));
    CHECK(line_at(buf, 5) == NULL);
    for (int i = 1; i <= 4; i++)
        CHECK((l = line_at(buf, i)) && csvlog_row_ok(l, line_len(l)));

    // Reopening appends after existing rows without a second header.
    CHECK(hub_open(&h, dir) == 0);
    r = soil(5, REC_OK, 100, 0.0125, 16);
    CHECK(hub_handle_msg(&h, &r, sizeof r) == HUB_WRITTEN);
    hub_close(&h);
    slurp(spath, buf, sizeof buf);
    CHECK(strstr(buf + 1, "recv_time_utc") == NULL);
    CHECK((l = line_at(buf, 5)) && strstr(l, ",5,OK,100,0.0125,16,") != NULL);
    // hub_seq continues from the file (5), not from 1.
    CHECK((l = line_at(buf, 5)) && body_is(l, ",5,5,OK,100,0.0125,16"));

    // A row torn by a crash is cut off on reopen and hub_seq still continues.
    int tfd = open(spath, O_WRONLY | O_APPEND | O_CLOEXEC);
    CHECK(tfd >= 0 && write(tfd, "2026-01-01T00:00", 16) == 16);
    if (tfd >= 0)
        close(tfd);
    CHECK(hub_open(&h, dir) == 0);
    r = soil(6, REC_OK, 200, 0.025, 16);
    CHECK(hub_handle_msg(&h, &r, sizeof r) == HUB_WRITTEN);
    hub_close(&h);
    slurp(spath, buf, sizeof buf);
    CHECK(strstr(buf, "2026-01-01T00:00") == NULL);
    CHECK((l = line_at(buf, 6)) && body_is(l, ",6,6,OK,200,0.0250,16"));
    CHECK(line_at(buf, 7) == NULL);

    // After a failed append the file is reopened (and repaired) before the
    // next write. Simulate a full disk by swapping in /dev/full (ENOSPC).
    CHECK(hub_open(&h, dir) == 0);
    close(h.fd[SENSOR_SOIL]);
    h.fd[SENSOR_SOIL] = open("/dev/full", O_WRONLY | O_CLOEXEC);
    CHECK(h.fd[SENSOR_SOIL] >= 0);
    r = soil(7, REC_OK, 300, 0.0375, 16);
    CHECK(hub_handle_msg(&h, &r, sizeof r) == HUB_STORE_FAILED);
    CHECK(h.fd[SENSOR_SOIL] == -1);
    r = soil(8, REC_OK, 400, 0.05, 16);
    CHECK(hub_handle_msg(&h, &r, sizeof r) == HUB_WRITTEN);
    hub_close(&h);
    slurp(spath, buf, sizeof buf);
    CHECK((l = line_at(buf, 7)) && body_is(l, ",7,8,OK,400,0.0500,16"));

    // SOCK_SEQPACKET keeps each record one message, even when queued back to back.
    int sp[2];
    CHECK(socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, sp) == 0);
    struct record a = climate(7, REC_OK, 20.0, 40.0), b = soil(6, REC_OK, 1, 0.000125, 16);
    CHECK(send(sp[0], &a, sizeof a, 0) == (ssize_t)sizeof a);
    CHECK(send(sp[0], &b, sizeof b, 0) == (ssize_t)sizeof b);
    unsigned char rb[sizeof(struct record) + 1];
    struct record got;
    CHECK(recv(sp[1], rb, sizeof rb, 0) == (ssize_t)sizeof a);
    CHECK(record_check(rb, sizeof a, &got) == NULL && got.sensor_id == SENSOR_CLIMATE);
    CHECK(recv(sp[1], rb, sizeof rb, 0) == (ssize_t)sizeof b);
    CHECK(record_check(rb, sizeof b, &got) == NULL && got.sensor_id == SENSOR_SOIL);
    close(sp[0]);
    close(sp[1]);

    // Status snapshot for the LAN page.
    char stpath[sizeof dir + 32], sttmp[sizeof dir + 32], want[256];
    snprintf(stpath, sizeof stpath, "%s/%s", dir, HUB_STATUS_FILE);
    snprintf(sttmp, sizeof sttmp, "%s/%s.tmp", dir, HUB_STATUS_FILE);
    struct analysis_result res = { .state = AN_LEARNING, .moisture_pct = 42.0, .vpd_kpa = NAN,
                                   .k = NAN, .days_until_dry = INFINITY };
    strcpy(res.reason, "say \"hi\"\\\n\x01");
    const char *why = "unset";
    CHECK(hub_open(&h, dir) == 0);

    // Nothing stored since open: sensors are null, hub_seq still comes from the files.
    // NaN and infinity become null, and the reason is escaped.
    CHECK(hub_write_snapshot(&h, &res, 0, dir, &why) == 0 && why == NULL);
    slurp(stpath, buf, sizeof buf);
    CHECK(strncmp(buf, "{\"generated_at\":\"", 17) == 0);
    CHECK(buf[0] != '\0' && strcmp(buf + strlen(buf) - 2, "}\n") == 0);
    CHECK(strstr(buf, "\"analysis\":{\"at\":null,\"state\":\"LEARNING\",\"moisture_pct\":42.0,"
                      "\"vpd_kpa\":null,\"k\":null,\"days_until_dry\":null,\"last_watered\":null,"
                      "\"soil_stale\":false,\"climate_stale\":false,\"soil_only\":false,"
                      "\"reason\":\"say \\\"hi\\\"\\\\\\n\\u0001\"}") != NULL);
    CHECK(strstr(buf, "\"soil\":{\"at\":null,\"hub_seq\":7,\"status\":null,\"volts\":null,"
                      "\"moisture_pct\":null}") != NULL);
    CHECK(strstr(buf, "\"climate\":{\"at\":null,\"hub_seq\":4,\"status\":null,\"temp_c\":null,"
                      "\"rh_pct\":null}") != NULL);
    CHECK(strstr(buf, "nan") == NULL && strstr(buf, "inf") == NULL);
    CHECK(strstr(buf, "\"config\":{\"v_wet\":1.400,\"v_dry\":2.600,\"water_at_pct\":20.0}}\n") !=
          NULL);
    CHECK(access(sttmp, F_OK) != 0 && errno == ENOENT); // no tmp file left behind

    // Stored records show up, and a second write replaces the file in place.
    r = climate(8, REC_OK, 21.5, 60.25);
    CHECK(hub_handle_msg(&h, &r, sizeof r) == HUB_WRITTEN);
    r = soil(9, REC_OK, 16000, 2.0, 16);
    CHECK(hub_handle_msg(&h, &r, sizeof r) == HUB_WRITTEN);
    res = (struct analysis_result){ .state = AN_WATER_NOW, .moisture_pct = 18.0, .vpd_kpa = 1.234,
                                    .k = 0.5, .days_until_dry = 0.0, .last_watered = 3600 };
    CHECK(hub_write_snapshot(&h, &res, 7200, dir, &why) == 0);
    slurp(stpath, buf, sizeof buf);
    CHECK(strstr(buf, "\"at\":\"1970-01-01T02:00:00.000Z\",\"state\":\"WATER_NOW\","
                      "\"moisture_pct\":18.0,\"vpd_kpa\":1.23,\"k\":0.500,\"days_until_dry\":0.0,"
                      "\"last_watered\":\"1970-01-01T01:00:00.000Z\"") != NULL);
    CHECK(strstr(buf, "LEARNING") == NULL); // old contents fully replaced
    snprintf(want, sizeof want, "\"hub_seq\":8,\"status\":\"OK\",\"volts\":2.0000,\"moisture_pct\":%.1f}",
             analysis_moisture(&h.an, 2.0));
    CHECK(strstr(buf, want) != NULL);
    CHECK(strstr(buf, "\"hub_seq\":5,\"status\":\"OK\",\"temp_c\":21.50,\"rh_pct\":60.25}") != NULL);
    CHECK(strstr(buf, "\"soil\":{\"at\":\"") != NULL && strstr(buf, "\"climate\":{\"at\":\"") != NULL);

    // A degraded sensor reports its status with null values.
    r = soil(10, REC_IO_ERR, 0, 0, 0);
    CHECK(hub_handle_msg(&h, &r, sizeof r) == HUB_WRITTEN);
    CHECK(hub_write_snapshot(&h, &res, 7200, dir, &why) == 0);
    slurp(stpath, buf, sizeof buf);
    CHECK(strstr(buf, "\"hub_seq\":9,\"status\":\"IO_ERR\",\"volts\":null,\"moisture_pct\":null}") !=
          NULL);
    hub_close(&h);

    // A missing status directory fails with the step named, and leaves nothing behind.
    errno = 0;
    CHECK(hub_write_snapshot(&h, &res, 0, "/nonexistent-orchid-dir", &why) == -1);
    CHECK(why != NULL && strcmp(why, "open") == 0 && errno == ENOENT);

    // A missing data directory fails cleanly with nothing left open.
    CHECK(hub_open(&h, "/nonexistent-orchid-dir") == -1);

    unlink(stpath);
    unlink(cpath);
    unlink(spath);
    rmdir(dir);
    close(null_fd);
    if (failures == 0)
        printf("test_hub: all checks passed\n");
    return failures != 0;
}
