/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * Tests for the configurator step back-stop in the TX layer. The Config Client send APIs are
 * wrapped at link time, so no mesh stack and no peer node are necessary.
 */

#include <stdlib.h>
#include <string.h>

#include "unity.h"

#include "esp_ble_mesh_defs.h"
#include "esp_ble_mesh_config_model_api.h"

#include "blemesh_internal.h"
#include "test_cfg_stubs.h"

#define TEST_ADDR        0x0005
#define TEST_TIMEOUT_MS  100
#define WD_PERIOD_MS     (TEST_TIMEOUT_MS + CONFIG_BLEMESH_MGR_CFG_STEP_WATCHDOG_MARGIN_S * 1000)
#define WD_SLACK_MS      300

static const uint8_t s_uuid[16] = { 0xAA };

static void drain_queue(void)
{
    blemesh_msg_t m;
    while (xQueueReceive(g_blemesh_ctx.queue, &m, 0) == pdTRUE) {
        blemesh_free_msg(&m);
    }
}

static void wd_setup(void)
{
    static int s_dummy_model;
    if (g_blemesh_ctx.queue == NULL) {
        g_blemesh_ctx.queue = xQueueCreate(8, sizeof(blemesh_msg_t));
        TEST_ASSERT_NOT_NULL(g_blemesh_ctx.queue);
    }
    TEST_ASSERT_EQUAL(ESP_OK, blemesh_deadline_init());
    TEST_ASSERT_EQUAL(ESP_OK, blemesh_tx_init());
    TEST_ASSERT_EQUAL(ESP_OK, blemesh_configurator_init());
    g_blemesh_ctx.models.config_client     = (esp_ble_mesh_model_t *)&s_dummy_model;
    g_blemesh_ctx.cfg.set_confirm_timeout_ms = TEST_TIMEOUT_MS;
    stub_cfg_reset();
    blemesh_node_reset_clear_all(true);
    /* Lets the timer task empty its command queue before the next arm. */
    vTaskDelay(pdMS_TO_TICKS(10));
    drain_queue();
}

/* A hard error reply aborts the node, which leaves the configurator idle for the next test. */
static void wd_teardown(void)
{
    if (blemesh_configurator_busy()) {
        blemesh_msg_t err = { .kind = BLEMESH_MSG_CFG_EVT };
        err.u.cfg.addr   = TEST_ADDR;
        err.u.cfg.opcode = g_stub_cfg_last_opcode;
        err.u.cfg.status = 1;
        blemesh_configurator_on_reply(&err);
    }
    TEST_ASSERT_FALSE(blemesh_configurator_busy());
    blemesh_node_reset_clear_all(true);
    blemesh_tx_clear_all();
    drain_queue();
}

/* Delivers a Config Client event through the same path as the manager task. */
static void feed(uint32_t opcode, int status)
{
    blemesh_msg_t m = { .kind = BLEMESH_MSG_CFG_EVT };
    m.u.cfg.addr   = TEST_ADDR;
    m.u.cfg.opcode = opcode;
    m.u.cfg.status = status;
    blemesh_handle_message(&m);
}

static void wait_deadline_tick(void)
{
    blemesh_msg_t m;
    TEST_ASSERT_EQUAL(pdTRUE, xQueueReceive(g_blemesh_ctx.queue, &m,
                                            pdMS_TO_TICKS(WD_PERIOD_MS + WD_SLACK_MS)));
    TEST_ASSERT_EQUAL(BLEMESH_MSG_DEADLINE_TICK, m.kind);
}

TEST_CASE("cfg watchdog resends the step when no Config Client event arrives", "[blemesh][cfg_wd]")
{
    wd_setup();
    blemesh_configurator_start(TEST_ADDR, s_uuid);
    TEST_ASSERT_EQUAL(1, g_stub_cfg_send_count);
    TEST_ASSERT_EQUAL_HEX32(ESP_BLE_MESH_MODEL_OP_COMPOSITION_DATA_GET, g_stub_cfg_last_opcode);

    blemesh_msg_t m;
    TEST_ASSERT_EQUAL(pdFALSE, xQueueReceive(g_blemesh_ctx.queue, &m,
                                             pdMS_TO_TICKS(WD_PERIOD_MS - WD_SLACK_MS)));
    wait_deadline_tick();
    blemesh_deadline_on_tick();
    TEST_ASSERT_EQUAL(2, g_stub_cfg_send_count);
    TEST_ASSERT_EQUAL_HEX32(ESP_BLE_MESH_MODEL_OP_COMPOSITION_DATA_GET, g_stub_cfg_last_opcode);
    wd_teardown();
}

