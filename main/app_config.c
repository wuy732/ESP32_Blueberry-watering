#include "app_config.h"

#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "nvs.h"
#include "nvs_flash.h"
#include "esp_log.h"
#include "sdkconfig.h"

static const char *TAG = "config";

#define NVS_NAMESPACE   "wcfg"
#define KEY_CONFIG      "cfg"
#define KEY_DAY         "day"
#define KEY_DAY_ML      "dml"

static water_config_t s_cfg;
static SemaphoreHandle_t s_lock;
static nvs_handle_t s_nvs;
static uint32_t s_today_ml;
static uint32_t s_stored_day;

static void clamp_u8(uint8_t *v, uint8_t lo, uint8_t hi)
{
    if (*v < lo) {
        *v = lo;
    }
    if (*v > hi) {
        *v = hi;
    }
}

static void clamp_u16(uint16_t *v, uint16_t lo, uint16_t hi)
{
    if (*v < lo) {
        *v = lo;
    }
    if (*v > hi) {
        *v = hi;
    }
}

static void set_defaults(water_config_t *cfg)
{
    memset(cfg, 0, sizeof(*cfg));
    cfg->magic = WATER_CONFIG_MAGIC;
    cfg->version = WATER_CONFIG_VERSION;
    cfg->size = sizeof(*cfg);

    strlcpy(cfg->wifi_ssid, CONFIG_WATER_WIFI_SSID, sizeof(cfg->wifi_ssid));
    strlcpy(cfg->wifi_pass, CONFIG_WATER_WIFI_PASSWORD, sizeof(cfg->wifi_pass));

    cfg->ml_per_pulse = 0.0f;
    cfg->flow_target_ml_min = 0;
    cfg->flow_max_ml_min = 0;

    cfg->min_duty_pct = 30;
    cfg->max_duty_pct = 100;
    cfg->start_duty_pct = 70;

    cfg->max_run_s = 300;
    cfg->dry_timeout_s = 10;
    cfg->daily_cap_ml = 2000;

    strlcpy(cfg->tz, CONFIG_WATER_DEFAULT_TZ, sizeof(cfg->tz));

    cfg->schedule_count = 0;
}

static void sanitize(water_config_t *cfg)
{
    cfg->magic = WATER_CONFIG_MAGIC;
    cfg->version = WATER_CONFIG_VERSION;
    cfg->size = sizeof(*cfg);

    cfg->wifi_ssid[sizeof(cfg->wifi_ssid) - 1] = '\0';
    cfg->wifi_pass[sizeof(cfg->wifi_pass) - 1] = '\0';
    cfg->tz[sizeof(cfg->tz) - 1] = '\0';
    if (cfg->tz[0] == '\0') {
        strlcpy(cfg->tz, CONFIG_WATER_DEFAULT_TZ, sizeof(cfg->tz));
    }

    if (!(cfg->ml_per_pulse > 0.0f && cfg->ml_per_pulse <= 100.0f)) {
        cfg->ml_per_pulse = 0.0f;
    }
    clamp_u16(&cfg->flow_target_ml_min, 0, 5000);
    clamp_u16(&cfg->flow_max_ml_min, 0, 5000);

    clamp_u8(&cfg->min_duty_pct, 1, 100);
    clamp_u8(&cfg->max_duty_pct, 1, 100);
    if (cfg->max_duty_pct < cfg->min_duty_pct) {
        cfg->max_duty_pct = cfg->min_duty_pct;
    }
    clamp_u8(&cfg->start_duty_pct, cfg->min_duty_pct, cfg->max_duty_pct);

    clamp_u16(&cfg->max_run_s, 5, 3600);
    clamp_u16(&cfg->dry_timeout_s, 2, 300);
    if (cfg->daily_cap_ml > 100000) {
        cfg->daily_cap_ml = 100000;
    }

    if (cfg->schedule_count > WATER_MAX_SCHEDULES) {
        cfg->schedule_count = WATER_MAX_SCHEDULES;
    }
    for (int i = 0; i < cfg->schedule_count; i++) {
        water_schedule_t *s = &cfg->schedules[i];
        s->enabled = s->enabled ? 1 : 0;
        if (s->hour > 23) {
            s->hour = 23;
        }
        if (s->minute > 59) {
            s->minute = 59;
        }
        s->dow_mask &= 0x7F;
        clamp_u16(&s->volume_ml, 0, 5000);
        clamp_u16(&s->flow_ml_min, 0, 2000);
    }
}

static esp_err_t save_config_locked(const water_config_t *cfg)
{
    esp_err_t err = nvs_set_blob(s_nvs, KEY_CONFIG, cfg, sizeof(*cfg));
    if (err == ESP_OK) {
        err = nvs_commit(s_nvs);
    }
    return err;
}

