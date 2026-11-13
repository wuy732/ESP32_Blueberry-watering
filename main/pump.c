#include "pump.h"

#include <stdlib.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#include "driver/gpio.h"
#include "driver/ledc.h"
#include "driver/pulse_cnt.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "sdkconfig.h"

#include "app_config.h"

static const char *TAG = "pump";

#define PUMP_LEDC_MODE      LEDC_LOW_SPEED_MODE
#define PUMP_LEDC_TIMER     LEDC_TIMER_0
#define PUMP_LEDC_CHANNEL   LEDC_CHANNEL_0
#define PUMP_LEDC_RES       LEDC_TIMER_10_BIT
#define PUMP_LEDC_FULL      (1u << 10)
#define PUMP_FLOW_WINDOW    5
#define PUMP_CMD_QUEUE_LEN  8
#define PUMP_TASK_STACK     4096
#define PUMP_TASK_PRIO      10

#ifdef CONFIG_WATER_PWM_INVERT
#define PUMP_PWM_INVERT     1
#else
#define PUMP_PWM_INVERT     0
#endif

typedef enum {
    CMD_START_VOLUME = 0,
    CMD_START_CONTINUOUS,
    CMD_START_DUTY,
    CMD_CAL_START,
} pump_cmd_type_t;

typedef struct {
    pump_cmd_type_t type;
    uint32_t ml;
    uint16_t flow;
    uint8_t  duty;
    uint32_t seconds;
} pump_cmd_t;

static SemaphoreHandle_t s_lock;
static QueueHandle_t s_cmd_q;
static pcnt_unit_handle_t s_pcnt_unit;
static pcnt_channel_handle_t s_pcnt_chan;

static pump_status_t s_status;

/* Command/task state */
static pump_state_t s_state = PUMP_IDLE;
static pump_fault_t s_fault = PUMP_FAULT_NONE;
static uint8_t  s_duty;
static uint32_t s_target_ml;
static uint16_t s_target_flow;
static uint32_t s_run_pulses;
static uint32_t s_cal_pulses;
static uint32_t s_sec_pulses;
static uint32_t s_window[PUMP_FLOW_WINDOW];
static int      s_window_idx;
static uint32_t s_run_start_ms;
static uint32_t s_cal_start_ms;
static uint32_t s_cal_target_s;
static uint32_t s_cal_elapsed_s;
static uint8_t  s_cal_duty;
static bool     s_cal_done;
static uint32_t s_last_pulse_ms;
static uint32_t s_last_elapsed;
static uint32_t s_delivered;
static uint16_t s_flow;
static uint16_t s_rpm;

/* Configuration cached at run start */
static float    s_ml_per_pulse;
static uint8_t  s_min_duty;
static uint8_t  s_max_duty;
static uint8_t  s_start_duty;
static uint16_t s_max_run_s;
static uint16_t s_dry_timeout_s;

static volatile bool s_stop_requested;

static pump_sample_t s_history[PUMP_HISTORY_LEN];
static int s_hist_head;
static int s_hist_count;

static uint32_t now_ms(void)
{
    return (uint32_t)(esp_timer_get_time() / 1000);
}

static void apply_duty_locked(uint8_t pct)
{
    if (pct > 100) {
        pct = 100;
    }
    uint32_t duty = (uint32_t)pct * PUMP_LEDC_FULL / 100u;
    ledc_set_duty(PUMP_LEDC_MODE, PUMP_LEDC_CHANNEL, duty);
    ledc_update_duty(PUMP_LEDC_MODE, PUMP_LEDC_CHANNEL);
    s_duty = pct;
}

