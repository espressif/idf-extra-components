/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file blemesh_heartbeat.c
 * @brief Per-node reachability tracking. Each message from a node restarts its
 *        silence time. One entry in the deadline list, set to the node that is
 *        silent for the longest time, reports a node that is silent for too long.
 *        Accessed only from the manager task, except stop().
 */

#include <inttypes.h>

#include "esp_log.h"

#include "blemesh_internal.h"

#define TAG "blemesh_hb"

/* The half period lets a heartbeat that is due at the end of the last period arrive. */
uint64_t blemesh_heartbeat_timeout_ms(void)
{
    uint64_t period_ms = (uint64_t)g_blemesh_ctx.cfg.heartbeat_period_s * 1000;
    return period_ms * g_blemesh_ctx.cfg.heartbeat_loss_threshold + period_ms / 2;
}

/* Later messages only move the deadline of a node back, so an early tick checks and arms again. */
static void rearm(void)
{
    if (!g_blemesh_ctx.started) {
        return;
    }
    uint64_t now     = blemesh_now_ms();
    uint64_t silence = 0;
    bool     tracked = false;
    for (size_t i = 0; i < CONFIG_BLEMESH_MGR_MAX_NODES; i++) {
        const blemesh_node_entry_t *e = &g_blemesh_ctx.nodes[i];
        if (e->used && e->info.reachability != BLEMESH_REACH_UNREACHABLE) {
            tracked = true;
            if (now - e->last_seen_ms > silence) {
                silence = now - e->last_seen_ms;
            }
        }
    }
    if (tracked) {
        uint64_t timeout = blemesh_heartbeat_timeout_ms();
        blemesh_deadline_set(BLEMESH_DL_HEARTBEAT, 0, now + (timeout > silence ? timeout - silence : 0));
    } else {
        blemesh_deadline_cancel(BLEMESH_DL_HEARTBEAT, 0);
    }
}

void blemesh_heartbeat_start(void)
{
    rearm();
}

void blemesh_heartbeat_stop(void)
{
    blemesh_deadline_cancel(BLEMESH_DL_HEARTBEAT, 0);
}

void blemesh_heartbeat_track(blemesh_node_entry_t *e)
{
    e->last_seen_ms          = blemesh_now_ms();
    e->heartbeats_since_read = 0;
    rearm();
}

void blemesh_heartbeat_on_packet(blemesh_addr_t addr)
{
    blemesh_node_entry_t *e = blemesh_dir_find(addr);
    if (e == NULL) {
        return;
    }
    e->last_seen_ms = blemesh_now_ms();
    if (e->info.reachability != BLEMESH_REACH_REACHABLE) {
        e->info.reachability = BLEMESH_REACH_REACHABLE;
        e->heartbeats_since_read = 0;
        rearm();
        ESP_LOGI(TAG, "node 0x%04x reachable", addr);
        if (g_blemesh_ctx.cb.on_reachability) {
            g_blemesh_ctx.cb.on_reachability(addr, BLEMESH_REACH_REACHABLE);
        }
        /* The state can have changed while the manager received nothing. */
        blemesh_initial_sync_enqueue(addr, e->info.profile);
    }
}

void blemesh_heartbeat_on_heartbeat(blemesh_addr_t addr)
{
    blemesh_heartbeat_on_packet(addr);
    blemesh_node_entry_t *e = blemesh_dir_find(addr);
    uint8_t               n = g_blemesh_ctx.cfg.heartbeats_per_state_read;
    if (e == NULL || n == 0) {
        return;
    }
    if (++e->heartbeats_since_read >= n) {
        e->heartbeats_since_read = 0;
        blemesh_initial_sync_enqueue(addr, e->info.profile);
    }
}

void blemesh_heartbeat_on_deadline(void)
{
    uint64_t now     = blemesh_now_ms();
    uint64_t timeout = blemesh_heartbeat_timeout_ms();
    for (size_t i = 0; i < CONFIG_BLEMESH_MGR_MAX_NODES; i++) {
        blemesh_node_entry_t *e = &g_blemesh_ctx.nodes[i];
        if (!e->used || e->info.reachability == BLEMESH_REACH_UNREACHABLE || now - e->last_seen_ms < timeout) {
            continue;
        }
        e->info.reachability = BLEMESH_REACH_UNREACHABLE;
        ESP_LOGW(TAG, "node 0x%04x unreachable (no message for %" PRIu32 " s)",
                 e->info.addr, (uint32_t)((now - e->last_seen_ms) / 1000));
        if (g_blemesh_ctx.cb.on_reachability) {
            g_blemesh_ctx.cb.on_reachability(e->info.addr, BLEMESH_REACH_UNREACHABLE);
        }
    }
    rearm();
}

void blemesh_heartbeat_forget(blemesh_node_entry_t *e)
{
    e->info.reachability = BLEMESH_REACH_UNKNOWN;
    blemesh_heartbeat_track(e);
}
