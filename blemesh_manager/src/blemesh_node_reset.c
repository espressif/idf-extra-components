/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file blemesh_node_reset.c
 * @brief Config Node Reset with retries; the stack keeps the device key until the node answers.
 */

#include <errno.h>
#include <stdio.h>
#include <string.h>

#include "esp_log.h"
#include "nvs.h"

#include "esp_ble_mesh_defs.h"
#include "esp_ble_mesh_config_model_api.h"
#include "esp_ble_mesh_networking_api.h"

#include "blemesh_internal.h"

#define TAG "blemesh_rst"

/* One slot for each stack node, so a removed node always gets its retries. */
#define RESET_SLOTS          CONFIG_BLE_MESH_MAX_PROV_NODES
#define RESET_TICK_MS        1000
#define RESET_NVS_NAMESPACE  "blemesh_rst"

typedef struct {
    blemesh_addr_t addr;          /* 0 when the slot is free */
    uint8_t        uuid[16];
    bool           has_uuid;
    uint8_t        retries_left;
    bool           retry_due;     /* resend on the next tick */
    uint32_t       try_ms;        /* client message timeout of each Node Reset */
    uint64_t       deadline_ms;
} reset_slot_t;

static reset_slot_t s_slots[RESET_SLOTS];
static bool s_signal_idle;
/* Time by which every Node Reset of a RESET_ALL ends; 0 until RESET_ALL runs. Guarded by s_lock. */
static uint64_t s_idle_by;
/* While true, a new Node Reset uses short tries and ends by s_all_deadline. */
static bool     s_all;
static uint64_t s_all_deadline;
/* Guards addr and uuid, which the BTC task reads in blemesh_node_reset_blocks_uuid. */
static portMUX_TYPE s_lock = portMUX_INITIALIZER_UNLOCKED;

esp_err_t blemesh_node_reset_init(void)
{
    if (g_blemesh_ctx.reset_idle == NULL) {
        g_blemesh_ctx.reset_idle = xSemaphoreCreateBinary();
    }
    return g_blemesh_ctx.reset_idle != NULL ? ESP_OK : ESP_ERR_NO_MEM;
}

static uint64_t reset_deadline_ms(uint32_t try_ms)
{
    uint64_t per_try_ms = (uint64_t)try_ms + CONFIG_BLEMESH_MGR_CFG_STEP_WATCHDOG_MARGIN_S * 1000ULL;
    return (CONFIG_BLEMESH_MGR_CFG_STEP_RETRIES + 1) * per_try_ms;
}

static void arm_timer(void)
{
    blemesh_deadline_set(BLEMESH_DL_RESET, 0, blemesh_now_ms() + RESET_TICK_MS);
}

static bool any_slot_used(void)
{
    for (size_t i = 0; i < RESET_SLOTS; i++) {
        if (s_slots[i].addr != 0) {
            return true;
        }
    }
    return false;
}

static reset_slot_t *find_slot(blemesh_addr_t addr)
{
    for (size_t i = 0; i < RESET_SLOTS; i++) {
        if (s_slots[i].addr == addr) {
            return &s_slots[i];
        }
    }
    return NULL;
}

static void mark_key(blemesh_addr_t addr, char key[NVS_KEY_NAME_MAX_SIZE])
{
    snprintf(key, NVS_KEY_NAME_MAX_SIZE, "rst_%04x", addr);
}

static void mark_set(blemesh_addr_t addr)
{
    nvs_handle_t h;
    esp_err_t err = nvs_open(RESET_NVS_NAMESPACE, NVS_READWRITE, &h);
    if (err == ESP_OK) {
        char key[NVS_KEY_NAME_MAX_SIZE];
        mark_key(addr, key);
        err = nvs_set_u8(h, key, 1);
        if (err == ESP_OK) {
            err = nvs_commit(h);
        }
        nvs_close(h);
    }
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "reset mark for 0x%04x failed: %s", addr, esp_err_to_name(err));
    }
}

static void mark_erase(blemesh_addr_t addr)
{
    nvs_handle_t h;
    if (nvs_open(RESET_NVS_NAMESPACE, NVS_READWRITE, &h) != ESP_OK) {
        return;
    }
    char key[NVS_KEY_NAME_MAX_SIZE];
    mark_key(addr, key);
    if (nvs_erase_key(h, key) == ESP_OK) {
        (void)nvs_commit(h);
    }
    nvs_close(h);
}

bool blemesh_node_reset_is_marked(blemesh_addr_t addr)
{
    nvs_handle_t h;
    if (nvs_open(RESET_NVS_NAMESPACE, NVS_READONLY, &h) != ESP_OK) {
        return false;
    }
    char key[NVS_KEY_NAME_MAX_SIZE];
    mark_key(addr, key);
    uint8_t v = 0;
    esp_err_t err = nvs_get_u8(h, key, &v);
    nvs_close(h);
    return err == ESP_OK;
}

