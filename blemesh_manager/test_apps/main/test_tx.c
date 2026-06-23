/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/* Tests for the TX layer and the Get completion path. The client APIs are wrapped at link time. */

#include <errno.h>
#include <string.h>

#include "unity.h"

#include "esp_ble_mesh_defs.h"
#include "esp_ble_mesh_generic_model_api.h"
#include "esp_ble_mesh_lighting_model_api.h"

#include "blemesh_internal.h"
#include "test_cfg_stubs.h"

#define ADDR_A           0x0010
#define ADDR_B           0x0020
#define ADDR_C           0x0030
#define ADDR_GROUP       0xC000
#define TEST_TIMEOUT_MS  100
#define BACKSTOP_MS      (TEST_TIMEOUT_MS + CONFIG_BLEMESH_MGR_CFG_STEP_WATCHDOG_MARGIN_S * 1000)
#define SLACK_MS         300

extern void blemesh_generic_client_cb(esp_ble_mesh_generic_client_cb_event_t event,
                                      esp_ble_mesh_generic_client_cb_param_t *param);

static void drain_queue(void)
{
    blemesh_msg_t m;
    while (xQueueReceive(g_blemesh_ctx.queue, &m, 0) == pdTRUE) {
        blemesh_free_msg(&m);
    }
}

static void tx_setup(void)
{
    static int s_dummy_model;
    if (g_blemesh_ctx.queue == NULL) {
        g_blemesh_ctx.queue = xQueueCreate(8, sizeof(blemesh_msg_t));
        TEST_ASSERT_NOT_NULL(g_blemesh_ctx.queue);
    }
    g_blemesh_ctx.models.generic_onoff_client   = (esp_ble_mesh_model_t *)&s_dummy_model;
    g_blemesh_ctx.models.generic_level_client   = (esp_ble_mesh_model_t *)&s_dummy_model;
    g_blemesh_ctx.models.light_lightness_client = (esp_ble_mesh_model_t *)&s_dummy_model;
    g_blemesh_ctx.cfg.set_confirm_timeout_ms    = TEST_TIMEOUT_MS;
    TEST_ASSERT_EQUAL(ESP_OK, blemesh_deadline_init());
    TEST_ASSERT_EQUAL(ESP_OK, blemesh_tx_init());
    blemesh_pending_init();
    blemesh_dir_clear();
    stub_cfg_reset();
    drain_queue();
}

static void tx_teardown(void)
{
    blemesh_tx_clear_all();
    blemesh_pending_init();
    drain_queue();
}

/* Uses @p n pacer tokens with Gets to group addresses, which complete at once. */
static void use_tokens(int n)
{
    for (int i = 0; i < n; i++) {
        TEST_ASSERT_EQUAL(ESP_OK, blemesh_tx_get(ADDR_GROUP + i, BLEMESH_STATE_ONOFF, BLEMESH_TX_HIGH));
    }
    TEST_ASSERT_EQUAL(n, g_stub_get_count);
    g_stub_get_count = 0;
}

/* Handles the next deadline tick; false when none arrives in @p ms. */
static bool run_tick(uint32_t ms)
{
    blemesh_msg_t m;
    if (xQueueReceive(g_blemesh_ctx.queue, &m, pdMS_TO_TICKS(ms)) != pdTRUE) {
        return false;
    }
    TEST_ASSERT_EQUAL(BLEMESH_MSG_DEADLINE_TICK, m.kind);
    blemesh_deadline_on_tick();
    return true;
}

