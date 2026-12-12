/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include <inttypes.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "esp_log.h"

#include "ecat_coe_example_app.h"

#define DOUT_STEP_INTERVAL_CYCLES   100U /* 100 ms. */
/* Device-specific constraints, please customize for your device according to ESI/XML specification. */
#define EV1616DP_PRODUCT_CODE      UINT32_C(0x010f0001)
#define EV1616DP_DOUT_BITS         16U
#define EV1616DP_DIN_BITS          16U

static const char *TAG = "ecat_coe_app";

typedef struct {
    uint8_t *data_out;
    uint8_t *data_in_prev;
    bool data_in_inited;
} ecat_io_app_t;

static ecx_contextt *s_ecat_ctx;
static ecat_io_app_t *s_io;

/* Helper function, can be applied to any array of bytes.
   Notes: At least one bit must be set in the data_out array. */
static void example_running_light(uint8_t *data_out, size_t size)
{
    uint8_t carry = 0;

    for (size_t i = 0; i < size; i++) {
        uint8_t next_carry = (uint8_t)(data_out[i] >> 7);
        data_out[i] = (uint8_t)((data_out[i] << 1) | carry);
        carry = next_carry;
    }

    if (carry != 0U) {
        data_out[0] = UINT8_C(0x01);
    }
}

esp_err_t example_app_init(ecx_contextt *ecat_ctx)
{
    if (ecat_ctx == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    s_io = calloc((size_t)ecat_ctx->slavecount + 1U, sizeof(*s_io)); /* Index zero reserved. */
    if (s_io == NULL) {
        return ESP_ERR_NO_MEM;
    }
    s_ecat_ctx = ecat_ctx;

    for (uint16_t slave_idx = 1; slave_idx <= (uint16_t)s_ecat_ctx->slavecount; slave_idx++) {
        ec_slavet *slave = &s_ecat_ctx->slavelist[slave_idx];
        ecat_io_app_t *io = &s_io[slave_idx];

        switch (slave->eep_id) {
        case EV1616DP_PRODUCT_CODE:
            if ((slave->outputs != NULL) &&
                    (slave->Obits == EV1616DP_DOUT_BITS) &&
                    (slave->Ostartbit == 0U)) {
                io->data_out = calloc(slave->Obytes, sizeof(uint8_t));
                if (io->data_out == NULL) {
                    return ESP_ERR_NO_MEM;
                }
                io->data_out[0] = UINT8_C(0x01);
                ESP_LOGI(TAG, "Slave %u: enabled 16-bit DOUT running light", slave_idx);
            }

            if ((slave->inputs != NULL) &&
                    (slave->Ibits == EV1616DP_DIN_BITS) &&
                    (slave->Istartbit == 0U)) {
                io->data_in_prev = calloc(slave->Ibytes, sizeof(uint8_t));
                if (io->data_in_prev == NULL) {
                    return ESP_ERR_NO_MEM;
                }
                ESP_LOGI(TAG, "Slave %u: enabled 16-bit DIN monitoring", slave_idx);
            }
            break;

        default:
            break;
        }
    }
    return ESP_OK;
}

void example_app_snapshot_inputs(uint32_t cycle)
{
    for (uint16_t slave_idx = 1; slave_idx <= (uint16_t)s_ecat_ctx->slavecount; slave_idx++) {
        ec_slavet *slave = &s_ecat_ctx->slavelist[slave_idx];
        ecat_io_app_t *io = &s_io[slave_idx];

        if (io->data_in_prev == NULL) {
            continue;
        }

        switch (slave->eep_id) {
        case EV1616DP_PRODUCT_CODE:
            if (io->data_in_inited && (memcmp(io->data_in_prev, slave->inputs, slave->Ibytes) == 0)) {
                continue;
            }

            memcpy(io->data_in_prev, slave->inputs, slave->Ibytes);
            uint16_t data_in = (uint16_t)io->data_in_prev[0] | ((uint16_t)io->data_in_prev[1] << 8);
            ESP_LOGI(TAG,
                     "Cycle %" PRIu32 ": Slave %u DIN %s: value=0x%04x",
                     cycle, slave_idx,
                     io->data_in_inited ? "changed" : "initial value",
                     (unsigned)data_in);

            io->data_in_inited = true;
            break;

        default:
            break;
        }
    }
}

void example_app_prepare_outputs(uint32_t cycle)
{
    if ((cycle % DOUT_STEP_INTERVAL_CYCLES) != 0U) {
        return;
    }

    for (uint16_t slave_idx = 1; slave_idx <= (uint16_t)s_ecat_ctx->slavecount; slave_idx++) {
        ec_slavet *slave = &s_ecat_ctx->slavelist[slave_idx];
        ecat_io_app_t *io = &s_io[slave_idx];

        if (io->data_out == NULL) {
            continue;
        }

        switch (slave->eep_id) {
        case EV1616DP_PRODUCT_CODE:
            memcpy(slave->outputs, io->data_out, slave->Obytes);
            example_running_light(io->data_out, slave->Obytes);
            break;

        default:
            break;
        }
    }
}
