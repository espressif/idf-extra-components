/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <ctype.h>
#include <inttypes.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "argtable3/argtable3.h"
#include "esp_console.h"
#include "sdkconfig.h"

#include "ecat_coe_example_app.h"
#include "ecat_coe_example_console.h"

/* Console command layer.
   Notes:
   - CoE SDO commands are available in both device control modes.
   - Interactive mode provides PDO commands through the RT/NRT PDO bridge. */

static ecx_contextt *s_ecat_ctx;
static esp_console_repl_t *s_repl;

static struct {
    struct arg_int *slave;
    struct arg_int *index;
    struct arg_int *subindex;
    struct arg_int *size;
    struct arg_end *end;
} s_sdo_read_args;
#ifdef CONFIG_EXAMPLE_DEVICE_CONTROL_MODE_INTERACTIVE
static struct {
    struct arg_int *slave;
    struct arg_str *data;
    struct arg_end *end;
} s_pdo_out_args;
static struct {
    struct arg_int *slave;
    struct arg_end *end;
} s_pdo_in_args;
#endif

static int cmd_sdo_read(int argc, char **argv)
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
    if ((size_arg <= 0) || (size_arg > CONFIG_EXAMPLE_SDO_READ_MAX_BYTES)) {
        printf("Error: SDO size must be between 1 and %d bytes\n", CONFIG_EXAMPLE_SDO_READ_MAX_BYTES);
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

    uint8_t *data = malloc((size_t)size_arg);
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

#ifdef CONFIG_EXAMPLE_DEVICE_CONTROL_MODE_INTERACTIVE
/* Helper. Parse a hexadecimal string into a newly allocated byte array.
   Notes:
   - Input must be non-empty, start with 0x or 0X, and contain an even number of hexadecimal digits.
   - Every two digits from left to right form one byte; no byte-order conversion is performed.
   - The function allocates the output array; the caller must free *out_data. */
static esp_err_t parse_hex_bytes(const char *text, uint8_t **out_data, size_t *out_size)
{
    if ((text == NULL) || (text[0] != '0') || ((text[1] != 'x') && (text[1] != 'X'))) {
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
        char byte_text[3] = { hex[i * 2U], hex[i * 2U + 1U], '\0', };
        data[i] = (uint8_t)strtoul(byte_text, NULL, 16);
    }

    *out_data = data;
    *out_size = data_size;
    return ESP_OK;
}

static int cmd_pdo_out(int argc, char **argv)
{
    int errors = arg_parse(argc, argv, (void **)&s_pdo_out_args);
    if (errors != 0) {
        arg_print_errors(stderr, s_pdo_out_args.end, argv[0]);
        return 1;
    }

    int slave_arg = s_pdo_out_args.slave->ival[0];
    if ((slave_arg <= 0) || (slave_arg > s_ecat_ctx->slavecount)) {
        printf("Error: slave index must be between 1 and %u\n", (unsigned)s_ecat_ctx->slavecount);
        return 1;
    }

    uint16_t slave_idx = (uint16_t)slave_arg;
    uint8_t *data = NULL;
    size_t data_size = 0;

    esp_err_t err = parse_hex_bytes(s_pdo_out_args.data->sval[0], &data, &data_size);
    if (err == ESP_ERR_NO_MEM) {
        printf("Error: not enough memory to parse --data\n");
        return 1;
    }
    if (err != ESP_OK) {
        printf("Error: --data must use a 0x prefix followed by a non-empty, even number of hexadecimal digits\n");
        return 1;
    }

    err = example_app_submit_pdo_output_request(slave_idx, data, data_size);
    free(data);
    if (err == ESP_ERR_INVALID_SIZE) {
        printf("Error: slave %u requires exactly %u PDO output bytes\n",
               (unsigned)slave_idx, (unsigned)s_ecat_ctx->slavelist[slave_idx].Obytes);
        return 1;
    }
    if (err == ESP_ERR_NOT_SUPPORTED) {
        printf("Error: slave %u has no supported byte-aligned PDO output\n", (unsigned)slave_idx);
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

    printf("PDO output request submitted: slave=%u\n", (unsigned)slave_idx);
    return 0;
}

static int cmd_pdo_in(int argc, char **argv)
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
    esp_err_t err = example_app_fetch_pdo_input_snapshot(slave_idx, &cycle, data, slave->Ibytes);
    if (err != ESP_OK) {
        free(data);
        if (err == ESP_ERR_NOT_SUPPORTED) {
            printf("Error: slave %u has no supported byte-aligned PDO input\n", (unsigned)slave_idx);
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
#endif

static esp_err_t register_commands(void)
{
    s_sdo_read_args.slave =
        arg_int1(NULL, "slave", "<index>", "EtherCAT slave index");
    s_sdo_read_args.index =
        arg_int1(NULL, "index", "<index>",
                 "CoE object index (hex convention: 0x1018)");
    s_sdo_read_args.subindex =
        arg_int1(NULL, "subindex", "<subindex>",
                 "CoE object subindex (hex convention: 0x02)");
    s_sdo_read_args.size =
        arg_int1(NULL, "size", "<bytes>", "Expected entry size in bytes");
    s_sdo_read_args.end = arg_end(4);
    if (arg_nullcheck((void **)&s_sdo_read_args) != 0) {
        return ESP_ERR_NO_MEM;
    }

#ifdef CONFIG_EXAMPLE_DEVICE_CONTROL_MODE_INTERACTIVE
    s_pdo_out_args.slave =
        arg_int1(NULL, "slave", "<index>", "EtherCAT slave index");
    s_pdo_out_args.data =
        arg_str1(NULL, "data", "<0xhex-bytes>",
                 "Raw PDO output bytes in increasing IOmap offset order");
    s_pdo_out_args.end = arg_end(2);

    s_pdo_in_args.slave =
        arg_int1(NULL, "slave", "<index>", "EtherCAT slave index");
    s_pdo_in_args.end = arg_end(1);

    if ((arg_nullcheck((void **)&s_pdo_out_args) != 0) ||
            (arg_nullcheck((void **)&s_pdo_in_args) != 0)) {
        return ESP_ERR_NO_MEM;
    }
#endif

    const esp_console_cmd_t cmds[] = {
        {
            .command = "sdo-read",
            .help = "Read a fixed-size CoE SDO entry while cyclic PDO continues",
            .hint = NULL,
            .func = cmd_sdo_read,
            .argtable = &s_sdo_read_args,
        },
#ifdef CONFIG_EXAMPLE_DEVICE_CONTROL_MODE_INTERACTIVE
        {
            .command = "pdo-out",
            .help = "Submit raw PDO output data for a slave",
            .hint = NULL,
            .func = cmd_pdo_out,
            .argtable = &s_pdo_out_args,
        },
        {
            .command = "pdo-in",
            .help = "Read the latest consistent PDO input snapshot",
            .hint = NULL,
            .func = cmd_pdo_in,
            .argtable = &s_pdo_in_args,
        },
#endif
    };

    size_t cmd_cnt = sizeof(cmds) / sizeof(cmds[0]);
    for (size_t i = 0; i < cmd_cnt; i++) {
        esp_err_t err = esp_console_cmd_register(&cmds[i]);
        if (err != ESP_OK) {
            return err;
        }
    }
    printf("Available Console commands: help");
    for (size_t i = 0; i < cmd_cnt; i++) {
        printf(", %s", cmds[i].command);
    }
    printf("\n");

    return ESP_OK;
}

esp_err_t example_console_start(ecx_contextt *ctx)
{
    if (s_repl != NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    s_ecat_ctx = ctx;

    esp_console_repl_config_t repl_config = ESP_CONSOLE_REPL_CONFIG_DEFAULT();
    repl_config.prompt = "ecat>";

    esp_err_t err = esp_console_register_help_command();
    if (err != ESP_OK) {
        return err;
    }

    err = register_commands();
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
