#include "web_server.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/time.h>
#include <time.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_system.h"
#include "sdkconfig.h"

#include "app_config.h"
#include "pump.h"
#include "wifi.h"

static const char *TAG = "web";

extern const uint8_t index_html_start[] asm("_binary_index_html_start");
extern const uint8_t index_html_end[] asm("_binary_index_html_end");

static httpd_handle_t s_server;

/* The HTTP server has a single task, so handlers never run concurrently. */
static char s_resp[4096];

static void url_decode(const char *src, char *dst, size_t dst_len)
{
    size_t j = 0;
    for (size_t i = 0; src[i] != '\0' && j + 1 < dst_len; i++) {
        char c = src[i];
        if (c == '+') {
            c = ' ';
        } else if (c == '%' && isxdigit((unsigned char)src[i + 1]) &&
                   isxdigit((unsigned char)src[i + 2])) {
            char hex[3] = {src[i + 1], src[i + 2], '\0'};
            c = (char)strtol(hex, NULL, 16);
            i += 2;
        }
        dst[j++] = c;
    }
    dst[j] = '\0';
}

static bool q_get(httpd_req_t *req, const char *key, char *out, size_t out_len)
{
    size_t qlen = httpd_req_get_url_query_len(req);
    if (qlen == 0 || qlen >= 1024) {
        return false;
    }

    char query[1024];
    if (httpd_req_get_url_query_str(req, query, sizeof(query)) != ESP_OK) {
        return false;
    }

    char raw[512];
    if (httpd_query_key_value(query, key, raw, sizeof(raw)) != ESP_OK) {
        return false;
    }

    url_decode(raw, out, out_len);
    return true;
}

static int q_get_int(httpd_req_t *req, const char *key, int def, bool *found)
{
    char value[24];
    if (!q_get(req, key, value, sizeof(value))) {
        if (found != NULL) {
            *found = false;
        }
        return def;
    }
    if (found != NULL) {
        *found = true;
    }
    return (int)strtol(value, NULL, 10);
}

static void json_escape(const char *src, char *dst, size_t dst_len)
{
    size_t j = 0;
    for (size_t i = 0; src[i] != '\0' && j + 1 < dst_len; i++) {
        unsigned char c = (unsigned char)src[i];
        if (c == '"' || c == '\\') {
            if (j + 2 >= dst_len) {
                break;
            }
            dst[j++] = '\\';
            dst[j++] = (char)c;
        } else if (c < 0x20) {
            if (j + 6 >= dst_len) {
                break;
            }
            j += (size_t)snprintf(dst + j, dst_len - j, "\\u%04x", c);
        } else {
            dst[j++] = (char)c;
        }
    }
    dst[j] = '\0';
}

static esp_err_t send_json(httpd_req_t *req, const char *body)
{
    httpd_resp_set_type(req, "application/json; charset=utf-8");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_send(req, body, (ssize_t)strlen(body));
}

static esp_err_t send_error(httpd_req_t *req, const char *status, const char *message)
{
    char buf[192];
    snprintf(buf, sizeof(buf), "{\"ok\":0,\"error\":\"%s\"}", message);
    httpd_resp_set_status(req, status);
    return send_json(req, buf);
}

static esp_err_t send_ok(httpd_req_t *req)
{
    return send_json(req, "{\"ok\":1}");
}

static const char *state_name(pump_state_t state)
{
    switch (state) {
    case PUMP_RUNNING:
        return "running";
    case PUMP_CALIBRATING:
        return "calibrating";
    case PUMP_FAULT:
        return "fault";
    default:
        return "idle";
    }
}

static const char *fault_name(pump_fault_t fault)
{
    switch (fault) {
    case PUMP_FAULT_DRY_RUN:
        return "dry_run";
    case PUMP_FAULT_MAX_RUN:
        return "max_run";
    default:
        return "none";
    }
}

/* ------------------------------------------------------------------ */
/* Handlers                                                            */
/* ------------------------------------------------------------------ */

static esp_err_t root_get(httpd_req_t *req)
{
    size_t len = (size_t)(index_html_end - index_html_start);
    if (len > 0) {
        len--; /* EMBED_TXTFILES appends a NUL terminator */
    }
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    httpd_resp_set_hdr(req, "Cache-Control", "no-cache");
    return httpd_resp_send(req, (const char *)index_html_start, (ssize_t)len);
}