static void publish_locked(uint32_t now)
{
    s_status.state = s_state;
    s_status.duty_pct = s_duty;
    s_status.rpm = s_rpm;
    s_status.flow_ml_min = s_flow;
    s_status.target_ml = s_target_ml;
    s_status.delivered_ml = s_delivered;
    s_status.fault = s_fault;

    if (s_state == PUMP_RUNNING) {
        s_status.elapsed_s = (now - s_run_start_ms) / 1000u;
    } else if (s_state == PUMP_CALIBRATING) {
        s_status.elapsed_s = (now - s_cal_start_ms) / 1000u;
    } else {
        s_status.elapsed_s = s_last_elapsed;
    }

    s_status.cal_pulses = s_cal_pulses;
    s_status.cal_done = s_cal_done;
    s_status.cal_duty_pct = s_cal_duty;
    s_status.cal_seconds = (uint16_t)s_cal_target_s;
}

/* Must be called with s_lock held. Returns the volume delivered by this run. */
static uint32_t stop_locked(uint32_t now, pump_fault_t fault, bool cal_finished)
{
    uint32_t delivered = 0;

    if (s_state == PUMP_RUNNING) {
        delivered = (uint32_t)((float)s_run_pulses * s_ml_per_pulse + 0.5f);
        s_last_elapsed = (now - s_run_start_ms) / 1000u;
    } else if (s_state == PUMP_CALIBRATING) {
        s_cal_elapsed_s = (now - s_cal_start_ms) / 1000u;
        s_cal_done = cal_finished;
        s_last_elapsed = s_cal_elapsed_s;
    }

    apply_duty_locked(0);
    s_state = fault != PUMP_FAULT_NONE ? PUMP_FAULT : PUMP_IDLE;
    s_fault = fault;
    s_target_ml = 0;
    s_target_flow = 0;
    s_sec_pulses = 0;
    memset(s_window, 0, sizeof(s_window));
    s_window_idx = 0;
    s_flow = 0;
    s_rpm = 0;
    s_delivered = delivered;
    publish_locked(now);
    return delivered;
}

static void push_history_locked(uint16_t pulses)
{
    s_history[s_hist_head].flow_ml_min = s_flow;
    s_history[s_hist_head].duty_pct = s_duty;
    s_history[s_hist_head].pulses = pulses;
    s_hist_head = (s_hist_head + 1) % PUMP_HISTORY_LEN;
    if (s_hist_count < PUMP_HISTORY_LEN) {
        s_hist_count++;
    }
}

static void poll_pulses(void)
{
    int count = 0;
    if (pcnt_unit_get_count(s_pcnt_unit, &count) != ESP_OK) {
        return;
    }
    pcnt_unit_clear_count(s_pcnt_unit);
    if (count <= 0) {
        return;
    }

    uint32_t now = now_ms();
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (s_state == PUMP_RUNNING) {
        s_run_pulses += (uint32_t)count;
        s_sec_pulses += (uint32_t)count;
        s_last_pulse_ms = now;
    } else if (s_state == PUMP_CALIBRATING) {
        s_cal_pulses += (uint32_t)count;
        s_sec_pulses += (uint32_t)count;
        s_last_pulse_ms = now;
    }
    xSemaphoreGive(s_lock);
}

