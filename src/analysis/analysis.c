#include "analysis.h"

#include <math.h>
#include <stdio.h>
#include <string.h>

#define N ANALYSIS_HOURS

void analysis_init(struct analysis *a)
{
    *a = (struct analysis){ .v_wet = SOIL_WET_V_DEFAULT, .v_dry = SOIL_DRY_V_DEFAULT,
                            .last_hour = INT64_MIN };
    for (int i = 0; i < N; i++)
        a->b[i].hour = INT64_MIN;
}

int analysis_set_cal(struct analysis *a, double v_wet, double v_dry)
{
    if (!isfinite(v_wet) || !isfinite(v_dry) || v_dry <= v_wet)
        return -1;
    a->v_wet = v_wet;
    a->v_dry = v_dry;
    return 0;
}

double vpd_kpa(double temp_c, double rh_pct)
{
    if (!isfinite(temp_c) || !isfinite(rh_pct))
        return NAN;
    double svp = 0.6108 * exp(17.27 * temp_c / (temp_c + 237.3));
    return svp * (1.0 - rh_pct / 100.0);
}

double analysis_moisture(const struct analysis *a, double volts)
{
    double m = 100.0 * (a->v_dry - volts) / (a->v_dry - a->v_wet);
    return m < 0.0 ? 0.0 : (m > 100.0 ? 100.0 : m);
}

const char *analysis_state_name(enum analysis_state s)
{
    switch (s) {
    case AN_NO_DATA:
        return "NO_DATA";
    case AN_LEARNING:
        return "LEARNING";
    case AN_OK:
        return "OK";
    case AN_WATER_NOW:
        return "WATER_NOW";
    }
    return "?";
}

static int64_t hour_of(int64_t t)
{
    return (t >= 0) ? t / 3600 : -((-t + 3599) / 3600);
}

// The bucket for hour, (re)claimed for it, or NULL if hour is outside the window.
static struct an_bucket *bucket_for(struct analysis *a, int64_t hour)
{
    if (a->last_hour == INT64_MIN || hour > a->last_hour)
        a->last_hour = hour;
    else if (hour <= a->last_hour - N)
        return NULL;
    struct an_bucket *b = &a->b[((hour % N) + N) % N];
    if (b->hour != hour)
        *b = (struct an_bucket){ .hour = hour };
    return b;
}

void analysis_add_soil(struct analysis *a, int64_t t, double volts)
{
    struct an_bucket *b = isfinite(volts) ? bucket_for(a, hour_of(t)) : NULL;

    if (b == NULL) {
        a->dropped++;
        return;
    }
    b->soil_sum += volts;
    b->soil_n++;
}

void analysis_add_climate(struct analysis *a, int64_t t, double temp_c, double rh_pct)
{
    struct an_bucket *b =
        (isfinite(temp_c) && isfinite(rh_pct)) ? bucket_for(a, hour_of(t)) : NULL;

    if (b == NULL) {
        a->dropped++;
        return;
    }
    b->temp_sum += temp_c;
    b->rh_sum += rh_pct;
    b->climate_n++;
}

static const char *vpd_words(double vpd)
{
    if (vpd < 0.6)
        return "humid air, slow drying";
    if (vpd < 1.2)
        return "moderate air";
    return "dry air, fast drying";
}

// Days for moisture m to fall to WATER_AT_PCT at rate %/h; NAN if not drying.
static double days_at(double m, double rate)
{
    if (!(rate > 0.01))
        return NAN;
    double d = (m - WATER_AT_PCT) / rate / 24.0;
    return d > MAX_DAYS ? MAX_DAYS : d;
}

