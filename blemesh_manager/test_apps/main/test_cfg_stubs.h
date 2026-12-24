/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#pragma once

#include <stdint.h>

#include "sdkconfig.h"
#include "esp_err.h"
#include "esp_ble_mesh_defs.h"
#include "esp_ble_mesh_config_model_api.h"

/* Link-time wraps of the Config Client and provisioner node table APIs. */
extern int                  g_stub_cfg_send_count;
extern uint32_t             g_stub_cfg_last_opcode;
extern uint16_t             g_stub_cfg_last_dst;
extern esp_ble_mesh_cfg_client_set_state_t g_stub_cfg_last_set;
extern esp_err_t            g_stub_cfg_set_ret;     /* return value of the set_state wrap */
extern int                  g_stub_delete_count;
extern uint16_t             g_stub_delete_addr;
extern esp_ble_mesh_node_t *g_stub_node;            /* given by get_node_with_addr; NULL by default */
extern const esp_ble_mesh_node_t *g_stub_node_table[CONFIG_BLE_MESH_MAX_PROV_NODES]; /* given by get_node_table_entry */

/* Link-time wraps of the Generic and Light client Get and Set APIs. */
extern int       g_stub_get_count;
extern uint16_t  g_stub_get_last_dst;
extern uint32_t  g_stub_get_last_opcode;
extern int       g_stub_set_count;
extern uint32_t  g_stub_set_last_opcode;
extern uint8_t   g_stub_set_last_onoff;

void stub_cfg_reset(void);
