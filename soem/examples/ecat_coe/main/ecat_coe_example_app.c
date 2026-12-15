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
#include <ctype.h>
#include <stdio.h>

#include "freertos/FreeRTOS.h"
#include "freertos/message_buffer.h"
#include "freertos/semphr.h"
#include "argtable3/argtable3.h"
#include "esp_log.h"
#include "esp_console.h"

#include "ecat_coe_example_app.h"

#define DOUT_STEP_INTERVAL_CYCLES   100U /* 100 ms. */
/* Device-specific constraints, please customize for your device according to ESI/XML specification. */
#define EV1616DP_PRODUCT_CODE       UINT32_C(0x010f0001)
#define EV1616DP_DOUT_BITS          16U
#define EV1616DP_DIN_BITS           16U
/* Limit Console-triggered SDO reads to bound dynamic memory use. */
#define SDO_READ_MAX_BYTES          256U

static const char *TAG = "ecat_coe_app";

typedef struct {
    uint16_t slave_idx;
    example_pdo_out_mode_t mode;
    uint32_t data_size;
    uint8_t data[];
} example_pdo_out_req_t;

typedef struct {
    uint8_t *data_out;
    example_pdo_out_mode_t pdo_out_mode;
    uint32_t cycle;
    uint8_t *data_in_snap;
    bool data_in_valid;
} example_io_app_t;

static ecx_contextt *s_ecat_ctx;
static example_io_app_t *s_io;

static MessageBufferHandle_t s_pdo_out_msg_buf;
static example_pdo_out_req_t *s_pdo_out_req;
static size_t s_pdo_out_req_size;
static esp_console_repl_t *s_repl;
static SemaphoreHandle_t s_pdo_in_mutex;
static struct {
    struct arg_int *slave;
    struct arg_str *mode;
    struct arg_str *data;
    struct arg_end *end;
} s_pdo_out_args;
static struct {
    struct arg_int *slave;
    struct arg_int *index;
    struct arg_int *subindex;
    struct arg_int *size;
    struct arg_end *end;
} s_sdo_read_args;
static struct {
    struct arg_int *slave;
    struct arg_end *end;
} s_pdo_in_args;

/* Helper. Circularly shift a caller-initialized chase-light pattern in any byte size left by one bit.
   The MSB of the last byte wraps to bit 0 of the first byte. A zero-filled pattern remains zero. */
static void example_advance_chase_light(uint8_t *data, size_t size)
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

