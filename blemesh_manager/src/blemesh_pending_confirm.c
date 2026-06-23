/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file blemesh_pending_confirm.c
 * @brief Set → Status confirmation. Holds an unsorted array of
 *        (addr, state, deadline, retries_left, kind) and keeps its earliest
 *        deadline in the shared deadline list. Accessed only from the manager task.
 */

#include <string.h>

#include "esp_log.h"

#include "blemesh_internal.h"

#define TAG "blemesh_pend"

/* Wait before a Set retry or an escalation Get that the TX pool refused is queued again. */
#define REQUEUE_DELAY_MS 1000

static blemesh_pending_entry_t *find_entry(blemesh_addr_t addr,
                                           blemesh_state_id_t state_id)
{
    for (size_t i = 0; i < CONFIG_BLEMESH_MGR_PENDING_TABLE_SIZE; i++) {
        blemesh_pending_entry_t *e = &g_blemesh_ctx.pending[i];
        if (e->used && e->addr == addr && e->state_id == state_id) {
            return e;
        }
    }
    return NULL;
}

static blemesh_pending_entry_t *alloc_entry(void)
{
    for (size_t i = 0; i < CONFIG_BLEMESH_MGR_PENDING_TABLE_SIZE; i++) {
        if (!g_blemesh_ctx.pending[i].used) {
            return &g_blemesh_ctx.pending[i];
        }
    }
    return NULL;
}

static uint64_t earliest_deadline(void)
{
    uint64_t best = UINT64_MAX;
    for (size_t i = 0; i < CONFIG_BLEMESH_MGR_PENDING_TABLE_SIZE; i++) {
        const blemesh_pending_entry_t *e = &g_blemesh_ctx.pending[i];
        if (e->used && e->deadline_ms < best) {
            best = e->deadline_ms;
        }
    }
    return best;
}

void blemesh_pending_init(void)
{
    memset(g_blemesh_ctx.pending, 0, sizeof(g_blemesh_ctx.pending));
    blemesh_deadline_cancel(BLEMESH_DL_PENDING, 0);
}

void blemesh_pending_rearm(void)
{
    uint64_t deadline = earliest_deadline();
    if (deadline == UINT64_MAX) {
        blemesh_deadline_cancel(BLEMESH_DL_PENDING, 0);
    } else {
        blemesh_deadline_set(BLEMESH_DL_PENDING, 0, deadline);
    }
}

void blemesh_pending_upsert(blemesh_addr_t addr,
                            blemesh_state_id_t state_id,
                            const blemesh_state_value_t *val,
                            uint64_t timeout_ms,
                            uint8_t retries)
{
    blemesh_pending_entry_t *e = find_entry(addr, state_id);
    if (e == NULL) {
        e = alloc_entry();
        if (e == NULL) {
            ESP_LOGE(TAG, "pending table full (addr=0x%04x state=%d)", addr, (int)state_id);
            return;
        }
        e->used     = true;
        e->addr     = addr;
        e->state_id = state_id;
    }
    e->kind         = BLEMESH_PENDING_KIND_SET;
    e->retries_left = retries;
    /* The deadline starts when the TX layer sends the Set. */
    e->timeout_ms   = timeout_ms;
    e->deadline_ms  = UINT64_MAX;
    if (val) {
        e->last_value = *val;
    }
    blemesh_pending_rearm();
}

void blemesh_pending_clear(blemesh_addr_t addr, blemesh_state_id_t state_id)
{
    blemesh_pending_entry_t *e = find_entry(addr, state_id);
    if (e) {
        memset(e, 0, sizeof(*e));
        blemesh_pending_rearm();
    }
}

static bool lightness_match(uint16_t want, uint16_t got)
{
    return want == got || want == BLEMESH_LIGHTNESS_UNCHANGED || got == BLEMESH_LIGHTNESS_UNCHANGED;
}

/* The RX path reports 0xFFFF as 0xFFFE, because 0xFFFF means "unchanged". */
static uint16_t reported_lightness(uint16_t v)
{
    return v == BLEMESH_LIGHTNESS_UNCHANGED ? 0xFFFE : v;
}

static bool value_match(const blemesh_state_value_t *want, const blemesh_state_value_t *got)
{
    switch (want->id) {
    case BLEMESH_STATE_ONOFF:
        return want->v.onoff == got->v.onoff;
    case BLEMESH_STATE_LEVEL:
        return want->v.level == got->v.level;
    case BLEMESH_STATE_LIGHTNESS:
        return reported_lightness(want->v.lightness) == reported_lightness(got->v.lightness);
    case BLEMESH_STATE_CTL:
        return want->v.ctl.temperature == got->v.ctl.temperature &&
               lightness_match(want->v.ctl.lightness, got->v.ctl.lightness);
    case BLEMESH_STATE_HSL:
        return want->v.hsl.h == got->v.hsl.h && want->v.hsl.s == got->v.hsl.s &&
               lightness_match(want->v.hsl.l, got->v.hsl.l);
    case BLEMESH_STATE_HSL_HUE:
        return want->v.hsl.h == got->v.hsl.h;
    case BLEMESH_STATE_HSL_SAT:
        return want->v.hsl.s == got->v.hsl.s;
    default:
        return true;
    }
}