static void second_tick(uint32_t now)
{
    uint32_t delivered = 0;
    bool stopped = false;
    pump_fault_t stop_fault = PUMP_FAULT_NONE;
    const char *stop_reason = NULL;

    xSemaphoreTake(s_lock, portMAX_DELAY);

    uint32_t this_sec = s_sec_pulses;
    s_sec_pulses = 0;
    s_window[s_window_idx] = this_sec;
    s_window_idx = (s_window_idx + 1) % PUMP_FLOW_WINDOW;

    uint32_t sum = 0;
    for (int i = 0; i < PUMP_FLOW_WINDOW; i++) {
        sum += s_window[i];
    }

    bool active = (s_state == PUMP_RUNNING || s_state == PUMP_CALIBRATING);
    if (active) {
        uint32_t active_sec = (s_state == PUMP_RUNNING)
                                  ? (now - s_run_start_ms) / 1000u
                                  : (now - s_cal_start_ms) / 1000u;
        uint32_t win = active_sec < 1u ? 1u : active_sec;
        if (win > PUMP_FLOW_WINDOW) {
            win = PUMP_FLOW_WINDOW;
        }

        uint32_t rpm = sum * 60u / win;
        s_rpm = rpm > UINT16_MAX ? UINT16_MAX : (uint16_t)rpm;
        if (s_ml_per_pulse > 0.0f) {
            uint32_t flow = (uint32_t)((float)sum * (60.0f / (float)win) *
                                           s_ml_per_pulse + 0.5f);
            s_flow = flow > UINT16_MAX ? UINT16_MAX : (uint16_t)flow;
        } else {
            s_flow = 0;
        }
    } else {
        s_flow = 0;
        s_rpm = 0;
    }

    if (s_state == PUMP_RUNNING) {
        s_delivered = (uint32_t)((float)s_run_pulses * s_ml_per_pulse + 0.5f);

        if (s_target_ml > 0 && s_delivered >= s_target_ml) {
            delivered = stop_locked(now, PUMP_FAULT_NONE, false);
            stopped = true;
            stop_reason = "target volume reached";
        } else if (s_max_run_s > 0 &&
                   (now - s_run_start_ms) >= (uint32_t)s_max_run_s * 1000u) {
            delivered = stop_locked(now, PUMP_FAULT_MAX_RUN, false);
            stopped = true;
            stop_fault = PUMP_FAULT_MAX_RUN;
            stop_reason = "maximum run time exceeded";
        } else if (s_duty >= s_min_duty &&
                   (now - s_last_pulse_ms) > (uint32_t)s_dry_timeout_s * 1000u) {
            delivered = stop_locked(now, PUMP_FAULT_DRY_RUN, false);
            stopped = true;
            stop_fault = PUMP_FAULT_DRY_RUN;
            stop_reason = "no hall pulses, dry-run protection";
        }
    } else if (s_state == PUMP_CALIBRATING) {
        if ((now - s_cal_start_ms) >= s_cal_target_s * 1000u) {
            stop_locked(now, PUMP_FAULT_NONE, true);
            stopped = true;
            stop_reason = "calibration finished";
        }
    }

    push_history_locked((uint16_t)(this_sec > UINT16_MAX ? UINT16_MAX : this_sec));
    publish_locked(now);
    xSemaphoreGive(s_lock);

    if (delivered > 0) {
        esp_err_t err = app_config_add_run_ml(delivered);
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "failed to store daily volume: %s", esp_err_to_name(err));
        }
    }
    if (stopped) {
        ESP_LOGI(TAG, "stopped: %s, fault=%d, delivered=%u ml",
                 stop_reason, (int)stop_fault, (unsigned)delivered);
    }
}

static void control_tick(uint32_t now)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (s_state == PUMP_RUNNING && s_target_flow > 0 && s_ml_per_pulse > 0.0f) {
        int target = s_target_flow;
        int flow = s_flow;
        int diff = abs(target - flow);
        int deadband = target / 20;
        if (deadband < 2) {
            deadband = 2;
        }

        if (diff > deadband) {
            int duty;
            if (flow > 0) {
                float ratio = (float)target / (float)flow;
                if (ratio < 0.85f) {
                    ratio = 0.85f;
                } else if (ratio > 1.18f) {
                    ratio = 1.18f;
                }
                duty = (int)((float)s_duty * ratio + 0.5f);
            } else {
                duty = s_duty + 5;
            }
            if (duty < s_min_duty) {
                duty = s_min_duty;
            }
            if (duty > s_max_duty) {
                duty = s_max_duty;
            }
            apply_duty_locked((uint8_t)duty);
        }
    }
    publish_locked(now);
    xSemaphoreGive(s_lock);
}