static esp_err_t status_get(httpd_req_t *req)
{
    pump_status_t ps;
    wifi_status_t ws;
    water_config_t cfg;

    pump_get_status(&ps);
    wifi_get_status(&ws);
    app_config_snapshot(&cfg);

    char ssid[96];
    char ap_ssid[96];
    json_escape(ws.ssid, ssid, sizeof(ssid));
    json_escape(ws.ap_ssid, ap_ssid, sizeof(ap_ssid));

    char timebuf[32] = "unsynced";
    time_t now = time(NULL);
    if (now > 1700000000) {
        struct tm tm;
        localtime_r(&now, &tm);
        strftime(timebuf, sizeof(timebuf), "%Y-%m-%d %H:%M:%S", &tm);
    }

    snprintf(s_resp, sizeof(s_resp),
             "{\"ok\":1,\"state\":%d,\"state_name\":\"%s\",\"fault\":%d,"
             "\"fault_name\":\"%s\",\"duty\":%u,\"flow\":%u,\"rpm\":%u,"
             "\"target_ml\":%u,\"delivered_ml\":%u,\"elapsed_s\":%u,"
             "\"today_ml\":%u,\"daily_cap_ml\":%u,\"ml_per_pulse_milli\":%u,"
             "\"target_flow\":%u,\"flow_max\":%u,\"cal_pulses\":%u,"
             "\"cal_done\":%d,\"cal_duty\":%u,\"cal_seconds\":%u,"
             "\"sched_count\":%u,"
             "\"wifi\":{\"sta\":%d,\"ap\":%d,\"ssid\":\"%s\",\"ip\":\"%s\","
             "\"rssi\":%d,\"ap_ssid\":\"%s\",\"ap_ip\":\"%s\","
             "\"time_synced\":%d,\"time\":\"%s\",\"scanning\":%d,\"mode\":%u}}",
             (int)ps.state, state_name(ps.state), (int)ps.fault,
             fault_name(ps.fault), (unsigned)ps.duty_pct,
             (unsigned)ps.flow_ml_min, (unsigned)ps.rpm,
             (unsigned)ps.target_ml, (unsigned)ps.delivered_ml,
             (unsigned)ps.elapsed_s, (unsigned)app_config_today_ml(),
             (unsigned)cfg.daily_cap_ml,
             (unsigned)(cfg.ml_per_pulse * 1000.0f + 0.5f),
             (unsigned)cfg.flow_target_ml_min, (unsigned)cfg.flow_max_ml_min,
             (unsigned)ps.cal_pulses, ps.cal_done ? 1 : 0,
             (unsigned)ps.cal_duty_pct, (unsigned)ps.cal_seconds,
             (unsigned)cfg.schedule_count,
             ws.sta_connected ? 1 : 0, ws.ap_active ? 1 : 0, ssid, ws.ip,
             (int)ws.rssi, ap_ssid, ws.ap_ip, ws.time_synced ? 1 : 0,
             timebuf, ws.scan_running ? 1 : 0, (unsigned)ws.mode);

    return send_json(req, s_resp);
}

static esp_err_t history_get(httpd_req_t *req)
{
    pump_sample_t samples[PUMP_HISTORY_LEN];
    int count = pump_get_history(samples, PUMP_HISTORY_LEN);

    int off = snprintf(s_resp, sizeof(s_resp), "{\"ok\":1,\"samples\":[");
    for (int i = 0; i < count; i++) {
        if (off < 0 || off >= (int)sizeof(s_resp) - 48) {
            break;
        }
        off += snprintf(s_resp + off, sizeof(s_resp) - (size_t)off,
                        "%s{\"f\":%u,\"d\":%u,\"p\":%u}",
                        i == 0 ? "" : ",", (unsigned)samples[i].flow_ml_min,
                        (unsigned)samples[i].duty_pct,
                        (unsigned)samples[i].pulses);
    }
    if (off < (int)sizeof(s_resp) - 4) {
        snprintf(s_resp + off, sizeof(s_resp) - (size_t)off, "]}");
    }
    return send_json(req, s_resp);
}