esp_err_t example_app_init(ecx_contextt *ecat_ctx)
{
    if (ecat_ctx == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    s_io = calloc((size_t)ecat_ctx->slavecount + 1U, sizeof(*s_io)); /* Index zero reserved. */
    if (s_io == NULL) {
        return ESP_ERR_NO_MEM;
    }
    s_pdo_in_mutex = xSemaphoreCreateMutex();
    if (s_pdo_in_mutex == NULL) {
        return ESP_ERR_NO_MEM;
    }
    s_ecat_ctx = ecat_ctx;
    size_t max_pdo_out_bytes = 0;

    for (uint16_t slave_idx = 1; slave_idx <= (uint16_t)s_ecat_ctx->slavecount; slave_idx++) {
        ec_slavet *slave = &s_ecat_ctx->slavelist[slave_idx];
        example_io_app_t *io = &s_io[slave_idx];

        switch (slave->eep_id) {
        case EV1616DP_PRODUCT_CODE:
            if ((slave->outputs != NULL) && (slave->Obits == EV1616DP_DOUT_BITS) && (slave->Ostartbit == 0U)) {
                io->data_out = calloc(slave->Obytes, sizeof(uint8_t));
                if (io->data_out == NULL) {
                    return ESP_ERR_NO_MEM;
                }
                if ((size_t)slave->Obytes > max_pdo_out_bytes) {
                    max_pdo_out_bytes = (size_t)slave->Obytes;
                }
                io->data_out[0] = UINT8_C(0x55);
                io->pdo_out_mode = EXAMPLE_PDO_OUT_MODE_AUTO;
                ESP_LOGI(TAG, "Slave %u: enabled 16-bit DOUT chase light", slave_idx);
            }

            if ((slave->inputs != NULL) && (slave->Ibits == EV1616DP_DIN_BITS) && (slave->Istartbit == 0U)) {
                io->data_in_snap = calloc(slave->Ibytes, sizeof(uint8_t));
                if (io->data_in_snap == NULL) {
                    return ESP_ERR_NO_MEM;
                }
                ESP_LOGI(TAG, "Slave %u: enabled 16-bit DIN monitoring", slave_idx);
            }
            break;

        default:
            break;
        }
    }

    if (max_pdo_out_bytes > 0U) {
        /* Since sizeof() omits flexible array data[], calculate the maximum possible message size explicitly.
           MessageBuffer stores an internal size_t length before each message.
           Keep enough capacity for one maximum-sized PDO output request message. */
        s_pdo_out_req_size = sizeof(*s_pdo_out_req) + max_pdo_out_bytes;
        s_pdo_out_req = malloc(s_pdo_out_req_size); /* Memory for PDO thread to collect request. */
        if (s_pdo_out_req == NULL) {
            return ESP_ERR_NO_MEM;
        }
        size_t msg_buf_size = s_pdo_out_req_size + sizeof(size_t);
        s_pdo_out_msg_buf = xMessageBufferCreate(msg_buf_size);
        if (s_pdo_out_msg_buf == NULL) {
            return ESP_ERR_NO_MEM;
        }
    }

    return ESP_OK;
}

void example_app_snapshot_inputs(uint32_t cycle)
{
    for (uint16_t slave_idx = 1; slave_idx <= (uint16_t)s_ecat_ctx->slavecount; slave_idx++) {
        ec_slavet *slave = &s_ecat_ctx->slavelist[slave_idx];
        example_io_app_t *io = &s_io[slave_idx];

        if (io->data_in_snap == NULL) {
            continue;
        }

        switch (slave->eep_id) {
        case EV1616DP_PRODUCT_CODE:
            if (io->data_in_valid && (memcmp(io->data_in_snap, slave->inputs, slave->Ibytes) == 0)) {
                break;
            }

            /* Defensive RT/NRT data-sharing pattern: use a non-blocking try-lock.
               If the mutex is busy, skip immediately rather than blocking the RT task.
               Never block the PDO task. If Console is copying the snapshot, retry the update on the next PDO cycle. */
            if (xSemaphoreTake(s_pdo_in_mutex, 0) != pdTRUE) {
                break;
            }
            bool uninit = !io->data_in_valid;
            memcpy(io->data_in_snap, slave->inputs, slave->Ibytes);
            io->cycle = cycle;
            io->data_in_valid = true;
            uint16_t data_in = (uint16_t)io->data_in_snap[0] | ((uint16_t)io->data_in_snap[1] << 8);
            xSemaphoreGive(s_pdo_in_mutex);

            ESP_LOGD(TAG, "Cycle %" PRIu32 ": Slave %u DIN %s: value=0x%04x",
                     cycle, slave_idx, uninit ? "initial value" : "changed", (unsigned)data_in);
            break;

        default:
            break;
        }
    }
}

esp_err_t example_app_get_pdo_input_snapshot(uint16_t slave_idx, uint32_t *cycle,
                                             uint8_t *data, size_t data_size)
{
    if ((data == NULL) || (cycle == NULL)) {
        return ESP_ERR_INVALID_ARG;
    }
    if ((s_ecat_ctx == NULL) || (s_pdo_in_mutex == NULL)) {
        return ESP_ERR_INVALID_STATE;
    }
    if ((slave_idx == 0U) || (slave_idx > (uint16_t)s_ecat_ctx->slavecount)) {
        return ESP_ERR_INVALID_ARG;
    }

    const ec_slavet *slave = &s_ecat_ctx->slavelist[slave_idx];
    example_io_app_t *io = &s_io[slave_idx];
    if (io->data_in_snap == NULL) {
        return ESP_ERR_NOT_SUPPORTED;
    }
    if (data_size != (size_t)slave->Ibytes) {
        return ESP_ERR_INVALID_SIZE;
    }

    /* This is an NRT caller. It may wait, while the PDO task always uses
       a zero-timeout try-lock and therefore never waits for Console. */
    if (xSemaphoreTake(s_pdo_in_mutex, portMAX_DELAY) != pdTRUE) {
        return ESP_ERR_TIMEOUT;
    }
    esp_err_t err = ESP_ERR_INVALID_STATE;
    if (io->data_in_valid) {
        memcpy(data, io->data_in_snap, data_size);
        *cycle = io->cycle;
        err = ESP_OK;
    }
    xSemaphoreGive(s_pdo_in_mutex);
    return err;
}

esp_err_t example_app_request_pdo_output(uint16_t slave_idx, example_pdo_out_mode_t mode,
                                         const uint8_t *data, size_t data_size)
{
    if ((s_ecat_ctx == NULL) || (s_pdo_out_msg_buf == NULL)) {
        return ESP_ERR_INVALID_STATE;
    }

    if ((slave_idx == 0U) || (slave_idx > (uint16_t)s_ecat_ctx->slavecount)) {
        return ESP_ERR_INVALID_ARG;
    }

    ec_slavet *slave = &s_ecat_ctx->slavelist[slave_idx];
    example_io_app_t *io = &s_io[slave_idx];

    if (io->data_out == NULL) {
        return ESP_ERR_NOT_SUPPORTED;
    }

    switch (mode) {
    case EXAMPLE_PDO_OUT_MODE_MANUAL:
        if (data == NULL) {
            return ESP_ERR_INVALID_ARG;
        }
        if (data_size != (size_t)slave->Obytes) {
            return ESP_ERR_INVALID_SIZE;
        }
        break;

    case EXAMPLE_PDO_OUT_MODE_AUTO:
        if ((data != NULL) || (data_size != 0U)) {
            return ESP_ERR_INVALID_ARG;
        }
        break;

    default:
        return ESP_ERR_INVALID_ARG;
    }

    size_t req_size = sizeof(example_pdo_out_req_t) + data_size;
    example_pdo_out_req_t *req = malloc(req_size);
    if (req == NULL) {
        return ESP_ERR_NO_MEM;
    }

    req->slave_idx = slave_idx;
    req->mode = mode;
    req->data_size = data_size;

    if (data_size > 0U) {
        memcpy(req->data, data, data_size);
    }

    size_t sent_size = xMessageBufferSend(s_pdo_out_msg_buf, req, req_size, 0);
    free(req);

    return sent_size == req_size ? ESP_OK : ESP_ERR_TIMEOUT;
}

/* Non-blocking function to apply PDO output request. */
static void example_apply_pdo_out_request(void)
{
    if (s_pdo_out_msg_buf == NULL) {
        return;
    }

    size_t req_size = xMessageBufferReceive(s_pdo_out_msg_buf, s_pdo_out_req, s_pdo_out_req_size, 0);
    if (req_size == 0U) {
        return;
    }

    if (req_size < sizeof(*s_pdo_out_req)) {
        ESP_LOGE(TAG, "Invalid PDO output request size: %zu", req_size);
        return;
    }

    size_t data_size = req_size - sizeof(*s_pdo_out_req);
    if (data_size != (size_t)s_pdo_out_req->data_size) {
        ESP_LOGE(TAG, "Inconsistent PDO output request data size");
        return;
    }

    uint16_t slave_idx = s_pdo_out_req->slave_idx;
    if ((slave_idx == 0U) || (slave_idx > (uint16_t)s_ecat_ctx->slavecount)) {
        ESP_LOGE(TAG, "Invalid PDO output slave index: %u", slave_idx);
        return;
    }

    ec_slavet *slave = &s_ecat_ctx->slavelist[slave_idx];
    example_io_app_t *io = &s_io[slave_idx];

    if (io->data_out == NULL) {
        ESP_LOGE(TAG, "Slave %u has no supported PDO output application", slave_idx);
        return;
    }

    switch (s_pdo_out_req->mode) {
    case EXAMPLE_PDO_OUT_MODE_MANUAL:
        if (data_size != (size_t)slave->Obytes) {
            ESP_LOGE(TAG, "Slave %u PDO output requires %u bytes, got %zu",
                     slave_idx, slave->Obytes, data_size);
            return;
        }

        memcpy(io->data_out, s_pdo_out_req->data, data_size);
        io->pdo_out_mode = EXAMPLE_PDO_OUT_MODE_MANUAL;
        break;

    case EXAMPLE_PDO_OUT_MODE_AUTO:
        if (data_size != 0U) {
            ESP_LOGE(TAG, "AUTO mode must not contain output data");
            return;
        }

        memset(io->data_out, 0, slave->Obytes);
        io->data_out[0] = UINT8_C(0x55);
        io->pdo_out_mode = EXAMPLE_PDO_OUT_MODE_AUTO;
        break;

    default:
        ESP_LOGE(TAG, "Invalid PDO output mode");
        break;
    }
}

void example_app_prepare_outputs(uint32_t cycle)
{
    example_apply_pdo_out_request();

    for (uint16_t slave_idx = 1; slave_idx <= (uint16_t)s_ecat_ctx->slavecount; slave_idx++) {
        ec_slavet *slave = &s_ecat_ctx->slavelist[slave_idx];
        example_io_app_t *io = &s_io[slave_idx];

        if (io->data_out == NULL) {
            continue;
        }

        switch (slave->eep_id) {
        case EV1616DP_PRODUCT_CODE: {
            if (io->pdo_out_mode == EXAMPLE_PDO_OUT_MODE_AUTO) {
                if ((cycle % DOUT_STEP_INTERVAL_CYCLES) != 0U) {
                    break;
                }
                memcpy(slave->outputs, io->data_out, slave->Obytes);
                example_advance_chase_light(io->data_out, slave->Obytes);
                break;
            } else if (io->pdo_out_mode == EXAMPLE_PDO_OUT_MODE_MANUAL) {
                memcpy(slave->outputs, io->data_out, slave->Obytes);
                break;
            }
        }

        default:
            break;
        }
    }
}

static esp_err_t example_parse_hex_bytes(const char *text, uint8_t **out_data, size_t *out_size)
{
    if ((text == NULL) ||
            (text[0] != '0') ||
            ((text[1] != 'x') && (text[1] != 'X'))) {
        return ESP_ERR_INVALID_ARG;
    }

    const char *hex = text + 2;
    size_t hex_len = strlen(hex);
    if ((hex_len == 0U) || ((hex_len % 2U) != 0U)) {
        return ESP_ERR_INVALID_ARG;
    }

    for (size_t i = 0; i < hex_len; i++) {
        if (!isxdigit((unsigned char)hex[i])) {
            return ESP_ERR_INVALID_ARG;
        }
    }

    size_t data_size = hex_len / 2U;
    uint8_t *data = malloc(data_size);
    if (data == NULL) {
        return ESP_ERR_NO_MEM;
    }

    for (size_t i = 0; i < data_size; i++) {
        char byte_text[3] = {
            hex[i * 2U],
            hex[i * 2U + 1U],
            '\0',
        };
        data[i] = (uint8_t)strtoul(byte_text, NULL, 16);
    }

    *out_data = data;
    *out_size = data_size;
    return ESP_OK;
}

static int example_pdo_out_command(int argc, char **argv)
{
    int errors = arg_parse(argc, argv, (void **)&s_pdo_out_args);
    if (errors != 0) {
        arg_print_errors(stderr, s_pdo_out_args.end, argv[0]);
        return 1;
    }

    int slave_arg = s_pdo_out_args.slave->ival[0];
    if ((slave_arg <= 0) || (slave_arg > s_ecat_ctx->slavecount)) {
        printf("Error: slave index must be between 1 and %u\n",
               (unsigned)s_ecat_ctx->slavecount);
        return 1;
    }

    uint16_t slave_idx = (uint16_t)slave_arg;
    const char *mode = s_pdo_out_args.mode->sval[0];
    uint8_t *data = NULL;
    size_t data_size = 0;
    example_pdo_out_mode_t pdo_out_mode;

    if (strcmp(mode, "manual") == 0) {
        if (s_pdo_out_args.data->count == 0) {
            printf("Error: MANUAL mode requires --data\n");
            return 1;
        }
        esp_err_t err = example_parse_hex_bytes(s_pdo_out_args.data->sval[0], &data, &data_size);
        if (err == ESP_ERR_NO_MEM) {
            printf("Error: not enough memory to parse --data\n");
            return 1;
        }
        if (err != ESP_OK) {
            printf("Error: --data must use a 0x prefix followed by a non-empty, even number of hexadecimal digits\n");
            return 1;
        }
        pdo_out_mode = EXAMPLE_PDO_OUT_MODE_MANUAL;
    } else if (strcmp(mode, "auto") == 0) {
        if (s_pdo_out_args.data->count != 0) {
            printf("Error: AUTO mode does not accept --data\n");
            return 1;
        }
        pdo_out_mode = EXAMPLE_PDO_OUT_MODE_AUTO;
    } else {
        printf("Error: --mode must be auto or manual\n");
        return 1;
    }

    esp_err_t err = example_app_request_pdo_output(slave_idx, pdo_out_mode, data, data_size);
    free(data);
    if (err == ESP_ERR_INVALID_SIZE) {
        printf("Error: slave %u requires exactly %u PDO output bytes\n",
               (unsigned)slave_idx, (unsigned)s_ecat_ctx->slavelist[slave_idx].Obytes);
        return 1;
    }
    if (err == ESP_ERR_NOT_SUPPORTED) {
        printf("Error: slave %u has no supported PDO output application\n", slave_idx);
        return 1;
    }
    if (err == ESP_ERR_TIMEOUT) {
        printf("Error: PDO output request queue is busy; retry the command\n");
        return 1;
    }
    if (err != ESP_OK) {
        printf("Error: failed to queue PDO output request: %s\n", esp_err_to_name(err));
        return 1;
    }

    printf("PDO output request queued: slave=%u, mode=%s\n", slave_idx, mode);
    return 0;
}

static esp_err_t example_register_pdo_out_command(void)
{
    s_pdo_out_args.slave =
        arg_int1(NULL, "slave", "<index>", "EtherCAT slave index");
    s_pdo_out_args.mode =
        arg_str1(NULL, "mode", "<auto|manual>", "PDO output mode");
    s_pdo_out_args.data =
        arg_str0(NULL, "data", "<0xhex-bytes>", "Raw PDO output bytes in increasing IOmap offset order for MANUAL mode");
    s_pdo_out_args.end = arg_end(3);

    if (arg_nullcheck((void **)&s_pdo_out_args) != 0) {
        return ESP_ERR_NO_MEM;
    }

    const esp_console_cmd_t command = {
        .command = "pdo-out",
        .help = "Control a slave's raw PDO output data",
        .hint = NULL,
        .func = example_pdo_out_command,
        .argtable = &s_pdo_out_args,
    };

    return esp_console_cmd_register(&command);
}

static int example_sdo_read_command(int argc, char **argv)
{
    int errors = arg_parse(argc, argv, (void **)&s_sdo_read_args);
    if (errors != 0) {
        arg_print_errors(stderr, s_sdo_read_args.end, argv[0]);
        return 1;
    }

    int slave_arg = s_sdo_read_args.slave->ival[0];
    int index_arg = s_sdo_read_args.index->ival[0];
    int subindex_arg = s_sdo_read_args.subindex->ival[0];
    int size_arg = s_sdo_read_args.size->ival[0];

    if ((slave_arg <= 0) || (slave_arg > s_ecat_ctx->slavecount)) {
        printf("Error: slave index must be between 1 and %u\n", (unsigned)s_ecat_ctx->slavecount);
        return 1;
    }
    if ((index_arg < 0) || (index_arg > UINT16_MAX)) {
        printf("Error: SDO index must be between 0x0000 and 0xffff\n");
        return 1;
    }
    if ((subindex_arg < 0) || (subindex_arg > UINT8_MAX)) {
        printf("Error: SDO subindex must be between 0x00 and 0xff\n");
        return 1;
    }
    if ((size_arg <= 0) || (size_arg > (int)SDO_READ_MAX_BYTES)) {
        printf("Error: SDO size must be between 1 and %u bytes\n",
               SDO_READ_MAX_BYTES);
        return 1;
    }

    uint16_t slave_idx = (uint16_t)slave_arg;
    uint16_t index = (uint16_t)index_arg;
    uint8_t subindex = (uint8_t)subindex_arg;
    const ec_slavet *slave = &s_ecat_ctx->slavelist[slave_idx];

    if (!(slave->mbx_proto & ECT_MBXPROT_COE) || !(slave->CoEdetails & ECT_COEDET_SDO)) {
        printf("Error: slave %u does not advertise CoE SDO support\n", (unsigned)slave_idx);
        return 1;
    }

    uint8_t *data = calloc((size_t)size_arg, sizeof(uint8_t));
    if (data == NULL) {
        printf("Error: not enough memory for SDO read buffer\n");
        return 1;
    }

    int size_ret = size_arg;
    int wkc = ecx_SDOread(s_ecat_ctx, slave_idx, index, subindex,
                          FALSE, &size_ret, data, EC_TIMEOUTRXM);
    if (wkc <= 0) {
        printf("Error: SDO 0x%04x:%02x read failed, WKC=%d\n", (unsigned)index, (unsigned)subindex, wkc);

        while (s_ecat_ctx->ecaterror) {
            const char *error = ecx_elist2string(s_ecat_ctx);
            if (error[0] == '\0') {
                break;
            }
            printf("SOEM: %s\n", error);
        }

        free(data);
        return 1;
    }

    if (size_ret != size_arg) {
        printf("Error: SDO 0x%04x:%02x returned %d bytes, expected %d\n",
               (unsigned)index, (unsigned)subindex, size_ret, size_arg);
        free(data);
        return 1;
    }

    printf("Slave %u SDO 0x%04x:%02x, %d byte(s), raw data (hex):",
           (unsigned)slave_idx, (unsigned)index, (unsigned)subindex, size_ret);

    for (int i = 0; i < size_ret; i++) {
        printf(" %02x", (unsigned)data[i]);
    }
    printf("\n");

    free(data);
    return 0;
}

static esp_err_t example_register_sdo_read_command(void)
{
    s_sdo_read_args.slave =
        arg_int1(NULL, "slave", "<index>", "EtherCAT slave index");
    s_sdo_read_args.index =
        arg_int1(NULL, "index", "<index>", "CoE object index (hex convention: 0x1018)");
    s_sdo_read_args.subindex =
        arg_int1(NULL, "subindex", "<subindex>", "CoE object subindex (hex convention: 0x02)");
    s_sdo_read_args.size =
        arg_int1(NULL, "size", "<bytes>", "Expected entry size in bytes");
    s_sdo_read_args.end = arg_end(4);

    if (arg_nullcheck((void **)&s_sdo_read_args) != 0) {
        return ESP_ERR_NO_MEM;
    }

    const esp_console_cmd_t command = {
        .command = "sdo-read",
        .help = "Read a fixed-size CoE SDO entry while cyclic PDO continues",
        .hint = NULL,
        .func = example_sdo_read_command,
        .argtable = &s_sdo_read_args,
    };

    return esp_console_cmd_register(&command);
}

static int example_pdo_in_command(int argc, char **argv)
{
    int errors = arg_parse(argc, argv, (void **)&s_pdo_in_args);
    if (errors != 0) {
        arg_print_errors(stderr, s_pdo_in_args.end, argv[0]);
        return 1;
    }

    int slave_arg = s_pdo_in_args.slave->ival[0];
    if ((slave_arg <= 0) || (slave_arg > s_ecat_ctx->slavecount)) {
        printf("Error: slave index must be between 1 and %u\n",
               (unsigned)s_ecat_ctx->slavecount);
        return 1;
    }

    uint16_t slave_idx = (uint16_t)slave_arg;
    const ec_slavet *slave = &s_ecat_ctx->slavelist[slave_idx];

    if (slave->Ibytes == 0U) {
        printf("Error: slave %u has no PDO input data\n",
               (unsigned)slave_idx);
        return 1;
    }

    uint8_t *data = malloc(slave->Ibytes);
    if (data == NULL) {
        printf("Error: not enough memory for PDO input snapshot\n");
        return 1;
    }

    uint32_t cycle = 0;
    esp_err_t err = example_app_get_pdo_input_snapshot(slave_idx, &cycle, data, slave->Ibytes);
    if (err != ESP_OK) {
        free(data);
        if (err == ESP_ERR_NOT_SUPPORTED) {
            printf("Error: slave %u has no supported PDO input application\n", (unsigned)slave_idx);
        } else if (err == ESP_ERR_INVALID_STATE) {
            printf("Error: no valid PDO input snapshot is available yet\n");
        } else {
            printf("Error: failed to read PDO input snapshot: %s\n", esp_err_to_name(err));
        }
        return 1;
    }

    printf("Slave %u PDO input snapshot: cycle=%" PRIu32 ", %u byte(s), raw data (hex):",
           (unsigned)slave_idx, cycle, (unsigned)slave->Ibytes);

    for (size_t i = 0; i < (size_t)slave->Ibytes; i++) {
        printf(" %02x", (unsigned)data[i]);
    }
    printf("\n");

    free(data);
    return 0;
}

static esp_err_t example_register_pdo_in_command(void)
{
    s_pdo_in_args.slave =
        arg_int1(NULL, "slave", "<index>", "EtherCAT slave index");
    s_pdo_in_args.end = arg_end(1);

    if (arg_nullcheck((void **)&s_pdo_in_args) != 0) {
        return ESP_ERR_NO_MEM;
    }

    const esp_console_cmd_t command = {
        .command = "pdo-in",
        .help = "Read the latest consistent PDO input snapshot",
        .hint = NULL,
        .func = example_pdo_in_command,
        .argtable = &s_pdo_in_args,
    };

    return esp_console_cmd_register(&command);
}

esp_err_t example_app_start_console(void)
{
    if (s_repl != NULL) {
        return ESP_ERR_INVALID_STATE;
    }

    esp_console_repl_config_t repl_config = ESP_CONSOLE_REPL_CONFIG_DEFAULT();
    repl_config.prompt = "ecat>";

    esp_err_t err = esp_console_register_help_command();
    if (err != ESP_OK) {
        return err;
    }
    err = example_register_pdo_out_command();
    if (err != ESP_OK) {
        return err;
    }
    err = example_register_pdo_in_command();
    if (err != ESP_OK) {
        return err;
    }
    err = example_register_sdo_read_command();
    if (err != ESP_OK) {
        return err;
    }

#if defined(CONFIG_ESP_CONSOLE_UART_DEFAULT) || defined(CONFIG_ESP_CONSOLE_UART_CUSTOM)
    esp_console_dev_uart_config_t dev_config = ESP_CONSOLE_DEV_UART_CONFIG_DEFAULT();
    err = esp_console_new_repl_uart(&dev_config, &repl_config, &s_repl);

#elif defined(CONFIG_ESP_CONSOLE_USB_CDC)
    esp_console_dev_usb_cdc_config_t dev_config = ESP_CONSOLE_DEV_CDC_CONFIG_DEFAULT();
    err = esp_console_new_repl_usb_cdc(&dev_config, &repl_config, &s_repl);

#elif defined(CONFIG_ESP_CONSOLE_USB_SERIAL_JTAG)
    esp_console_dev_usb_serial_jtag_config_t dev_config = ESP_CONSOLE_DEV_USB_SERIAL_JTAG_CONFIG_DEFAULT();
    err = esp_console_new_repl_usb_serial_jtag(&dev_config, &repl_config, &s_repl);

#else
    return ESP_ERR_NOT_SUPPORTED;
#endif

    if (err != ESP_OK) {
        return err;
    }

    return esp_console_start_repl(s_repl);
}
