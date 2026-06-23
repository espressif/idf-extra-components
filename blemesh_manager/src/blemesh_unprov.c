/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file blemesh_unprov.c
 * @brief Unprovisioned devices that wait for approval, in manual approval mode.
 *
 * The BTC task adds and refreshes entries from beacons; the manager task removes them and fires
 * the callbacks. A spinlock guards the tables, as the approve and reject APIs run on any task.
 * A reject frees the entry and keeps only the UUID, so rejections never block a new device.
 * A window close keeps approved entries, so their provisioning still starts at the next beacon.
 */

#include <string.h>

#include "esp_log.h"

#include "blemesh_internal.h"

#define TAG "blemesh_unprov"

typedef struct {
    bool     used;
    bool     announced;     /**< on_unprov_found has fired */
    bool     approved;
    uint8_t  uuid[16];
    uint8_t  addr[6];
    uint8_t  addr_type;
    uint16_t oob_info;
    int8_t   rssi;
    uint64_t last_seen_ms;
} unprov_entry_t;

static unprov_entry_t s_list[CONFIG_BLEMESH_MGR_UNPROV_LIST_SIZE];
/* Ring of rejected UUIDs: when full, a new reject overwrites the oldest. */
static uint8_t        s_rejected[CONFIG_BLEMESH_MGR_UNPROV_REJECT_LIST_SIZE][16];
static size_t         s_rejected_count;
static size_t         s_rejected_next;
static portMUX_TYPE   s_lock = portMUX_INITIALIZER_UNLOCKED;

static void unprov_timer_cb(TimerHandle_t t)
{
    (void)t;
    blemesh_msg_t m = { .kind = BLEMESH_MSG_UNPROV_TICK };
    (void)blemesh_post(&m);
}

/* Caller holds s_lock. */
static unprov_entry_t *find(const uint8_t uuid[16])
{
    for (size_t i = 0; i < CONFIG_BLEMESH_MGR_UNPROV_LIST_SIZE; i++) {
        if (s_list[i].used && memcmp(s_list[i].uuid, uuid, 16) == 0) {
            return &s_list[i];
        }
    }
    return NULL;
}

/* Caller holds s_lock. */
static bool is_rejected(const uint8_t uuid[16])
{
    for (size_t i = 0; i < s_rejected_count; i++) {
        if (memcmp(s_rejected[i], uuid, 16) == 0) {
            return true;
        }
    }
    return false;
}

/* Caller holds s_lock. */
static void add_rejected(const uint8_t uuid[16])
{
    memcpy(s_rejected[s_rejected_next], uuid, 16);
    s_rejected_next = (s_rejected_next + 1) % CONFIG_BLEMESH_MGR_UNPROV_REJECT_LIST_SIZE;
    if (s_rejected_count < CONFIG_BLEMESH_MGR_UNPROV_REJECT_LIST_SIZE) {
        s_rejected_count++;
    }
}

static void to_public(const unprov_entry_t *e, blemesh_unprov_device_t *out)
{
    static const char hex[] = "0123456789abcdef";
    memcpy(out->uuid, e->uuid, 16);
    char *p = out->uuid_str;
    for (int j = 0; j < 16; j++) {
        *p++ = hex[(e->uuid[j] >> 4) & 0xF];
        *p++ = hex[e->uuid[j] & 0xF];
        if (j == 3 || j == 5 || j == 7 || j == 9) {
            *p++ = '-';
        }
    }
    *p = '\0';
    memcpy(out->addr, e->addr, sizeof(out->addr));
    out->addr_type = e->addr_type;
    out->oob_info  = e->oob_info;
    out->rssi      = e->rssi;
    out->approved  = e->approved;
}

static void fire_gone(const uint8_t uuid[16])
{
    if (g_blemesh_ctx.cb.on_unprov_gone) {
        g_blemesh_ctx.cb.on_unprov_gone(uuid);
    }
}

