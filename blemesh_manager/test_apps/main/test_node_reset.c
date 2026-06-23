/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/* Tests for Node Reset with retries. The Config Client and node table APIs are wrapped at link time. */

#include <errno.h>
#include <string.h>

#include "unity.h"
#include "nvs_flash.h"

#include "esp_ble_mesh_defs.h"

#include "blemesh_internal.h"
#include "test_cfg_stubs.h"

#define RST_ADDR        0x0010
#define RST_TIMEOUT_MS  100
#define RST_DEADLINE_MS ((CONFIG_BLEMESH_MGR_CFG_STEP_RETRIES + 1) * \
                         (RST_TIMEOUT_MS + CONFIG_BLEMESH_MGR_CFG_STEP_WATCHDOG_MARGIN_S * 1000))

static esp_ble_mesh_node_t s_node = { .dev_uuid = { 0x5A, 0x01 } };

static void drain_queue(void)
{
    blemesh_msg_t m;
    while (xQueueReceive(g_blemesh_ctx.queue, &m, 0) == pdTRUE) {
        blemesh_free_msg(&m);
    }
}

static void rst_setup(void)
{
    static int s_dummy_model;
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        TEST_ASSERT_EQUAL(ESP_OK, nvs_flash_erase());
        err = nvs_flash_init();
    }
    TEST_ASSERT_EQUAL(ESP_OK, err);
    if (g_blemesh_ctx.queue == NULL) {
        g_blemesh_ctx.queue = xQueueCreate(8, sizeof(blemesh_msg_t));
        TEST_ASSERT_NOT_NULL(g_blemesh_ctx.queue);
    }
    g_blemesh_ctx.models.config_client       = (esp_ble_mesh_model_t *)&s_dummy_model;
    g_blemesh_ctx.cfg.set_confirm_timeout_ms = RST_TIMEOUT_MS;
    TEST_ASSERT_EQUAL(ESP_OK, blemesh_deadline_init());
    TEST_ASSERT_EQUAL(ESP_OK, blemesh_tx_init());
    TEST_ASSERT_EQUAL(ESP_OK, blemesh_node_reset_init());
    blemesh_node_reset_clear_all(true);
    (void)xSemaphoreTake(g_blemesh_ctx.reset_idle, 0);
    drain_queue();
    stub_cfg_reset();
    g_stub_node = &s_node;
}

static void rst_teardown(void)
{
    blemesh_node_reset_clear_all(true);
    blemesh_tx_clear_all();
    drain_queue();
}

/* Handles deadline ticks until @p done is true or no tick arrives in @p ms. */
static void run_ticks_until(const int *count, int want, uint32_t ms)
{
    blemesh_msg_t m;
    while (*count < want && xQueueReceive(g_blemesh_ctx.queue, &m, pdMS_TO_TICKS(ms)) == pdTRUE) {
        TEST_ASSERT_EQUAL(BLEMESH_MSG_DEADLINE_TICK, m.kind);
        blemesh_deadline_on_tick();
    }
}

static bool feed(blemesh_addr_t addr, uint32_t opcode, int status)
{
    blemesh_msg_t m = { .kind = BLEMESH_MSG_CFG_EVT };
    m.u.cfg.addr   = addr;
    m.u.cfg.opcode = opcode;
    m.u.cfg.status = status;
    return blemesh_tx_on_complete(addr, opcode, status) && blemesh_node_reset_on_cfg(&m);
}

