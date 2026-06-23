/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file blemesh_tx.c
 * @brief TX layer: one pool with two priorities, a token-bucket pacer, and one acknowledged message in flight per destination.
 */

#include <errno.h>
#include <inttypes.h>
#include <stdlib.h>
#include <string.h>

#include "esp_log.h"

#include "esp_ble_mesh_defs.h"
#include "esp_ble_mesh_config_model_api.h"

#include "blemesh_internal.h"

#define TAG "blemesh_tx"

#define PACER_KEY     0
#define BUSY_HOLD_MS  500
#define BURST         CONFIG_BLEMESH_MGR_TX_BURST
#define PACE_MS       CONFIG_BLEMESH_MGR_TX_PACE_MS
/* A low-priority message needs this many tokens, so it uses only the top TX_LOW_BURST ones. */
#define LOW_NEED      (CONFIG_BLEMESH_MGR_TX_BURST - CONFIG_BLEMESH_MGR_TX_LOW_BURST + 1)

typedef enum {
    KIND_SET,
    KIND_GET,
    KIND_VENDOR,
    KIND_CFG,
    KIND_RESET,
} tx_kind_t;

typedef enum {
    ST_FREE = 0,
    ST_QUEUED,
    ST_IN_FLIGHT,
} tx_state_t;

typedef struct {
    uint8_t        state;
    uint8_t        prio;
    uint8_t        kind;
    bool           acked;
    uint32_t       seq;
    blemesh_addr_t addr;        /* address that the sender gave */
    blemesh_addr_t dst;         /* destination element of the message */
    uint32_t       opcode;      /* opcode that the completion event carries */
    uint32_t       timeout_ms;  /* client message timeout of an acknowledged message */
    uint64_t       hold_until;  /* not sent before this time, after -EBUSY */
    union {
        struct {
            blemesh_state_value_t val;
            uint32_t              transition_ms;
        } set;
        blemesh_state_id_t state_id;
        struct {
            uint16_t company_id;
            uint32_t opcode;
            size_t   len;
            uint8_t *data;
        } vendor;
    } u;
} tx_entry_t;

static tx_entry_t s_pool[BLEMESH_TX_POOL_SIZE];
static uint32_t   s_seq;
static uint32_t   s_tokens;
static uint64_t   s_token_at;
static bool       s_pumping;
static bool       s_again;

static void pump(void);

static void free_entry(tx_entry_t *e)
{
    if (e->kind == KIND_VENDOR) {
        free(e->u.vendor.data);
    }
    memset(e, 0, sizeof(*e));
}

static tx_entry_t *alloc(blemesh_tx_prio_t prio, tx_kind_t kind)
{
    size_t low = 0;
    tx_entry_t *free_e = NULL;
    for (size_t i = 0; i < BLEMESH_TX_POOL_SIZE; i++) {
        tx_entry_t *e = &s_pool[i];
        if (e->state == ST_FREE) {
            if (free_e == NULL) {
                free_e = e;
            }
        } else if (e->prio == BLEMESH_TX_LOW) {
            low++;
        }
    }
    if (free_e == NULL || (prio == BLEMESH_TX_LOW && low >= BLEMESH_TX_LOW_CAP)) {
        return NULL;
    }
    memset(free_e, 0, sizeof(*free_e));
    free_e->state = ST_QUEUED;
    free_e->prio  = (uint8_t)prio;
    free_e->kind  = (uint8_t)kind;
    free_e->seq   = ++s_seq;
    return free_e;
}

static tx_entry_t *find_queued(tx_kind_t kind, blemesh_addr_t addr)
{
    for (size_t i = 0; i < BLEMESH_TX_POOL_SIZE; i++) {
        tx_entry_t *e = &s_pool[i];
        if (e->state == ST_QUEUED && e->kind == kind && e->addr == addr) {
            return e;
        }
    }
    return NULL;
}

static tx_entry_t *find_in_flight(blemesh_addr_t dst, uint32_t opcode)
{
    for (size_t i = 0; i < BLEMESH_TX_POOL_SIZE; i++) {
        tx_entry_t *e = &s_pool[i];
        if (e->state == ST_IN_FLIGHT && e->dst == dst && (opcode == 0 || e->opcode == opcode)) {
            return e;
        }
    }
    return NULL;
}