TEST_CASE("tx: one acknowledged message in flight for each destination", "[blemesh][tx]")
{
    tx_setup();
    TEST_ASSERT_EQUAL(ESP_OK, blemesh_tx_get(ADDR_A, BLEMESH_STATE_ONOFF, BLEMESH_TX_HIGH));
    TEST_ASSERT_EQUAL(ESP_OK, blemesh_tx_get(ADDR_A, BLEMESH_STATE_LIGHTNESS, BLEMESH_TX_HIGH));
    TEST_ASSERT_EQUAL(1, g_stub_get_count);

    TEST_ASSERT_EQUAL(ESP_OK, blemesh_tx_get(ADDR_B, BLEMESH_STATE_ONOFF, BLEMESH_TX_HIGH));
    TEST_ASSERT_EQUAL(2, g_stub_get_count);

    TEST_ASSERT_TRUE(blemesh_tx_on_complete(ADDR_A, ESP_BLE_MESH_MODEL_OP_GEN_ONOFF_GET, 0));
    TEST_ASSERT_EQUAL(3, g_stub_get_count);
    TEST_ASSERT_EQUAL_HEX16(ADDR_A, g_stub_get_last_dst);
    TEST_ASSERT_EQUAL_HEX32(ESP_BLE_MESH_MODEL_OP_LIGHT_LIGHTNESS_GET, g_stub_get_last_opcode);
    tx_teardown();
}

TEST_CASE("tx: a completion with another opcode does not free the destination", "[blemesh][tx]")
{
    tx_setup();
    TEST_ASSERT_EQUAL(ESP_OK, blemesh_tx_get(ADDR_A, BLEMESH_STATE_ONOFF, BLEMESH_TX_HIGH));
    TEST_ASSERT_EQUAL(ESP_OK, blemesh_tx_get(ADDR_A, BLEMESH_STATE_LIGHTNESS, BLEMESH_TX_HIGH));
    TEST_ASSERT_TRUE(blemesh_tx_on_complete(ADDR_A, ESP_BLE_MESH_MODEL_OP_GEN_LEVEL_GET, 0));
    TEST_ASSERT_EQUAL(1, g_stub_get_count);

    TEST_ASSERT_TRUE(blemesh_tx_on_complete(ADDR_A, ESP_BLE_MESH_MODEL_OP_GEN_ONOFF_GET, -ENOMEM));
    TEST_ASSERT_EQUAL(2, g_stub_get_count);
    tx_teardown();
}

TEST_CASE("tx: Gets to a group address are not tracked", "[blemesh][tx]")
{
    tx_setup();
    TEST_ASSERT_EQUAL(ESP_OK, blemesh_tx_get(ADDR_GROUP, BLEMESH_STATE_ONOFF, BLEMESH_TX_HIGH));
    TEST_ASSERT_EQUAL(ESP_OK, blemesh_tx_get(ADDR_GROUP, BLEMESH_STATE_LIGHTNESS, BLEMESH_TX_HIGH));
    TEST_ASSERT_EQUAL(ESP_OK, blemesh_tx_get(ADDR_GROUP, BLEMESH_STATE_ONOFF, BLEMESH_TX_HIGH));
    TEST_ASSERT_EQUAL(3, g_stub_get_count);
    tx_teardown();
}

TEST_CASE("tx: the back-stop frees a destination when no completion arrives", "[blemesh][tx]")
{
    tx_setup();
    TEST_ASSERT_EQUAL(ESP_OK, blemesh_tx_get(ADDR_A, BLEMESH_STATE_ONOFF, BLEMESH_TX_HIGH));
    TEST_ASSERT_EQUAL(ESP_OK, blemesh_tx_get(ADDR_A, BLEMESH_STATE_LIGHTNESS, BLEMESH_TX_HIGH));
    TEST_ASSERT_FALSE(run_tick(BACKSTOP_MS - SLACK_MS));
    TEST_ASSERT_TRUE(run_tick(2 * SLACK_MS));
    TEST_ASSERT_EQUAL(2, g_stub_get_count);
    TEST_ASSERT_EQUAL_HEX32(ESP_BLE_MESH_MODEL_OP_LIGHT_LIGHTNESS_GET, g_stub_get_last_opcode);
    tx_teardown();
}