esp_err_t app_config_init(void)
{
    if (s_lock == NULL) {
        s_lock = xSemaphoreCreateMutex();
        if (s_lock == NULL) {
            return ESP_ERR_NO_MEM;
        }
    }

    esp_err_t err = nvs_open(NVS_NAMESPACE, NVS_READWRITE, &s_nvs);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "nvs_open failed: %s", esp_err_to_name(err));
        return err;
    }

    size_t len = sizeof(s_cfg);
    err = nvs_get_blob(s_nvs, KEY_CONFIG, &s_cfg, &len);
    if (err != ESP_OK || s_cfg.magic != WATER_CONFIG_MAGIC ||
        s_cfg.version != WATER_CONFIG_VERSION || s_cfg.size != sizeof(s_cfg)) {
        ESP_LOGW(TAG, "no valid config, loading defaults");
        set_defaults(&s_cfg);
        ESP_ERROR_CHECK(save_config_locked(&s_cfg));
    } else {
        sanitize(&s_cfg);
    }

    if (nvs_get_u32(s_nvs, KEY_DAY, &s_stored_day) != ESP_OK) {
        s_stored_day = 0;
    }
    if (nvs_get_u32(s_nvs, KEY_DAY_ML, &s_today_ml) != ESP_OK) {
        s_today_ml = 0;
    }

    ESP_LOGI(TAG, "loaded: calibrated=%d, ml/pulse=%u/1000, schedules=%u",
             s_cfg.ml_per_pulse > 0.0f,
             (unsigned)(s_cfg.ml_per_pulse * 1000.0f),
             s_cfg.schedule_count);
    return ESP_OK;
}

void app_config_snapshot(water_config_t *out)
{
    if (out == NULL) {
        return;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    memcpy(out, &s_cfg, sizeof(*out));
    xSemaphoreGive(s_lock);
}

esp_err_t app_config_update(const water_config_t *cfg)
{
    if (cfg == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    water_config_t next = *cfg;
    sanitize(&next);

    xSemaphoreTake(s_lock, portMAX_DELAY);
    esp_err_t err = save_config_locked(&next);
    if (err == ESP_OK) {
        memcpy(&s_cfg, &next, sizeof(s_cfg));
    }
    xSemaphoreGive(s_lock);
    return err;
}

esp_err_t app_config_set_wifi(const char *ssid, const char *pass)
{
    water_config_t cfg;
    app_config_snapshot(&cfg);
    strlcpy(cfg.wifi_ssid, ssid ? ssid : "", sizeof(cfg.wifi_ssid));
    strlcpy(cfg.wifi_pass, pass ? pass : "", sizeof(cfg.wifi_pass));
    return app_config_update(&cfg);
}

esp_err_t app_config_set_schedule(int idx, const water_schedule_t *sched)
{
    if (sched == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    water_config_t cfg;
    app_config_snapshot(&cfg);

    int slot = idx;
    if (slot < 0) {
        if (cfg.schedule_count >= WATER_MAX_SCHEDULES) {
            return ESP_ERR_NO_MEM;
        }
        slot = cfg.schedule_count;
        cfg.schedule_count++;
    } else if (slot >= cfg.schedule_count) {
        if (slot >= WATER_MAX_SCHEDULES) {
            return ESP_ERR_INVALID_ARG;
        }
        cfg.schedule_count = slot + 1;
    }

    cfg.schedules[slot] = *sched;
    return app_config_update(&cfg);
}

esp_err_t app_config_remove_schedule(int idx)
{
    water_config_t cfg;
    app_config_snapshot(&cfg);
    if (idx < 0 || idx >= cfg.schedule_count) {
        return ESP_ERR_INVALID_ARG;
    }
    for (int i = idx; i < cfg.schedule_count - 1; i++) {
        cfg.schedules[i] = cfg.schedules[i + 1];
    }
    cfg.schedule_count--;
    memset(&cfg.schedules[cfg.schedule_count], 0, sizeof(water_schedule_t));
    return app_config_update(&cfg);
}

esp_err_t app_config_mark_run(int idx, uint32_t day)
{
    water_config_t cfg;
    app_config_snapshot(&cfg);
    if (idx < 0 || idx >= cfg.schedule_count) {
        return ESP_ERR_INVALID_ARG;
    }
    cfg.schedules[idx].last_run_day = day;
    return app_config_update(&cfg);
}

esp_err_t app_config_set_calibration(float ml_per_pulse, uint16_t flow_max_ml_min)
{
    water_config_t cfg;
    app_config_snapshot(&cfg);
    cfg.ml_per_pulse = ml_per_pulse;
    cfg.flow_max_ml_min = flow_max_ml_min;
    if (cfg.flow_target_ml_min == 0 && flow_max_ml_min > 0) {
        uint32_t target = (uint32_t)flow_max_ml_min * 6u / 10u;
        cfg.flow_target_ml_min = target < 1 ? 1 : (uint16_t)target;
    }
    return app_config_update(&cfg);
}

uint32_t app_config_today_ml(void)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    uint32_t value = s_today_ml;
    xSemaphoreGive(s_lock);
    return value;
}

uint32_t app_config_stored_day(void)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    uint32_t value = s_stored_day;
    xSemaphoreGive(s_lock);
    return value;
}

esp_err_t app_config_add_run_ml(uint32_t ml)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    uint32_t next = s_today_ml + ml;
    if (next < s_today_ml) {
        next = UINT32_MAX;
    }
    s_today_ml = next;
    esp_err_t err = nvs_set_u32(s_nvs, KEY_DAY_ML, s_today_ml);
    if (err == ESP_OK) {
        err = nvs_commit(s_nvs);
    }
    xSemaphoreGive(s_lock);
    return err;
}

esp_err_t app_config_reset_day(uint32_t day)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_stored_day = day;
    s_today_ml = 0;
    esp_err_t err = nvs_set_u32(s_nvs, KEY_DAY, s_stored_day);
    if (err == ESP_OK) {
        err = nvs_set_u32(s_nvs, KEY_DAY_ML, s_today_ml);
    }
    if (err == ESP_OK) {
        err = nvs_commit(s_nvs);
    }
    xSemaphoreGive(s_lock);
    return err;
}
