/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#pragma once

#include <stdint.h>
#include <stddef.h>

#include "esp_err.h"
#include "esp_soem.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    EXAMPLE_PDO_OUT_MODE_AUTO,
    EXAMPLE_PDO_OUT_MODE_MANUAL,
} example_pdo_out_mode_t;

esp_err_t example_app_init(ecx_contextt *context);

void example_app_snapshot_inputs(uint32_t cycle);

void example_app_prepare_outputs(uint32_t cycle);

esp_err_t example_app_request_pdo_output(uint16_t slave_idx, example_pdo_out_mode_t mode,
                                         const uint8_t *data, size_t data_size);

esp_err_t example_app_get_pdo_input_snapshot(uint16_t slave_idx, uint32_t *cycle,
                                             uint8_t *data, size_t data_size);

esp_err_t example_app_start_console(void);

#ifdef __cplusplus
}
#endif