static void do_start(uint32_t ml, uint16_t flow, uint8_t fixed_duty,
                     bool calibration, uint32_t cal_seconds, uint8_t cal_duty)
{
    water_config_t cfg;
    app_config_snapshot(&cfg);
    uint32_t today_ml = app_config_today_ml();

    uint32_t now = now_ms();
    xSemaphoreTake(s_lock, portMAX_DELAY);

    if (s_state != PUMP_IDLE) {
        xSemaphoreGive(s_lock);
        ESP_LOGW(TAG, "start rejected: pump is busy");
        return;
    }
    if (!calibration && ml > 0 && !(cfg.ml_per_pulse > 0.0f)) {
        xSemaphoreGive(s_lock);
        ESP_LOGW(TAG, "start rejected: not calibrated");
        return;
    }
    if (!calibration && ml > 0 && cfg.daily_cap_ml > 0 &&
        today_ml + ml > cfg.daily_cap_ml) {
        xSemaphoreGive(s_lock);
        ESP_LOGW(TAG, "start rejected: daily cap reached");
        return;
    }

    s_ml_per_pulse = cfg.ml_per_pulse;
    s_min_duty = cfg.min_duty_pct;
    s_max_duty = cfg.max_duty_pct;
    s_start_duty = cfg.start_duty_pct;
    s_max_run_s = cfg.max_run_s;
    s_dry_timeout_s = cfg.dry_timeout_s;

    s_run_pulses = 0;
    s_cal_pulses = 0;
    s_sec_pulses = 0;
    memset(s_window, 0, sizeof(s_window));
    s_window_idx = 0;
    s_delivered = 0;
    s_last_elapsed = 0;
    s_last_pulse_ms = now;
    s_fault = PUMP_FAULT_NONE;
    s_flow = 0;
    s_rpm = 0;

    uint8_t duty;
    if (calibration) {
        s_state = PUMP_CALIBRATING;
        s_cal_duty = cal_duty > 100 ? 100 : cal_duty;
        s_cal_target_s = cal_seconds;
        s_cal_start_ms = now;
        s_cal_elapsed_s = 0;
        s_cal_pulses = 0;
        s_cal_done = false;
        s_target_ml = 0;
        s_target_flow = 0;
        duty = s_cal_duty;
    } else {
        s_state = PUMP_RUNNING;
        s_run_start_ms = now;
        s_target_ml = ml;
        s_target_flow = flow;
        if (fixed_duty > 0) {
            duty = fixed_duty > 100 ? 100 : fixed_duty;
        } else if (flow > 0 && cfg.ml_per_pulse > 0.0f) {
            duty = cfg.start_duty_pct;
        } else {
            duty = cfg.max_duty_pct;
        }
    }

    apply_duty_locked(duty);
    publish_locked(now);
    xSemaphoreGive(s_lock);

    if (calibration) {
        ESP_LOGI(TAG, "calibration started: duty=%u%%, %u s", duty, (unsigned)cal_seconds);
    } else {
        ESP_LOGI(TAG, "run started: target=%u ml, flow=%u ml/min, duty=%u%%",
                 (unsigned)ml, (unsigned)flow, duty);
    }
}

static void handle_command(const pump_cmd_t *cmd)
{
    switch (cmd->type) {
    case CMD_START_VOLUME:
        do_start(cmd->ml, cmd->flow, 0, false, 0, 0);
        break;
    case CMD_START_CONTINUOUS:
        do_start(0, cmd->flow, 0, false, 0, 0);
        break;
    case CMD_START_DUTY:
        do_start(0, 0, cmd->duty, false, 0, 0);
        break;
    case CMD_CAL_START:
        do_start(0, 0, 0, true, cmd->seconds, cmd->duty);
        break;
    default:
        break;
    }
}

static void pump_task(void *arg)
{
    uint32_t last_poll = now_ms();
    uint32_t last_second = last_poll;
    uint32_t last_control = last_poll;

    while (1) {
        pump_cmd_t cmd;
        while (xQueueReceive(s_cmd_q, &cmd, 0) == pdTRUE) {
            handle_command(&cmd);
        }

        if (s_stop_requested) {
            s_stop_requested = false;
            uint32_t now = now_ms();
            uint32_t stopped_ml = 0;
            xSemaphoreTake(s_lock, portMAX_DELAY);
            if (s_state == PUMP_RUNNING || s_state == PUMP_CALIBRATING) {
                stopped_ml = stop_locked(now, PUMP_FAULT_NONE, false);
            } else {
                apply_duty_locked(0);
                s_state = PUMP_IDLE;
                s_fault = PUMP_FAULT_NONE;
                publish_locked(now);
            }
            xSemaphoreGive(s_lock);
            if (stopped_ml > 0) {
                esp_err_t err = app_config_add_run_ml(stopped_ml);
                if (err != ESP_OK) {
                    ESP_LOGW(TAG, "failed to store daily volume: %s", esp_err_to_name(err));
                }
            }
        }

        uint32_t now = now_ms();
        if (now - last_poll >= 50u) {
            last_poll = now;
            poll_pulses();
        }
        if (now - last_second >= 1000u) {
            last_second = now;
            second_tick(now);
        }
        if (now - last_control >= 2000u) {
            last_control = now;
            control_tick(now);
        }

        vTaskDelay(pdMS_TO_TICKS(20));
    }
}