TEST_CASE("tx: high priority goes first, and a duplicate Get raises the priority", "[blemesh][tx]")
{
    tx_setup();
    TEST_ASSERT_EQUAL(ESP_OK, blemesh_tx_get(ADDR_A, BLEMESH_STATE_ONOFF, BLEMESH_TX_HIGH));
    TEST_ASSERT_EQUAL(ESP_OK, blemesh_tx_get(ADDR_A, BLEMESH_STATE_LEVEL, BLEMESH_TX_LOW));
    TEST_ASSERT_EQUAL(ESP_OK, blemesh_tx_get(ADDR_A, BLEMESH_STATE_LIGHTNESS, BLEMESH_TX_LOW));
    TEST_ASSERT_EQUAL(ESP_OK, blemesh_tx_get(ADDR_A, BLEMESH_STATE_LIGHTNESS, BLEMESH_TX_HIGH));
    TEST_ASSERT_EQUAL(1, g_stub_get_count);

    blemesh_tx_on_complete(ADDR_A, ESP_BLE_MESH_MODEL_OP_GEN_ONOFF_GET, 0);
    TEST_ASSERT_EQUAL(2, g_stub_get_count);
    TEST_ASSERT_EQUAL_HEX32(ESP_BLE_MESH_MODEL_OP_LIGHT_LIGHTNESS_GET, g_stub_get_last_opcode);

    blemesh_tx_on_complete(ADDR_A, ESP_BLE_MESH_MODEL_OP_LIGHT_LIGHTNESS_GET, 0);
    TEST_ASSERT_EQUAL(3, g_stub_get_count);
    TEST_ASSERT_EQUAL_HEX32(ESP_BLE_MESH_MODEL_OP_GEN_LEVEL_GET, g_stub_get_last_opcode);
    tx_teardown();
}

TEST_CASE("tx: low priority uses only the top tokens", "[blemesh][tx]")
{
    tx_setup();
    use_tokens(CONFIG_BLEMESH_MGR_TX_LOW_BURST);
    uint64_t t0 = blemesh_now_ms();
    TEST_ASSERT_EQUAL(ESP_OK, blemesh_tx_get(ADDR_B, BLEMESH_STATE_ONOFF, BLEMESH_TX_LOW));
    TEST_ASSERT_EQUAL(0, g_stub_get_count);
    TEST_ASSERT_EQUAL(ESP_OK, blemesh_tx_get(ADDR_C, BLEMESH_STATE_ONOFF, BLEMESH_TX_HIGH));
    TEST_ASSERT_EQUAL(1, g_stub_get_count);

    /* Two more tokens bring the bucket back to the low-priority level. */
    while (g_stub_get_count < 2 && run_tick(1000)) {
    }
    TEST_ASSERT_EQUAL(2, g_stub_get_count);
    TEST_ASSERT_EQUAL_HEX16(ADDR_B, g_stub_get_last_dst);
    TEST_ASSERT_TRUE(blemesh_now_ms() - t0 + 20 >= 2 * CONFIG_BLEMESH_MGR_TX_PACE_MS);
    tx_teardown();
}

TEST_CASE("tx: a queued Set is overwritten by a newer Set", "[blemesh][tx]")
{
    tx_setup();
    use_tokens(CONFIG_BLEMESH_MGR_TX_BURST);
    blemesh_state_value_t on  = { .id = BLEMESH_STATE_ONOFF, .v.onoff = true };
    blemesh_state_value_t off = { .id = BLEMESH_STATE_ONOFF, .v.onoff = false };
    TEST_ASSERT_EQUAL(ESP_OK, blemesh_tx_set(ADDR_A, &on, 0));
    TEST_ASSERT_EQUAL(ESP_OK, blemesh_tx_set(ADDR_A, &off, 0));
    TEST_ASSERT_EQUAL(0, g_stub_set_count);

    TEST_ASSERT_TRUE(run_tick(1000));
    TEST_ASSERT_EQUAL(1, g_stub_set_count);
    TEST_ASSERT_EQUAL(0, g_stub_set_last_onoff);
    TEST_ASSERT_FALSE(run_tick(300));
    TEST_ASSERT_EQUAL(1, g_stub_set_count);
    tx_teardown();
}