TEST_CASE("cfg watchdog tick queued before a reply changes nothing", "[blemesh][cfg_wd]")
{
    wd_setup();
    blemesh_configurator_start(TEST_ADDR, s_uuid);
    wait_deadline_tick();

    feed(ESP_BLE_MESH_MODEL_OP_COMPOSITION_DATA_GET, -1);
    TEST_ASSERT_EQUAL(2, g_stub_cfg_send_count);

    blemesh_deadline_on_tick();
    TEST_ASSERT_EQUAL(2, g_stub_cfg_send_count);
    wd_teardown();
}

TEST_CASE("cfg late reply after a watchdog timeout advances the step once", "[blemesh][cfg_wd]")
{
    wd_setup();
    blemesh_configurator_start(TEST_ADDR, s_uuid);
    wait_deadline_tick();
    blemesh_deadline_on_tick();
    TEST_ASSERT_EQUAL(2, g_stub_cfg_send_count);

    feed(ESP_BLE_MESH_MODEL_OP_COMPOSITION_DATA_GET, 0);
    TEST_ASSERT_EQUAL(3, g_stub_cfg_send_count);
    TEST_ASSERT_EQUAL_HEX32(ESP_BLE_MESH_MODEL_OP_APP_KEY_ADD, g_stub_cfg_last_opcode);

    feed(ESP_BLE_MESH_MODEL_OP_COMPOSITION_DATA_GET, 0);
    TEST_ASSERT_EQUAL(3, g_stub_cfg_send_count);
    TEST_ASSERT_EQUAL_HEX32(ESP_BLE_MESH_MODEL_OP_APP_KEY_ADD, g_stub_cfg_last_opcode);
    wd_teardown();
}

TEST_CASE("cfg watchdog timeouts exhaust retries and clear provisioning_busy", "[blemesh][cfg_wd]")
{
    wd_setup();
    g_blemesh_ctx.provisioning_busy = true;
    blemesh_configurator_start(TEST_ADDR, s_uuid);

    for (int i = 0; i <= CONFIG_BLEMESH_MGR_CFG_STEP_RETRIES; i++) {
        wait_deadline_tick();
        blemesh_deadline_on_tick();
    }
    TEST_ASSERT_EQUAL_HEX32(ESP_BLE_MESH_MODEL_OP_NODE_RESET, g_stub_cfg_last_opcode);
    TEST_ASSERT_FALSE(blemesh_configurator_busy());
    TEST_ASSERT_FALSE(g_blemesh_ctx.provisioning_busy);
    TEST_ASSERT_EQUAL(0, g_stub_delete_count);
    blemesh_node_reset_clear_all(true);
    blemesh_tx_clear_all();

    blemesh_msg_t m;
    TEST_ASSERT_EQUAL(pdFALSE, xQueueReceive(g_blemesh_ctx.queue, &m,
                                             pdMS_TO_TICKS(WD_PERIOD_MS + WD_SLACK_MS)));
    wd_teardown();
}

/* The Node Reset waits for the step in flight, because the stack holds one message per destination. */
TEST_CASE("cfg cancel of the running node aborts it and sends Node Reset", "[blemesh][cfg_wd]")
{
    wd_setup();
    g_blemesh_ctx.provisioning_busy = true;
    blemesh_configurator_start(TEST_ADDR, s_uuid);
    blemesh_configurator_cancel(TEST_ADDR);
    TEST_ASSERT_FALSE(blemesh_configurator_busy());
    TEST_ASSERT_FALSE(g_blemesh_ctx.provisioning_busy);
    TEST_ASSERT_EQUAL_HEX32(ESP_BLE_MESH_MODEL_OP_COMPOSITION_DATA_GET, g_stub_cfg_last_opcode);

    feed(ESP_BLE_MESH_MODEL_OP_COMPOSITION_DATA_GET, -1);
    TEST_ASSERT_EQUAL_HEX32(ESP_BLE_MESH_MODEL_OP_NODE_RESET, g_stub_cfg_last_opcode);
    TEST_ASSERT_EQUAL_HEX16(TEST_ADDR, g_stub_cfg_last_dst);
    wd_teardown();
}