static esp_err_t pump_post(httpd_req_t *req)
{
    char action[16];
    if (!q_get(req, "action", action, sizeof(action))) {
        return send_error(req, "400 Bad Request", "missing action");
    }

    if (strcmp(action, "stop") == 0) {
        pump_stop();
        return send_ok(req);
    }

    if (strcmp(action, "start") != 0) {
        return send_error(req, "400 Bad Request", "unknown action");
    }

    int ml = q_get_int(req, "ml", 0, NULL);
    int flow = q_get_int(req, "flow", 0, NULL);
    if (ml < 0 || ml > 5000 || flow < 0 || flow > 2000) {
        return send_error(req, "400 Bad Request", "invalid volume or flow");
    }

    water_config_t cfg;
    app_config_snapshot(&cfg);

    if (pump_has_fault()) {
        return send_error(req, "409 Conflict", "pump is in fault state, press Stop to reset");
    }
    if (pump_is_busy()) {
        return send_error(req, "409 Conflict", "pump is already running");
    }
    if (ml > 0) {
        if (!(cfg.ml_per_pulse > 0.0f)) {
            return send_error(req, "409 Conflict", "not calibrated, run calibration first");
        }
        if (cfg.daily_cap_ml > 0 &&
            app_config_today_ml() + (uint32_t)ml > cfg.daily_cap_ml) {
            return send_error(req, "409 Conflict", "daily water cap reached");
        }
    }

    esp_err_t err = (ml > 0) ? pump_start_volume((uint32_t)ml, (uint16_t)flow)
                             : pump_start_continuous((uint16_t)flow);
    if (err != ESP_OK) {
        return send_error(req, "409 Conflict", "unable to start pump");
    }
    return send_ok(req);
}

static esp_err_t config_get(httpd_req_t *req)
{
    water_config_t cfg;
    app_config_snapshot(&cfg);

    char ssid[96];
    json_escape(cfg.wifi_ssid, ssid, sizeof(ssid));

    snprintf(s_resp, sizeof(s_resp),
             "{\"ok\":1,\"ml_per_pulse_milli\":%u,\"target_flow\":%u,"
             "\"flow_max\":%u,\"min_duty\":%u,\"max_duty\":%u,"
             "\"start_duty\":%u,\"max_run_s\":%u,\"dry_timeout_s\":%u,"
             "\"daily_cap_ml\":%u,\"tz\":\"%s\",\"wifi_ssid\":\"%s\"}",
             (unsigned)(cfg.ml_per_pulse * 1000.0f + 0.5f),
             (unsigned)cfg.flow_target_ml_min, (unsigned)cfg.flow_max_ml_min,
             (unsigned)cfg.min_duty_pct, (unsigned)cfg.max_duty_pct,
             (unsigned)cfg.start_duty_pct, (unsigned)cfg.max_run_s,
             (unsigned)cfg.dry_timeout_s, (unsigned)cfg.daily_cap_ml,
             cfg.tz, ssid);
    return send_json(req, s_resp);
}