esp_err_t blemesh_node_reset_tx_send(blemesh_addr_t addr)
{
    reset_slot_t *s = addr != 0 ? find_slot(addr) : NULL;
    if (s == NULL) {
        return ESP_ERR_NOT_FOUND;
    }
    if (g_blemesh_ctx.models.config_client == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    esp_ble_mesh_client_common_param_t common = {
        .opcode       = ESP_BLE_MESH_MODEL_OP_NODE_RESET,
        .model        = g_blemesh_ctx.models.config_client,
        .ctx.net_idx  = 0x0000,
        .ctx.app_idx  = 0x0000,
        .ctx.addr     = addr,
        .ctx.send_ttl = g_blemesh_ctx.cfg.default_ttl,
        .msg_timeout  = s->try_ms,
    };
    esp_ble_mesh_cfg_client_set_state_t reset_state = { 0 };
    esp_err_t err = esp_ble_mesh_config_client_set_state(&common, &reset_state);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "node_reset send to 0x%04x failed: %s", addr, esp_err_to_name(err));
    }
    return err;
}

static void check_idle(void)
{
    if (s_signal_idle && !any_slot_used()) {
        s_signal_idle = false;
        (void)xSemaphoreGive(g_blemesh_ctx.reset_idle);
    }
}

static void free_slot(reset_slot_t *s)
{
    taskENTER_CRITICAL(&s_lock);
    s->addr     = 0;
    s->has_uuid = false;
    taskEXIT_CRITICAL(&s_lock);
    if (!any_slot_used()) {
        blemesh_deadline_cancel(BLEMESH_DL_RESET, 0);
    }
    check_idle();
}

static void finish(reset_slot_t *s)
{
    (void)esp_ble_mesh_provisioner_delete_node_with_addr(s->addr);
    mark_erase(s->addr);
    free_slot(s);
}

static void attempt(reset_slot_t *s);

/* Uses one retry: sends now, or sets retry_due for the next tick. */
static void retry(reset_slot_t *s, bool now)
{
    if (s->retries_left == 0) {
        ESP_LOGW(TAG, "0x%04x sent no Node Reset Status, deleting it anyway", s->addr);
        finish(s);
        return;
    }
    s->retries_left--;
    s->retry_due = !now;
    if (now) {
        attempt(s);
    }
}

/* A full TX pool uses no retry; a send error comes back as a Config event and uses one. */
static void attempt(reset_slot_t *s)
{
    s->retry_due = false;
    if (blemesh_tx_reset(s->addr, s->try_ms) != ESP_OK) {
        s->retry_due = true;
    }
}

void blemesh_node_reset_start(blemesh_addr_t addr)
{
    if (addr == 0 || find_slot(addr) != NULL) {
        return;
    }
    reset_slot_t *s = find_slot(0);
    if (s == NULL || g_blemesh_ctx.models.config_client == NULL) {
        ESP_LOGW(TAG, "0x%04x is deleted with no Node Reset", addr);
        (void)esp_ble_mesh_provisioner_delete_node_with_addr(addr);
        mark_erase(addr);
        return;
    }
    mark_set(addr);
    const esp_ble_mesh_node_t *node = esp_ble_mesh_provisioner_get_node_with_addr(addr);
    taskENTER_CRITICAL(&s_lock);
    s->addr     = addr;
    s->has_uuid = (node != NULL);
    if (node != NULL) {
        memcpy(s->uuid, node->dev_uuid, 16);
    }
    taskEXIT_CRITICAL(&s_lock);
    s->retries_left = CONFIG_BLEMESH_MGR_CFG_STEP_RETRIES;
    s->try_ms       = s_all ? CONFIG_BLEMESH_MGR_RESET_ALL_TRY_MS : g_blemesh_ctx.cfg.set_confirm_timeout_ms;
    s->deadline_ms  = blemesh_now_ms() + reset_deadline_ms(s->try_ms);
    if (s_all && s_all_deadline < s->deadline_ms) {
        s->deadline_ms = s_all_deadline;
    }
    ESP_LOGI(TAG, "node_reset 0x%04x", addr);
    attempt(s);
    if (any_slot_used()) {
        arm_timer();
    }
}

bool blemesh_node_reset_on_cfg(const blemesh_msg_t *msg)
{
    if (msg->u.cfg.opcode != ESP_BLE_MESH_MODEL_OP_NODE_RESET) {
        return false;
    }
    reset_slot_t *s = msg->u.cfg.addr != 0 ? find_slot(msg->u.cfg.addr) : NULL;
    if (s == NULL) {
        return true;
    }
    if (msg->u.cfg.status == 0) {
        ESP_LOGI(TAG, "0x%04x confirmed Node Reset", s->addr);
        finish(s);
    } else if (msg->u.cfg.status == -EBUSY) {
        /* Another message to this DST is in flight; the deadline limits the wait. */
        s->retry_due = true;
    } else {
        /* A timeout resends now; a send error waits for the next tick. */
        retry(s, msg->u.cfg.status == -1);
    }
    return true;
}

void blemesh_node_reset_on_tick(void)
{
    uint64_t now = blemesh_now_ms();
    for (size_t i = 0; i < RESET_SLOTS; i++) {
        reset_slot_t *s = &s_slots[i];
        if (s->addr == 0) {
            continue;
        }
        if (now >= s->deadline_ms) {
            ESP_LOGW(TAG, "0x%04x Node Reset deadline expired, deleting it", s->addr);
            finish(s);
        } else if (s->retry_due) {
            attempt(s);
        }
    }
    if (any_slot_used()) {
        arm_timer();
    }
}