/* The teardown aborts the running node; a queued node would then start and fail the busy check. */
TEST_CASE("cfg cancel drops a queued node and keeps the running one", "[blemesh][cfg_wd]")
{
    wd_setup();
    blemesh_configurator_start(TEST_ADDR, s_uuid);
    blemesh_configurator_start(TEST_ADDR + 1, s_uuid);
    blemesh_configurator_cancel(TEST_ADDR + 1);
    TEST_ASSERT_TRUE(blemesh_configurator_busy());
    TEST_ASSERT_EQUAL(1, g_stub_cfg_send_count);
    TEST_ASSERT_EQUAL_HEX32(ESP_BLE_MESH_MODEL_OP_COMPOSITION_DATA_GET, g_stub_cfg_last_opcode);
    wd_teardown();
}

static void feed_bind_status(uint16_t model_id)
{
    blemesh_msg_t m = { .kind = BLEMESH_MSG_CFG_EVT };
    m.u.cfg.addr      = TEST_ADDR;
    m.u.cfg.opcode    = ESP_BLE_MESH_MODEL_OP_MODEL_APP_BIND;
    m.u.cfg.elem_addr = TEST_ADDR;
    m.u.cfg.model_id  = model_id;
    blemesh_handle_message(&m);
}

/* A late Status of the previous BIND must not end the BIND in flight, else its back-stop is lost. */
TEST_CASE("cfg stale BIND Status keeps the step in flight", "[blemesh][cfg_wd]")
{
    /* Page 0: CID, PID, VID, CRPL, Features; one element with Generic OnOff and Level Servers. */
    static const uint8_t comp[] = {
        0xE5, 0x02, 0x01, 0x00, 0x01, 0x00, 0x0A, 0x00, 0x00, 0x00,
        0x00, 0x00, 0x02, 0x00, 0x00, 0x10, 0x02, 0x10,
    };
    wd_setup();
    blemesh_configurator_start(TEST_ADDR, s_uuid);
    blemesh_msg_t m = { .kind = BLEMESH_MSG_CFG_EVT };
    m.u.cfg.addr   = TEST_ADDR;
    m.u.cfg.opcode = ESP_BLE_MESH_MODEL_OP_COMPOSITION_DATA_GET;
    m.u.cfg.data   = malloc(sizeof(comp));
    TEST_ASSERT_NOT_NULL(m.u.cfg.data);
    memcpy(m.u.cfg.data, comp, sizeof(comp));
    m.u.cfg.len = sizeof(comp);
    blemesh_handle_message(&m);
    feed(ESP_BLE_MESH_MODEL_OP_APP_KEY_ADD, 0);
    TEST_ASSERT_EQUAL_HEX32(ESP_BLE_MESH_MODEL_OP_MODEL_APP_BIND, g_stub_cfg_last_opcode);

    feed_bind_status(ESP_BLE_MESH_MODEL_ID_GEN_ONOFF_SRV);
    TEST_ASSERT_EQUAL(4, g_stub_cfg_send_count);

    /* The Level BIND is still in flight, so a Node Reset to the node must wait. */
    feed_bind_status(ESP_BLE_MESH_MODEL_ID_GEN_ONOFF_SRV);
    blemesh_node_reset_start(TEST_ADDR);
    TEST_ASSERT_EQUAL(4, g_stub_cfg_send_count);

    feed_bind_status(ESP_BLE_MESH_MODEL_ID_GEN_LEVEL_SRV);
    TEST_ASSERT_EQUAL_HEX32(ESP_BLE_MESH_MODEL_OP_NODE_RESET, g_stub_cfg_last_opcode);
    blemesh_configurator_cancel(TEST_ADDR);
    wd_teardown();
}

