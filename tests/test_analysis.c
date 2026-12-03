// Unit tests for src/analysis: VPD, calibration, the k*VPD fit and forecast,
// watering detection, fallbacks, bad input, and seeding from the CSV files.
#include "../src/analysis/analysis.h"
#include "../src/common/csvlog.h"
#include "../src/common/log.h"
#include "../src/hub/hub_core.h"

#include <fcntl.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

static int failures;

#define CHECK(cond)                                                        \
    do {                                                                   \
        if (!(cond)) {                                                     \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
            failures++;                                                    \
        }                                                                  \
    } while (0)

#define NEAR(a, b, tol) (fabs((a) - (b)) <= (tol))

static const int64_t H0 = 497000; // an hour index in late 2026
static const double K = 0.5; // true drying constant, %/h per kPa

static double volts_for(const struct analysis *a, double m)
{
    return a->v_dry - m / 100.0 * (a->v_dry - a->v_wet);
}

// Feed hour (H0 + h): four soil samples at moisture m and, if rh >= 0, four
// climate samples at 25 C / rh.
static void feed_hour(struct analysis *a, int h, double m, double rh)
{
    int64_t t = (H0 + h) * 3600;

    for (int s = 0; s < 4; s++) {
        analysis_add_soil(a, t + s * 900, volts_for(a, m));
        if (rh >= 0)
            analysis_add_climate(a, t + s * 900, 25.0, rh);
    }
}

// Drying hours [from, to) at the true k under rh, starting from moisture m.
// Returns the moisture of the last hour fed.
static double dry_hours(struct analysis *a, int from, int to, double m, double rh)
{
    double rate = K * vpd_kpa(25.0, rh);
    double last = m;

    for (int h = from; h < to; h++) {
        last = m - rate * (h - from);
        feed_hour(a, h, last, rh);
    }
    return last;
}

static int64_t at_hour(int h)
{
    return (H0 + h) * 3600 + 1800;
}

static void test_vpd_and_cal(void)
{
    struct analysis a;

    CHECK(NEAR(vpd_kpa(25.0, 50.0), 1.584, 0.005));
    CHECK(NEAR(vpd_kpa(25.0, 100.0), 0.0, 1e-12));
    CHECK(isnan(vpd_kpa(NAN, 50.0)));

    analysis_init(&a);
    CHECK(a.v_wet == SOIL_WET_V_DEFAULT && a.v_dry == SOIL_DRY_V_DEFAULT);
    CHECK(NEAR(analysis_moisture(&a, SOIL_DRY_V_DEFAULT), 0.0, 1e-9));
    CHECK(NEAR(analysis_moisture(&a, SOIL_WET_V_DEFAULT), 100.0, 1e-9));
    CHECK(NEAR(analysis_moisture(&a, 2.0), 50.0, 1e-9));
    CHECK(analysis_moisture(&a, 3.3) == 0.0 && analysis_moisture(&a, 0.5) == 100.0);

    CHECK(analysis_set_cal(&a, 2.0, 1.0) == -1);
    CHECK(analysis_set_cal(&a, 1.5, 1.5) == -1);
    CHECK(analysis_set_cal(&a, NAN, 2.0) == -1);
    CHECK(a.v_wet == SOIL_WET_V_DEFAULT); // unchanged on rejection
    CHECK(analysis_set_cal(&a, 1.0, 3.0) == 0 && a.v_wet == 1.0 && a.v_dry == 3.0);
}

static void test_forecast(void)
{
    struct analysis a;
    struct analysis_result r;

    // 48 h at constant VPD: the forecast matches the analytic answer.
    analysis_init(&a);
    double m = dry_hours(&a, 0, 48, 90.0, 50.0);
    analysis_run(&a, at_hour(47), &r);
    double rate = K * vpd_kpa(25.0, 50.0);
    double want = (m - WATER_AT_PCT) / rate / 24.0;
    CHECK(r.state == AN_OK && !r.soil_only && !r.soil_stale && !r.climate_stale);
    CHECK(NEAR(r.moisture_pct, m, 1e-6));
    CHECK(NEAR(r.k, K, 0.005));
    CHECK(NEAR(r.days_until_dry, want, want * 0.05));
    CHECK(r.last_watered == 0 && strstr(r.reason, "dry in") != NULL);

    // Two VPD regimes: one k explains both.
    analysis_init(&a);
    m = dry_hours(&a, 0, 30, 95.0, 50.0);
    dry_hours(&a, 30, 60, m - K * vpd_kpa(25.0, 80.0), 80.0);
    analysis_run(&a, at_hour(59), &r);
    CHECK(r.state == AN_OK && NEAR(r.k, K, 0.01));
    CHECK(NEAR(r.vpd_kpa, vpd_kpa(25.0, 80.0), 1e-6)); // last 24 h all at 80 %

    // Watering mid-series: detected, and the jump does not bend the fit.
    analysis_init(&a);
    dry_hours(&a, 0, 30, 60.0, 50.0);
    dry_hours(&a, 30, 60, 95.0, 50.0);
    analysis_run(&a, at_hour(59), &r);
    CHECK(r.last_watered == (H0 + 30) * 3600);
    CHECK(r.state == AN_OK && NEAR(r.k, K, 0.01));

    // At or below the water-at point: water now.
    analysis_init(&a);
    dry_hours(&a, 0, 30, 40.0, 50.0);
    analysis_run(&a, at_hour(29), &r);
    CHECK(r.state == AN_WATER_NOW && r.days_until_dry == 0.0);
}

