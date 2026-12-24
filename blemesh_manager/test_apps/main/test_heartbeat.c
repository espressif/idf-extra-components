/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/* Tests for the heartbeat configuration, the reachability reports and the state reads. */

#include <string.h>

#include "unity.h"

#include "esp_ble_mesh_generic_model_api.h"

#include "blemesh_internal.h"
#include "test_cfg_stubs.h"

#define ADDR_NODE    0x0011
#define ADDR_NODE_B  0x0012
#define PERIOD_S     16
#define LOSS_THRESH  6
#define TIMEOUT_MS   104000

static int                    s_reports;
static blemesh_addr_t         s_last_addr;
static blemesh_reachability_t s_last;

static void on_reachability(blemesh_addr_t addr, blemesh_reachability_t reachability)
{
    s_reports++;
    s_last_addr = addr;
    s_last = reachability;
}

static void drain_queue(void)
{
    blemesh_msg_t m;
    while (xQueueReceive(g_blemesh_ctx.queue, &m, 0) == pdTRUE) {
        blemesh_free_msg(&m);
    }
}

static blemesh_node_entry_t *add_node(blemesh_addr_t addr)
{
    blemesh_node_info_t info = { .addr = addr, .profile = BLEMESH_DEV_ONOFF, .element_count = 1 };
    blemesh_node_entry_t *e = blemesh_dir_insert(&info);
    TEST_ASSERT_NOT_NULL(e);
    return e;
}

static blemesh_node_entry_t *hb_setup(void)
{
    static int s_dummy_model;
    if (g_blemesh_ctx.queue == NULL) {
        g_blemesh_ctx.queue = xQueueCreate(8, sizeof(blemesh_msg_t));
        TEST_ASSERT_NOT_NULL(g_blemesh_ctx.queue);
    }
    memset(g_blemesh_ctx.nodes, 0, sizeof(g_blemesh_ctx.nodes));
    memset(&g_blemesh_ctx.cb, 0, sizeof(g_blemesh_ctx.cb));
    g_blemesh_ctx.cb.on_reachability = on_reachability;
    g_blemesh_ctx.models.generic_onoff_client = (esp_ble_mesh_model_t *)&s_dummy_model;
    g_blemesh_ctx.cfg.heartbeat_period_s = PERIOD_S;
    g_blemesh_ctx.cfg.heartbeat_loss_threshold = LOSS_THRESH;
    g_blemesh_ctx.cfg.heartbeats_per_state_read = 0;
    g_blemesh_ctx.started = true;
    TEST_ASSERT_EQUAL(ESP_OK, blemesh_deadline_init());
    TEST_ASSERT_EQUAL(ESP_OK, blemesh_tx_init());
    stub_cfg_reset();
    /* Lets the timer task empty its command queue before the next arm. */
    vTaskDelay(pdMS_TO_TICKS(10));
    drain_queue();
    s_reports = 0;
    s_last = BLEMESH_REACH_UNKNOWN;
    return add_node(ADDR_NODE);
}

static void hb_teardown(void)
{
    blemesh_heartbeat_stop();
    g_blemesh_ctx.started = false;
    memset(g_blemesh_ctx.nodes, 0, sizeof(g_blemesh_ctx.nodes));
    memset(&g_blemesh_ctx.cb, 0, sizeof(g_blemesh_ctx.cb));
    blemesh_tx_clear_all();
    drain_queue();
}

/* Checks the node as if its last message arrived @p ms ago. */
static void check_after(blemesh_node_entry_t *e, uint64_t ms)
{
    e->last_seen_ms = blemesh_now_ms() - ms;
    blemesh_heartbeat_on_deadline();
}

TEST_CASE("heartbeat: 6 missed heartbeats of 16 s are a silence of 104 s", "[blemesh][heartbeat]")
{
    blemesh_node_entry_t *e = hb_setup();
    TEST_ASSERT_TRUE(blemesh_heartbeat_timeout_ms() == TIMEOUT_MS);

    /* The 6th heartbeat is due after 96 s, and it can still arrive. */
    check_after(e, TIMEOUT_MS - 1000);
    TEST_ASSERT_EQUAL(0, s_reports);
    check_after(e, TIMEOUT_MS);
    TEST_ASSERT_EQUAL(1, s_reports);
    TEST_ASSERT_EQUAL(BLEMESH_REACH_UNREACHABLE, s_last);
    check_after(e, 2 * TIMEOUT_MS);
    TEST_ASSERT_EQUAL(1, s_reports);
    hb_teardown();
}

