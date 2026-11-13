#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"

#define WIFI_SCAN_MAX 20

typedef struct {
    char    ssid[33];
    int8_t  rssi;
    uint8_t authmode;
} wifi_scan_item_t;

typedef struct {
    bool    sta_connected;
    bool    ap_active;
    bool    time_synced;
    bool    scan_running;
    char    ssid[33];
    char    ip[16];
    char    ap_ssid[33];
    char    ap_ip[16];
    int8_t  rssi;
    uint8_t mode;
} wifi_status_t;

esp_err_t wifi_init(void);
esp_err_t wifi_connect(const char *ssid, const char *pass);
void      wifi_get_status(wifi_status_t *out);

esp_err_t wifi_scan_async(void);
int       wifi_get_scan_results(wifi_scan_item_t *out, int max);

bool      wifi_time_ready(void);
void      wifi_apply_timezone(void);