TEST_CASE("tx: the Set confirm deadline starts when the Set is sent", "[blemesh][tx]")
{
    tx_setup();
    use_tokens(CONFIG_BLEMESH_MGR_TX_BURST);
    blemesh_state_value_t on = { .id = BLEMESH_STATE_ONOFF, .v.onoff = true };
    blemesh_pending_upsert(ADDR_A, BLEMESH_STATE_ONOFF, &on, TEST_TIMEOUT_MS, 1);
    TEST_ASSERT_EQUAL(ESP_OK, blemesh_tx_set(ADDR_A, &on, 0));
    blemesh_pending_entry_t *e = NULL;
    for (size_t i = 0; i < CONFIG_BLEMESH_MGR_PENDING_TABLE_SIZE; i++) {
        if (g_blemesh_ctx.pending[i].used) {
            e = &g_blemesh_ctx.pending[i];
        }
    }
    TEST_ASSERT_NOT_NULL(e);
    TEST_ASSERT_TRUE(e->deadline_ms == UINT64_MAX);

    TEST_ASSERT_TRUE(run_tick(1000));
    TEST_ASSERT_EQUAL(1, g_stub_set_count);
    uint64_t now = blemesh_now_ms();
    TEST_ASSERT_TRUE(e->deadline_ms > now && e->deadline_ms <= now + TEST_TIMEOUT_MS);
    tx_teardown();
}

TEST_CASE("tx: EBUSY holds the message, then sends it again", "[blemesh][tx]")
{
    tx_setup();
    TEST_ASSERT_EQUAL(ESP_OK, blemesh_tx_get(ADDR_A, BLEMESH_STATE_ONOFF, BLEMESH_TX_HIGH));
    TEST_ASSERT_FALSE(blemesh_tx_on_complete(ADDR_A, ESP_BLE_MESH_MODEL_OP_GEN_ONOFF_GET, -EBUSY));
    TEST_ASSERT_EQUAL(1, g_stub_get_count);

    TEST_ASSERT_TRUE(run_tick(1000));
    TEST_ASSERT_EQUAL(2, g_stub_get_count);
    TEST_ASSERT_EQUAL_HEX16(ADDR_A, g_stub_get_last_dst);
    tx_teardown();
}

TEST_CASE("tx: a full low class refuses a background Get but not a user Get", "[blemesh][tx]")
{
    tx_setup();
    use_tokens(CONFIG_BLEMESH_MGR_TX_BURST);
    for (int i = 0; i < BLEMESH_TX_LOW_CAP; i++) {
        TEST_ASSERT_EQUAL(ESP_OK, blemesh_tx_get(0x0100 + i, BLEMESH_STATE_ONOFF, BLEMESH_TX_LOW));
    }
    TEST_ASSERT_EQUAL(ESP_ERR_NO_MEM, blemesh_tx_get(0x0200, BLEMESH_STATE_ONOFF, BLEMESH_TX_LOW));
    TEST_ASSERT_EQUAL(ESP_OK, blemesh_tx_get(0x0200, BLEMESH_STATE_ONOFF, BLEMESH_TX_HIGH));
    tx_teardown();
}

TEST_CASE("tx: clear_for drops the queued messages to a node", "[blemesh][tx]")
{
    tx_setup();
    use_tokens(CONFIG_BLEMESH_MGR_TX_BURST);
    TEST_ASSERT_EQUAL(ESP_OK, blemesh_tx_get(ADDR_A, BLEMESH_STATE_ONOFF, BLEMESH_TX_HIGH));
    TEST_ASSERT_EQUAL(ESP_OK, blemesh_tx_get(ADDR_A + 1, BLEMESH_STATE_ONOFF, BLEMESH_TX_HIGH));
    TEST_ASSERT_EQUAL(ESP_OK, blemesh_tx_get(ADDR_B, BLEMESH_STATE_ONOFF, BLEMESH_TX_HIGH));
    blemesh_tx_clear_for(ADDR_A, 2);
    while (run_tick(500)) {
    }
    TEST_ASSERT_EQUAL(1, g_stub_get_count);
    TEST_ASSERT_EQUAL_HEX16(ADDR_B, g_stub_get_last_dst);
    tx_teardown();
}

static int s_set_failed;

static void count_set_failed(blemesh_addr_t addr, blemesh_state_id_t state_id)
{
    (void)addr;
    (void)state_id;
    s_set_failed++;
}

