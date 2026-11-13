#include "wifi.h"

#include <stdlib.h>
#include <string.h>
#include <sys/time.h>
#include <time.h>

#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#include "esp_event.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_netif.h"
#include "esp_netif_sntp.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "sdkconfig.h"

#include "app_config.h"

static const char *TAG = "wifi";

static SemaphoreHandle_t s_lock;
static SemaphoreHandle_t s_scan_sem;
static esp_netif_t *s_sta_netif;
static esp_netif_t *s_ap_netif;

static volatile bool s_sta_connected;
static volatile bool s_sta_link_up;
static volatile bool s_ap_active;
static volatile bool s_time_synced;
static volatile bool s_has_creds;
static volatile bool s_scan_running;
static bool s_sntp_started;
static volatile bool s_ap_wanted;
static volatile bool s_ever_connected;

static char s_ip[16];
static char s_ap_ip[16];
static char s_ssid[33];
static char s_ap_ssid[33];
static volatile int8_t s_rssi;
static volatile uint8_t s_mode;

static wifi_scan_item_t s_scan[WIFI_SCAN_MAX];
static int s_scan_count;

static uint32_t s_boot_ms;
static volatile uint32_t s_last_connect_ms;
static volatile uint32_t s_got_ip_ms;
static volatile uint32_t s_disconnected_since;
static volatile int s_retry;

static uint32_t now_ms(void)
{
    return (uint32_t)(esp_timer_get_time() / 1000);
}

static void make_ap_ssid(void)
{
    uint8_t mac[6] = {0};
    esp_read_mac(mac, ESP_MAC_WIFI_SOFTAP);
    snprintf(s_ap_ssid, sizeof(s_ap_ssid), "%s-%02X%02X",
             CONFIG_WATER_SOFTAP_SSID_PREFIX, mac[4], mac[5]);
}

void wifi_apply_timezone(void)
{
    water_config_t cfg;
    app_config_snapshot(&cfg);
    setenv("TZ", cfg.tz[0] ? cfg.tz : "CST-8", 1);
    tzset();
}

static void sntp_sync_cb(struct timeval *tv)
{
    (void)tv;
    s_time_synced = true;
    ESP_LOGI(TAG, "SNTP time synchronized");
}

static void start_sntp(void)
{
    if (s_sntp_started) {
        return;
    }

    esp_sntp_config_t cfg = ESP_NETIF_SNTP_DEFAULT_CONFIG("ntp.aliyun.com");
    cfg.wait_for_sync = false;
    cfg.sync_cb = sntp_sync_cb;

    esp_err_t err = esp_netif_sntp_init(&cfg);
    if (err == ESP_OK || err == ESP_ERR_INVALID_STATE) {
        s_sntp_started = true;
        ESP_LOGI(TAG, "SNTP started");
    } else {
        ESP_LOGW(TAG, "SNTP init failed: %s", esp_err_to_name(err));
    }
}

static void start_ap(bool with_sta)
{
    if (s_ap_wanted) {
        return;
    }

    wifi_config_t apcfg;
    memset(&apcfg, 0, sizeof(apcfg));
    strlcpy((char *)apcfg.ap.ssid, s_ap_ssid, sizeof(apcfg.ap.ssid));
    apcfg.ap.ssid_len = (uint8_t)strlen(s_ap_ssid);
    apcfg.ap.channel = 1;
    apcfg.ap.max_connection = 4;

    const char *password = CONFIG_WATER_SOFTAP_PASSWORD;
    if (strlen(password) >= 8) {
        strlcpy((char *)apcfg.ap.password, password, sizeof(apcfg.ap.password));
        apcfg.ap.authmode = WIFI_AUTH_WPA2_PSK;
    } else {
        apcfg.ap.authmode = WIFI_AUTH_OPEN;
    }

    esp_err_t err = esp_wifi_set_mode(with_sta ? WIFI_MODE_APSTA : WIFI_MODE_AP);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "AP mode switch failed: %s", esp_err_to_name(err));
        return;
    }
    err = esp_wifi_set_config(WIFI_IF_AP, &apcfg);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "AP config failed: %s", esp_err_to_name(err));
    }

    s_mode = with_sta ? WIFI_MODE_APSTA : WIFI_MODE_AP;
    s_ap_wanted = true;
    ESP_LOGI(TAG, "provisioning AP: SSID=%s, open http://192.168.4.1", s_ap_ssid);
}

