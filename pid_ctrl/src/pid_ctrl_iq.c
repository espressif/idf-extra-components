/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <sys/param.h>
#include "esp_check.h"
#include "esp_log.h"
#include "pid_ctrl.h"

/**
 * @brief High-precision fixed-point representation for PID arithmetic.
 *
 * IQmath represents QN values using int32_t with N fractional bits.
 * The high-precision representation uses int64_t with 2N fractional
 * bits to preserve the full product precision during accumulation.
 */
typedef int64_t pid_iq_hp_t;

static inline pid_iq_hp_t pid_qn_to_hp(int32_t value, unsigned int q)
{
    return (pid_iq_hp_t)value * (INT64_C(1) << q);
}

/*
 * Round to nearest, with ties away from zero.
 * The input must already be limited to the representable QN range.
 */
static inline int32_t pid_hp_to_qn(pid_iq_hp_t value, unsigned int q)
{
    pid_iq_hp_t half = INT64_C(1) << (q - 1);
    if (value < 0) {
        return (int32_t)(-((-value + half) >> q));
    }
    return (int32_t)((value + half) >> q);
}

static inline pid_iq_hp_t pid_clamp_iq(pid_iq_hp_t value, pid_iq_hp_t min, pid_iq_hp_t max)
{
    return MAX(min, MIN(value, max));
}

static const char *TAG = "pid_ctrl";

/*
 * One algorithm body, instantiated for every Q in PID_IQ_FORMATS.
 * The unsuffixed _iq API dispatches to the Q-format selected by GLOBAL_IQ
 * in the caller's translation unit.
 */

#define PID_IQ_BLOCK_FIELDS(_q) \
    bool enable_output_limit;                          \
    bool enable_internal_state_limit;                  \
                                                       \
    _iq##_q kp;                 \
    _iq##_q ki;                 \
    _iq##_q kd;                 \
    pid_iq_hp_t output_max;                         \
    pid_iq_hp_t output_min;                         \
    pid_iq_hp_t internal_state_max;                 \
    pid_iq_hp_t internal_state_min;                 \
                                                       \
    _iq##_q err_prev1;                                 \
    _iq##_q err_prev2;                                 \
    union {                                            \
        pid_iq_hp_t internal_state;                 \
        pid_iq_hp_t i_term;       /*!< Positional PID */  \
        pid_iq_hp_t output_prev_term; /*!< Incremental PID */ \
    }