TEST_CASE("tx: a Set with no Status is sent again, then checked with a Get, then reported failed", "[blemesh][tx]")
{
    tx_setup();
    s_set_failed = 0;
    g_blemesh_ctx.cb.on_set_failed = count_set_failed;
    blemesh_state_value_t on = { .id = BLEMESH_STATE_ONOFF, .v.onoff = true };
    blemesh_pending_upsert(ADDR_A, BLEMESH_STATE_ONOFF, &on, TEST_TIMEOUT_MS, 1);
    TEST_ASSERT_EQUAL(ESP_OK, blemesh_tx_set(ADDR_A, &on, 0));
    TEST_ASSERT_EQUAL(1, g_stub_set_count);

    while (s_set_failed == 0 && run_tick(1000)) {
    }
    g_blemesh_ctx.cb.on_set_failed = NULL;
    TEST_ASSERT_EQUAL(2, g_stub_set_count);
    TEST_ASSERT_EQUAL(1, g_stub_get_count);
    TEST_ASSERT_EQUAL_HEX32(ESP_BLE_MESH_MODEL_OP_GEN_ONOFF_GET, g_stub_get_last_opcode);
    TEST_ASSERT_EQUAL(1, s_set_failed);
    tx_teardown();
}

static void client_event(esp_ble_mesh_generic_client_cb_event_t event, int error)
{
    esp_ble_mesh_client_common_param_t common = {
        .opcode   = ESP_BLE_MESH_MODEL_OP_GEN_ONOFF_GET,
        .ctx.addr = ADDR_A,
    };
    esp_ble_mesh_generic_client_cb_param_t param = {
        .error_code = error,
        .params     = &common,
    };
    blemesh_generic_client_cb(event, &param);
}

static void expect_get_done(int error)
{
    blemesh_msg_t m;
    TEST_ASSERT_EQUAL(pdTRUE, xQueueReceive(g_blemesh_ctx.queue, &m, 0));
    TEST_ASSERT_EQUAL(BLEMESH_MSG_GET_DONE, m.kind);
    TEST_ASSERT_EQUAL_HEX16(ADDR_A, m.u.get_done.dst);
    TEST_ASSERT_EQUAL_HEX32(ESP_BLE_MESH_MODEL_OP_GEN_ONOFF_GET, m.u.get_done.opcode);
    TEST_ASSERT_EQUAL(error, m.u.get_done.error);
}

TEST_CASE("client timeout and send error post only a Get completion", "[blemesh][tx]")
{
    tx_setup();
    blemesh_msg_t m;

    client_event(ESP_BLE_MESH_GENERIC_CLIENT_TIMEOUT_EVT, 0);
    expect_get_done(0);
    TEST_ASSERT_EQUAL(pdFALSE, xQueueReceive(g_blemesh_ctx.queue, &m, 0));

    client_event(ESP_BLE_MESH_GENERIC_CLIENT_GET_STATE_EVT, -EBUSY);
    expect_get_done(-EBUSY);
    TEST_ASSERT_EQUAL(pdFALSE, xQueueReceive(g_blemesh_ctx.queue, &m, 0));

    client_event(ESP_BLE_MESH_GENERIC_CLIENT_GET_STATE_EVT, 0);
    expect_get_done(0);
    TEST_ASSERT_EQUAL(pdTRUE, xQueueReceive(g_blemesh_ctx.queue, &m, 0));
    TEST_ASSERT_EQUAL(BLEMESH_MSG_RX_STATUS, m.kind);
    blemesh_free_msg(&m);

    client_event(ESP_BLE_MESH_GENERIC_CLIENT_PUBLISH_EVT, 0);
    TEST_ASSERT_EQUAL(pdTRUE, xQueueReceive(g_blemesh_ctx.queue, &m, 0));
    TEST_ASSERT_EQUAL(BLEMESH_MSG_RX_STATUS, m.kind);
    blemesh_free_msg(&m);
    tx_teardown();
}

static int                   s_state_count;
static blemesh_addr_t        s_state_addr;
static blemesh_state_value_t s_state_val;

