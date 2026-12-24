/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <string.h>

#include "esp_ble_mesh_config_model_api.h"
#include "esp_ble_mesh_generic_model_api.h"
#include "esp_ble_mesh_lighting_model_api.h"
#include "esp_ble_mesh_networking_api.h"

#include "test_cfg_stubs.h"

int                  g_stub_cfg_send_count;
uint32_t             g_stub_cfg_last_opcode;
uint16_t             g_stub_cfg_last_dst;
esp_ble_mesh_cfg_client_set_state_t g_stub_cfg_last_set;
esp_err_t            g_stub_cfg_set_ret;
int                  g_stub_delete_count;
uint16_t             g_stub_delete_addr;
esp_ble_mesh_node_t *g_stub_node;
const esp_ble_mesh_node_t *g_stub_node_table[CONFIG_BLE_MESH_MAX_PROV_NODES];
int                  g_stub_get_count;
uint16_t             g_stub_get_last_dst;
uint32_t             g_stub_get_last_opcode;
int                  g_stub_set_count;
uint32_t             g_stub_set_last_opcode;
uint8_t              g_stub_set_last_onoff;

void stub_cfg_reset(void)
{
    g_stub_cfg_send_count  = 0;
    g_stub_cfg_last_opcode = 0;
    g_stub_cfg_last_dst    = 0;
    g_stub_cfg_set_ret     = ESP_OK;
    g_stub_delete_count    = 0;
    g_stub_delete_addr     = 0;
    g_stub_node            = NULL;
    memset(g_stub_node_table, 0, sizeof(g_stub_node_table));
    g_stub_get_count       = 0;
    g_stub_get_last_dst    = 0;
    g_stub_get_last_opcode = 0;
    g_stub_set_count       = 0;
    g_stub_set_last_opcode = 0;
    g_stub_set_last_onoff  = 0;
}

static esp_err_t record_get(const esp_ble_mesh_client_common_param_t *params)
{
    g_stub_get_count++;
    g_stub_get_last_dst    = params->ctx.addr;
    g_stub_get_last_opcode = params->opcode;
    return ESP_OK;
}

esp_err_t __wrap_esp_ble_mesh_generic_client_get_state(esp_ble_mesh_client_common_param_t *params,
                                                       esp_ble_mesh_generic_client_get_state_t *get_state)
{
    (void)get_state;
    return record_get(params);
}

esp_err_t __wrap_esp_ble_mesh_light_client_get_state(esp_ble_mesh_client_common_param_t *params,
                                                     esp_ble_mesh_light_client_get_state_t *get_state)
{
    (void)get_state;
    return record_get(params);
}

esp_err_t __wrap_esp_ble_mesh_generic_client_set_state(esp_ble_mesh_client_common_param_t *params,
                                                       esp_ble_mesh_generic_client_set_state_t *set_state)
{
    g_stub_set_count++;
    g_stub_set_last_opcode = params->opcode;
    if (params->opcode == ESP_BLE_MESH_MODEL_OP_GEN_ONOFF_SET_UNACK) {
        g_stub_set_last_onoff = set_state->onoff_set.onoff;
    }
    return ESP_OK;
}

esp_err_t __wrap_esp_ble_mesh_config_client_get_state(esp_ble_mesh_client_common_param_t *params,
                                                      esp_ble_mesh_cfg_client_get_state_t *get_state)
{
    (void)get_state;
    g_stub_cfg_send_count++;
    g_stub_cfg_last_opcode = params->opcode;
    g_stub_cfg_last_dst    = params->ctx.addr;
    return ESP_OK;
}

esp_err_t __wrap_esp_ble_mesh_config_client_set_state(esp_ble_mesh_client_common_param_t *params,
                                                      esp_ble_mesh_cfg_client_set_state_t *set_state)
{
    g_stub_cfg_last_set = *set_state;
    g_stub_cfg_send_count++;
    g_stub_cfg_last_opcode = params->opcode;
    g_stub_cfg_last_dst    = params->ctx.addr;
    return g_stub_cfg_set_ret;
}

esp_err_t __wrap_esp_ble_mesh_provisioner_delete_node_with_addr(uint16_t unicast_addr)
{
    g_stub_delete_count++;
    g_stub_delete_addr = unicast_addr;
    return ESP_OK;
}

esp_ble_mesh_node_t *__wrap_esp_ble_mesh_provisioner_get_node_with_addr(uint16_t unicast_addr)
{
    (void)unicast_addr;
    return g_stub_node;
}

const esp_ble_mesh_node_t **__wrap_esp_ble_mesh_provisioner_get_node_table_entry(void)
{
    return g_stub_node_table;
}

esp_err_t __wrap_esp_ble_mesh_provisioner_store_node_comp_data(uint16_t unicast_addr,
                                                               uint8_t *data, uint16_t length)
{
    (void)unicast_addr;
    (void)data;
    (void)length;
    return ESP_OK;
}