TEST_CASE("node reset: the node stays until its Status arrives", "[blemesh][node_reset]")
{
    rst_setup();
    blemesh_node_reset_start(RST_ADDR);
    TEST_ASSERT_EQUAL(1, g_stub_cfg_send_count);
    TEST_ASSERT_EQUAL_HEX32(ESP_BLE_MESH_MODEL_OP_NODE_RESET, g_stub_cfg_last_opcode);
    TEST_ASSERT_EQUAL_HEX16(RST_ADDR, g_stub_cfg_last_dst);
    TEST_ASSERT_EQUAL(0, g_stub_delete_count);
    TEST_ASSERT_TRUE(blemesh_node_reset_is_marked(RST_ADDR));
    TEST_ASSERT_TRUE(blemesh_node_reset_blocks_uuid(s_node.dev_uuid));

    TEST_ASSERT_TRUE(feed(RST_ADDR, ESP_BLE_MESH_MODEL_OP_NODE_RESET, 0));
    TEST_ASSERT_EQUAL(1, g_stub_cfg_send_count);
    TEST_ASSERT_EQUAL(1, g_stub_delete_count);
    TEST_ASSERT_EQUAL_HEX16(RST_ADDR, g_stub_delete_addr);
    TEST_ASSERT_FALSE(blemesh_node_reset_is_marked(RST_ADDR));
    TEST_ASSERT_FALSE(blemesh_node_reset_blocks_uuid(s_node.dev_uuid));
    rst_teardown();
}

TEST_CASE("node reset: a timeout resends at once, then a Status deletes", "[blemesh][node_reset]")
{
    rst_setup();
    blemesh_node_reset_start(RST_ADDR);
    TEST_ASSERT_TRUE(feed(RST_ADDR, ESP_BLE_MESH_MODEL_OP_NODE_RESET, -1));
    TEST_ASSERT_EQUAL(2, g_stub_cfg_send_count);
    TEST_ASSERT_EQUAL(0, g_stub_delete_count);

    TEST_ASSERT_TRUE(feed(RST_ADDR, ESP_BLE_MESH_MODEL_OP_NODE_RESET, 0));
    TEST_ASSERT_EQUAL(1, g_stub_delete_count);
    rst_teardown();
}

TEST_CASE("node reset: the node is deleted when the retries run out", "[blemesh][node_reset]")
{
    rst_setup();
    blemesh_node_reset_start(RST_ADDR);
    for (int i = 0; i < CONFIG_BLEMESH_MGR_CFG_STEP_RETRIES; i++) {
        feed(RST_ADDR, ESP_BLE_MESH_MODEL_OP_NODE_RESET, -1);
        TEST_ASSERT_EQUAL(0, g_stub_delete_count);
    }
    TEST_ASSERT_EQUAL(CONFIG_BLEMESH_MGR_CFG_STEP_RETRIES + 1, g_stub_cfg_send_count);

    feed(RST_ADDR, ESP_BLE_MESH_MODEL_OP_NODE_RESET, -1);
    TEST_ASSERT_EQUAL(CONFIG_BLEMESH_MGR_CFG_STEP_RETRIES + 1, g_stub_cfg_send_count);
    TEST_ASSERT_EQUAL(1, g_stub_delete_count);
    TEST_ASSERT_FALSE(blemesh_node_reset_is_marked(RST_ADDR));

    feed(RST_ADDR, ESP_BLE_MESH_MODEL_OP_NODE_RESET, 0);
    TEST_ASSERT_EQUAL(1, g_stub_delete_count);
    rst_teardown();
}

TEST_CASE("node reset: a send error resends on the next tick", "[blemesh][node_reset]")
{
    rst_setup();
    blemesh_node_reset_start(RST_ADDR);
    feed(RST_ADDR, ESP_BLE_MESH_MODEL_OP_NODE_RESET, -EIO);
    TEST_ASSERT_EQUAL(1, g_stub_cfg_send_count);

    blemesh_node_reset_on_tick();
    TEST_ASSERT_EQUAL(2, g_stub_cfg_send_count);
    blemesh_node_reset_on_tick();
    TEST_ASSERT_EQUAL(2, g_stub_cfg_send_count);
    TEST_ASSERT_EQUAL(0, g_stub_delete_count);
    rst_teardown();
}

