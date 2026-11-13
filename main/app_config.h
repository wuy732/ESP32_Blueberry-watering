#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"

#define WATER_CONFIG_MAGIC    0x57415452u   /* 'WATR' */
#define WATER_CONFIG_VERSION  1
#define WATER_MAX_SCHEDULES   8

typedef struct {
    uint8_t  enabled;
    uint8_t  hour;          /* 0-23, local time */
    uint8_t  minute;        /* 0-59, local time */
    uint16_t volume_ml;     /* target volume for this run */
    uint16_t flow_ml_min;   /* target flow, 0 = full duty */
    uint8_t  dow_mask;      /* bit0 = Sunday ... bit6 = Saturday (tm_wday) */
    uint32_t last_run_day;  /* YYYYMMDD, prevents double triggering */
} water_schedule_t;

typedef struct {
    uint32_t magic;
    uint16_t version;
    uint16_t size;

    char     wifi_ssid[33];
    char     wifi_pass[65];

    float    ml_per_pulse;          /* calibrated volume per hall pulse, 0 = not calibrated */
    uint16_t flow_target_ml_min;    /* default target flow, 0 = full duty */
    uint16_t flow_max_ml_min;       /* measured flow at 100% duty */

    uint8_t  min_duty_pct;
    uint8_t  max_duty_pct;
    uint8_t  start_duty_pct;

    uint16_t max_run_s;             /* hard limit for one continuous run */
    uint16_t dry_timeout_s;         /* no-pulse timeout while pumping */
    uint32_t daily_cap_ml;          /* 0 = unlimited */

    char     tz[40];                /* POSIX timezone, e.g. "CST-8" */

    uint8_t  schedule_count;
    water_schedule_t schedules[WATER_MAX_SCHEDULES];
} water_config_t;

esp_err_t app_config_init(void);

/* Thread-safe copy of the current configuration. */
void app_config_snapshot(water_config_t *out);

/* Persist a complete configuration (validated and clamped internally). */
esp_err_t app_config_update(const water_config_t *cfg);

esp_err_t app_config_set_wifi(const char *ssid, const char *pass);
esp_err_t app_config_set_schedule(int idx, const water_schedule_t *sched); /* idx < 0 appends */
esp_err_t app_config_remove_schedule(int idx);
esp_err_t app_config_mark_run(int idx, uint32_t day);
esp_err_t app_config_set_calibration(float ml_per_pulse, uint16_t flow_max_ml_min);

uint32_t app_config_today_ml(void);
uint32_t app_config_stored_day(void);
esp_err_t app_config_add_run_ml(uint32_t ml);
esp_err_t app_config_reset_day(uint32_t day);