esp_err_t blemesh_unprov_init(void)
{
    memset(s_list, 0, sizeof(s_list));
    s_rejected_count = 0;
    s_rejected_next  = 0;
    g_blemesh_ctx.unprov_timer = xTimerCreate("ble_mgr_unprov", pdMS_TO_TICKS(BLEMESH_UNPROV_TICK_MS),
                                              pdTRUE, NULL, unprov_timer_cb);
    return g_blemesh_ctx.unprov_timer ? ESP_OK : ESP_ERR_NO_MEM;
}

bool blemesh_unprov_on_beacon(const uint8_t uuid[16], const uint8_t addr[6], uint8_t addr_type,
                              uint16_t oob_info, int8_t rssi)
{
    uint64_t now = blemesh_now_ms();
    bool added = false;
    bool claimed = false;

    taskENTER_CRITICAL(&s_lock);
    /* A closed window lists no new device; a listed (approved) device still refreshes. */
    bool skip = is_rejected(uuid);
    unprov_entry_t *e = skip ? NULL : find(uuid);
    if (e == NULL && !skip && g_blemesh_ctx.commissioning_open) {
        for (size_t i = 0; i < CONFIG_BLEMESH_MGR_UNPROV_LIST_SIZE; i++) {
            if (!s_list[i].used) {
                e = &s_list[i];
                memset(e, 0, sizeof(*e));
                e->used = true;
                memcpy(e->uuid, uuid, 16);
                added = true;
                break;
            }
        }
    }
    if (e) {
        memcpy(e->addr, addr, sizeof(e->addr));
        e->addr_type    = addr_type;
        e->oob_info     = oob_info;
        e->rssi         = rssi;
        e->last_seen_ms = now;
        /* Claim the slot under s_lock, so a reject cannot slip in before the stack queues it. */
        if (e->approved && !g_blemesh_ctx.provisioning_busy) {
            memcpy(g_blemesh_ctx.prov_wait_uuid, uuid, 16);
            g_blemesh_ctx.provisioning_busy = true;
            claimed = true;
        }
    }
    taskEXIT_CRITICAL(&s_lock);

    /* Only a new entry posts, so a beacon storm does not flood the queue; the tick retries a lost post. */
    if (added) {
        blemesh_msg_t m = { .kind = BLEMESH_MSG_UNPROV_FOUND };
        memcpy(m.u.unprov.uuid, uuid, 16);
        (void)blemesh_post(&m);
    }
    return claimed;
}

esp_err_t blemesh_unprov_approve(const uint8_t uuid[16])
{
    esp_err_t err = ESP_ERR_NOT_FOUND;
    taskENTER_CRITICAL(&s_lock);
    unprov_entry_t *e = find(uuid);
    if (e) {
        e->approved = true;
        err = ESP_OK;
    }
    taskEXIT_CRITICAL(&s_lock);
    return err;
}

/* Caller holds s_lock; the BTC task claims a listed device under it. */
static bool in_provisioning(const uint8_t uuid[16])
{
    return g_blemesh_ctx.provisioning_busy && memcmp(g_blemesh_ctx.prov_wait_uuid, uuid, 16) == 0;
}

esp_err_t blemesh_unprov_reject(const uint8_t uuid[16])
{
    esp_err_t err = ESP_ERR_NOT_FOUND;
    bool notify = false;
    taskENTER_CRITICAL(&s_lock);
    unprov_entry_t *e = find(uuid);
    if (e && in_provisioning(uuid)) {
        err = ESP_ERR_INVALID_STATE;
    } else if (e) {
        notify = e->announced;
        e->used = false;
        add_rejected(uuid);
        err = ESP_OK;
    }
    taskEXIT_CRITICAL(&s_lock);

    if (notify) {
        blemesh_msg_t m = { .kind = BLEMESH_MSG_UNPROV_GONE };
        memcpy(m.u.unprov.uuid, uuid, 16);
        (void)blemesh_post(&m);
    }
    return err;
}

void blemesh_unprov_snapshot(blemesh_unprov_device_t *out, size_t *count)
{
    size_t cap = *count;
    size_t n = 0;
    taskENTER_CRITICAL(&s_lock);
    for (size_t i = 0; i < CONFIG_BLEMESH_MGR_UNPROV_LIST_SIZE; i++) {
        const unprov_entry_t *e = &s_list[i];
        if (!e->used) {
            continue;
        }
        if (out && n < cap) {
            to_public(e, &out[n]);
        }
        n++;
    }
    taskEXIT_CRITICAL(&s_lock);
    *count = n;
}