static void on_state_changed(blemesh_addr_t addr, const blemesh_state_value_t *val)
{
    s_state_count++;
    s_state_addr = addr;
    s_state_val  = *val;
}

TEST_CASE("get reply decodes the Status opcode and fires on_state_changed", "[blemesh][tx]")
{
    tx_setup();
    void (*saved_cb)(blemesh_addr_t, const blemesh_state_value_t *) = g_blemesh_ctx.cb.on_state_changed;
    g_blemesh_ctx.cb.on_state_changed = on_state_changed;
    s_state_count = 0;

    esp_ble_mesh_client_common_param_t common = {
        .opcode      = ESP_BLE_MESH_MODEL_OP_GEN_ONOFF_GET,
        .ctx.addr    = ADDR_A,
        .ctx.recv_op = ESP_BLE_MESH_MODEL_OP_GEN_ONOFF_STATUS,
    };
    esp_ble_mesh_generic_client_cb_param_t param = {
        .params = &common,
        .status_cb.onoff_status.present_onoff = 1,
    };
    blemesh_generic_client_cb(ESP_BLE_MESH_GENERIC_CLIENT_GET_STATE_EVT, &param);
    expect_get_done(0);

    blemesh_msg_t m;
    TEST_ASSERT_EQUAL(pdTRUE, xQueueReceive(g_blemesh_ctx.queue, &m, 0));
    TEST_ASSERT_EQUAL(BLEMESH_MSG_RX_STATUS, m.kind);
    TEST_ASSERT_EQUAL_HEX32(ESP_BLE_MESH_MODEL_OP_GEN_ONOFF_STATUS, m.u.rx_status.opcode);
    blemesh_publication_rx_dispatch(&m);
    blemesh_free_msg(&m);

    g_blemesh_ctx.cb.on_state_changed = saved_cb;
    TEST_ASSERT_EQUAL(1, s_state_count);
    TEST_ASSERT_EQUAL_HEX16(ADDR_A, s_state_addr);
    TEST_ASSERT_EQUAL(BLEMESH_STATE_ONOFF, s_state_val.id);
    TEST_ASSERT_TRUE(s_state_val.v.onoff);
    tx_teardown();
}

/* Set confirmation: a repeat of an old status report can arrive after a new Set. */

#define SETTLE_MS  50

static bool set_pending(void)
{
    for (size_t i = 0; i < CONFIG_BLEMESH_MGR_PENDING_TABLE_SIZE; i++) {
        if (g_blemesh_ctx.pending[i].used) {
            return true;
        }
    }
    return false;
}

static void send_on(uint16_t settle_ms)
{
    tx_setup();
    g_blemesh_ctx.cfg.set_settle_ms = settle_ms;
    blemesh_state_value_t on = { .id = BLEMESH_STATE_ONOFF, .v.onoff = true };
    blemesh_pending_upsert(ADDR_A, BLEMESH_STATE_ONOFF, &on, TEST_TIMEOUT_MS, 1);
    TEST_ASSERT_EQUAL(ESP_OK, blemesh_tx_set(ADDR_A, &on, 0));
    TEST_ASSERT_TRUE(set_pending());
}

static const blemesh_state_value_t s_on  = { .id = BLEMESH_STATE_ONOFF, .v.onoff = true };
static const blemesh_state_value_t s_off = { .id = BLEMESH_STATE_ONOFF, .v.onoff = false };

TEST_CASE("confirm: an old value during the settle time does not stop the Set retry", "[blemesh][confirm]")
{
    send_on(SETTLE_MS);
    blemesh_pending_on_status(ADDR_A, &s_off, NULL);
    TEST_ASSERT_TRUE(set_pending());
    TEST_ASSERT_TRUE(run_tick(1000));
    TEST_ASSERT_EQUAL(2, g_stub_set_count);
    TEST_ASSERT_EQUAL(1, g_stub_set_last_onoff);

    blemesh_pending_on_status(ADDR_A, &s_on, NULL);
    TEST_ASSERT_FALSE(set_pending());
    g_blemesh_ctx.cfg.set_settle_ms = 0;
    tx_teardown();
}

