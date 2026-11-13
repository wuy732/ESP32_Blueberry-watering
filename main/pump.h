#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"

typedef enum {
    PUMP_IDLE = 0,
    PUMP_RUNNING = 1,
    PUMP_CALIBRATING = 2,
    PUMP_FAULT = 3,
} pump_state_t;

typedef enum {
    PUMP_FAULT_NONE = 0,
    PUMP_FAULT_DRY_RUN = 1,
    PUMP_FAULT_MAX_RUN = 2,
} pump_fault_t;

typedef struct {
    pump_state_t state;
    uint8_t  duty_pct;
    uint16_t rpm;
    uint16_t flow_ml_min;
    uint32_t target_ml;
    uint32_t delivered_ml;
    uint32_t elapsed_s;
    pump_fault_t fault;

    uint32_t cal_pulses;
    bool     cal_done;
    uint8_t  cal_duty_pct;
    uint16_t cal_seconds;
} pump_status_t;

typedef struct {
    uint16_t flow_ml_min;
    uint8_t  duty_pct;
    uint16_t pulses;
} pump_sample_t;

#define PUMP_HISTORY_LEN 120

esp_err_t pump_init(void);

/* Non-blocking: the command is executed by the pump task. */
esp_err_t pump_start_volume(uint32_t ml, uint16_t flow_ml_min);
esp_err_t pump_start_continuous(uint16_t flow_ml_min);
esp_err_t pump_start_duty(uint8_t duty_pct);
esp_err_t pump_stop(void);

esp_err_t pump_cal_start(uint8_t duty_pct, uint32_t seconds);
esp_err_t pump_cal_finish(float measured_ml, float *ml_per_pulse_out);
esp_err_t pump_cal_abort(void);

void pump_get_status(pump_status_t *out);
bool pump_is_busy(void);
bool pump_has_fault(void);
int  pump_get_history(pump_sample_t *out, int max);
