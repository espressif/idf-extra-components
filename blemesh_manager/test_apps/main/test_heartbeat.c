/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/* Tests for the reachability reports of the heartbeat tracker. */

#include <string.h>

#include "unity.h"

#include "blemesh_internal.h"

#define ADDR_NODE    0x0011
#define LOSS_THRESH  3

static int                    s_reports;
static blemesh_reachability_t s_last;

static void on_reachability(blemesh_addr_t addr, blemesh_reachability_t reachability)
{
    TEST_ASSERT_EQUAL_HEX16(ADDR_NODE, addr);
    s_reports++;
    s_last = reachability;
}

static void drain_queue(void)
{
    blemesh_msg_t m;
    while (xQueueReceive(g_blemesh_ctx.queue, &m, 0) == pdTRUE) {
        blemesh_free_msg(&m);
    }
}

static blemesh_node_entry_t *hb_setup(void)
{
    if (g_blemesh_ctx.queue == NULL) {
        g_blemesh_ctx.queue = xQueueCreate(8, sizeof(blemesh_msg_t));
        TEST_ASSERT_NOT_NULL(g_blemesh_ctx.queue);
    }
    memset(g_blemesh_ctx.nodes, 0, sizeof(g_blemesh_ctx.nodes));
    memset(&g_blemesh_ctx.cb, 0, sizeof(g_blemesh_ctx.cb));
    g_blemesh_ctx.cb.on_reachability = on_reachability;
    g_blemesh_ctx.cfg.heartbeat_loss_threshold = LOSS_THRESH;
    TEST_ASSERT_EQUAL(ESP_OK, blemesh_tx_init());
    drain_queue();
    s_reports = 0;
    s_last = BLEMESH_REACH_UNKNOWN;

    blemesh_node_info_t info = { .addr = ADDR_NODE, .profile = BLEMESH_DEV_ONOFF };
    blemesh_node_entry_t *e = blemesh_dir_insert(&info);
    TEST_ASSERT_NOT_NULL(e);
    return e;
}

static void hb_teardown(void)
{
    memset(g_blemesh_ctx.nodes, 0, sizeof(g_blemesh_ctx.nodes));
    memset(&g_blemesh_ctx.cb, 0, sizeof(g_blemesh_ctx.cb));
    blemesh_tx_clear_all();
    drain_queue();
}

static void tick(int n)
{
    for (int i = 0; i < n; i++) {
        blemesh_heartbeat_on_tick();
    }
}

TEST_CASE("heartbeat: a restored node without heartbeats is reported unreachable once", "[blemesh][heartbeat]")
{
    blemesh_node_entry_t *e = hb_setup();
    blemesh_heartbeat_forget(e);
    TEST_ASSERT_EQUAL(BLEMESH_REACH_UNKNOWN, e->info.reachability);

    tick(LOSS_THRESH - 1);
    TEST_ASSERT_EQUAL(0, s_reports);
    tick(1);
    TEST_ASSERT_EQUAL(1, s_reports);
    TEST_ASSERT_EQUAL(BLEMESH_REACH_UNREACHABLE, s_last);
    TEST_ASSERT_EQUAL(BLEMESH_REACH_UNREACHABLE, e->info.reachability);
    tick(LOSS_THRESH * 2);
    TEST_ASSERT_EQUAL(1, s_reports);

    blemesh_heartbeat_on_packet(ADDR_NODE);
    TEST_ASSERT_EQUAL(2, s_reports);
    TEST_ASSERT_EQUAL(BLEMESH_REACH_REACHABLE, s_last);
    hb_teardown();
}

TEST_CASE("heartbeat: a restored node with a heartbeat is reported reachable, not unreachable", "[blemesh][heartbeat]")
{
    blemesh_node_entry_t *e = hb_setup();
    blemesh_heartbeat_forget(e);

    tick(LOSS_THRESH - 1);
    blemesh_heartbeat_on_packet(ADDR_NODE);
    TEST_ASSERT_EQUAL(1, s_reports);
    TEST_ASSERT_EQUAL(BLEMESH_REACH_REACHABLE, s_last);
    tick(LOSS_THRESH - 1);
    TEST_ASSERT_EQUAL(1, s_reports);
    hb_teardown();
}

TEST_CASE("heartbeat: a fresh node is reported unreachable after the loss threshold", "[blemesh][heartbeat]")
{
    blemesh_node_entry_t *e = hb_setup();
    TEST_ASSERT_EQUAL(BLEMESH_REACH_REACHABLE, e->info.reachability);
    tick(LOSS_THRESH - 1);
    TEST_ASSERT_EQUAL(0, s_reports);
    tick(1);
    TEST_ASSERT_EQUAL(1, s_reports);
    TEST_ASSERT_EQUAL(BLEMESH_REACH_UNREACHABLE, s_last);
    tick(LOSS_THRESH);
    TEST_ASSERT_EQUAL(1, s_reports);
    hb_teardown();
}

TEST_CASE("heartbeat: a node replayed after a report is reported again", "[blemesh][heartbeat]")
{
    blemesh_node_entry_t *e = hb_setup();
    tick(LOSS_THRESH);
    TEST_ASSERT_EQUAL(1, s_reports);

    /* As the START_SYNC replay of stop() and start() leaves a node. */
    blemesh_heartbeat_forget(e);
    tick(LOSS_THRESH - 1);
    TEST_ASSERT_EQUAL(1, s_reports);
    tick(1);
    TEST_ASSERT_EQUAL(2, s_reports);
    TEST_ASSERT_EQUAL(BLEMESH_REACH_UNREACHABLE, s_last);
    hb_teardown();
}