/* Else the retry overrides a change that the user made at the device after the Set. */
TEST_CASE("confirm: another value after the settle time stops the Set retry", "[blemesh][confirm]")
{
    send_on(SETTLE_MS);
    vTaskDelay(pdMS_TO_TICKS(SETTLE_MS + 20));
    blemesh_pending_on_status(ADDR_A, &s_off, NULL);
    TEST_ASSERT_FALSE(set_pending());
    g_blemesh_ctx.cfg.set_settle_ms = 0;
    tx_teardown();
}

TEST_CASE("confirm: with no settle time, any value confirms the Set", "[blemesh][confirm]")
{
    send_on(0);
    blemesh_pending_on_status(ADDR_A, &s_off, NULL);
    TEST_ASSERT_FALSE(set_pending());
    tx_teardown();
}

TEST_CASE("confirm: the target of a transition confirms the Set", "[blemesh][confirm]")
{
    send_on(SETTLE_MS);
    blemesh_pending_on_status(ADDR_A, &s_off, &s_on);
    TEST_ASSERT_FALSE(set_pending());
    g_blemesh_ctx.cfg.set_settle_ms = 0;
    tx_teardown();
}

/* Sends @p want, then gives a Light Status to the RX path in the settle time. */
static bool pending_after_status(const blemesh_state_value_t *want, bool sent, uint32_t opcode,
                                 esp_ble_mesh_light_client_status_cb_t *status)
{
    tx_setup();
    g_blemesh_ctx.cfg.set_settle_ms = SETTLE_MS;
    blemesh_pending_upsert(ADDR_A, want->id, want, TEST_TIMEOUT_MS, 1);
    if (sent) {
        blemesh_pending_on_sent(ADDR_A, want->id);
    }
    blemesh_msg_t m = { .kind = BLEMESH_MSG_RX_STATUS };
    m.u.rx_status.addr   = ADDR_A;
    m.u.rx_status.opcode = opcode;
    m.u.rx_status.data   = (void *)status;
    m.u.rx_status.len    = sizeof(*status);
    blemesh_publication_rx_dispatch(&m);
    bool pending = set_pending();
    g_blemesh_ctx.cfg.set_settle_ms = 0;
    tx_teardown();
    return pending;
}

TEST_CASE("confirm: maximum lightness confirms the Set", "[blemesh][confirm]")
{
    blemesh_state_value_t want = { .id = BLEMESH_STATE_LIGHTNESS, .v.lightness = 0xFFFF };
    esp_ble_mesh_light_client_status_cb_t st = { .lightness_status.present_lightness = 0xFFFF };
    TEST_ASSERT_FALSE(pending_after_status(&want, true, ESP_BLE_MESH_MODEL_OP_LIGHT_LIGHTNESS_STATUS, &st));

    st.lightness_status.present_lightness = 0x8000;
    TEST_ASSERT_TRUE(pending_after_status(&want, true, ESP_BLE_MESH_MODEL_OP_LIGHT_LIGHTNESS_STATUS, &st));
}

TEST_CASE("confirm: an HSL transition confirms only a Set that is sent", "[blemesh][confirm]")
{
    blemesh_state_value_t want = { .id = BLEMESH_STATE_HSL, .v.hsl = { .h = 100, .s = 200, .l = 300 } };
    esp_ble_mesh_light_client_status_cb_t st = {
        .hsl_status = { .op_en = true, .hsl_lightness = 1, .hsl_hue = 2, .hsl_saturation = 3, .remain_time = 10 },
    };
    TEST_ASSERT_FALSE(pending_after_status(&want, true, ESP_BLE_MESH_MODEL_OP_LIGHT_HSL_STATUS, &st));
    TEST_ASSERT_TRUE(pending_after_status(&want, false, ESP_BLE_MESH_MODEL_OP_LIGHT_HSL_STATUS, &st));

    st.hsl_status.op_en = false;
    TEST_ASSERT_TRUE(pending_after_status(&want, true, ESP_BLE_MESH_MODEL_OP_LIGHT_HSL_STATUS, &st));
}