static esp_err_t send_command(const pump_cmd_t *cmd)
{
    if (s_cmd_q == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    if (xQueueSend(s_cmd_q, cmd, pdMS_TO_TICKS(20)) != pdTRUE) {
        return ESP_ERR_TIMEOUT;
    }
    return ESP_OK;
}

esp_err_t pump_init(void)
{
    s_lock = xSemaphoreCreateMutex();
    if (s_lock == NULL) {
        return ESP_ERR_NO_MEM;
    }

    ledc_timer_config_t timer = {
        .speed_mode = PUMP_LEDC_MODE,
        .duty_resolution = PUMP_LEDC_RES,
        .timer_num = PUMP_LEDC_TIMER,
        .freq_hz = CONFIG_WATER_PWM_FREQ_HZ,
        .clk_cfg = LEDC_USE_APB_CLK,
    };
    esp_err_t err = ledc_timer_config(&timer);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "ledc_timer_config failed: %s", esp_err_to_name(err));
        return err;
    }

    ledc_channel_config_t channel = {
        .gpio_num = CONFIG_WATER_PUMP_GPIO,
        .speed_mode = PUMP_LEDC_MODE,
        .channel = PUMP_LEDC_CHANNEL,
        .timer_sel = PUMP_LEDC_TIMER,
        .duty = 0,
        .hpoint = 0,
        .sleep_mode = LEDC_SLEEP_MODE_NO_ALIVE_NO_PD,
        .flags.output_invert = PUMP_PWM_INVERT,
    };
    err = ledc_channel_config(&channel);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "ledc_channel_config failed: %s", esp_err_to_name(err));
        return err;
    }
    ledc_set_duty(PUMP_LEDC_MODE, PUMP_LEDC_CHANNEL, 0);
    ledc_update_duty(PUMP_LEDC_MODE, PUMP_LEDC_CHANNEL);

    pcnt_unit_config_t unit_cfg = {
        .high_limit = 32767,
        .low_limit = -32768,
        .flags.accum_count = 1,
    };
    err = pcnt_new_unit(&unit_cfg, &s_pcnt_unit);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "pcnt_new_unit failed: %s", esp_err_to_name(err));
        return err;
    }

    pcnt_glitch_filter_config_t filter = {
        .max_glitch_ns = 1000,
    };
    err = pcnt_unit_set_glitch_filter(s_pcnt_unit, &filter);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "pcnt glitch filter failed: %s", esp_err_to_name(err));
    }

    pcnt_chan_config_t chan_cfg = {
        .edge_gpio_num = CONFIG_WATER_HALL_GPIO,
        .level_gpio_num = -1,
    };
    err = pcnt_new_channel(s_pcnt_unit, &chan_cfg, &s_pcnt_chan);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "pcnt_new_channel failed: %s", esp_err_to_name(err));
        return err;
    }

    err = pcnt_channel_set_edge_action(s_pcnt_chan,
                                       PCNT_CHANNEL_EDGE_ACTION_INCREASE,
                                       PCNT_CHANNEL_EDGE_ACTION_HOLD);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "pcnt edge action failed: %s", esp_err_to_name(err));
        return err;
    }
    err = pcnt_channel_set_level_action(s_pcnt_chan,
                                        PCNT_CHANNEL_LEVEL_ACTION_KEEP,
                                        PCNT_CHANNEL_LEVEL_ACTION_KEEP);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "pcnt level action failed: %s", esp_err_to_name(err));
        return err;
    }

    err = pcnt_unit_add_watch_point(s_pcnt_unit, 32767);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "high limit watch point: %s", esp_err_to_name(err));
    }
    err = pcnt_unit_add_watch_point(s_pcnt_unit, -32768);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "low limit watch point: %s", esp_err_to_name(err));
    }

    err = gpio_pullup_en(CONFIG_WATER_HALL_GPIO);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "hall GPIO pull-up unavailable: %s", esp_err_to_name(err));
    }

    err = pcnt_unit_enable(s_pcnt_unit);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "pcnt_unit_enable failed: %s", esp_err_to_name(err));
        return err;
    }
    pcnt_unit_clear_count(s_pcnt_unit);
    err = pcnt_unit_start(s_pcnt_unit);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "pcnt_unit_start failed: %s", esp_err_to_name(err));
        return err;
    }

    s_cmd_q = xQueueCreate(PUMP_CMD_QUEUE_LEN, sizeof(pump_cmd_t));
    if (s_cmd_q == NULL) {
        return ESP_ERR_NO_MEM;
    }

    memset(&s_status, 0, sizeof(s_status));
    s_state = PUMP_IDLE;
    s_fault = PUMP_FAULT_NONE;
    s_duty = 0;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    publish_locked(now_ms());
    xSemaphoreGive(s_lock);

    BaseType_t created = xTaskCreate(pump_task, "pump_task", PUMP_TASK_STACK, NULL,
                                     PUMP_TASK_PRIO, NULL);
    if (created != pdPASS) {
        return ESP_ERR_NO_MEM;
    }

    ESP_LOGI(TAG, "initialized: PWM GPIO%d at %u Hz, hall GPIO%d",
             CONFIG_WATER_PUMP_GPIO, (unsigned)ledc_get_freq(PUMP_LEDC_MODE, PUMP_LEDC_TIMER),
             CONFIG_WATER_HALL_GPIO);
    return ESP_OK;
}