static void refill(uint64_t now)
{
    if (s_tokens >= BURST) {
        s_token_at = now;
        return;
    }
    uint64_t n = (now - s_token_at) / PACE_MS;
    if (n == 0) {
        return;
    }
    if (s_tokens + n >= BURST) {
        s_tokens   = BURST;
        s_token_at = now;
    } else {
        s_tokens   += (uint32_t)n;
        s_token_at += n * PACE_MS;
    }
}

/* Highest priority, then oldest, with a free destination; also gives the next end of a hold. */
static tx_entry_t *pick(uint64_t now, uint64_t *wake)
{
    tx_entry_t *best = NULL;
    for (size_t i = 0; i < BLEMESH_TX_POOL_SIZE; i++) {
        tx_entry_t *e = &s_pool[i];
        if (e->state != ST_QUEUED) {
            continue;
        }
        if (e->hold_until > now) {
            if (e->hold_until < *wake) {
                *wake = e->hold_until;
            }
            continue;
        }
        if (e->acked && find_in_flight(e->dst, 0) != NULL) {
            continue;
        }
        if (best == NULL || e->prio < best->prio ||
                (e->prio == best->prio && e->seq < best->seq)) {
            best = e;
        }
    }
    return best;
}

/* Gives the sender of a configurator or Node Reset message the result that no stack event gives. */
static void deliver(tx_kind_t kind, blemesh_addr_t dst, uint32_t opcode, int status)
{
    blemesh_msg_t m = { .kind = BLEMESH_MSG_CFG_EVT };
    m.u.cfg.addr   = dst;
    m.u.cfg.opcode = opcode;
    m.u.cfg.status = status;
    if (kind == KIND_CFG) {
        blemesh_configurator_on_reply(&m);
    } else if (kind == KIND_RESET) {
        (void)blemesh_node_reset_on_cfg(&m);
    }
}

static void send(tx_entry_t *e, uint64_t now)
{
    esp_err_t err = ESP_OK;
    switch ((tx_kind_t)e->kind) {
    case KIND_SET: {
        blemesh_addr_t        addr  = e->addr;
        blemesh_state_value_t val   = e->u.set.val;
        uint32_t              trans = e->u.set.transition_ms;
        free_entry(e);
        if (blemesh_dispatcher_send_set(addr, &val, trans) == ESP_OK) {
            blemesh_pending_on_sent(addr, val.id);
        } else {
            blemesh_pending_on_send_failed(addr, val.id);
        }
        return;
    }
    case KIND_VENDOR:
        err = blemesh_dispatcher_send_vendor(e->addr, e->u.vendor.company_id, e->u.vendor.opcode,
                                             e->u.vendor.data, e->u.vendor.len);
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "vendor send to 0x%04x failed: %s", e->addr, esp_err_to_name(err));
        }
        free_entry(e);
        return;
    case KIND_GET:
        err = blemesh_dispatcher_send_get(e->addr, e->u.state_id);
        blemesh_pending_on_sent(e->addr, e->u.state_id);
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "Get to 0x%04x failed: %s", e->dst, esp_err_to_name(err));
        }
        if (err != ESP_OK || !e->acked) {
            free_entry(e);
            return;
        }
        break;
    case KIND_CFG:
        err = blemesh_configurator_tx_send(e->dst, e->opcode);
        break;
    case KIND_RESET:
        err = blemesh_node_reset_tx_send(e->dst);
        break;
    }

    if (err == ESP_ERR_NOT_FOUND) {
        /* The sender dropped the message; the token is not used. */
        free_entry(e);
        s_tokens++;
        return;
    }
    if (err != ESP_OK) {
        tx_kind_t      kind   = (tx_kind_t)e->kind;
        blemesh_addr_t dst    = e->dst;
        uint32_t       opcode = e->opcode;
        free_entry(e);
        deliver(kind, dst, opcode, -EIO);
        return;
    }
    e->state = ST_IN_FLIGHT;
    blemesh_deadline_set(BLEMESH_DL_TX, e->dst, now + e->timeout_ms +
                         CONFIG_BLEMESH_MGR_CFG_STEP_WATCHDOG_MARGIN_S * 1000ULL);
}

