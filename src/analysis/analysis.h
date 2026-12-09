// Watering analysis: hourly averages of soil moisture and climate over the
// last 7 days, a one-parameter fit of drying rate against vapor-pressure
// deficit (rate = k * VPD), and a "days until dry" forecast with its reason.
//
// analysis.c is pure: no I/O, no allocation, no clock reads (time is passed
// in). analysis_load.c seeds it from the hub's CSV files at startup.
#ifndef ORCHID_ANALYSIS_H
#define ORCHID_ANALYSIS_H

#include <stdint.h>

// Soil probe calibration: probe output in saturated (wet) and fully dry bark
// mix. PLACEHOLDERS, NOT MEASURED: confirm with the real probe and change
// them here or with hub -W / -D if needed.
#define SOIL_WET_V_DEFAULT 1.40
#define SOIL_DRY_V_DEFAULT 2.60

#define ANALYSIS_HOURS 168 // history window: 7 days of hourly buckets
#define WATER_AT_PCT 20.0 // moisture at or below this: water now
#define WATER_JUMP_PCT 15.0 // rise within 2 h that counts as a watering
#define MIN_PAIRS 24 // hourly drying steps needed before the VPD fit is trusted
#define MIN_TREND_POINTS 12 // hourly points needed for the soil-only trend
#define STALE_HOURS 2 // no reading in this many hours: sensor is stale
#define MAX_DAYS 30.0 // forecasts are clamped to this

struct an_bucket {
    int64_t hour; // unix time / 3600; the bucket is empty unless this matches
    double soil_sum, temp_sum, rh_sum;
    uint32_t soil_n, climate_n;
};

struct analysis {
    double v_wet, v_dry;
    int64_t last_hour; // newest hour fed; INT64_MIN = nothing fed yet
    uint32_t dropped; // samples refused (non-finite, or older than the window)
    struct an_bucket b[ANALYSIS_HOURS];
};

enum analysis_state { AN_NO_DATA, AN_LEARNING, AN_OK, AN_WATER_NOW };

struct analysis_result {
    enum analysis_state state;
    double moisture_pct; // NAN when unknown
    double vpd_kpa; // mean over the last 24 h; NAN when unknown
    double k; // fitted %/h per kPa; NAN when the fit is not usable
    double days_until_dry; // NAN when unknown or not drying measurably
    int64_t last_watered; // unix time of the hour a watering was seen; 0 = none
    unsigned soil_stale : 1, climate_stale : 1, soil_only : 1;
    char reason[160];
};

// Empty engine with the default calibration.
void analysis_init(struct analysis *a);

// Set the wet/dry calibration. Returns 0, or -1 (nothing changed) unless both
// are finite and dry > wet.
int analysis_set_cal(struct analysis *a, double v_wet, double v_dry);

// Feed one good reading taken at unix time t (seconds).
void analysis_add_soil(struct analysis *a, int64_t t, double volts);
void analysis_add_climate(struct analysis *a, int64_t t, double temp_c, double rh_pct);

// Analyze everything fed so far as of unix time now.
void analysis_run(struct analysis *a, int64_t now, struct analysis_result *res);

// Vapor-pressure deficit in kPa (Tetens). NAN for non-finite input.
double vpd_kpa(double temp_c, double rh_pct);

// Moisture 0-100 % from probe volts under a's calibration.
double analysis_moisture(const struct analysis *a, double volts);

const char *analysis_state_name(enum analysis_state s);

// Seed a from dir/climate.csv and dir/soil.csv: rows with a valid CRC, status
// OK or PARTIAL, and a receive time within the 7 days before now. A missing
// file is no history, not an error. Returns 0, or -1 if a file could not be
// read (logged; whatever was read before the error is kept).
int analysis_load_csv(struct analysis *a, const char *dir, int64_t now);

#endif