void analysis_run(struct analysis *a, int64_t now, struct analysis_result *res)
{
    int64_t now_h = hour_of(now);
    int64_t first_h = now_h - (N - 1);
    double m[N], v[N];
    unsigned char watered[N + 1] = { 0 };
    int last_soil = -1, last_climate = -1, last_w = -1;

    *res = (struct analysis_result){ .state = AN_NO_DATA, .moisture_pct = NAN, .vpd_kpa = NAN,
                                     .k = NAN, .days_until_dry = NAN };

    // The clock stepped back past what we hold: that history cannot be placed.
    if (a->last_hour != INT64_MIN && a->last_hour > now_h + 1) {
        double w = a->v_wet, d = a->v_dry;
        uint32_t dropped = a->dropped;
        analysis_init(a);
        a->v_wet = w;
        a->v_dry = d;
        a->dropped = dropped;
    }

    for (int i = 0; i < N; i++) {
        const struct an_bucket *b = &a->b[(((first_h + i) % N) + N) % N];
        int here = (b->hour == first_h + i);

        m[i] = (here && b->soil_n) ? analysis_moisture(a, b->soil_sum / b->soil_n) : NAN;
        v[i] = (here && b->climate_n)
            ? vpd_kpa(b->temp_sum / b->climate_n, b->rh_sum / b->climate_n)
            : NAN;
        if (!isnan(m[i]))
            last_soil = i;
        if (!isnan(v[i]))
            last_climate = i;
    }

    // Watering: a rise of WATER_JUMP_PCT over the previous one or two hours.
    for (int i = 1; i < N; i++) {
        double prev = NAN;
        if (!isnan(m[i - 1]))
            prev = m[i - 1];
        if (i >= 2 && !isnan(m[i - 2]) && (isnan(prev) || m[i - 2] > prev))
            prev = m[i - 2];
        if (!isnan(m[i]) && !isnan(prev) && m[i] - prev >= WATER_JUMP_PCT) {
            watered[i] = 1;
            last_w = i;
        }
    }
    if (last_w >= 0)
        res->last_watered = (first_h + last_w) * 3600;

    res->soil_stale = (last_soil < N - 1 - STALE_HOURS);
    res->climate_stale = (last_climate < N - 1 - STALE_HOURS);

    double vsum = 0.0;
    int vn = 0;
    for (int i = N - 24; i < N; i++) {
        if (!isnan(v[i])) {
            vsum += v[i];
            vn++;
        }
    }
    if (vn > 0)
        res->vpd_kpa = vsum / vn;

    if (last_soil < 0) {
        snprintf(res->reason, sizeof res->reason, "no soil readings in the last 7 days");
        return;
    }
    if (res->soil_stale) {
        snprintf(res->reason, sizeof res->reason, "no soil reading for %d hours",
                 N - 1 - last_soil);
        return;
    }
    double now_m = m[last_soil];
    res->moisture_pct = now_m;
    if (now_m <= WATER_AT_PCT) {
        res->state = AN_WATER_NOW;
        res->days_until_dry = 0.0;
        snprintf(res->reason, sizeof res->reason, "soil at %.0f%% (water at %.0f%%): water now",
                 now_m, WATER_AT_PCT);
        return;
    }

    // Fit rate = k * VPD over hourly drying steps, skipping steps near a watering.
    double sxy = 0.0, sxx = 0.0;
    int pairs = 0;
    for (int i = 1; i < N; i++) {
        if (isnan(m[i]) || isnan(m[i - 1]) || isnan(v[i]))
            continue;
        if (watered[i + 1] || watered[i] || watered[i - 1] || (i >= 2 && watered[i - 2]))
            continue;
        sxy += (m[i - 1] - m[i]) * v[i];
        sxx += v[i] * v[i];
        pairs++;
    }
    if (pairs >= MIN_PAIRS && sxx > 1e-9 && sxy > 0.0)
        res->k = sxy / sxx;

    if (!isnan(res->k) && !res->climate_stale && !isnan(res->vpd_kpa)) {
        res->state = AN_OK;
        res->days_until_dry = days_at(now_m, res->k * res->vpd_kpa);
        if (isnan(res->days_until_dry))
            snprintf(res->reason, sizeof res->reason,
                     "soil at %.0f%%, not drying measurably; VPD %.2f kPa (%s)", now_m,
                     res->vpd_kpa, vpd_words(res->vpd_kpa));
        else
            snprintf(res->reason, sizeof res->reason,
                     "dry in %.1f days; soil at %.0f%%, VPD %.2f kPa (%s)",
                     res->days_until_dry, now_m, res->vpd_kpa, vpd_words(res->vpd_kpa));
        return;
    }

    // Fallback: least-squares slope of moisture since the last watering.
    const char *why = res->climate_stale ? "no climate data" : "still learning VPD response";
    double sx = 0.0, sy = 0.0, sxx2 = 0.0, sxy2 = 0.0;
    int n = 0;
    for (int i = (last_w >= 0 ? last_w : 0); i < N; i++) {
        if (isnan(m[i]))
            continue;
        sx += i;
        sy += m[i];
        sxx2 += (double)i * i;
        sxy2 += i * m[i];
        n++;
    }
    double den = n * sxx2 - sx * sx;
    if (n < MIN_TREND_POINTS || den <= 0.0) {
        res->state = AN_LEARNING;
        snprintf(res->reason, sizeof res->reason,
                 "learning: soil at %.0f%%, %d of %d drying hours seen (%s)", now_m,
                 pairs > n ? pairs : n, MIN_PAIRS, why);
        return;
    }
    res->state = AN_OK;
    res->soil_only = 1;
    res->days_until_dry = days_at(now_m, -(n * sxy2 - sx * sy) / den);
    if (isnan(res->days_until_dry))
        snprintf(res->reason, sizeof res->reason,
                 "soil at %.0f%%, not drying measurably (soil trend only: %s)", now_m, why);
    else
        snprintf(res->reason, sizeof res->reason,
                 "dry in %.1f days; soil at %.0f%% (soil trend only: %s)", res->days_until_dry,
                 now_m, why);
}
