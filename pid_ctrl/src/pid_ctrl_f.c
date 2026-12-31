/*
 * SPDX-FileCopyrightText: 2015-2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <stdbool.h>
#include <stdlib.h>
#include <sys/param.h>
#include <math.h>
#include "esp_check.h"
#include "esp_log.h"
#include "pid_ctrl.h"

static const char *TAG = "pid_ctrl";

struct pid_ctrl_block_f_t {
    bool enable_output_limit;
    bool enable_internal_state_limit;

    float kp;
    float ki;
    float kd;
    float output_max;
    float output_min;
    float internal_state_max;
    float internal_state_min;

    float err_prev1;
    float err_prev2;
    union {
        float internal_state;
        float i_term;             /*!< Positional PID */
        float output_prev_term;   /*!< Incremental PID */
    };

    float (*cal_func)(struct pid_ctrl_block_f_t *pid, float err);
};

static inline float pid_clamp_f(float value, float min_value, float max_value)
{
    return MAX(min_value, MIN(value, max_value));
}

static float pid_calculate_positional_f(struct pid_ctrl_block_f_t *pid, float err)
{
    pid->i_term += pid->ki * err;
    /* The limited integral term contributes to the current cycle's output. */
    pid->i_term = pid_clamp_f(pid->i_term, pid->internal_state_min, pid->internal_state_max);

    float output_raw = pid->kp * err +
                       pid->i_term +
                       pid->kd * (err - pid->err_prev1);

    pid->err_prev1 = err;

    return pid_clamp_f(output_raw, pid->output_min, pid->output_max);
}

static float pid_calculate_incremental_f(struct pid_ctrl_block_f_t *pid, float err)
{
    float output_raw = pid->kp * (err - pid->err_prev1) +
                       pid->ki * err +
                       pid->kd * (err - pid->err_prev1 - pid->err_prev1 + pid->err_prev2) +
                       pid->output_prev_term;

    /* The limited output history affects the next cycle, not the current output. */
    pid->output_prev_term = pid_clamp_f(output_raw, pid->internal_state_min, pid->internal_state_max);

    pid->err_prev2 = pid->err_prev1;
    pid->err_prev1 = err;

    return pid_clamp_f(output_raw, pid->output_min, pid->output_max);
}

esp_err_t pid_update_parameters_f(pid_ctrl_block_handle_f_t pid, const pid_ctrl_parameter_f_t *params)
{
    struct pid_ctrl_block_f_t *b = (struct pid_ctrl_block_f_t *)pid;
    if (!b || !params) {
        return ESP_ERR_INVALID_ARG;
    }
    if (b->enable_output_limit && params->output_max < params->output_min) {
        return ESP_ERR_INVALID_ARG;
    }
    if (b->enable_internal_state_limit && params->internal_state_max < params->internal_state_min) {
        return ESP_ERR_INVALID_ARG;
    }

    b->kp = params->kp;
    b->ki = params->ki;
    b->kd = params->kd;
    /* Use infinite bounds for disabled limits to avoid enable checks during PID computation. */
    b->output_max = b->enable_output_limit ? params->output_max : INFINITY;
    b->output_min = b->enable_output_limit ? params->output_min : -INFINITY;
    b->internal_state_max = b->enable_internal_state_limit ? params->internal_state_max : INFINITY;
    b->internal_state_min = b->enable_internal_state_limit ? params->internal_state_min : -INFINITY;

    return ESP_OK;
}

esp_err_t pid_new_control_block_f(const pid_ctrl_config_f_t *config, pid_ctrl_block_handle_f_t *ret_pid)
{
    esp_err_t ret = ESP_OK;
    struct pid_ctrl_block_f_t *pid = NULL;

    ESP_GOTO_ON_FALSE(config && ret_pid, ESP_ERR_INVALID_ARG, err, TAG, "invalid argument");

    pid = calloc(1, sizeof(struct pid_ctrl_block_f_t));
    ESP_GOTO_ON_FALSE(pid, ESP_ERR_NO_MEM, err, TAG, "no mem for PID control block");

    pid->enable_output_limit = config->flags.enable_output_limit;
    pid->enable_internal_state_limit = config->flags.enable_internal_state_limit;
    if (config->cal_type == PID_CAL_TYPE_INCREMENTAL) {
        pid->cal_func = pid_calculate_incremental_f;
    } else if (config->cal_type == PID_CAL_TYPE_POSITIONAL) {
        pid->cal_func = pid_calculate_positional_f;
    } else {
        ESP_GOTO_ON_FALSE(false, ESP_ERR_INVALID_ARG, err, TAG, "invalid PID calculation type:%d", config->cal_type);
    }

    ESP_GOTO_ON_ERROR(pid_update_parameters_f(pid, &config->init_param), err, TAG, "init PID parameters failed");
    *ret_pid = pid;
    return ret;

err:
    free(pid);
    return ret;
}

esp_err_t pid_delete_control_block_f(pid_ctrl_block_handle_f_t pid)
{
    ESP_RETURN_ON_FALSE(pid, ESP_ERR_INVALID_ARG, TAG, "invalid argument");
    free(pid);
    return ESP_OK;
}

esp_err_t pid_compute_f(pid_ctrl_block_handle_f_t pid, float err, float *ret_result)
{
    struct pid_ctrl_block_f_t *b = (struct pid_ctrl_block_f_t *)pid;
    if (!b || !ret_result) {
        return ESP_ERR_INVALID_ARG;
    }

    *ret_result = b->cal_func(b, err);
    return ESP_OK;
}

esp_err_t pid_adjust_internal_state_f(pid_ctrl_block_handle_f_t pid, float delta)
{
    struct pid_ctrl_block_f_t *b = (struct pid_ctrl_block_f_t *)pid;
    if (!b) {
        return ESP_ERR_INVALID_ARG;
    }

    b->internal_state += delta;
    b->internal_state = pid_clamp_f(b->internal_state, b->internal_state_min, b->internal_state_max);
    return ESP_OK;
}

esp_err_t pid_reset_control_block_f(pid_ctrl_block_handle_f_t pid)
{
    struct pid_ctrl_block_f_t *b = (struct pid_ctrl_block_f_t *)pid;
    if (!b) {
        return ESP_ERR_INVALID_ARG;
    }

    b->err_prev1 = 0.0f;
    b->err_prev2 = 0.0f;
    b->internal_state = 0.0f;
    return ESP_OK;
}