/* Manager task. A listed entry that has not been announced is announced here. */
static bool announce(const uint8_t uuid[16])
{
    blemesh_unprov_device_t dev;
    bool fire = false;
    taskENTER_CRITICAL(&s_lock);
    unprov_entry_t *e = find(uuid);
    if (e && !e->announced) {
        e->announced = true;
        to_public(e, &dev);
        fire = true;
    }
    taskEXIT_CRITICAL(&s_lock);

    if (fire && g_blemesh_ctx.cb.on_unprov_found) {
        g_blemesh_ctx.cb.on_unprov_found(&dev);
    }
    return fire;
}

void blemesh_unprov_on_found(const blemesh_msg_t *msg)
{
    (void)announce(msg->u.unprov.uuid);
}

void blemesh_unprov_on_gone(const blemesh_msg_t *msg)
{
    fire_gone(msg->u.unprov.uuid);
}

/* Manager task: the tick only matters while the window is open or an approved device waits. */
static void stop_tick_if_idle(void)
{
    size_t n = 0;
    blemesh_unprov_snapshot(NULL, &n);
    if (!g_blemesh_ctx.commissioning_open && n == 0 && g_blemesh_ctx.unprov_timer) {
        (void)xTimerStop(g_blemesh_ctx.unprov_timer, 0);
    }
}

void blemesh_unprov_on_tick(void)
{
    uint64_t now = blemesh_now_ms();
    uint64_t stale_ms = (uint64_t)CONFIG_BLEMESH_MGR_UNPROV_STALE_S * 1000u;

    for (size_t i = 0; i < CONFIG_BLEMESH_MGR_UNPROV_LIST_SIZE; i++) {
        uint8_t uuid[16];
        bool stale = false;
        bool notify = false;
        bool unannounced = false;

        taskENTER_CRITICAL(&s_lock);
        unprov_entry_t *e = &s_list[i];
        if (e->used) {
            memcpy(uuid, e->uuid, 16);
            /* The device in provisioning sends no beacons on the link, so it never goes stale. */
            if (!in_provisioning(e->uuid) && e->last_seen_ms + stale_ms <= now) {
                stale = true;
                notify = e->announced;
                e->used = false;
            } else {
                unannounced = !e->announced;
            }
        }
        taskEXIT_CRITICAL(&s_lock);

        if (stale) {
            ESP_LOGD(TAG, "unprovisioned device stale, dropped");
            if (notify) {
                fire_gone(uuid);
            }
        } else if (unannounced) {
            (void)announce(uuid);
        }
    }
    stop_tick_if_idle();
}

void blemesh_unprov_remove(const uint8_t uuid[16])
{
    bool notify = false;
    taskENTER_CRITICAL(&s_lock);
    unprov_entry_t *e = find(uuid);
    if (e) {
        notify = e->announced;
        e->used = false;
    }
    taskEXIT_CRITICAL(&s_lock);

    if (notify) {
        fire_gone(uuid);
    }
}

static void drop(bool keep_approved)
{
    taskENTER_CRITICAL(&s_lock);
    s_rejected_count = 0;
    s_rejected_next  = 0;
    taskEXIT_CRITICAL(&s_lock);

    for (size_t i = 0; i < CONFIG_BLEMESH_MGR_UNPROV_LIST_SIZE; i++) {
        uint8_t uuid[16];
        bool notify = false;
        taskENTER_CRITICAL(&s_lock);
        unprov_entry_t *e = &s_list[i];
        if (e->used && !(keep_approved && e->approved)) {
            memcpy(uuid, e->uuid, 16);
            notify = e->announced;
            e->used = false;
        }
        taskEXIT_CRITICAL(&s_lock);

        if (notify) {
            fire_gone(uuid);
        }
    }
    stop_tick_if_idle();
}

void blemesh_unprov_close(void)
{
    drop(true);
}

void blemesh_unprov_clear(void)
{
    drop(false);
}