void blemesh_pending_on_status(blemesh_addr_t addr, const blemesh_state_value_t *val,
                               const blemesh_state_value_t *target)
{
    blemesh_pending_entry_t *e = find_entry(addr, val->id);
    if (e == NULL) {
        return;
    }
    uint16_t settle_ms = g_blemesh_ctx.cfg.set_settle_ms;
    if (settle_ms > 0 && e->kind == BLEMESH_PENDING_KIND_SET && !value_match(&e->last_value, val) &&
            (target == NULL || !value_match(&e->last_value, target))) {
        /* The deadline is UINT64_MAX until the Set is sent, then the send time plus the timeout. */
        if (e->deadline_ms == UINT64_MAX || blemesh_now_ms() + e->timeout_ms < e->deadline_ms + settle_ms) {
            ESP_LOGD(TAG, "old value from 0x%04x does not confirm the Set (state=%d)", addr, (int)val->id);
            return;
        }
    }
    memset(e, 0, sizeof(*e));
    blemesh_pending_rearm();
}

void blemesh_pending_on_transition(blemesh_addr_t addr, blemesh_state_id_t state_id)
{
    blemesh_pending_entry_t *e = find_entry(addr, state_id);
    /* Before the Set is sent, the transition belongs to an earlier Set. */
    if (e != NULL && e->deadline_ms != UINT64_MAX) {
        blemesh_pending_clear(addr, state_id);
    }
}

void blemesh_pending_clear_all_for(blemesh_addr_t addr)
{
    bool changed = false;
    for (size_t i = 0; i < CONFIG_BLEMESH_MGR_PENDING_TABLE_SIZE; i++) {
        blemesh_pending_entry_t *e = &g_blemesh_ctx.pending[i];
        if (e->used && e->addr == addr) {
            memset(e, 0, sizeof(*e));
            changed = true;
        }
    }
    if (changed) {
        blemesh_pending_rearm();
    }
}

static void fail(blemesh_pending_entry_t *e)
{
    blemesh_addr_t     addr     = e->addr;
    blemesh_state_id_t state_id = e->state_id;
    ESP_LOGW(TAG, "Set failed (addr=0x%04x state=%d)", addr, (int)state_id);
    memset(e, 0, sizeof(*e));
    if (g_blemesh_ctx.cb.on_set_failed) {
        g_blemesh_ctx.cb.on_set_failed(addr, state_id);
    }
}

void blemesh_pending_on_tick(void)
{
    uint64_t now = blemesh_now_ms();
    for (size_t i = 0; i < CONFIG_BLEMESH_MGR_PENDING_TABLE_SIZE; i++) {
        blemesh_pending_entry_t *e = &g_blemesh_ctx.pending[i];
        if (!e->used) {
            continue;
        }
        if (e->deadline_ms > now) {
            continue;
        }
        if (e->kind == BLEMESH_PENDING_KIND_SET && e->retries_left > 0) {
            /* No confirming Status yet. Sets go out unacknowledged with no
             * model-layer retransmit, so the most likely cause is the Set was
             * dropped on-air (radio contention). Re-send it before giving up —
             * this is what makes an OnOff Off actually stick instead of a stale
             * Get snapping the consumer's cached value back to its old value. */
            ESP_LOGD(TAG, "Set deadline elapsed (addr=0x%04x state=%d) — re-sending Set (%u left)",
                     e->addr, (int)e->state_id, (unsigned)e->retries_left);
            /* Before the call: the TX layer can send at once and start the deadline. */
            e->deadline_ms = UINT64_MAX;
            if (blemesh_tx_set(e->addr, &e->last_value, 0) == ESP_OK) {
                /* A send error inside the call clears the entry. */
                if (e->used) {
                    e->retries_left--;
                }
            } else {
                e->deadline_ms = now + REQUEUE_DELAY_MS;
            }
        } else if (e->kind == BLEMESH_PENDING_KIND_SET) {
            /* Re-sends exhausted: fall back to a single Get so the manager at
             * least learns (and reports) the leaf's actual state. */
            ESP_LOGD(TAG, "Set re-sends exhausted (addr=0x%04x state=%d) — escalating to Get",
                     e->addr, (int)e->state_id);
            e->kind        = BLEMESH_PENDING_KIND_GET;
            e->deadline_ms = UINT64_MAX;
            esp_err_t err = blemesh_tx_get(e->addr, e->state_id, BLEMESH_TX_HIGH);
            if (err == ESP_ERR_NO_MEM) {
                e->kind        = BLEMESH_PENDING_KIND_SET;
                e->deadline_ms = now + REQUEUE_DELAY_MS;
            } else if (err != ESP_OK) {
                fail(e);
            }
        } else {
            fail(e);
        }
    }
    blemesh_pending_rearm();
}

void blemesh_pending_on_sent(blemesh_addr_t addr, blemesh_state_id_t state_id)
{
    blemesh_pending_entry_t *e = find_entry(addr, state_id);
    if (e != NULL && e->deadline_ms == UINT64_MAX) {
        e->deadline_ms = blemesh_now_ms() + e->timeout_ms;
        blemesh_pending_rearm();
    }
}

void blemesh_pending_on_send_failed(blemesh_addr_t addr, blemesh_state_id_t state_id)
{
    blemesh_pending_entry_t *e = find_entry(addr, state_id);
    if (e == NULL) {
        return;
    }
    ESP_LOGW(TAG, "Set send failed (addr=0x%04x state=%d)", addr, (int)state_id);
    memset(e, 0, sizeof(*e));
    blemesh_pending_rearm();
    if (g_blemesh_ctx.cb.on_set_failed) {
        g_blemesh_ctx.cb.on_set_failed(addr, state_id);
    }
}