#define PID_IQ_DEFINE(_q)                                                                        \
                                                                                                 \
    struct pid_ctrl_block_iq##_q##_t {                                                           \
        PID_IQ_BLOCK_FIELDS(_q);                                                                 \
        _iq##_q (*cal_func)(struct pid_ctrl_block_iq##_q##_t *pid,                         \
                                  _iq##_q err);                                                \
    };                                                                                           \
                                                                                                 \
    static _iq##_q pid_calculate_positional_iq##_q(                                                   \
        struct pid_ctrl_block_iq##_q##_t *pid, _iq##_q err)                                    \
    {                                                                                            \
        pid->i_term += (pid_iq_hp_t)pid->ki * err;                                              \
        /* The limited integral term contributes to the current cycle's output. */                \
        pid->i_term = pid_clamp_iq(pid->i_term, pid->internal_state_min, pid->internal_state_max); \
                                                                                                 \
        pid_iq_hp_t output_raw = (pid_iq_hp_t)pid->kp * err +                                   \
                                 pid->i_term +                                                    \
                                 (pid_iq_hp_t)pid->kd * (err - pid->err_prev1);                   \
                                                                                                 \
        pid->err_prev1 = err;                                                                    \
                                                                                                 \
        output_raw = pid_clamp_iq(output_raw, pid->output_min, pid->output_max);                  \
        return pid_hp_to_qn(output_raw, _q);                                                     \
    }                                                                                            \
                                                                                                 \
    static _iq##_q pid_calculate_incremental_iq##_q(                                                  \
        struct pid_ctrl_block_iq##_q##_t *pid, _iq##_q err)                                    \
    {                                                                                            \
        pid_iq_hp_t output_raw = (pid_iq_hp_t)pid->kp * (err - pid->err_prev1) +                 \
                                 (pid_iq_hp_t)pid->ki * err +                                     \
                                 (pid_iq_hp_t)pid->kd * (err - pid->err_prev1 -                  \
                                                         pid->err_prev1 + pid->err_prev2) +       \
                                 pid->output_prev_term;                                           \
                                                                                                \
        /* The limited output history affects the next cycle, not the current output. */           \
        pid->output_prev_term = pid_clamp_iq(output_raw, pid->internal_state_min,                  \
                                             pid->internal_state_max);                           \
                                                                                                \
        pid->err_prev2 = pid->err_prev1;                                                         \
        pid->err_prev1 = err;                                                                    \
                                                                                                \
        output_raw = pid_clamp_iq(output_raw, pid->output_min, pid->output_max);                  \
        return pid_hp_to_qn(output_raw, _q);                                                     \
    }                                                                                            \
                                                                                                 \
    esp_err_t pid_update_parameters_iq##_q(pid_ctrl_block_handle_iq##_q##_t pid,                 \
                                           const pid_ctrl_parameter_iq##_q##_t *params)          \
    {                                                                                            \
        struct pid_ctrl_block_iq##_q##_t *b = (struct pid_ctrl_block_iq##_q##_t *)pid;           \
        if (!b || !params) {                                                                     \
            return ESP_ERR_INVALID_ARG;                                                          \
        }                                                                                        \
        if (b->enable_output_limit && params->output_max < params->output_min) {                  \
            return ESP_ERR_INVALID_ARG;                                                          \
        }                                                                                        \
        if (b->enable_internal_state_limit && params->internal_state_max < params->internal_state_min) { \
            return ESP_ERR_INVALID_ARG;                                                          \
        }                                                                                        \
                                                                                                 \
        b->kp = params->kp;                                                                      \
        b->ki = params->ki;                                                                      \
        b->kd = params->kd;                                                                      \
        /* Disabling control limits does not disable QN range protection. */                     \
        /* Store limits in high precision for direct comparison during PID computation. */         \
        b->output_max = pid_qn_to_hp(b->enable_output_limit ? params->output_max : INT32_MAX, _q); \
        b->output_min = pid_qn_to_hp(b->enable_output_limit ? params->output_min : INT32_MIN, _q); \
        b->internal_state_max = pid_qn_to_hp(b->enable_internal_state_limit ? params->internal_state_max : INT32_MAX, _q); \
        b->internal_state_min = pid_qn_to_hp(b->enable_internal_state_limit ? params->internal_state_min : INT32_MIN, _q); \
                                                                                                 \
        return ESP_OK;                                                                           \
    }                                                                                            \
                                                                                                 \
    esp_err_t pid_new_control_block_iq##_q(const pid_ctrl_config_iq##_q##_t *config,             \
                                           pid_ctrl_block_handle_iq##_q##_t *ret_pid)            \
    {                                                                                            \
        esp_err_t ret = ESP_OK;                                                                  \
        struct pid_ctrl_block_iq##_q##_t *pid = NULL;                                            \
                                                                                                 \
        ESP_GOTO_ON_FALSE(config && ret_pid, ESP_ERR_INVALID_ARG, err, TAG, "invalid argument"); \
                                                                                                 \
        pid = calloc(1, sizeof(struct pid_ctrl_block_iq##_q##_t));                               \
        ESP_GOTO_ON_FALSE(pid, ESP_ERR_NO_MEM, err, TAG, "no mem for PID control block");        \
                                                                                                 \
        pid->enable_output_limit = config->flags.enable_output_limit;                            \
        pid->enable_internal_state_limit = config->flags.enable_internal_state_limit;            \
        if (config->cal_type == PID_CAL_TYPE_INCREMENTAL) {                                      \
            pid->cal_func = pid_calculate_incremental_iq##_q;                                    \
        } else if (config->cal_type == PID_CAL_TYPE_POSITIONAL) {                                \
            pid->cal_func = pid_calculate_positional_iq##_q;                                     \
        } else {                                                                                 \
            ESP_GOTO_ON_FALSE(false, ESP_ERR_INVALID_ARG, err, TAG,                               \
                            "invalid PID calculation type:%d", config->cal_type);               \
        }                                                                                        \
                                                                                                 \
        ESP_GOTO_ON_ERROR(pid_update_parameters_iq##_q(pid, &config->init_param),                \
                          err, TAG, "init PID parameters failed");                               \
        *ret_pid = pid;                                                                          \
        return ret;                                                                              \
                                                                                                 \
    err:                                                                                         \
        free(pid);                                                                               \
        return ret;                                                                              \
    }                                                                                            \
                                                                                                 \
    esp_err_t pid_delete_control_block_iq##_q(pid_ctrl_block_handle_iq##_q##_t pid)                 \
    {                                                                                            \
        ESP_RETURN_ON_FALSE(pid, ESP_ERR_INVALID_ARG, TAG, "invalid argument");                  \
        free(pid);                                                                               \
        return ESP_OK;                                                                           \
    }                                                                                            \
                                                                                                 \
    esp_err_t pid_compute_iq##_q(pid_ctrl_block_handle_iq##_q##_t pid,                           \
                                 _iq##_q err, _iq##_q *ret_result)                       \
    {                                                                                            \
        struct pid_ctrl_block_iq##_q##_t *b = (struct pid_ctrl_block_iq##_q##_t *)pid;           \
        if (!b || !ret_result) {                                                                 \
            return ESP_ERR_INVALID_ARG;                                                          \
        }                                                                                        \
                                                                                                 \
        *ret_result = b->cal_func(b, err);                                         \
        return ESP_OK;                                                                           \
    }                                                                                            \
                                                                                                 \
    esp_err_t pid_adjust_internal_state_iq##_q(pid_ctrl_block_handle_iq##_q##_t pid,            \
                                               _iq##_q delta)                                    \
    {                                                                                            \
        struct pid_ctrl_block_iq##_q##_t *b = (struct pid_ctrl_block_iq##_q##_t *)pid;           \
        if (!b) {                                                                                \
            return ESP_ERR_INVALID_ARG;                                                          \
        }                                                                                        \
                                                                                                \
        b->internal_state += pid_qn_to_hp(delta, _q);                                            \
        b->internal_state = pid_clamp_iq(b->internal_state, b->internal_state_min,               \
                                         b->internal_state_max);                                 \
        return ESP_OK;                                                                           \
    }                                                                                            \
                                                                                                \
    esp_err_t pid_reset_control_block_iq##_q(pid_ctrl_block_handle_iq##_q##_t pid)                  \
    {                                                                                            \
        struct pid_ctrl_block_iq##_q##_t *b = (struct pid_ctrl_block_iq##_q##_t *)pid;           \
        if (!b) {                                                                                \
            return ESP_ERR_INVALID_ARG;                                                          \
        }                                                                                        \
                                                                                                 \
        b->err_prev1 = 0;                                                                        \
        b->err_prev2 = 0;                                                                        \
        b->internal_state = 0;                                                                   \
        return ESP_OK;                                                                           \
    }

PID_IQ_FORMATS(PID_IQ_DEFINE)
#undef PID_IQ_DEFINE
#undef PID_IQ_BLOCK_FIELDS
