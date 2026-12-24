/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file blemesh_initial_sync.c
 * @brief Initial-state synchronization. After a node is provisioned
 *        (fresh) or restored from NVS the manager doesn't yet know what
 *        the node's actual state is — Composition Data tells us its
 *        capabilities, not its current OnOff/Lightness/CTL/HSL/Sensor
 *        values. Without this layer, the consumer keeps showing whatever
 *        default/persisted value it had, and the first user write drives
 *        the leaf to a value it may already be at, causing log noise and
 *        stale UI.
 *
 *        This module turns a profile into its list of Gets and queues them
 *        at low priority in the TX layer, which paces and deduplicates them.
 *        The Status replies arrive through the regular RX path and the
 *        consumer's `on_state_changed` callback.
 */

#include "esp_log.h"

#include "blemesh_internal.h"

#define TAG "blemesh_sync"

static void queue_get(blemesh_addr_t addr, blemesh_state_id_t state_id)
{
    esp_err_t err = blemesh_tx_get(addr, state_id, BLEMESH_TX_LOW);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "sync Get dropped (addr=0x%04x state=%d): %s",
                 addr, (int)state_id, esp_err_to_name(err));
    }
}

void blemesh_initial_sync_enqueue(blemesh_addr_t addr,
                                  blemesh_device_profile_t profile)
{
    /* Most light profiles also implement Generic OnOff Server, so always
     * Get OnOff first — it's cheap and gives the manager an unambiguous
     * power-state baseline before deriving Level / Color from the
     * profile-specific Status. Sensor-only nodes skip OnOff. */
    switch (profile) {
    case BLEMESH_DEV_ONOFF:
        queue_get(addr, BLEMESH_STATE_ONOFF);
        break;
    case BLEMESH_DEV_DIMMABLE:
        queue_get(addr, BLEMESH_STATE_ONOFF);
        queue_get(addr, BLEMESH_STATE_LIGHTNESS);
        break;
    case BLEMESH_DEV_COLOR_TEMP:
        queue_get(addr, BLEMESH_STATE_ONOFF);
        queue_get(addr, BLEMESH_STATE_CTL);
        break;
    case BLEMESH_DEV_COLOR_HSL:
        queue_get(addr, BLEMESH_STATE_ONOFF);
        queue_get(addr, BLEMESH_STATE_HSL);
        break;
    case BLEMESH_DEV_OCCUPANCY:
    case BLEMESH_DEV_TEMPERATURE:
    case BLEMESH_DEV_SENSOR:
        queue_get(addr, BLEMESH_STATE_SENSOR_VALUE);
        break;
    case BLEMESH_DEV_UNKNOWN:
    case BLEMESH_DEV_VENDOR:
    default:
        /* No SIG state catalogue match — nothing to Get automatically. */
        break;
    }
}