TEST_CASE("node reset: EBUSY resends after a hold and uses no retry", "[blemesh][node_reset]")
{
    rst_setup();
    blemesh_node_reset_start(RST_ADDR);
    for (int i = 0; i < CONFIG_BLEMESH_MGR_CFG_STEP_RETRIES + 2; i++) {
        TEST_ASSERT_FALSE(feed(RST_ADDR, ESP_BLE_MESH_MODEL_OP_NODE_RESET, -EBUSY));
        run_ticks_until(&g_stub_cfg_send_count, i + 2, 1500);
    }
    TEST_ASSERT_EQUAL(CONFIG_BLEMESH_MGR_CFG_STEP_RETRIES + 3, g_stub_cfg_send_count);
    TEST_ASSERT_EQUAL(0, g_stub_delete_count);

    for (int i = 0; i < CONFIG_BLEMESH_MGR_CFG_STEP_RETRIES; i++) {
        feed(RST_ADDR, ESP_BLE_MESH_MODEL_OP_NODE_RESET, -1);
    }
    TEST_ASSERT_EQUAL(0, g_stub_delete_count);
    feed(RST_ADDR, ESP_BLE_MESH_MODEL_OP_NODE_RESET, -1);
    TEST_ASSERT_EQUAL(1, g_stub_delete_count);
    rst_teardown();
}

TEST_CASE("node reset: a refused send uses a retry on the next tick", "[blemesh][node_reset]")
{
    rst_setup();
    g_stub_cfg_set_ret = ESP_FAIL;
    blemesh_node_reset_start(RST_ADDR);
    TEST_ASSERT_EQUAL(1, g_stub_cfg_send_count);

    for (int i = 0; i < CONFIG_BLEMESH_MGR_CFG_STEP_RETRIES; i++) {
        blemesh_node_reset_on_tick();
    }
    TEST_ASSERT_EQUAL(CONFIG_BLEMESH_MGR_CFG_STEP_RETRIES + 1, g_stub_cfg_send_count);
    TEST_ASSERT_EQUAL(1, g_stub_delete_count);
    rst_teardown();
}

/* With no event, the TX back-stop gives each try a timeout, so the retries run out at the deadline. */
TEST_CASE("node reset: the node is deleted when no event arrives", "[blemesh][node_reset]")
{
    rst_setup();
    uint64_t t0 = blemesh_now_ms();
    blemesh_node_reset_start(RST_ADDR);

    run_ticks_until(&g_stub_delete_count, 1, RST_DEADLINE_MS + 2000);
    TEST_ASSERT_EQUAL(1, g_stub_delete_count);
    TEST_ASSERT_EQUAL(CONFIG_BLEMESH_MGR_CFG_STEP_RETRIES + 1, g_stub_cfg_send_count);
    TEST_ASSERT_TRUE(blemesh_now_ms() - t0 + 100 >= RST_DEADLINE_MS);

    /* A back-stop that is still armed must not send or delete again. */
    run_ticks_until(&g_stub_delete_count, 2, RST_TIMEOUT_MS + CONFIG_BLEMESH_MGR_CFG_STEP_WATCHDOG_MARGIN_S * 1000 + 1000);
    TEST_ASSERT_EQUAL(1, g_stub_delete_count);
    TEST_ASSERT_EQUAL(CONFIG_BLEMESH_MGR_CFG_STEP_RETRIES + 1, g_stub_cfg_send_count);
    rst_teardown();
}

TEST_CASE("node reset: duplicates and other events change nothing", "[blemesh][node_reset]")
{
    rst_setup();
    blemesh_node_reset_start(RST_ADDR);
    blemesh_node_reset_start(RST_ADDR);
    TEST_ASSERT_EQUAL(1, g_stub_cfg_send_count);

    TEST_ASSERT_FALSE(feed(RST_ADDR, ESP_BLE_MESH_MODEL_OP_APP_KEY_ADD, -1));
    TEST_ASSERT_TRUE(feed(RST_ADDR + 1, ESP_BLE_MESH_MODEL_OP_NODE_RESET, 0));
    TEST_ASSERT_TRUE(feed(0, ESP_BLE_MESH_MODEL_OP_NODE_RESET, 0));
    TEST_ASSERT_EQUAL(1, g_stub_cfg_send_count);
    TEST_ASSERT_EQUAL(0, g_stub_delete_count);
    rst_teardown();
}

