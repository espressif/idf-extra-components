/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#pragma once

#include "esp_err.h"
#include "esp_soem.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Register the EtherCAT commands and start the Console REPL. */
esp_err_t example_console_start(ecx_contextt *ctx);

#ifdef __cplusplus
}
#endif