#include "scheduler.h"

#include <time.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "esp_log.h"

#include "app_config.h"
#include "pump.h"
#include "wifi.h"

static const char *TAG = "sched";

static void scheduler_task(void *arg)
{
    bool warned_no_time = false;

    while (1) {
        if (wifi_time_ready()) {
            time_t now = time(NULL);
            struct tm tm;
            localtime_r(&now, &tm);

            uint32_t day = (uint32_t)(tm.tm_year + 1900) * 10000u +
                           (uint32_t)(tm.tm_mon + 1) * 100u +
                           (uint32_t)tm.tm_mday;

            if (app_config_stored_day() != day) {
                app_config_reset_day(day);
                ESP_LOGI(TAG, "new day %u, daily water counter reset", (unsigned)day);
            }

            water_config_t cfg;
            app_config_snapshot(&cfg);

            if (!pump_is_busy()) {
                uint32_t today_ml = app_config_today_ml();
                for (int i = 0; i < cfg.schedule_count; i++) {
                    const water_schedule_t *s = &cfg.schedules[i];
                    if (!s->enabled || s->volume_ml == 0) {
                        continue;
                    }
                    if ((s->dow_mask & (1u << (tm.tm_wday & 7))) == 0) {
                        continue;
                    }
                    if (s->hour != tm.tm_hour || s->minute != tm.tm_min) {
                        continue;
                    }
                    if (s->last_run_day == day) {
                        continue;
                    }
                    if (cfg.daily_cap_ml > 0 &&
                        today_ml + s->volume_ml > cfg.daily_cap_ml) {
                        ESP_LOGW(TAG, "schedule %d skipped: daily cap reached", i);
                        app_config_mark_run(i, day);
                        continue;
                    }

                    esp_err_t err = pump_start_volume(s->volume_ml, s->flow_ml_min);
                    if (err == ESP_OK) {
                        app_config_mark_run(i, day);
                        ESP_LOGI(TAG, "schedule %d triggered: %u ml at %02u:%02u",
                                 i, (unsigned)s->volume_ml, s->hour, s->minute);
                        break;
                    }
                    ESP_LOGW(TAG, "schedule %d start failed: %s", i, esp_err_to_name(err));
                }
            }
            warned_no_time = false;
        } else if (!warned_no_time) {
            ESP_LOGW(TAG, "time not synchronized, scheduled watering disabled");
            warned_no_time = true;
        }

        vTaskDelay(pdMS_TO_TICKS(1000));
    }
}

esp_err_t scheduler_start(void)
{
    BaseType_t created = xTaskCreate(scheduler_task, "scheduler", 4096, NULL, 5, NULL);
    return created == pdPASS ? ESP_OK : ESP_ERR_NO_MEM;
}