static void feed_comp_data(const uint8_t *comp, size_t len)
{
    blemesh_msg_t m = { .kind = BLEMESH_MSG_CFG_EVT };
    m.u.cfg.addr   = TEST_ADDR;
    m.u.cfg.opcode = ESP_BLE_MESH_MODEL_OP_COMPOSITION_DATA_GET;
    m.u.cfg.data   = malloc(len);
    TEST_ASSERT_NOT_NULL(m.u.cfg.data);
    memcpy(m.u.cfg.data, comp, len);
    m.u.cfg.len = len;
    blemesh_handle_message(&m);
}

/* Runs the configurator to HEARTBEAT_PUB; returns the Publish Retransmit value of the PUB step. */
static uint8_t run_to_heartbeat_pub(void)
{
    /* As above, but with only a Generic OnOff Server. */
    static const uint8_t comp[] = {
        0xE5, 0x02, 0x01, 0x00, 0x01, 0x00, 0x0A, 0x00, 0x00, 0x00,
        0x00, 0x00, 0x01, 0x00, 0x00, 0x10,
    };
    blemesh_configurator_start(TEST_ADDR, s_uuid);
    feed_comp_data(comp, sizeof(comp));
    feed(ESP_BLE_MESH_MODEL_OP_APP_KEY_ADD, 0);
    feed_bind_status(ESP_BLE_MESH_MODEL_ID_GEN_ONOFF_SRV);
    TEST_ASSERT_EQUAL_HEX32(ESP_BLE_MESH_MODEL_OP_MODEL_PUB_SET, g_stub_cfg_last_opcode);
    uint8_t retransmit = g_stub_cfg_last_set.model_pub_set.publish_retransmit;

    blemesh_msg_t m = { .kind = BLEMESH_MSG_CFG_EVT };
    m.u.cfg.addr      = TEST_ADDR;
    m.u.cfg.opcode    = ESP_BLE_MESH_MODEL_OP_MODEL_PUB_SET;
    m.u.cfg.elem_addr = TEST_ADDR;
    m.u.cfg.model_id  = ESP_BLE_MESH_MODEL_ID_GEN_ONOFF_SRV;
    blemesh_handle_message(&m);
    TEST_ASSERT_EQUAL_HEX32(ESP_BLE_MESH_MODEL_OP_HEARTBEAT_PUB_SET, g_stub_cfg_last_opcode);
    return retransmit;
}

TEST_CASE("cfg gives a node the configured heartbeat period and status repeats", "[blemesh][cfg_hb]")
{
    wd_setup();
    g_blemesh_ctx.cfg.heartbeat_period_s        = 16;
    g_blemesh_ctx.cfg.status_repeat_count       = 2;
    g_blemesh_ctx.cfg.status_repeat_interval_ms = 100;
    uint8_t retransmit = run_to_heartbeat_pub();
    TEST_ASSERT_EQUAL(2, ESP_BLE_MESH_GET_PUBLISH_TRANSMIT_COUNT(retransmit));
    TEST_ASSERT_EQUAL(100, ESP_BLE_MESH_GET_PUBLISH_TRANSMIT_INTERVAL(retransmit));
    /* 2^(5 - 1) = 16 s */
    TEST_ASSERT_EQUAL(5, g_stub_cfg_last_set.heartbeat_pub_set.period);
    TEST_ASSERT_EQUAL_HEX8(0xFF, g_stub_cfg_last_set.heartbeat_pub_set.count);
    wd_teardown();
}

TEST_CASE("cfg accepts the limits of the heartbeat period, and no status repeats", "[blemesh][cfg_hb]")
{
    wd_setup();
    g_blemesh_ctx.cfg.heartbeat_period_s        = 65536;
    g_blemesh_ctx.cfg.status_repeat_count       = 0;
    g_blemesh_ctx.cfg.status_repeat_interval_ms = 0;
    uint8_t retransmit = run_to_heartbeat_pub();
    TEST_ASSERT_EQUAL(0, ESP_BLE_MESH_GET_PUBLISH_TRANSMIT_COUNT(retransmit));
    TEST_ASSERT_EQUAL(17, g_stub_cfg_last_set.heartbeat_pub_set.period);
    wd_teardown();

    wd_setup();
    g_blemesh_ctx.cfg.heartbeat_period_s = 1;
    (void)run_to_heartbeat_pub();
    TEST_ASSERT_EQUAL(1, g_stub_cfg_last_set.heartbeat_pub_set.period);
    wd_teardown();
}
