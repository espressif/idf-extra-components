/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file blemesh_deadline.c
 * @brief Deadline list with one shared one-shot timer, armed to the earliest deadline.
 */

#include <inttypes.h>
#include <string.h>

#include "esp_log.h"

#include "blemesh_internal.h"

#define TAG "blemesh_dl"

/* One back-stop for each TX pool entry, the TX pacer, and the other owners. */
#define DEADLINE_SLOTS   (BLEMESH_TX_POOL_SIZE + 5)
#define MAX_DELAY_MS     0x7FFFFFFFULL
/* Time to wait for space in the command queue of the timer task. */
#define ARM_WAIT_MS      100

typedef struct {
    bool               used;
    blemesh_dl_owner_t owner;
    uint32_t           key;
    uint64_t           at_ms;
} deadline_t;

static deadline_t   s_list[DEADLINE_SLOTS];
static uint64_t     s_armed_at = UINT64_MAX;
/* Guards the list; reset() and deinit() cancel deadlines from the caller task. */
static portMUX_TYPE s_lock = portMUX_INITIALIZER_UNLOCKED;

static void timer_cb(TimerHandle_t t)
{
    blemesh_msg_t m = { .kind = BLEMESH_MSG_DEADLINE_TICK };
    /* Retries soon; the last period can be much longer than the next deadline. */
    if (blemesh_post(&m) == ESP_FAIL) {
        (void)xTimerChangePeriod(t, 2, 0);
    }
}

esp_err_t blemesh_deadline_init(void)
{
    taskENTER_CRITICAL(&s_lock);
    memset(s_list, 0, sizeof(s_list));
    s_armed_at = UINT64_MAX;
    taskEXIT_CRITICAL(&s_lock);
    if (g_blemesh_ctx.deadline_timer == NULL) {
        g_blemesh_ctx.deadline_timer = xTimerCreate("ble_mgr_dl", 1, pdFALSE, NULL, timer_cb);
    } else {
        (void)xTimerStop(g_blemesh_ctx.deadline_timer, 0);
    }
    return g_blemesh_ctx.deadline_timer != NULL ? ESP_OK : ESP_ERR_NO_MEM;
}

void blemesh_deadline_deinit(void)
{
    if (g_blemesh_ctx.deadline_timer != NULL) {
        (void)xTimerStop(g_blemesh_ctx.deadline_timer, 0);
        (void)xTimerDelete(g_blemesh_ctx.deadline_timer, 0);
        g_blemesh_ctx.deadline_timer = NULL;
    }
    taskENTER_CRITICAL(&s_lock);
    memset(s_list, 0, sizeof(s_list));
    s_armed_at = UINT64_MAX;
    taskEXIT_CRITICAL(&s_lock);
}

static void arm(uint64_t at_ms)
{
    if (g_blemesh_ctx.deadline_timer == NULL) {
        return;
    }
    uint64_t now = blemesh_now_ms();
    uint64_t delay_ms = at_ms > now ? at_ms - now : 1;
    if (delay_ms > MAX_DELAY_MS) {
        delay_ms = MAX_DELAY_MS;
    }
    /* Rounds up, plus one tick, because the current tick has already started. */
    TickType_t ticks = (TickType_t)((delay_ms + portTICK_PERIOD_MS - 1) / portTICK_PERIOD_MS) + 1;
    /* Changes the period and starts the timer. */
    if (xTimerChangePeriod(g_blemesh_ctx.deadline_timer, ticks, pdMS_TO_TICKS(ARM_WAIT_MS)) != pdPASS) {
        ESP_LOGW(TAG, "timer arm failed");
        /* Lets the next set() arm again. */
        taskENTER_CRITICAL(&s_lock);
        s_armed_at = UINT64_MAX;
        taskEXIT_CRITICAL(&s_lock);
    }
}

static deadline_t *find(blemesh_dl_owner_t owner, uint32_t key)
{
    for (size_t i = 0; i < DEADLINE_SLOTS; i++) {
        if (s_list[i].used && s_list[i].owner == owner && s_list[i].key == key) {
            return &s_list[i];
        }
    }
    return NULL;
}