TEST_CASE("node reset: a new node at the address cancels the reset without a delete", "[blemesh][node_reset]")
{
    rst_setup();
    blemesh_node_reset_start(RST_ADDR);
    blemesh_node_reset_cancel(RST_ADDR);
    TEST_ASSERT_FALSE(blemesh_node_reset_is_marked(RST_ADDR));
    TEST_ASSERT_FALSE(blemesh_node_reset_blocks_uuid(s_node.dev_uuid));

    feed(RST_ADDR, ESP_BLE_MESH_MODEL_OP_NODE_RESET, -1);
    TEST_ASSERT_EQUAL(1, g_stub_cfg_send_count);
    TEST_ASSERT_EQUAL(0, g_stub_delete_count);
    rst_teardown();
}

TEST_CASE("node reset: a new node at the address erases a mark that has no slot", "[blemesh][node_reset]")
{
    rst_setup();
    blemesh_node_reset_start(RST_ADDR);
    blemesh_node_reset_clear_all(false);
    TEST_ASSERT_TRUE(blemesh_node_reset_is_marked(RST_ADDR));

    blemesh_node_reset_cancel(RST_ADDR);
    TEST_ASSERT_FALSE(blemesh_node_reset_is_marked(RST_ADDR));
    TEST_ASSERT_EQUAL(0, g_stub_delete_count);
    rst_teardown();
}

TEST_CASE("node reset: a full table deletes the node with no Node Reset", "[blemesh][node_reset]")
{
    rst_setup();
    const int slots = CONFIG_BLE_MESH_MAX_PROV_NODES;
    for (blemesh_addr_t a = RST_ADDR; a < RST_ADDR + slots; a++) {
        blemesh_node_reset_start(a);
    }
    TEST_ASSERT_EQUAL(slots, g_stub_cfg_send_count);
    TEST_ASSERT_EQUAL(0, g_stub_delete_count);

    blemesh_node_reset_start(RST_ADDR + slots);
    TEST_ASSERT_EQUAL(slots, g_stub_cfg_send_count);
    TEST_ASSERT_EQUAL(1, g_stub_delete_count);
    TEST_ASSERT_EQUAL_HEX16(RST_ADDR + slots, g_stub_delete_addr);
    TEST_ASSERT_FALSE(blemesh_node_reset_is_marked(RST_ADDR + slots));
    rst_teardown();
}

TEST_CASE("node reset: the NVS mark stays until the reset ends", "[blemesh][node_reset]")
{
    rst_setup();
    blemesh_node_reset_start(RST_ADDR);
    blemesh_node_reset_clear_all(false);
    TEST_ASSERT_TRUE(blemesh_node_reset_is_marked(RST_ADDR));
    TEST_ASSERT_FALSE(blemesh_node_reset_blocks_uuid(s_node.dev_uuid));

    blemesh_node_reset_clear_all(true);
    TEST_ASSERT_FALSE(blemesh_node_reset_is_marked(RST_ADDR));
    rst_teardown();
}

TEST_CASE("node reset: the idle signal comes at once when no reset is in progress", "[blemesh][node_reset]")
{
    rst_setup();
    blemesh_node_reset_signal_when_idle();
    TEST_ASSERT_EQUAL(pdTRUE, xSemaphoreTake(g_blemesh_ctx.reset_idle, 0));
    rst_teardown();
}