static void wifi_event_handler(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    if (base == WIFI_EVENT) {
        switch (id) {
        case WIFI_EVENT_STA_START:
            if (s_has_creds) {
                s_last_connect_ms = now_ms();
                esp_wifi_connect();
            }
            break;

        case WIFI_EVENT_STA_CONNECTED: {
            wifi_event_sta_connected_t *ev = data;
            s_sta_link_up = true;
            ESP_LOGI(TAG, "STA connected to %.*s, channel %u",
                     (int)sizeof(ev->ssid), (const char *)ev->ssid, ev->channel);
            break;
        }

        case WIFI_EVENT_STA_DISCONNECTED: {
            wifi_event_sta_disconnected_t *ev = data;
            s_sta_connected = false;
            s_sta_link_up = false;
            s_retry++;
            s_last_connect_ms = now_ms();
            if (s_disconnected_since == 0) {
                s_disconnected_since = now_ms();
            }
            xSemaphoreTake(s_lock, portMAX_DELAY);
            s_rssi = 0;
            s_ip[0] = '\0';
            xSemaphoreGive(s_lock);
            ESP_LOGW(TAG, "STA disconnected (reason %d), retry %d",
                     ev->reason, s_retry);
            break;
        }

        case WIFI_EVENT_AP_START: {
            s_ap_active = true;
            esp_netif_ip_info_t ip;
            char ip_str[16] = "192.168.4.1";
            if (s_ap_netif && esp_netif_get_ip_info(s_ap_netif, &ip) == ESP_OK) {
                esp_ip4addr_ntoa(&ip.ip, ip_str, sizeof(ip_str));
            }
            xSemaphoreTake(s_lock, portMAX_DELAY);
            strlcpy(s_ap_ip, ip_str, sizeof(s_ap_ip));
            xSemaphoreGive(s_lock);
            ESP_LOGI(TAG, "AP started, IP %s", ip_str);
            break;
        }

        case WIFI_EVENT_AP_STOP:
            s_ap_active = false;
            ESP_LOGI(TAG, "AP stopped");
            break;

        default:
            break;
        }
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        ip_event_got_ip_t *ev = data;
        char ip_str[16];
        esp_ip4addr_ntoa(&ev->ip_info.ip, ip_str, sizeof(ip_str));
        xSemaphoreTake(s_lock, portMAX_DELAY);
        strlcpy(s_ip, ip_str, sizeof(s_ip));
        xSemaphoreGive(s_lock);
        s_sta_connected = true;
        s_sta_link_up = true;
        s_ever_connected = true;
        s_retry = 0;
        s_got_ip_ms = now_ms();
        s_disconnected_since = 0;
        ESP_LOGI(TAG, "got IP %s", ip_str);
        wifi_apply_timezone();
        start_sntp();
    }
}

static void wifi_manager_task(void *arg)
{
    uint32_t last_rssi = 0;

    while (1) {
        uint32_t now = now_ms();

        if (!s_ap_wanted && s_has_creds && !s_sta_connected &&
            s_disconnected_since != 0) {
            uint32_t grace = s_ever_connected ? 30000u : 15000u;
            if ((now - s_disconnected_since) > grace) {
                start_ap(true);
            }
        }

        if (s_has_creds && !s_sta_connected && !s_sta_link_up) {
            int shift = s_retry > 3 ? 3 : s_retry;
            uint32_t backoff = 2000u << shift;
            if (backoff > 15000u) {
                backoff = 15000u;
            }
            if ((now - s_last_connect_ms) >= backoff) {
                s_last_connect_ms = now;
                esp_err_t err = esp_wifi_connect();
                if (err != ESP_OK && err != ESP_ERR_WIFI_STATE) {
                    ESP_LOGD(TAG, "connect failed: %s", esp_err_to_name(err));
                }
            }
        }

        if (s_ap_active && s_sta_connected && s_got_ip_ms != 0 &&
            (now - s_got_ip_ms) > 120000u) {
            ESP_LOGI(TAG, "STA is stable, stopping provisioning AP");
            s_ap_wanted = false;
            esp_wifi_set_mode(WIFI_MODE_STA);
            s_mode = WIFI_MODE_STA;
        }

        if (s_sta_connected && (now - last_rssi) >= 5000u) {
            last_rssi = now;
            wifi_ap_record_t ap;
            if (esp_wifi_sta_get_ap_info(&ap) == ESP_OK) {
                s_rssi = ap.rssi;
            }
        }

        vTaskDelay(pdMS_TO_TICKS(1000));
    }
}

