/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/message_buffer.h"
#include "freertos/semphr.h"
#include "esp_log.h"
#include "esp_check.h"
#include "sdkconfig.h"

#include "ecat_coe_example_app.h"

/* User application layer above SOEM.
   Notes:
   - The PDO RT task exclusively owns the process-data IOmap.
   - Built-in mode directly executes product-specific field-device control logic.
   - Interactive mode connects NRT clients through the RT/NRT PDO bridge. */
static const char *TAG = "ecat_coe_app";
static ecx_contextt *s_ecat_ctx;

static esp_err_t init(void);
static void handle_in(uint32_t cycle);
static void handle_out(uint32_t cycle);

esp_err_t example_app_init(ecx_contextt *ctx)
{
    ESP_LOGI(TAG, "Initializing SOEM application layer...");
    s_ecat_ctx = ctx;
    return init();
}

void example_app_handle_inputs(uint32_t cycle)
{
    handle_in(cycle);
}

void example_app_handle_outputs(uint32_t cycle)
{
    handle_out(cycle);
}

#if defined(CONFIG_EXAMPLE_DEVICE_CONTROL_MODE_BUILT_IN)
#define EV1616DP_PRODUCT_CODE           UINT32_C(0x010f0001)
#define EV1616DP_CHASE_STEP_CYCLES      100U

/* EV1616DP-specific application state used by this example.
   Notes:
   - The demonstration relies on the EV1616DP default byte-aligned 16-DI/16-DO PDO mapping.
   - This is not a generic EtherCAT device abstraction. Users should adapt it to their device topology
     and required functions, or introduce their own common device abstraction when appropriate. */
typedef struct {
    uint32_t chase_last_cycle;
    uint8_t chase_pattern;
    uint8_t input_ch1to8;
    bool chase_started;
} ev1616dp_t;

static ev1616dp_t *s_ev1616dp;

/* Circularly shift a caller-initialized chase-light pattern left by one bit.
   Notes:
   - The highest bit wraps to bit zero.
   - A zero-filled pattern remains zero. */
static void advance_chase_light(uint8_t *data, size_t size)
{
    uint8_t carry_prev = 0;

    for (size_t i = 0; i < size; i++) {
        uint8_t carry = (uint8_t)(data[i] >> 7);
        data[i] = (uint8_t)((data[i] << 1) | carry_prev);
        carry_prev = carry;
    }

    if (carry_prev != 0U) {
        data[0] |= carry_prev;
    }
}

static esp_err_t init(void)
{
    ESP_LOGI(TAG, "Device control mode: built-in (RT/NRT PDO bridge disabled)");

    s_ev1616dp = calloc((size_t)s_ecat_ctx->slavecount + 1U, sizeof(*s_ev1616dp)); /* Index zero reserved. */
    ESP_RETURN_ON_FALSE(s_ev1616dp, ESP_ERR_NO_MEM, TAG, "no memory");

    for (uint16_t slave_idx = 1; slave_idx <= (uint16_t)s_ecat_ctx->slavecount; slave_idx++) {
        const ec_slavet *slave = &s_ecat_ctx->slavelist[slave_idx];

        if (slave->eep_id == EV1616DP_PRODUCT_CODE) {
            ev1616dp_t *device = &s_ev1616dp[slave_idx];
            device->chase_pattern = UINT8_C(0x01);
            ESP_LOGI(TAG,
                     "Slave %u: EV1616DP built-in control enabled: "
                     "DO1-DO8 chase light mirrored to DO9-DO16 via DI1-DI8 external loopback",
                     (unsigned)slave_idx);
        }
    }

    return ESP_OK;
}

static void handle_in(uint32_t cycle)
{
    (void)cycle;
    for (uint16_t slave_idx = 1; slave_idx <= (uint16_t)s_ecat_ctx->slavecount; slave_idx++) {
        const ec_slavet *slave = &s_ecat_ctx->slavelist[slave_idx];

        if (slave->eep_id == EV1616DP_PRODUCT_CODE) {
            ev1616dp_t *device = &s_ev1616dp[slave_idx];
            device->input_ch1to8 = slave->inputs[0];
        }
    }
}