static void test_fallbacks(void)
{
    struct analysis a;
    struct analysis_result r;

    analysis_init(&a);
    analysis_run(&a, at_hour(0), &r);
    CHECK(r.state == AN_NO_DATA && r.soil_stale && isnan(r.moisture_pct));

    // Too little history for either model.
    analysis_init(&a);
    dry_hours(&a, 0, 5, 90.0, 50.0);
    analysis_run(&a, at_hour(4), &r);
    CHECK(r.state == AN_LEARNING && isnan(r.k) && strstr(r.reason, "learning") != NULL);

    // Climate gone for the last 10 h: soil trend only, same answer for a straight line.
    analysis_init(&a);
    double rate = K * vpd_kpa(25.0, 50.0);
    for (int h = 0; h < 30; h++)
        feed_hour(&a, h, 90.0 - rate * h, h < 20 ? 50.0 : -1);
    analysis_run(&a, at_hour(29), &r);
    double want = (90.0 - rate * 29 - WATER_AT_PCT) / rate / 24.0;
    CHECK(r.state == AN_OK && r.soil_only && r.climate_stale && !r.soil_stale);
    CHECK(NEAR(r.days_until_dry, want, want * 0.05));
    CHECK(strstr(r.reason, "no climate data") != NULL);

    // Soil silent for 10 h: no forecast, and it says why.
    analysis_init(&a);
    dry_hours(&a, 0, 10, 90.0, 50.0);
    analysis_run(&a, at_hour(19), &r);
    CHECK(r.state == AN_NO_DATA && r.soil_stale && strstr(r.reason, "no soil reading") != NULL);

    // Flat soil: not drying, so no day count.
    analysis_init(&a);
    for (int h = 0; h < 30; h++)
        feed_hour(&a, h, 70.0, 50.0);
    analysis_run(&a, at_hour(29), &r);
    CHECK(r.state != AN_WATER_NOW && isnan(r.days_until_dry));
}

static void test_bad_input(void)
{
    struct analysis a;
    struct analysis_result r;

    analysis_init(&a);
    analysis_add_soil(&a, at_hour(0), NAN);
    analysis_add_soil(&a, at_hour(0), INFINITY);
    analysis_add_climate(&a, at_hour(0), 25.0, NAN);
    CHECK(a.dropped == 3 && a.last_hour == INT64_MIN);

    // Older than the window relative to the newest sample: refused.
    analysis_add_soil(&a, at_hour(ANALYSIS_HOURS + 5), 2.0);
    analysis_add_soil(&a, at_hour(0), 2.0);
    CHECK(a.dropped == 4);
    // Inside the window but older (the loader feeds soil, then climate): kept.
    analysis_add_climate(&a, at_hour(10), 25.0, 50.0);
    CHECK(a.dropped == 4);

    // The clock steps back a day: history that is now "in the future" is
    // cleared, not misplaced, and the calibration survives.
    analysis_init(&a);
    CHECK(analysis_set_cal(&a, 1.0, 3.0) == 0);
    dry_hours(&a, 0, 48, 90.0, 50.0);
    analysis_run(&a, at_hour(20), &r);
    CHECK(r.state == AN_NO_DATA && a.last_hour == INT64_MIN);
    CHECK(a.v_wet == 1.0 && a.v_dry == 3.0);
    analysis_add_soil(&a, at_hour(20), 2.0);
    analysis_run(&a, at_hour(20), &r);
    CHECK(NEAR(r.moisture_pct, 50.0, 1e-9));
}