TEST_CASE("heartbeat: with a threshold of 1, one late heartbeat is not a missed one", "[blemesh][heartbeat]")
{
    blemesh_node_entry_t *e = hb_setup();
    g_blemesh_ctx.cfg.heartbeat_loss_threshold = 1;
    check_after(e, PERIOD_S * 1000 + 2000);
    TEST_ASSERT_EQUAL(0, s_reports);
    check_after(e, PERIOD_S * 1500);
    TEST_ASSERT_EQUAL(1, s_reports);
    hb_teardown();
}

TEST_CASE("heartbeat: each message restarts the silence time", "[blemesh][heartbeat]")
{
    blemesh_node_entry_t *e = hb_setup();
    e->last_seen_ms = blemesh_now_ms() - TIMEOUT_MS + 1000;
    blemesh_heartbeat_on_packet(ADDR_NODE);
    TEST_ASSERT_TRUE(blemesh_now_ms() - e->last_seen_ms < 1000);
    blemesh_heartbeat_on_deadline();
    TEST_ASSERT_EQUAL(0, s_reports);
    hb_teardown();
}

TEST_CASE("heartbeat: only the silent node is reported", "[blemesh][heartbeat]")
{
    (void)hb_setup();
    blemesh_node_entry_t *b = add_node(ADDR_NODE_B);
    check_after(b, TIMEOUT_MS);
    TEST_ASSERT_EQUAL(1, s_reports);
    TEST_ASSERT_EQUAL_HEX16(ADDR_NODE_B, s_last_addr);
    hb_teardown();
}

TEST_CASE("heartbeat: a restored node is unknown, then reported once", "[blemesh][heartbeat]")
{
    blemesh_node_entry_t *e = hb_setup();
    blemesh_heartbeat_forget(e);
    TEST_ASSERT_EQUAL(BLEMESH_REACH_UNKNOWN, e->info.reachability);
    check_after(e, TIMEOUT_MS - 1000);
    TEST_ASSERT_EQUAL(0, s_reports);
    check_after(e, TIMEOUT_MS);
    TEST_ASSERT_EQUAL(1, s_reports);
    TEST_ASSERT_EQUAL(BLEMESH_REACH_UNREACHABLE, s_last);

    blemesh_heartbeat_on_packet(ADDR_NODE);
    TEST_ASSERT_EQUAL(2, s_reports);
    TEST_ASSERT_EQUAL(BLEMESH_REACH_REACHABLE, s_last);

    /* As the START_SYNC replay of stop() and start() leaves a node. */
    blemesh_heartbeat_forget(e);
    blemesh_heartbeat_on_packet(ADDR_NODE);
    TEST_ASSERT_EQUAL(3, s_reports);
    TEST_ASSERT_EQUAL(BLEMESH_REACH_REACHABLE, s_last);
    hb_teardown();
}

/* Uses the real timer: 1 heartbeat each second and 1 missed give 1.5 s. */
TEST_CASE("heartbeat: the deadline reports a silent node at the correct time", "[blemesh][heartbeat]")
{
    blemesh_node_entry_t *e = hb_setup();
    g_blemesh_ctx.cfg.heartbeat_period_s = 1;
    g_blemesh_ctx.cfg.heartbeat_loss_threshold = 1;
    uint64_t t0 = blemesh_now_ms();
    blemesh_heartbeat_forget(e);

    blemesh_msg_t m;
    while (s_reports == 0 && xQueueReceive(g_blemesh_ctx.queue, &m, pdMS_TO_TICKS(3000)) == pdTRUE) {
        TEST_ASSERT_EQUAL(BLEMESH_MSG_DEADLINE_TICK, m.kind);
        blemesh_deadline_on_tick();
    }
    uint64_t elapsed = blemesh_now_ms() - t0;
    TEST_ASSERT_EQUAL(1, s_reports);
    TEST_ASSERT_TRUE(elapsed >= 1500 && elapsed < 1700);

    /* No node is left to track, so no more ticks arrive. */
    TEST_ASSERT_EQUAL(pdFALSE, xQueueReceive(g_blemesh_ctx.queue, &m, pdMS_TO_TICKS(2000)));
    hb_teardown();
}

/* Delivers a heartbeat, and completes the Get that it can cause. */
static void heartbeat(void)
{
    blemesh_heartbeat_on_heartbeat(ADDR_NODE);
    (void)blemesh_tx_on_complete(ADDR_NODE, ESP_BLE_MESH_MODEL_OP_GEN_ONOFF_GET, 0);
}