static esp_err_t config_post(httpd_req_t *req)
{
    water_config_t cfg;
    app_config_snapshot(&cfg);
    bool changed = false;
    bool found = false;
    int value;

    value = q_get_int(req, "ml_per_pulse_milli", -1, &found);
    if (found) {
        if (value < 0 || value > 100000) {
            return send_error(req, "400 Bad Request", "invalid ml_per_pulse_milli");
        }
        cfg.ml_per_pulse = (float)value / 1000.0f;
        changed = true;
    }

    value = q_get_int(req, "target_flow", -1, &found);
    if (found) {
        if (value < 0 || value > 2000) {
            return send_error(req, "400 Bad Request", "invalid target_flow");
        }
        cfg.flow_target_ml_min = (uint16_t)value;
        changed = true;
    }

    value = q_get_int(req, "min_duty", -1, &found);
    if (found) {
        if (value < 1 || value > 100) {
            return send_error(req, "400 Bad Request", "invalid min_duty");
        }
        cfg.min_duty_pct = (uint8_t)value;
        changed = true;
    }

    value = q_get_int(req, "max_duty", -1, &found);
    if (found) {
        if (value < 1 || value > 100) {
            return send_error(req, "400 Bad Request", "invalid max_duty");
        }
        cfg.max_duty_pct = (uint8_t)value;
        changed = true;
    }

    value = q_get_int(req, "start_duty", -1, &found);
    if (found) {
        if (value < 1 || value > 100) {
            return send_error(req, "400 Bad Request", "invalid start_duty");
        }
        cfg.start_duty_pct = (uint8_t)value;
        changed = true;
    }

    value = q_get_int(req, "max_run_s", -1, &found);
    if (found) {
        if (value < 5 || value > 3600) {
            return send_error(req, "400 Bad Request", "invalid max_run_s");
        }
        cfg.max_run_s = (uint16_t)value;
        changed = true;
    }

    value = q_get_int(req, "dry_timeout_s", -1, &found);
    if (found) {
        if (value < 2 || value > 300) {
            return send_error(req, "400 Bad Request", "invalid dry_timeout_s");
        }
        cfg.dry_timeout_s = (uint16_t)value;
        changed = true;
    }

    value = q_get_int(req, "daily_cap_ml", -1, &found);
    if (found) {
        if (value < 0 || value > 100000) {
            return send_error(req, "400 Bad Request", "invalid daily_cap_ml");
        }
        cfg.daily_cap_ml = (uint32_t)value;
        changed = true;
    }

    char tz[40];
    if (q_get(req, "tz", tz, sizeof(tz))) {
        strlcpy(cfg.tz, tz, sizeof(cfg.tz));
        changed = true;
    }

    if (!changed) {
        return send_error(req, "400 Bad Request", "no configuration fields");
    }

    esp_err_t err = app_config_update(&cfg);
    if (err != ESP_OK) {
        return send_error(req, "500 Internal Server Error", "failed to save configuration");
    }
    wifi_apply_timezone();
    return send_ok(req);
}

static esp_err_t schedule_get(httpd_req_t *req)
{
    water_config_t cfg;
    app_config_snapshot(&cfg);

    int off = snprintf(s_resp, sizeof(s_resp), "{\"ok\":1,\"schedules\":[");
    for (int i = 0; i < cfg.schedule_count; i++) {
        const water_schedule_t *s = &cfg.schedules[i];
        if (off < 0 || off >= (int)sizeof(s_resp) - 128) {
            break;
        }
        off += snprintf(s_resp + off, sizeof(s_resp) - (size_t)off,
                        "%s{\"idx\":%d,\"enabled\":%d,\"hour\":%u,"
                        "\"minute\":%u,\"ml\":%u,\"flow\":%u,\"dow\":%u,"
                        "\"last_run_day\":%u}",
                        i == 0 ? "" : ",", i, s->enabled ? 1 : 0,
                        (unsigned)s->hour, (unsigned)s->minute,
                        (unsigned)s->volume_ml, (unsigned)s->flow_ml_min,
                        (unsigned)s->dow_mask, (unsigned)s->last_run_day);
    }
    if (off < (int)sizeof(s_resp) - 4) {
        snprintf(s_resp + off, sizeof(s_resp) - (size_t)off, "]}");
    }
    return send_json(req, s_resp);
}