static void handle_out(uint32_t cycle)
{
    for (uint16_t slave_idx = 1; slave_idx <= (uint16_t)s_ecat_ctx->slavecount; slave_idx++) {
        ec_slavet *slave = &s_ecat_ctx->slavelist[slave_idx];

        if (slave->eep_id == EV1616DP_PRODUCT_CODE) {
            ev1616dp_t *device = &s_ev1616dp[slave_idx];

            if (!device->chase_started) {
                device->chase_started = true;
                device->chase_last_cycle = cycle;
            } else if ((uint32_t)(cycle - device->chase_last_cycle) >= EV1616DP_CHASE_STEP_CYCLES) {
                advance_chase_light(&device->chase_pattern, sizeof(device->chase_pattern));
                device->chase_last_cycle = cycle;
            }

            slave->outputs[0] = device->chase_pattern;
            slave->outputs[1] = device->input_ch1to8;
        }
    }
}

#elif defined(CONFIG_EXAMPLE_DEVICE_CONTROL_MODE_INTERACTIVE)
/* NRT-to-RT raw PDO output request. */
typedef struct {
    uint16_t slave_idx;
    uint8_t data[];
} pdo_output_request_t;

/* Per-slave RT-to-NRT PDO input snapshot. */
typedef struct {
    uint8_t *data;
    uint32_t cycle;
    bool valid;
} pdo_input_snapshot_t;

static pdo_input_snapshot_t *s_pdo_input_snapshots;
static SemaphoreHandle_t s_pdo_input_mutex;

static pdo_output_request_t *s_pdo_output_request_buf;
static size_t s_pdo_output_request_buf_size;
static MessageBufferHandle_t s_pdo_output_message_buffer;

static esp_err_t init(void)
{
    ESP_LOGI(TAG, "Device control mode: interactive (RT/NRT PDO bridge enabled)");
    s_pdo_input_snapshots = calloc((size_t)s_ecat_ctx->slavecount + 1U, sizeof(*s_pdo_input_snapshots)); /* Index zero reserved. */
    ESP_RETURN_ON_FALSE(s_pdo_input_snapshots, ESP_ERR_NO_MEM, TAG, "no memory");

    s_pdo_input_mutex = xSemaphoreCreateMutex();
    ESP_RETURN_ON_FALSE(s_pdo_input_mutex, ESP_ERR_NO_MEM, TAG, "no memory");

    size_t max_output_bytes = 0;

    for (uint16_t slave_idx = 1; slave_idx <= (uint16_t)s_ecat_ctx->slavecount; slave_idx++) {
        const ec_slavet *slave = &s_ecat_ctx->slavelist[slave_idx];
        pdo_input_snapshot_t *snapshot = &s_pdo_input_snapshots[slave_idx];

        if ((slave->inputs != NULL) && (slave->Ibytes > 0U) && (slave->Istartbit == 0U)) {
            snapshot->data = calloc(slave->Ibytes, sizeof(uint8_t));
            ESP_RETURN_ON_FALSE(snapshot->data, ESP_ERR_NO_MEM, TAG, "no memory");
            ESP_LOGI(TAG, "Slave %u: enabled %u-bit PDO input bridge", (unsigned)slave_idx, (unsigned)slave->Ibits);
        }

        if ((slave->outputs != NULL) && (slave->Obytes > 0U) && (slave->Ostartbit == 0U)) {
            if ((size_t)slave->Obytes > max_output_bytes) {
                max_output_bytes = (size_t)slave->Obytes;
            }
            ESP_LOGI(TAG, "Slave %u: enabled %u-bit PDO output bridge", (unsigned)slave_idx, (unsigned)slave->Obits);
        }
    }

    if (max_output_bytes > 0U) {
        /* Since sizeof() omits flexible array data[], calculate the maximum possible message size explicitly. */
        s_pdo_output_request_buf_size = sizeof(*s_pdo_output_request_buf) + max_output_bytes;
        s_pdo_output_request_buf = malloc(s_pdo_output_request_buf_size); /* Memory for PDO thread to collect request. */
        ESP_RETURN_ON_FALSE(s_pdo_output_request_buf, ESP_ERR_NO_MEM, TAG, "no memory");

        size_t message_buffer_size = s_pdo_output_request_buf_size + sizeof(size_t); /* MessageBuffer stores an internal size_t length before each message. */
        s_pdo_output_message_buffer = xMessageBufferCreate(message_buffer_size);
        ESP_RETURN_ON_FALSE(s_pdo_output_message_buffer, ESP_ERR_NO_MEM, TAG, "no memory");
    }

    return ESP_OK;
}

