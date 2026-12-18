/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file blemesh_prov_task.c
 * @brief Single-threaded task loop. All public-API messages, ESP-BLE-MESH
 *        stack callbacks, and scheduler ticks funnel through one queue and
 *        are dispatched here. Every internal subsystem runs on this thread
 *        of control; no internal locking is required.
 */

#include <string.h>

#include "esp_log.h"
#include "esp_system.h"

#include "esp_ble_mesh_defs.h"
#include "esp_ble_mesh_common_api.h"
#include "esp_ble_mesh_config_model_api.h"
#include "esp_ble_mesh_networking_api.h"

#include "blemesh_internal.h"

#define TAG "blemesh_task"

void blemesh_task_main(void *arg)
{
    (void)arg;
    blemesh_msg_t msg;
    for (;;) {
        if (xQueueReceive(g_blemesh_ctx.queue, &msg, portMAX_DELAY) == pdTRUE) {
            blemesh_handle_message(&msg);
        }
    }
}

static void remove_node(blemesh_addr_t addr)
{
    blemesh_node_entry_t *e = blemesh_dir_find(addr);
    uint8_t elems = (e != NULL && e->info.element_count > 0) ? e->info.element_count : 1;
    /* Stops Config Client sends to the node, which would block its Node Reset. */
    blemesh_configurator_cancel(addr);
    blemesh_pending_clear_all_for(addr);
    blemesh_tx_clear_for(addr, elems);
    /* The stack node table keeps the node until the node confirms the reset. */
    blemesh_node_reset_start(addr);
    blemesh_profile_store_erase(addr);
    if (blemesh_dir_remove(addr) == ESP_OK && g_blemesh_ctx.cb.on_node_removed) {
        g_blemesh_ctx.cb.on_node_removed(addr);
    }
}