static esp_err_t schedule_post(httpd_req_t *req)
{
    water_config_t cfg;
    app_config_snapshot(&cfg);

    bool found = false;
    int idx = q_get_int(req, "idx", -1, &found);
    if (!found) {
        idx = -1;
    }

    int remove = q_get_int(req, "remove", 0, NULL);
    if (remove != 0) {
        if (idx < 0 || idx >= cfg.schedule_count) {
            return send_error(req, "400 Bad Request", "invalid schedule index");
        }
        esp_err_t err = app_config_remove_schedule(idx);
        if (err != ESP_OK) {
            return send_error(req, "500 Internal Server Error", "failed to delete schedule");
        }
        return send_ok(req);
    }

    if (idx >= cfg.schedule_count) {
        return send_error(req, "400 Bad Request", "invalid schedule index");
    }

    water_schedule_t sched;
    memset(&sched, 0, sizeof(sched));
    if (idx >= 0) {
        sched = cfg.schedules[idx];
    }

    int enabled = q_get_int(req, "enabled", 1, NULL);
    int hour = q_get_int(req, "hour", 7, NULL);
    int minute = q_get_int(req, "minute", 0, NULL);
    int ml = q_get_int(req, "ml", 200, NULL);
    int flow = q_get_int(req, "flow", 0, NULL);
    int dow = q_get_int(req, "dow", 0x7F, NULL);

    if (hour < 0 || hour > 23 || minute < 0 || minute > 59 ||
        ml < 1 || ml > 5000 || flow < 0 || flow > 2000 ||
        dow < 0 || dow > 0x7F) {
        return send_error(req, "400 Bad Request", "invalid schedule fields");
    }

    sched.enabled = enabled ? 1 : 0;
    sched.hour = (uint8_t)hour;
    sched.minute = (uint8_t)minute;
    sched.volume_ml = (uint16_t)ml;
    sched.flow_ml_min = (uint16_t)flow;
    sched.dow_mask = (uint8_t)dow;

    esp_err_t err = app_config_set_schedule(idx, &sched);
    if (err != ESP_OK) {
        return send_error(req, "409 Conflict", "failed to save schedule");
    }
    return send_ok(req);
}

static esp_err_t cal_start_post(httpd_req_t *req)
{
    int duty = q_get_int(req, "duty", 100, NULL);
    int seconds = q_get_int(req, "sec", 30, NULL);
    if (duty < 1 || duty > 100 || seconds < 5 || seconds > 600) {
        return send_error(req, "400 Bad Request", "invalid calibration parameters");
    }
    if (pump_has_fault()) {
        return send_error(req, "409 Conflict", "pump is in fault state");
    }

    esp_err_t err = pump_cal_start((uint8_t)duty, (uint32_t)seconds);
    if (err != ESP_OK) {
        return send_error(req, "409 Conflict", "pump is busy");
    }
    return send_ok(req);
}

static esp_err_t cal_finish_post(httpd_req_t *req)
{
    int ml = q_get_int(req, "ml", 0, NULL);
    if (ml < 1 || ml > 20000) {
        return send_error(req, "400 Bad Request", "invalid measured volume");
    }

    float ml_per_pulse = 0.0f;
    esp_err_t err = pump_cal_finish((float)ml, &ml_per_pulse);
    if (err != ESP_OK) {
        return send_error(req, "409 Conflict",
                          "calibration not finished or too few pulses");
    }

    water_config_t cfg;
    app_config_snapshot(&cfg);
    snprintf(s_resp, sizeof(s_resp),
             "{\"ok\":1,\"ml_per_pulse_milli\":%u,\"flow_max\":%u,"
             "\"target_flow\":%u}",
             (unsigned)(ml_per_pulse * 1000.0f + 0.5f),
             cfg.flow_max_ml_min, cfg.flow_target_ml_min);
    return send_json(req, s_resp);
}

static esp_err_t cal_abort_post(httpd_req_t *req)
{
    pump_cal_abort();
    return send_ok(req);
}

static esp_err_t reset_today_post(httpd_req_t *req)
{
    esp_err_t err = app_config_reset_day(app_config_stored_day());
    if (err != ESP_OK) {
        return send_error(req, "500 Internal Server Error", "failed to reset daily volume");
    }
    return send_ok(req);
}

static esp_err_t wifi_post(httpd_req_t *req)
{
    char ssid[33];
    char pass[65];

    if (!q_get(req, "ssid", ssid, sizeof(ssid)) || ssid[0] == '\0') {
        return send_error(req, "400 Bad Request", "missing WiFi SSID");
    }
    if (!q_get(req, "pass", pass, sizeof(pass))) {
        pass[0] = '\0';
    }

    esp_err_t err = wifi_connect(ssid, pass);
    if (err != ESP_OK) {
        return send_error(req, "500 Internal Server Error", "failed to save WiFi settings");
    }

    char safe_ssid[96];
    json_escape(ssid, safe_ssid, sizeof(safe_ssid));
    snprintf(s_resp, sizeof(s_resp),
             "{\"ok\":1,\"message\":\"saved, connecting to %s\"}", safe_ssid);
    return send_json(req, s_resp);
}

