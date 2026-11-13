#include <stdbool.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "driver/gpio.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "nvs_flash.h"
#include "sdkconfig.h"

#include "app_config.h"
#include "pump.h"
#include "scheduler.h"
#include "web_server.h"
#include "wifi.h"

static const char *TAG = "app";

static void status_led_task(void *arg)
{
    (void)arg;
    const gpio_num_t led = (gpio_num_t)CONFIG_WATER_STATUS_LED_GPIO;
    bool on = false;
    int tick = 0;

    while (1) {
        pump_status_t ps;
        wifi_status_t ws;
        pump_get_status(&ps);
        wifi_get_status(&ws);

        if (ps.state == PUMP_FAULT) {
            on = true;
        } else if (ps.state == PUMP_RUNNING || ps.state == PUMP_CALIBRATING) {
            if ((++tick % 2) == 0) {
                on = !on;
            }
        } else if (ws.ap_active) {
            if ((++tick % 10) == 0) {
                on = !on;
            }
        } else if (ws.sta_connected) {
            if ((++tick % 30) == 0) {
                on = !on;
            }
        } else {
            on = false;
        }

        gpio_set_level(led, on ? 1 : 0);
        vTaskDelay(pdMS_TO_TICKS(100));
    }
}

void app_main(void)
{
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_LOGW(TAG, "erasing NVS partition");
        ESP_ERROR_CHECK(nvs_flash_erase());
        err = nvs_flash_init();
    }
    ESP_ERROR_CHECK(err);

    ESP_LOGI(TAG, "Blueberry watering controller starting");

    /* Pump output is forced off inside pump_init() before anything else runs. */
    ESP_ERROR_CHECK(app_config_init());
    ESP_ERROR_CHECK(pump_init());

    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    ESP_ERROR_CHECK(wifi_init());
    ESP_ERROR_CHECK(web_server_start());
    ESP_ERROR_CHECK(scheduler_start());

    if (CONFIG_WATER_STATUS_LED_GPIO >= 0) {
        gpio_config_t io = {
            .pin_bit_mask = 1ULL << CONFIG_WATER_STATUS_LED_GPIO,
            .mode = GPIO_MODE_OUTPUT,
            .intr_type = GPIO_INTR_DISABLE,
        };
        ESP_ERROR_CHECK(gpio_config(&io));
        gpio_set_level((gpio_num_t)CONFIG_WATER_STATUS_LED_GPIO, 0);
        xTaskCreate(status_led_task, "status_led", 2560, NULL, 3, NULL);
    }

    ESP_LOGI(TAG, "startup complete; open http://<device-ip>/ on your phone");
}