esp_err_t pump_start_volume(uint32_t ml, uint16_t flow_ml_min)
{
    if (ml == 0 || ml > 5000 || flow_ml_min > 2000) {
        return ESP_ERR_INVALID_ARG;
    }

    water_config_t cfg;
    app_config_snapshot(&cfg);
    if (!(cfg.ml_per_pulse > 0.0f)) {
        return ESP_ERR_INVALID_STATE;
    }
    if (cfg.daily_cap_ml > 0 && app_config_today_ml() + ml > cfg.daily_cap_ml) {
        return ESP_ERR_INVALID_STATE;
    }
    if (pump_is_busy() || pump_has_fault()) {
        return ESP_ERR_INVALID_STATE;
    }

    pump_cmd_t cmd = {
        .type = CMD_START_VOLUME,
        .ml = ml,
        .flow = flow_ml_min,
    };
    return send_command(&cmd);
}

esp_err_t pump_start_continuous(uint16_t flow_ml_min)
{
    if (flow_ml_min > 2000) {
        return ESP_ERR_INVALID_ARG;
    }
    if (pump_is_busy() || pump_has_fault()) {
        return ESP_ERR_INVALID_STATE;
    }

    pump_cmd_t cmd = {
        .type = CMD_START_CONTINUOUS,
        .flow = flow_ml_min,
    };
    return send_command(&cmd);
}

esp_err_t pump_start_duty(uint8_t duty_pct)
{
    if (duty_pct < 1 || duty_pct > 100) {
        return ESP_ERR_INVALID_ARG;
    }
    if (pump_is_busy() || pump_has_fault()) {
        return ESP_ERR_INVALID_STATE;
    }

    pump_cmd_t cmd = {
        .type = CMD_START_DUTY,
        .duty = duty_pct,
    };
    return send_command(&cmd);
}

esp_err_t pump_stop(void)
{
    s_stop_requested = true;
    return ESP_OK;
}