static void stamp(char *buf, size_t cap, int64_t t)
{
    time_t tt = (time_t)t;
    struct tm tm;

    gmtime_r(&tt, &tm);
    strftime(buf, cap, "%Y-%m-%dT%H:%M:%S.000Z", &tm);
}

static uint32_t soil_n_total(const struct analysis *a)
{
    uint32_t n = 0;
    for (int i = 0; i < ANALYSIS_HOURS; i++)
        if (a->b[i].hour != INT64_MIN)
            n += a->b[i].soil_n;
    return n;
}

static uint32_t climate_n_total(const struct analysis *a)
{
    uint32_t n = 0;
    for (int i = 0; i < ANALYSIS_HOURS; i++)
        if (a->b[i].hour != INT64_MIN)
            n += a->b[i].climate_n;
    return n;
}

static void test_load(void)
{
    char dir[] = "/tmp/orchid-test-analysis-XXXXXX";
    char spath[sizeof dir + 16], cpath[sizeof dir + 16];
    char ts[32], row[CSV_ROW_MAX];
    struct analysis a;
    int64_t now = at_hour(100);

    if (mkdtemp(dir) == NULL) {
        perror("mkdtemp");
        failures++;
        return;
    }
    snprintf(spath, sizeof spath, "%s/%s", dir, HUB_SOIL_FILE);
    snprintf(cpath, sizeof cpath, "%s/%s", dir, HUB_CLIMATE_FILE);

    // Empty directory: no history, no error.
    analysis_init(&a);
    CHECK(analysis_load_csv(&a, dir, now) == 0 && a.last_hour == INT64_MIN);

    int fd = csvlog_open(spath, HUB_SOIL_HEADER, NULL, 0);
    CHECK(fd >= 0);
    // 8 days old: outside the window.
    stamp(ts, sizeof ts, now - 8 * 86400);
    snprintf(row, sizeof row, "%s,1,1,OK,13000,2.0000,16", ts);
    CHECK(csvlog_append(fd, row) == 0);
    // Three good recent rows, one PARTIAL (kept), one IO_ERR (skipped).
    for (int i = 0; i < 3; i++) {
        stamp(ts, sizeof ts, now - 3600 * (3 - i));
        snprintf(row, sizeof row, "%s,%d,%d,OK,13000,2.0000,16", ts, i + 2, i + 2);
        CHECK(csvlog_append(fd, row) == 0);
    }
    stamp(ts, sizeof ts, now - 600);
    snprintf(row, sizeof row, "%s,5,5,PARTIAL,13000,2.1000,9", ts);
    CHECK(csvlog_append(fd, row) == 0);
    snprintf(row, sizeof row, "%s,6,6,IO_ERR,,,0", ts);
    CHECK(csvlog_append(fd, row) == 0);
    // A damaged row in the middle, then a good row, then a torn tail.
    snprintf(row, sizeof row, "%s,7,7,OK,13000,2.0000,16,DEADBEEF\n", ts);
    CHECK(write(fd, row, strlen(row)) == (ssize_t)strlen(row));
    snprintf(row, sizeof row, "%s,8,8,OK,13000,2.0000,16", ts);
    CHECK(csvlog_append(fd, row) == 0);
    CHECK(write(fd, ts, 16) == 16);
    close(fd);

    fd = csvlog_open(cpath, HUB_CLIMATE_HEADER, NULL, 0);
    CHECK(fd >= 0);
    stamp(ts, sizeof ts, now - 1800);
    snprintf(row, sizeof row, "%s,1,1,OK,25.00,50.00,0x6666,0x8000", ts);
    CHECK(csvlog_append(fd, row) == 0);
    snprintf(row, sizeof row, "%s,2,2,OUT_OF_RANGE,25.00,nan,0x6666,0x8000", ts);
    CHECK(csvlog_append(fd, row) == 0);
    close(fd);

    analysis_init(&a);
    CHECK(analysis_load_csv(&a, dir, now) == 0);
    CHECK(soil_n_total(&a) == 5); // 3 OK + 1 PARTIAL + 1 OK after the bad row
    CHECK(climate_n_total(&a) == 1);
    CHECK(a.dropped == 0);

    unlink(spath);
    unlink(cpath);
    rmdir(dir);
}

int main(void)
{
    int null_fd = open("/dev/null", O_WRONLY | O_CLOEXEC);

    log_init(null_fd, "test");
    test_vpd_and_cal();
    test_forecast();
    test_fallbacks();
    test_bad_input();
    test_load();
    close(null_fd);
    if (failures == 0)
        printf("test_analysis: all checks passed\n");
    return failures != 0;
}