TEST_CASE("node reset: the idle signal comes only when the last reset ends", "[blemesh][node_reset]")
{
    rst_setup();
    blemesh_node_reset_start(RST_ADDR);
    feed(RST_ADDR, ESP_BLE_MESH_MODEL_OP_NODE_RESET, 0);
    TEST_ASSERT_EQUAL(pdFALSE, xSemaphoreTake(g_blemesh_ctx.reset_idle, 0));

    blemesh_node_reset_start(RST_ADDR);
    blemesh_node_reset_start(RST_ADDR + 1);
    blemesh_node_reset_signal_when_idle();
    feed(RST_ADDR, ESP_BLE_MESH_MODEL_OP_NODE_RESET, 0);
    TEST_ASSERT_EQUAL(pdFALSE, xSemaphoreTake(g_blemesh_ctx.reset_idle, 0));
    blemesh_node_reset_cancel(RST_ADDR + 1);
    TEST_ASSERT_EQUAL(pdTRUE, xSemaphoreTake(g_blemesh_ctx.reset_idle, 0));
    rst_teardown();
}

static int s_removed_count;

static void count_removed(blemesh_addr_t addr)
{
    (void)addr;
    s_removed_count++;
}

/* One node is in the directory; the other is in configuration, so only the stack table holds it. */
TEST_CASE("node reset: RESET_ALL resets every stack node and signals when the resets end", "[blemesh][node_reset]")
{
    rst_setup();
    static esp_ble_mesh_node_t s_a = { .unicast_addr = RST_ADDR };
    static esp_ble_mesh_node_t s_b = { .unicast_addr = RST_ADDR + 1 };
    g_stub_node_table[0] = &s_a;
    g_stub_node_table[1] = &s_b;
    blemesh_dir_clear();
    blemesh_node_info_t info = { .addr = RST_ADDR, .element_count = 1 };
    TEST_ASSERT_NOT_NULL(blemesh_dir_insert(&info));
    TEST_ASSERT_EQUAL(ESP_OK, blemesh_configurator_init());
    blemesh_configurator_start(RST_ADDR + 1, s_b.dev_uuid);
    TEST_ASSERT_EQUAL(1, g_stub_cfg_send_count);
    s_removed_count = 0;
    g_blemesh_ctx.cb.on_node_removed = count_removed;

    blemesh_msg_t m = { .kind = BLEMESH_MSG_RESET_ALL };
    blemesh_handle_message(&m);
    TEST_ASSERT_EQUAL(2, g_stub_cfg_send_count);
    TEST_ASSERT_EQUAL_HEX16(RST_ADDR, g_stub_cfg_last_dst);
    TEST_ASSERT_FALSE(blemesh_configurator_busy());
    TEST_ASSERT_EQUAL(1, s_removed_count);
    TEST_ASSERT_EQUAL(0, blemesh_dir_count());
    TEST_ASSERT_EQUAL(pdFALSE, xSemaphoreTake(g_blemesh_ctx.reset_idle, 0));

    /* The Node Reset to the node in configuration waits for its step in flight. */
    feed(RST_ADDR + 1, ESP_BLE_MESH_MODEL_OP_COMPOSITION_DATA_GET, -1);
    TEST_ASSERT_EQUAL(3, g_stub_cfg_send_count);
    TEST_ASSERT_EQUAL_HEX32(ESP_BLE_MESH_MODEL_OP_NODE_RESET, g_stub_cfg_last_opcode);
    TEST_ASSERT_EQUAL_HEX16(RST_ADDR + 1, g_stub_cfg_last_dst);

    feed(RST_ADDR, ESP_BLE_MESH_MODEL_OP_NODE_RESET, 0);
    feed(RST_ADDR + 1, ESP_BLE_MESH_MODEL_OP_NODE_RESET, 0);
    TEST_ASSERT_EQUAL(2, g_stub_delete_count);
    TEST_ASSERT_TRUE(blemesh_node_reset_wait_idle());

    g_blemesh_ctx.cb.on_node_removed = NULL;
    rst_teardown();
}