static esp_err_t scan_get(httpd_req_t *req)
{
    char start[8];
    if (q_get(req, "start", start, sizeof(start)) && strcmp(start, "1") == 0) {
        wifi_scan_async();
    }

    wifi_scan_item_t items[WIFI_SCAN_MAX];
    int count = wifi_get_scan_results(items, WIFI_SCAN_MAX);
    wifi_status_t ws;
    wifi_get_status(&ws);

    int off = snprintf(s_resp, sizeof(s_resp),
                       "{\"ok\":1,\"scanning\":%d,\"aps\":[",
                       ws.scan_running ? 1 : 0);
    for (int i = 0; i < count; i++) {
        char ssid[96];
        json_escape(items[i].ssid, ssid, sizeof(ssid));
        if (off < 0 || off >= (int)sizeof(s_resp) - 128) {
            break;
        }
        off += snprintf(s_resp + off, sizeof(s_resp) - (size_t)off,
                        "%s{\"ssid\":\"%s\",\"rssi\":%d,\"auth\":%u}",
                        i == 0 ? "" : ",", ssid, (int)items[i].rssi,
                        (unsigned)items[i].authmode);
    }
    if (off < (int)sizeof(s_resp) - 4) {
        snprintf(s_resp + off, sizeof(s_resp) - (size_t)off, "]}");
    }
    return send_json(req, s_resp);
}

static void reboot_task(void *arg)
{
    (void)arg;
    vTaskDelay(pdMS_TO_TICKS(500));
    esp_restart();
}

static esp_err_t reboot_post(httpd_req_t *req)
{
    esp_err_t err = send_ok(req);
    if (xTaskCreate(reboot_task, "reboot", 2048, NULL, 3, NULL) != pdPASS) {
        esp_restart();
    }
    return err;
}

/* ------------------------------------------------------------------ */
/* Server setup                                                        */
/* ------------------------------------------------------------------ */

esp_err_t web_server_start(void)
{
    httpd_config_t config = HTTPD_DEFAULT_CONFIG();
    config.max_uri_handlers = 24;
    config.stack_size = 8192;
    config.lru_purge_enable = true;
    config.recv_wait_timeout = 10;
    config.send_wait_timeout = 10;

    esp_err_t err = httpd_start(&s_server, &config);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "httpd_start failed: %s", esp_err_to_name(err));
        return err;
    }

    static const httpd_uri_t routes[] = {
        {.uri = "/", .method = HTTP_GET, .handler = root_get},
        {.uri = "/api/status", .method = HTTP_GET, .handler = status_get},
        {.uri = "/api/history", .method = HTTP_GET, .handler = history_get},
        {.uri = "/api/pump", .method = HTTP_POST, .handler = pump_post},
        {.uri = "/api/config", .method = HTTP_GET, .handler = config_get},
        {.uri = "/api/config", .method = HTTP_POST, .handler = config_post},
        {.uri = "/api/schedule", .method = HTTP_GET, .handler = schedule_get},
        {.uri = "/api/schedule", .method = HTTP_POST, .handler = schedule_post},
        {.uri = "/api/cal/start", .method = HTTP_POST, .handler = cal_start_post},
        {.uri = "/api/cal/finish", .method = HTTP_POST, .handler = cal_finish_post},
        {.uri = "/api/cal/abort", .method = HTTP_POST, .handler = cal_abort_post},
        {.uri = "/api/reset_today", .method = HTTP_POST, .handler = reset_today_post},
        {.uri = "/api/wifi", .method = HTTP_POST, .handler = wifi_post},
        {.uri = "/api/scan", .method = HTTP_GET, .handler = scan_get},
        {.uri = "/api/reboot", .method = HTTP_POST, .handler = reboot_post},
    };

    for (size_t i = 0; i < sizeof(routes) / sizeof(routes[0]); i++) {
        err = httpd_register_uri_handler(s_server, &routes[i]);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "register %s failed: %s", routes[i].uri,
                     esp_err_to_name(err));
            return err;
        }
    }

    ESP_LOGI(TAG, "web server started on port %d", config.server_port);
    return ESP_OK;
}