static void pump(void)
{
    /* A sender can queue a message from send(); the outer loop then picks it up. */
    if (s_pumping) {
        s_again = true;
        return;
    }
    s_pumping = true;
    uint64_t wake;
    do {
        s_again = false;
        wake = UINT64_MAX;
        uint64_t now = blemesh_now_ms();
        refill(now);
        for (;;) {
            tx_entry_t *e = pick(now, &wake);
            if (e == NULL) {
                break;
            }
            uint32_t need = e->prio == BLEMESH_TX_HIGH ? 1 : LOW_NEED;
            if (s_tokens < need) {
                uint64_t at = s_token_at + (uint64_t)(need - s_tokens) * PACE_MS;
                if (at < wake) {
                    wake = at;
                }
                break;
            }
            s_tokens--;
            send(e, now);
        }
    } while (s_again);
    s_pumping = false;
    if (wake == UINT64_MAX) {
        blemesh_deadline_cancel(BLEMESH_DL_TX, PACER_KEY);
    } else {
        blemesh_deadline_set(BLEMESH_DL_TX, PACER_KEY, wake);
    }
}

void blemesh_tx_clear_all(void)
{
    for (size_t i = 0; i < BLEMESH_TX_POOL_SIZE; i++) {
        if (s_pool[i].state == ST_IN_FLIGHT) {
            blemesh_deadline_cancel(BLEMESH_DL_TX, s_pool[i].dst);
        }
        if (s_pool[i].state != ST_FREE) {
            free_entry(&s_pool[i]);
        }
    }
    blemesh_deadline_cancel(BLEMESH_DL_TX, PACER_KEY);
}

esp_err_t blemesh_tx_init(void)
{
    blemesh_tx_clear_all();
    s_seq      = 0;
    s_tokens   = BURST;
    s_token_at = blemesh_now_ms();
    s_pumping  = false;
    s_again    = false;
    return ESP_OK;
}

void blemesh_tx_clear_for(blemesh_addr_t addr, uint8_t count)
{
    for (size_t i = 0; i < BLEMESH_TX_POOL_SIZE; i++) {
        tx_entry_t *e = &s_pool[i];
        /* The configurator and Node Reset own their queued messages. */
        if (e->state != ST_QUEUED || e->kind == KIND_CFG || e->kind == KIND_RESET) {
            continue;
        }
        if ((e->addr >= addr && e->addr < addr + count) ||
                (e->dst >= addr && e->dst < addr + count)) {
            free_entry(e);
        }
    }
}

esp_err_t blemesh_tx_set(blemesh_addr_t addr, const blemesh_state_value_t *val, uint32_t transition_ms)
{
    for (size_t i = 0; i < BLEMESH_TX_POOL_SIZE; i++) {
        tx_entry_t *e = &s_pool[i];
        if (e->state == ST_QUEUED && e->kind == KIND_SET && e->addr == addr &&
                e->u.set.val.id == val->id) {
            e->u.set.val           = *val;
            e->u.set.transition_ms = transition_ms;
            return ESP_OK;
        }
    }
    tx_entry_t *e = alloc(BLEMESH_TX_HIGH, KIND_SET);
    if (e == NULL) {
        return ESP_ERR_NO_MEM;
    }
    e->addr                = addr;
    e->dst                 = addr;
    e->u.set.val           = *val;
    e->u.set.transition_ms = transition_ms;
    pump();
    return ESP_OK;
}

esp_err_t blemesh_tx_get(blemesh_addr_t addr, blemesh_state_id_t state_id, blemesh_tx_prio_t prio)
{
    uint32_t opcode = 0;
    blemesh_addr_t dst = blemesh_dispatcher_get_target(addr, state_id, &opcode);
    if (dst == 0) {
        return ESP_ERR_INVALID_STATE;
    }
    for (size_t i = 0; i < BLEMESH_TX_POOL_SIZE; i++) {
        tx_entry_t *e = &s_pool[i];
        if (e->state == ST_QUEUED && e->kind == KIND_GET && e->addr == addr &&
                e->u.state_id == state_id) {
            if (prio < e->prio) {
                e->prio = (uint8_t)prio;
                pump();
            }
            return ESP_OK;
        }
    }
    tx_entry_t *e = alloc(prio, KIND_GET);
    if (e == NULL) {
        return ESP_ERR_NO_MEM;
    }
    e->addr       = addr;
    e->dst        = dst;
    e->opcode     = opcode;
    /* Group Gets get no completion event. */
    e->acked      = ESP_BLE_MESH_ADDR_IS_UNICAST(dst);
    e->timeout_ms = g_blemesh_ctx.cfg.set_confirm_timeout_ms;
    e->u.state_id = state_id;
    pump();
    return ESP_OK;
}