bool blemesh_node_reset_blocks_uuid(const uint8_t uuid[16])
{
    bool found = false;
    taskENTER_CRITICAL(&s_lock);
    for (size_t i = 0; i < RESET_SLOTS && !found; i++) {
        found = s_slots[i].addr != 0 && s_slots[i].has_uuid &&
                memcmp(s_slots[i].uuid, uuid, 16) == 0;
    }
    taskEXIT_CRITICAL(&s_lock);
    return found;
}

void blemesh_node_reset_cancel(blemesh_addr_t addr)
{
    if (addr == 0) {
        return;
    }
    /* A mark with no slot is also out of date, so erase it in all cases. */
    mark_erase(addr);
    reset_slot_t *s = find_slot(addr);
    if (s == NULL) {
        return;
    }
    ESP_LOGW(TAG, "0x%04x provisioned again, Node Reset cancelled", addr);
    free_slot(s);
}

void blemesh_node_reset_resume(void)
{
    const esp_ble_mesh_node_t **table = esp_ble_mesh_provisioner_get_node_table_entry();
    if (table == NULL) {
        return;
    }
    for (size_t i = 0; i < CONFIG_BLE_MESH_MAX_PROV_NODES; i++) {
        if (table[i] != NULL && blemesh_node_reset_is_marked(table[i]->unicast_addr)) {
            ESP_LOGI(TAG, "0x%04x resumes its Node Reset", table[i]->unicast_addr);
            blemesh_node_reset_start(table[i]->unicast_addr);
        }
    }
}

void blemesh_node_reset_clear_all(bool erase_marks)
{
    taskENTER_CRITICAL(&s_lock);
    memset(s_slots, 0, sizeof(s_slots));
    s_idle_by = 0;
    taskEXIT_CRITICAL(&s_lock);
    s_signal_idle = false;
    s_all         = false;
    blemesh_deadline_cancel(BLEMESH_DL_RESET, 0);
    if (!erase_marks) {
        return;
    }
    nvs_handle_t h;
    if (nvs_open(RESET_NVS_NAMESPACE, NVS_READWRITE, &h) == ESP_OK) {
        if (nvs_erase_all(h) == ESP_OK) {
            (void)nvs_commit(h);
        }
        nvs_close(h);
    }
}

void blemesh_node_reset_begin_all(size_t count)
{
    /* The pacer needs count tokens before each node has had its first Node Reset. */
    s_all          = true;
    s_all_deadline = blemesh_now_ms() + (uint64_t)count * CONFIG_BLEMESH_MGR_TX_PACE_MS +
                     CONFIG_BLEMESH_MGR_RESET_ALL_TIMEOUT_S * 1000ULL;
    /* Node Resets that started before also end by the shared deadline. */
    for (size_t i = 0; i < RESET_SLOTS; i++) {
        if (s_slots[i].addr != 0 && s_slots[i].deadline_ms > s_all_deadline) {
            s_slots[i].deadline_ms = s_all_deadline;
        }
    }
}

void blemesh_node_reset_signal_when_idle(void)
{
    uint64_t latest = blemesh_now_ms();
    for (size_t i = 0; i < RESET_SLOTS; i++) {
        if (s_slots[i].addr != 0 && s_slots[i].deadline_ms > latest) {
            latest = s_slots[i].deadline_ms;
        }
    }
    taskENTER_CRITICAL(&s_lock);
    /* Two ticks of margin: a slot ends on the first tick after its deadline. */
    s_idle_by = latest + 2 * RESET_TICK_MS;
    taskEXIT_CRITICAL(&s_lock);
    s_signal_idle = true;
    check_idle();
}

void blemesh_node_reset_prepare_wait(void)
{
    taskENTER_CRITICAL(&s_lock);
    s_idle_by = 0;
    taskEXIT_CRITICAL(&s_lock);
    if (g_blemesh_ctx.reset_idle != NULL) {
        (void)xSemaphoreTake(g_blemesh_ctx.reset_idle, 0);
    }
}

bool blemesh_node_reset_wait_idle(void)
{
    if (g_blemesh_ctx.reset_idle == NULL) {
        return false;
    }
    /* Until RESET_ALL runs, allow one full deadline for the messages queued before it. */
    uint64_t end = blemesh_now_ms() + reset_deadline_ms(g_blemesh_ctx.cfg.set_confirm_timeout_ms) +
                   2 * RESET_TICK_MS;
    for (;;) {
        taskENTER_CRITICAL(&s_lock);
        uint64_t idle_by = s_idle_by;
        taskEXIT_CRITICAL(&s_lock);
        if (idle_by != 0) {
            end = idle_by;
        }
        uint64_t now = blemesh_now_ms();
        if (now >= end) {
            return false;
        }
        if (xSemaphoreTake(g_blemesh_ctx.reset_idle, pdMS_TO_TICKS(end - now) + 1) == pdTRUE) {
            return true;
        }
    }
}