TEST_CASE("heartbeat: the states are read at each Nth heartbeat", "[blemesh][heartbeat]")
{
    static const struct {
        uint8_t n;
        int     reads;
    } cases[] = { { 0, 0 }, { 1, 4 }, { 2, 2 }, { 4, 1 }, { 5, 0 } };
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        (void)hb_setup();
        g_blemesh_ctx.cfg.heartbeats_per_state_read = cases[i].n;
        for (int k = 0; k < 4; k++) {
            heartbeat();
        }
        TEST_ASSERT_EQUAL(cases[i].reads, g_stub_get_count);
        hb_teardown();
    }
}

TEST_CASE("heartbeat: a node that returns is read at once, also without heartbeat reads", "[blemesh][heartbeat]")
{
    blemesh_node_entry_t *e = hb_setup();
    check_after(e, TIMEOUT_MS);
    TEST_ASSERT_EQUAL(0, g_stub_get_count);
    heartbeat();
    TEST_ASSERT_EQUAL(1, g_stub_get_count);
    hb_teardown();
}

TEST_CASE("config: 0 selects the documented defaults", "[blemesh][config]")
{
    blemesh_manager_config_t cfg = { 0 };
    TEST_ASSERT_EQUAL(ESP_OK, blemesh_config_resolve(&cfg));
    TEST_ASSERT_EQUAL(16, cfg.heartbeat_period_s);
    TEST_ASSERT_EQUAL(6, cfg.heartbeat_loss_threshold);
    TEST_ASSERT_EQUAL(4000, cfg.set_confirm_timeout_ms);
    TEST_ASSERT_EQUAL(1, cfg.set_retries);
    TEST_ASSERT_EQUAL(7, cfg.default_ttl);
    /* 0 means off for these. */
    TEST_ASSERT_EQUAL(0, cfg.heartbeats_per_state_read);
    TEST_ASSERT_EQUAL(0, cfg.status_repeat_count);
    TEST_ASSERT_EQUAL(0, cfg.set_settle_ms);
}

TEST_CASE("config: a value that a node cannot use is refused", "[blemesh][config]")
{
    blemesh_manager_config_t cfg = BLEMESH_MANAGER_CONFIG_DEFAULT();
    TEST_ASSERT_EQUAL(ESP_OK, blemesh_config_resolve(&cfg));

    static const uint32_t bad_periods[] = { 3, 30, 17, 65537, 131072 };
    for (size_t i = 0; i < sizeof(bad_periods) / sizeof(bad_periods[0]); i++) {
        cfg.heartbeat_period_s = bad_periods[i];
        TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, blemesh_config_resolve(&cfg));
    }
    cfg.heartbeat_period_s = 65536;
    TEST_ASSERT_EQUAL(ESP_OK, blemesh_config_resolve(&cfg));

    static const uint16_t bad_intervals[] = { 0, 49, 75, 1650 };
    for (size_t i = 0; i < sizeof(bad_intervals) / sizeof(bad_intervals[0]); i++) {
        cfg.status_repeat_interval_ms = bad_intervals[i];
        TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, blemesh_config_resolve(&cfg));
    }
    cfg.status_repeat_count = 0;
    TEST_ASSERT_EQUAL(ESP_OK, blemesh_config_resolve(&cfg));
    cfg.status_repeat_interval_ms = 1600;
    cfg.status_repeat_count = 8;
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, blemesh_config_resolve(&cfg));
}

TEST_CASE("start: a full queue fails the call, and the next call starts", "[blemesh][start]")
{
    QueueHandle_t saved = g_blemesh_ctx.queue;
    g_blemesh_ctx.queue = xQueueCreate(1, sizeof(blemesh_msg_t));
    TEST_ASSERT_NOT_NULL(g_blemesh_ctx.queue);
    g_blemesh_ctx.initialized = true;
    g_blemesh_ctx.started = false;
    blemesh_msg_t m = { .kind = BLEMESH_MSG_STOP };
    TEST_ASSERT_EQUAL(ESP_OK, blemesh_post(&m));

    TEST_ASSERT_EQUAL(ESP_FAIL, blemesh_manager_start());
    drain_queue();
    TEST_ASSERT_EQUAL(ESP_OK, blemesh_manager_start());
    TEST_ASSERT_EQUAL(pdTRUE, xQueueReceive(g_blemesh_ctx.queue, &m, 0));
    TEST_ASSERT_EQUAL(BLEMESH_MSG_START_SYNC, m.kind);

    g_blemesh_ctx.started = false;
    g_blemesh_ctx.initialized = false;
    vQueueDelete(g_blemesh_ctx.queue);
    g_blemesh_ctx.queue = saved;
}
