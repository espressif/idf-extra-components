/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#pragma once

#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"
#include "esp_soem.h"
#include "sdkconfig.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Initialize the SOEM application layer after IOmap configuration and before starting the PDO task. */
esp_err_t example_app_init(ecx_contextt *ctx);

/* Handle PDO inputs from the RT task.
   Notes:
   - In built-in mode, this is the user application input call point.
   - In interactive mode, it publishes PDO input snapshots for NRT clients such as Console. */
void example_app_handle_inputs(uint32_t cycle);

/* Handle PDO outputs from the RT task.
    Notes:
    - In built-in mode, this is the user application output call point.
    - In interactive mode, it applies at most one pending NRT output request. */
void example_app_handle_outputs(uint32_t cycle);

/* PDO Bridge API declarations */
#ifdef CONFIG_EXAMPLE_DEVICE_CONTROL_MODE_INTERACTIVE
/* Publish all supported PDO input snapshots from the RT task.
   Notes:
   - This function is non-blocking.
   - If the snapshot mutex is busy, the entire publication is skipped until the next PDO cycle. */
void example_app_publish_pdo_input_snapshots(uint32_t cycle);

/* Fetch one slave's latest consistent PDO input snapshot from NRT code.
   Notes:
   - This function may wait for the snapshot mutex, while the RT publisher never waits.
   - data_size must equal the slave's mapped PDO input size.
   - ESP_ERR_INVALID_STATE is returned before the first valid snapshot is published. */
esp_err_t example_app_fetch_pdo_input_snapshot(uint16_t slave_idx, uint32_t *cycle, uint8_t *data, size_t data_size);

/* Submit one slave's raw PDO output request from NRT code.
   Notes:
   - The request data is copied before this function returns.
   - data_size must equal the slave's mapped PDO output size.
   - The request is submitted without directly accessing the IOmap.
   - This example assumes a single NRT producer for the MessageBuffer. */
esp_err_t example_app_submit_pdo_output_request(uint16_t slave_idx, const uint8_t *data, size_t data_size);

/* Apply at most one pending PDO output request from the RT task.
   Notes:
   - This function is non-blocking.
   - Call it before the next process-data transmission. */
void example_app_apply_pdo_output_request(void);
#endif

#ifdef __cplusplus
}
#endif