static void wifi_scan_task(void *arg)
{
    while (1) {
        if (xSemaphoreTake(s_scan_sem, portMAX_DELAY) != pdTRUE) {
            continue;
        }

        wifi_scan_config_t scan_cfg;
        memset(&scan_cfg, 0, sizeof(scan_cfg));

        esp_err_t err = esp_wifi_scan_start(&scan_cfg, true);
        if (err == ESP_OK) {
            uint16_t num = WIFI_SCAN_MAX;
            wifi_ap_record_t records[WIFI_SCAN_MAX];
            err = esp_wifi_scan_get_ap_records(&num, records);
            if (err == ESP_OK) {
                xSemaphoreTake(s_lock, portMAX_DELAY);
                s_scan_count = 0;
                for (int i = 0; i < num && s_scan_count < WIFI_SCAN_MAX; i++) {
                    if (records[i].ssid[0] == '\0') {
                        continue;
                    }
                    strlcpy(s_scan[s_scan_count].ssid,
                            (const char *)records[i].ssid,
                            sizeof(s_scan[s_scan_count].ssid));
                    s_scan[s_scan_count].rssi = records[i].rssi;
                    s_scan[s_scan_count].authmode = records[i].authmode;
                    s_scan_count++;
                }
                xSemaphoreGive(s_lock);
                ESP_LOGI(TAG, "scan found %d APs", s_scan_count);
            }
        } else {
            ESP_LOGW(TAG, "scan failed: %s", esp_err_to_name(err));
        }

        s_scan_running = false;
    }
}

esp_err_t wifi_init(void)
{
    s_lock = xSemaphoreCreateMutex();
    s_scan_sem = xSemaphoreCreateBinary();
    if (s_lock == NULL || s_scan_sem == NULL) {
        return ESP_ERR_NO_MEM;
    }

    s_boot_ms = now_ms();
    if (s_boot_ms == 0) {
        s_boot_ms = 1;
    }
    s_last_connect_ms = s_boot_ms;
    s_disconnected_since = s_boot_ms;
    make_ap_ssid();
    strlcpy(s_ap_ip, "192.168.4.1", sizeof(s_ap_ip));

    s_sta_netif = esp_netif_create_default_wifi_sta();
    s_ap_netif = esp_netif_create_default_wifi_ap();
    if (s_sta_netif == NULL || s_ap_netif == NULL) {
        ESP_LOGE(TAG, "failed to create default netifs");
        return ESP_FAIL;
    }

    wifi_init_config_t init_cfg = WIFI_INIT_CONFIG_DEFAULT();
    esp_err_t err = esp_wifi_init(&init_cfg);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_wifi_init failed: %s", esp_err_to_name(err));
        return err;
    }
    esp_wifi_set_storage(WIFI_STORAGE_RAM);

    ESP_ERROR_CHECK(esp_event_handler_instance_register(WIFI_EVENT, ESP_EVENT_ANY_ID,
                                                        &wifi_event_handler, NULL, NULL));
    ESP_ERROR_CHECK(esp_event_handler_instance_register(IP_EVENT, IP_EVENT_STA_GOT_IP,
                                                        &wifi_event_handler, NULL, NULL));

    water_config_t cfg;
    app_config_snapshot(&cfg);

    const char *ssid;
    const char *pass;
    if (cfg.wifi_ssid[0] != '\0') {
        ssid = cfg.wifi_ssid;
        pass = cfg.wifi_pass;
    } else {
        ssid = CONFIG_WATER_WIFI_SSID;
        pass = CONFIG_WATER_WIFI_PASSWORD;
    }

    if (ssid != NULL && ssid[0] != '\0') {
        strlcpy(s_ssid, ssid, sizeof(s_ssid));
        s_has_creds = true;

        wifi_config_t stacfg;
        memset(&stacfg, 0, sizeof(stacfg));
        strlcpy((char *)stacfg.sta.ssid, ssid, sizeof(stacfg.sta.ssid));
        strlcpy((char *)stacfg.sta.password, pass ? pass : "", sizeof(stacfg.sta.password));
        stacfg.sta.threshold.authmode =
            (pass != NULL && pass[0] != '\0') ? WIFI_AUTH_WPA2_PSK : WIFI_AUTH_OPEN;

        err = esp_wifi_set_mode(WIFI_MODE_STA);
        if (err == ESP_OK) {
            err = esp_wifi_set_config(WIFI_IF_STA, &stacfg);
        }
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "STA config failed: %s", esp_err_to_name(err));
            return err;
        }
        s_mode = WIFI_MODE_STA;
    } else {
        start_ap(false);
        if (!s_ap_wanted) {
            ESP_LOGE(TAG, "no WiFi credentials and provisioning AP failed");
            return ESP_FAIL;
        }
    }

    err = esp_wifi_start();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_wifi_start failed: %s", esp_err_to_name(err));
        return err;
    }
    esp_wifi_set_ps(WIFI_PS_NONE);

    wifi_apply_timezone();

    BaseType_t created = xTaskCreate(wifi_manager_task, "wifi_mgr", 4096, NULL, 5, NULL);
    if (created != pdPASS) {
        return ESP_ERR_NO_MEM;
    }
    created = xTaskCreate(wifi_scan_task, "wifi_scan", 5120, NULL, 4, NULL);
    if (created != pdPASS) {
        return ESP_ERR_NO_MEM;
    }

    ESP_LOGI(TAG, "initialized: ssid=%s, provisioning AP=%s",
             s_has_creds ? s_ssid : "(none)", s_ap_ssid);
    return ESP_OK;
}