static uint64_t earliest_locked(void)
{
    uint64_t earliest = UINT64_MAX;
    for (size_t i = 0; i < DEADLINE_SLOTS; i++) {
        if (s_list[i].used && s_list[i].at_ms < earliest) {
            earliest = s_list[i].at_ms;
        }
    }
    return earliest;
}

static bool list_empty(void)
{
    for (size_t i = 0; i < DEADLINE_SLOTS; i++) {
        if (s_list[i].used) {
            return false;
        }
    }
    return true;
}

void blemesh_deadline_set(blemesh_dl_owner_t owner, uint32_t key, uint64_t at_ms)
{
    uint64_t arm_at = UINT64_MAX;
    uint64_t now = blemesh_now_ms();
    taskENTER_CRITICAL(&s_lock);
    deadline_t *d = find(owner, key);
    if (d == NULL) {
        for (size_t i = 0; i < DEADLINE_SLOTS && d == NULL; i++) {
            if (!s_list[i].used) {
                d = &s_list[i];
            }
        }
    }
    if (d != NULL) {
        d->used  = true;
        d->owner = owner;
        d->key   = key;
        d->at_ms = at_ms;
        /* A later deadline needs no arm, unless the armed tick is overdue and possibly lost. */
        if (at_ms < s_armed_at) {
            arm_at = at_ms;
        } else if (s_armed_at <= now) {
            arm_at = earliest_locked();
        }
        if (arm_at != UINT64_MAX) {
            s_armed_at = arm_at;
        }
    }
    taskEXIT_CRITICAL(&s_lock);
    if (d == NULL) {
        ESP_LOGE(TAG, "deadline list full (owner=%d key=0x%" PRIx32 ")", (int)owner, key);
        return;
    }
    if (arm_at != UINT64_MAX) {
        arm(arm_at);
    }
}

void blemesh_deadline_cancel(blemesh_dl_owner_t owner, uint32_t key)
{
    bool stop = false;
    taskENTER_CRITICAL(&s_lock);
    deadline_t *d = find(owner, key);
    if (d != NULL) {
        d->used = false;
        /* With entries left, an early tick only rearms. */
        stop = list_empty();
        if (stop) {
            s_armed_at = UINT64_MAX;
        }
    }
    taskEXIT_CRITICAL(&s_lock);
    if (stop && g_blemesh_ctx.deadline_timer != NULL) {
        (void)xTimerStop(g_blemesh_ctx.deadline_timer, 0);
    }
}

static void expire(blemesh_dl_owner_t owner, uint32_t key)
{
    switch (owner) {
    case BLEMESH_DL_PENDING:
        blemesh_pending_on_tick();
        break;
    case BLEMESH_DL_CFG_RETRY:
        blemesh_configurator_on_retry();
        break;
    case BLEMESH_DL_RESET:
        blemesh_node_reset_on_tick();
        break;
    case BLEMESH_DL_TX:
        blemesh_tx_on_deadline(key);
        break;
    case BLEMESH_DL_HEARTBEAT:
        blemesh_heartbeat_on_deadline();
        break;
    default:
        ESP_LOGW(TAG, "deadline for unknown owner %d", (int)owner);
        break;
    }
}

void blemesh_deadline_on_tick(void)
{
    uint64_t now = blemesh_now_ms();
    taskENTER_CRITICAL(&s_lock);
    s_armed_at = UINT64_MAX;
    taskEXIT_CRITICAL(&s_lock);

    for (size_t i = 0; i < DEADLINE_SLOTS; i++) {
        taskENTER_CRITICAL(&s_lock);
        deadline_t d = s_list[i];
        bool due = d.used && d.at_ms <= now;
        if (due) {
            s_list[i].used = false;
        }
        taskEXIT_CRITICAL(&s_lock);
        if (due) {
            expire(d.owner, d.key);
        }
    }

    taskENTER_CRITICAL(&s_lock);
    uint64_t earliest = earliest_locked();
    /* expire() can arm the timer to a later deadline than the earliest one. */
    bool rearm = earliest < s_armed_at;
    if (rearm) {
        s_armed_at = earliest;
    }
    taskEXIT_CRITICAL(&s_lock);
    if (rearm) {
        arm(earliest);
    }
}