esp_err_t pump_cal_start(uint8_t duty_pct, uint32_t seconds)
{
    if (duty_pct < 1 || duty_pct > 100 || seconds < 5 || seconds > 600) {
        return ESP_ERR_INVALID_ARG;
    }
    if (pump_is_busy() || pump_has_fault()) {
        return ESP_ERR_INVALID_STATE;
    }

    pump_cmd_t cmd = {
        .type = CMD_CAL_START,
        .duty = duty_pct,
        .seconds = seconds,
    };
    return send_command(&cmd);
}

esp_err_t pump_cal_finish(float measured_ml, float *ml_per_pulse_out)
{
    uint32_t pulses;
    uint32_t seconds;
    uint8_t duty;

    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (s_state != PUMP_IDLE || !s_cal_done || s_cal_pulses < 20) {
        xSemaphoreGive(s_lock);
        return ESP_ERR_INVALID_STATE;
    }
    pulses = s_cal_pulses;
    seconds = s_cal_elapsed_s > 0 ? s_cal_elapsed_s : s_cal_target_s;
    duty = s_cal_duty;
    xSemaphoreGive(s_lock);

    if (measured_ml <= 0.0f || pulses == 0 || seconds == 0 || duty == 0) {
        return ESP_ERR_INVALID_ARG;
    }

    float ml_per_pulse = measured_ml / (float)pulses;
    if (!(ml_per_pulse > 0.0f && ml_per_pulse <= 100.0f)) {
        return ESP_ERR_INVALID_ARG;
    }

    float flow_at_duty = ml_per_pulse * (float)pulses * 60.0f / (float)seconds;
    if (duty < 100) {
        flow_at_duty = flow_at_duty * 100.0f / (float)duty;
    }
    int flow_max = (int)(flow_at_duty + 0.5f);
    if (flow_max < 1) {
        flow_max = 1;
    } else if (flow_max > 5000) {
        flow_max = 5000;
    }

    esp_err_t err = app_config_set_calibration(ml_per_pulse, (uint16_t)flow_max);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "failed to save calibration: %s", esp_err_to_name(err));
        return err;
    }

    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_cal_done = false;
    publish_locked(now_ms());
    xSemaphoreGive(s_lock);

    if (ml_per_pulse_out != NULL) {
        *ml_per_pulse_out = ml_per_pulse;
    }
    ESP_LOGI(TAG, "calibrated: %u pulses in %u s -> %u/1000 ml per pulse, max flow ~%d ml/min",
             (unsigned)pulses, (unsigned)seconds,
             (unsigned)(ml_per_pulse * 1000.0f), flow_max);
    return ESP_OK;
}

esp_err_t pump_cal_abort(void)
{
    return pump_stop();
}

void pump_get_status(pump_status_t *out)
{
    if (out == NULL) {
        return;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    *out = s_status;
    xSemaphoreGive(s_lock);
}

bool pump_is_busy(void)
{
    if (s_lock == NULL) {
        return false;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    bool busy = (s_state == PUMP_RUNNING || s_state == PUMP_CALIBRATING);
    xSemaphoreGive(s_lock);
    return busy;
}

bool pump_has_fault(void)
{
    if (s_lock == NULL) {
        return false;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    bool fault = (s_state == PUMP_FAULT);
    xSemaphoreGive(s_lock);
    return fault;
}

int pump_get_history(pump_sample_t *out, int max)
{
    if (out == NULL || max <= 0 || s_lock == NULL) {
        return 0;
    }

    xSemaphoreTake(s_lock, portMAX_DELAY);
    int count = s_hist_count < max ? s_hist_count : max;
    int first = s_hist_head - s_hist_count;
    first = (first + (s_hist_count - count) + PUMP_HISTORY_LEN * 2) % PUMP_HISTORY_LEN;
    for (int i = 0; i < count; i++) {
        out[i] = s_history[(first + i) % PUMP_HISTORY_LEN];
    }
    xSemaphoreGive(s_lock);
    return count;
}