static void handle_in(uint32_t cycle)
{
    example_app_publish_pdo_input_snapshots(cycle);
}
static void handle_out(uint32_t cycle)
{
    (void)cycle;
    example_app_apply_pdo_output_request();
}

void example_app_publish_pdo_input_snapshots(uint32_t cycle)
{
    if (xSemaphoreTake(s_pdo_input_mutex, 0) != pdTRUE) {
        return;
    }
    for (uint16_t slave_idx = 1; slave_idx <= (uint16_t)s_ecat_ctx->slavecount; slave_idx++) {
        const ec_slavet *slave = &s_ecat_ctx->slavelist[slave_idx];
        pdo_input_snapshot_t *snapshot = &s_pdo_input_snapshots[slave_idx];

        if (snapshot->data == NULL) {
            continue;
        }

        memcpy(snapshot->data, slave->inputs, slave->Ibytes);
        snapshot->cycle = cycle;
        snapshot->valid = true;
    }
    xSemaphoreGive(s_pdo_input_mutex);
}

esp_err_t example_app_fetch_pdo_input_snapshot(uint16_t slave_idx, uint32_t *cycle, uint8_t *data, size_t data_size)
{
    if ((slave_idx == 0U) || (slave_idx > (uint16_t)s_ecat_ctx->slavecount)) {
        return ESP_ERR_INVALID_ARG;
    }

    const ec_slavet *slave = &s_ecat_ctx->slavelist[slave_idx];
    const pdo_input_snapshot_t *snapshot = &s_pdo_input_snapshots[slave_idx];
    if (snapshot->data == NULL) {
        return ESP_ERR_NOT_SUPPORTED;
    }
    if (data_size != (size_t)slave->Ibytes) {
        return ESP_ERR_INVALID_SIZE;
    }

    if (xSemaphoreTake(s_pdo_input_mutex, portMAX_DELAY) != pdTRUE) {
        return ESP_ERR_TIMEOUT;
    }
    esp_err_t err = ESP_ERR_INVALID_STATE;
    if (snapshot->valid) {
        memcpy(data, snapshot->data, data_size);
        *cycle = snapshot->cycle;
        err = ESP_OK;
    }
    xSemaphoreGive(s_pdo_input_mutex);
    return err;
}

esp_err_t example_app_submit_pdo_output_request(uint16_t slave_idx, const uint8_t *data, size_t data_size)
{
    if (data == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    if ((slave_idx == 0U) || (slave_idx > (uint16_t)s_ecat_ctx->slavecount)) {
        return ESP_ERR_INVALID_ARG;
    }

    const ec_slavet *slave = &s_ecat_ctx->slavelist[slave_idx];
    if ((slave->outputs == NULL) || (slave->Obytes == 0U) || (slave->Ostartbit != 0U)) {
        return ESP_ERR_NOT_SUPPORTED;
    }
    if (data_size != (size_t)slave->Obytes) {
        return ESP_ERR_INVALID_SIZE;
    }

    size_t request_size = sizeof(pdo_output_request_t) + data_size;
    pdo_output_request_t *request = malloc(request_size);
    if (request == NULL) {
        return ESP_ERR_NO_MEM;
    }

    request->slave_idx = slave_idx;
    memcpy(request->data, data, data_size);

    size_t sent_size = xMessageBufferSend(s_pdo_output_message_buffer, request, request_size, 0);
    free(request);

    return sent_size == request_size ? ESP_OK : ESP_ERR_TIMEOUT;
}

void example_app_apply_pdo_output_request(void)
{
    if (s_pdo_output_message_buffer == NULL) {
        return;
    }

    size_t request_size = xMessageBufferReceive(
                              s_pdo_output_message_buffer, s_pdo_output_request_buf, s_pdo_output_request_buf_size, 0);
    if (request_size < sizeof(*s_pdo_output_request_buf)) {
        return;
    }
    size_t data_size = request_size - sizeof(*s_pdo_output_request_buf);

    uint16_t slave_idx = s_pdo_output_request_buf->slave_idx;
    if ((slave_idx == 0U) || (slave_idx > (uint16_t)s_ecat_ctx->slavecount)) {
        return;
    }

    ec_slavet *slave = &s_ecat_ctx->slavelist[slave_idx];
    if ((slave->outputs == NULL) || (slave->Ostartbit != 0U) || (data_size != (size_t)slave->Obytes)) {
        return;
    }

    memcpy(slave->outputs, s_pdo_output_request_buf->data, data_size);
}
#else
#error "A device control mode must be selected"
#endif