esp_err_t wifi_connect(const char *ssid, const char *pass)
{
    if (ssid == NULL || ssid[0] == '\0') {
        return ESP_ERR_INVALID_ARG;
    }

    esp_err_t err = app_config_set_wifi(ssid, pass);
    if (err != ESP_OK) {
        return err;
    }

    xSemaphoreTake(s_lock, portMAX_DELAY);
    strlcpy(s_ssid, ssid, sizeof(s_ssid));
    s_has_creds = true;
    xSemaphoreGive(s_lock);

    wifi_config_t stacfg;
    memset(&stacfg, 0, sizeof(stacfg));
    strlcpy((char *)stacfg.sta.ssid, ssid, sizeof(stacfg.sta.ssid));
    strlcpy((char *)stacfg.sta.password, pass ? pass : "", sizeof(stacfg.sta.password));
    stacfg.sta.threshold.authmode =
        (pass != NULL && pass[0] != '\0') ? WIFI_AUTH_WPA2_PSK : WIFI_AUTH_OPEN;

    wifi_mode_t mode;
    if (esp_wifi_get_mode(&mode) == ESP_OK && mode == WIFI_MODE_AP) {
        esp_wifi_set_mode(WIFI_MODE_APSTA);
        s_mode = WIFI_MODE_APSTA;
    }

    err = esp_wifi_set_config(WIFI_IF_STA, &stacfg);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "STA config failed: %s", esp_err_to_name(err));
        return err;
    }

    esp_wifi_disconnect();
    s_retry = 0;
    s_sta_link_up = false;
    s_last_connect_ms = now_ms();
    s_disconnected_since = now_ms();
    err = esp_wifi_connect();
    if (err != ESP_OK && err != ESP_ERR_WIFI_STATE) {
        ESP_LOGW(TAG, "connect failed: %s", esp_err_to_name(err));
    }

    ESP_LOGI(TAG, "credentials saved, connecting to %s", ssid);
    return ESP_OK;
}

void wifi_get_status(wifi_status_t *out)
{
    if (out == NULL) {
        return;
    }

    xSemaphoreTake(s_lock, portMAX_DELAY);
    memset(out, 0, sizeof(*out));
    out->sta_connected = s_sta_connected;
    out->ap_active = s_ap_active;
    out->time_synced = s_time_synced && (time(NULL) > 1700000000);
    out->scan_running = s_scan_running;
    out->rssi = s_rssi;
    out->mode = s_mode;
    strlcpy(out->ssid, s_ssid, sizeof(out->ssid));
    strlcpy(out->ip, s_ip, sizeof(out->ip));
    strlcpy(out->ap_ssid, s_ap_ssid, sizeof(out->ap_ssid));
    strlcpy(out->ap_ip, s_ap_ip, sizeof(out->ap_ip));
    xSemaphoreGive(s_lock);
}

esp_err_t wifi_scan_async(void)
{
    if (s_scan_sem == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    if (s_scan_running) {
        return ESP_ERR_INVALID_STATE;
    }
    s_scan_running = true;
    if (xSemaphoreGive(s_scan_sem) != pdTRUE) {
        s_scan_running = false;
        return ESP_FAIL;
    }
    return ESP_OK;
}

int wifi_get_scan_results(wifi_scan_item_t *out, int max)
{
    if (out == NULL || max <= 0 || s_lock == NULL) {
        return 0;
    }

    xSemaphoreTake(s_lock, portMAX_DELAY);
    int count = s_scan_count < max ? s_scan_count : max;
    memcpy(out, s_scan, (size_t)count * sizeof(wifi_scan_item_t));
    xSemaphoreGive(s_lock);
    return count;
}

bool wifi_time_ready(void)
{
    return time(NULL) > 1700000000;
}
