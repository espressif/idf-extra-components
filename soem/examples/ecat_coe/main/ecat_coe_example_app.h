/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#pragma once

#include <stdint.h>

#include "esp_err.h"
#include "esp_soem.h"

#ifdef __cplusplus
extern "C" {
#endif

esp_err_t example_app_init(ecx_contextt *context);

void example_app_snapshot_inputs(uint32_t cycle);

void example_app_prepare_outputs(uint32_t cycle);

#ifdef __cplusplus
}
#endif
