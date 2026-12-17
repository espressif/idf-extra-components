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

/* Print slave identity, mailbox support, and mailbox SM information after discovery. */
void example_diag_print_slaves_bringup_info(ecx_contextt *ctx);

/* Validate CoE SDO and mandatory OD access in PRE-OP.
   OD entries 0x1000:00 and 0x1018:02 are read through normal SDO upload. */
esp_err_t example_diag_validate_coe_sdo(ecx_contextt *ctx);

/* Print the constructed IOmap and configured process-data SM/FMMU information. */
void example_diag_print_iomap_info(ecx_contextt *ctx, uint8_t group_idx, int iomap_size);

#ifdef __cplusplus
}
#endif