esp_err_t blemesh_tx_vendor(blemesh_addr_t addr, uint16_t company_id, uint32_t opcode,
                            const uint8_t *data, size_t len)
{
    uint8_t *copy = NULL;
    if (len > 0) {
        copy = malloc(len);
        if (copy == NULL) {
            return ESP_ERR_NO_MEM;
        }
        memcpy(copy, data, len);
    }
    tx_entry_t *e = alloc(BLEMESH_TX_HIGH, KIND_VENDOR);
    if (e == NULL) {
        free(copy);
        return ESP_ERR_NO_MEM;
    }
    e->addr                = addr;
    e->dst                 = addr;
    e->u.vendor.company_id = company_id;
    e->u.vendor.opcode     = opcode;
    e->u.vendor.len        = len;
    e->u.vendor.data       = copy;
    pump();
    return ESP_OK;
}

static esp_err_t queue_acked(tx_kind_t kind, blemesh_addr_t dst, uint32_t opcode, uint32_t timeout_ms)
{
    tx_entry_t *e = find_queued(kind, kind == KIND_CFG ? 0 : dst);
    if (e == NULL) {
        e = alloc(BLEMESH_TX_HIGH, kind);
        if (e == NULL) {
            return ESP_ERR_NO_MEM;
        }
    }
    /* A configurator entry has addr 0, so there is only one queued step. */
    e->addr       = kind == KIND_CFG ? 0 : dst;
    e->dst        = dst;
    e->opcode     = opcode;
    e->acked      = true;
    e->timeout_ms = timeout_ms;
    pump();
    return ESP_OK;
}

esp_err_t blemesh_tx_cfg(blemesh_addr_t dst, uint32_t opcode, uint32_t timeout_ms)
{
    return queue_acked(KIND_CFG, dst, opcode, timeout_ms);
}

esp_err_t blemesh_tx_reset(blemesh_addr_t addr, uint32_t timeout_ms)
{
    return queue_acked(KIND_RESET, addr, ESP_BLE_MESH_MODEL_OP_NODE_RESET, timeout_ms);
}

void blemesh_tx_drop_cfg(void)
{
    tx_entry_t *e = find_queued(KIND_CFG, 0);
    if (e != NULL) {
        free_entry(e);
    }
}

bool blemesh_tx_on_complete(blemesh_addr_t dst, uint32_t opcode, int status)
{
    tx_entry_t *e = find_in_flight(dst, opcode);
    if (e == NULL) {
        return true;
    }
    blemesh_deadline_cancel(BLEMESH_DL_TX, dst);
    if (status == -EBUSY) {
        /* The stack still holds an older message to dst; send this one again later. */
        e->state      = ST_QUEUED;
        e->hold_until = blemesh_now_ms() + BUSY_HOLD_MS;
        pump();
        return false;
    }
    free_entry(e);
    pump();
    return true;
}

void blemesh_tx_on_deadline(uint32_t key)
{
    if (key == PACER_KEY) {
        pump();
        return;
    }
    tx_entry_t *e = find_in_flight((blemesh_addr_t)key, 0);
    if (e == NULL) {
        return;
    }
    ESP_LOGW(TAG, "no completion from 0x%04x for op 0x%06" PRIx32 ", back-stop expired", e->dst, e->opcode);
    tx_kind_t      kind   = (tx_kind_t)e->kind;
    blemesh_addr_t dst    = e->dst;
    uint32_t       opcode = e->opcode;
    free_entry(e);
    deliver(kind, dst, opcode, -1);
    pump();
}