void blemesh_handle_message(const blemesh_msg_t *msg)
{
    switch (msg->kind) {

    case BLEMESH_MSG_COMMISSION_ENABLE:
        (void)blemesh_provisioner_set_enabled(msg->u.commission.enable);
        if (!msg->u.commission.enable) {
            blemesh_unprov_close();
        }
        break;

    case BLEMESH_MSG_COMMISSION_TIMEOUT:
        ESP_LOGI(TAG, "commissioning window expired");
        (void)blemesh_provisioner_set_enabled(false);
        blemesh_unprov_close();
        break;

    case BLEMESH_MSG_REMOVE_NODE:
        remove_node(msg->u.remove_node.addr);
        break;

    case BLEMESH_MSG_RESET_ALL: {
        /* The stack table also holds nodes that are not in the directory, such as one in configuration. */
        blemesh_addr_t addrs[CONFIG_BLE_MESH_MAX_PROV_NODES];
        size_t n = 0;
        const esp_ble_mesh_node_t **table = esp_ble_mesh_provisioner_get_node_table_entry();
        for (size_t i = 0; table != NULL && i < CONFIG_BLE_MESH_MAX_PROV_NODES; i++) {
            if (table[i] != NULL) {
                addrs[n++] = table[i]->unicast_addr;
            }
        }
        blemesh_node_reset_begin_all(n);
        /* Else each abort starts the next queued node, only to abort it too. */
        blemesh_configurator_clear_queue();
        for (size_t i = 0; i < n; i++) {
            remove_node(addrs[i]);
        }
        blemesh_node_reset_signal_when_idle();
        break;
    }

    case BLEMESH_MSG_SET_STATE: {
        blemesh_addr_t addr = msg->u.set_state.addr;
        const blemesh_state_value_t *val = &msg->u.set_state.val;
        blemesh_pending_upsert(addr, val->id, val,
                               g_blemesh_ctx.cfg.set_confirm_timeout_ms,
                               g_blemesh_ctx.cfg.set_retries);
        if (blemesh_tx_set(addr, val, msg->u.set_state.transition_ms) != ESP_OK) {
            ESP_LOGW(TAG, "TX pool full, Set to 0x%04x dropped", addr);
            blemesh_pending_clear(addr, val->id);
            if (g_blemesh_ctx.cb.on_set_failed) {
                g_blemesh_ctx.cb.on_set_failed(addr, val->id);
            }
        }
        break;
    }

    case BLEMESH_MSG_GET_STATE: {
        esp_err_t err = blemesh_tx_get(msg->u.get_state.addr, msg->u.get_state.state, BLEMESH_TX_HIGH);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "Get to 0x%04x dropped: %s", msg->u.get_state.addr, esp_err_to_name(err));
        }
        break;
    }

    case BLEMESH_MSG_GET_DONE:
        (void)blemesh_tx_on_complete(msg->u.get_done.dst, msg->u.get_done.opcode,
                                     msg->u.get_done.error);
        break;

    case BLEMESH_MSG_REQUEST_SYNC:
        blemesh_initial_sync_enqueue(msg->u.request_sync.addr,
                                     msg->u.request_sync.profile);
        break;

    case BLEMESH_MSG_START_SYNC:
        /* Replay restored nodes to the consumer so it can rebuild any of its
         * own cached state, then schedule paced initial-state Gets so the
         * consumer's view converges to whatever the leaves are actually doing
         * right now (rather than the stale defaults the consumer's own NVS may
         * have persisted). Runs on the manager task so the TX layer is only
         * ever touched from this thread. */
        for (size_t i = 0; i < CONFIG_BLEMESH_MGR_MAX_NODES; i++) {
            if (!g_blemesh_ctx.nodes[i].used) {
                continue;
            }
            /* A replayed node is unknown, also after stop() and start(). */
            blemesh_heartbeat_forget(&g_blemesh_ctx.nodes[i]);
            const blemesh_node_info_t *info = &g_blemesh_ctx.nodes[i].info;
            if (g_blemesh_ctx.cb.on_node_provisioned) {
                g_blemesh_ctx.cb.on_node_provisioned(info, false);
            }
            /* Sync logical elements only; channel elements do not answer Gets. */
            for (uint8_t li = 0; li < info->logical_elem_count; li++) {
                blemesh_initial_sync_enqueue(
                    (blemesh_addr_t)(info->addr + info->logical_elem_offset[li]), info->profile);
            }
        }
        /* Here, not at init, because the Config Client model is registered only now. */
        blemesh_node_reset_resume();
        break;

    case BLEMESH_MSG_VENDOR_SEND:
        if (blemesh_tx_vendor(msg->u.vendor.addr, msg->u.vendor.company_id, msg->u.vendor.opcode,
                              msg->u.vendor.data, msg->u.vendor.len) != ESP_OK) {
            ESP_LOGE(TAG, "vendor message to 0x%04x dropped", msg->u.vendor.addr);
        }
        break;

    case BLEMESH_MSG_PROV_EVT:
        blemesh_provisioner_on_event(msg);
        break;

    case BLEMESH_MSG_CFG_EVT:
        /* A stale Status must not end the step in flight; its back-stop then retries the step. */
        if (blemesh_configurator_is_stale_status(msg)) {
            blemesh_configurator_on_reply(msg);
        } else if (blemesh_tx_on_complete(msg->u.cfg.addr, msg->u.cfg.opcode, msg->u.cfg.status) &&
                   !blemesh_node_reset_on_cfg(msg)) {
            blemesh_configurator_on_reply(msg);
        }
        /* cfg.data (COMPOSITION_DATA_STATUS payload allocated in
         * blemesh_provisioner.c's config_client_cb) is released by the
         * blemesh_free_msg tail call below, which handles cleanup for every
         * message kind that owns heap. */
        break;

    case BLEMESH_MSG_RX_STATUS:
        /* The dispatcher decodes the opcode into the correct
         * blemesh_state_id_t and clears the matching pending-confirmation
         * entry inside emit(). A blanket clear here used to default to
         * state id 0 (== BLEMESH_STATE_ONOFF) and wiped unrelated
         * outstanding OnOff confirmations whenever a Lightness / CTL /
         * HSL / Sensor status arrived from the same node. */
        blemesh_publication_rx_dispatch(msg);
        break;

    case BLEMESH_MSG_RX_HEARTBEAT: {
        blemesh_addr_t hb_addr = msg->u.heartbeat.addr;
        blemesh_heartbeat_on_packet(hb_addr);
        /* Treat every received heartbeat as a "the leaf is alive, may
         * have rebooted recently, re-pull state" signal. The unreachable
         * to reachable transition in heartbeat_on_packet only catches
         * leaves that fell below the loss threshold; a leaf that reboots
         * and rejoins within a single heartbeat period stays cached as
         * reachable and would otherwise drift silently from the manager.
         * Dedup in the TX layer keeps this from compounding when the
         * previous round has not yet drained. The Status replies
         * arrive through the regular RX path and update the consumer's
         * cache via on_state_changed. */
        blemesh_node_entry_t *hb_node = blemesh_dir_find(hb_addr);
        if (hb_node != NULL && hb_node->used) {
            blemesh_initial_sync_enqueue(hb_addr, hb_node->info.profile);
        }
        break;
    }

    case BLEMESH_MSG_HEARTBEAT_TICK:
        blemesh_heartbeat_on_tick();
        break;

    case BLEMESH_MSG_PROV_WAIT_TIMEOUT:
        blemesh_provisioner_on_wait_timeout(msg);
        break;

    case BLEMESH_MSG_APPROVAL_MODE:
        /* A later call can set manual mode again before this message arrives. */
        if (!g_blemesh_ctx.manual_approval) {
            blemesh_unprov_clear();
        }
        break;

    case BLEMESH_MSG_UNPROV_FOUND:
        blemesh_unprov_on_found(msg);
        break;

    case BLEMESH_MSG_UNPROV_GONE:
        blemesh_unprov_on_gone(msg);
        break;

    case BLEMESH_MSG_UNPROV_TICK:
        blemesh_unprov_on_tick();
        break;

    case BLEMESH_MSG_DEADLINE_TICK:
        blemesh_deadline_on_tick();
        break;

    case BLEMESH_MSG_STOP:
        (void)blemesh_provisioner_set_enabled(false);
        blemesh_unprov_clear();
        break;

    case BLEMESH_MSG_NONE:
    default:
        ESP_LOGW(TAG, "unhandled msg kind %d", (int)msg->kind);
        break;
    }

    blemesh_free_msg(msg);
}
