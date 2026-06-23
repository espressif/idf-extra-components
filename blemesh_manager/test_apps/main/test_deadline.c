/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/* Tests for the deadline list. The PENDING and CFG_RETRY owners are idle, so their expiry has no effect. */

#include "unity.h"

#include "blemesh_internal.h"

#define DL_SLACK_MS 50

static void drain_queue(void)
{
    blemesh_msg_t m;
    while (xQueueReceive(g_blemesh_ctx.queue, &m, 0) == pdTRUE) {
        blemesh_free_msg(&m);
    }
}

static void dl_setup(void)
{
    if (g_blemesh_ctx.queue == NULL) {
        g_blemesh_ctx.queue = xQueueCreate(8, sizeof(blemesh_msg_t));
        TEST_ASSERT_NOT_NULL(g_blemesh_ctx.queue);
    }
    blemesh_pending_init();
    TEST_ASSERT_EQUAL(ESP_OK, blemesh_configurator_init());
    TEST_ASSERT_EQUAL(ESP_OK, blemesh_deadline_init());
    drain_queue();
}

static void dl_teardown(void)
{
    TEST_ASSERT_EQUAL(ESP_OK, blemesh_deadline_init());
    drain_queue();
}

/* Asserts that a tick arrives between @p ms - slack and @p ms + slack after @p t0. */
static void expect_tick_at(uint64_t t0, uint32_t ms)
{
    blemesh_msg_t m;
    TEST_ASSERT_EQUAL(pdTRUE, xQueueReceive(g_blemesh_ctx.queue, &m,
                                            pdMS_TO_TICKS(ms + DL_SLACK_MS)));
    TEST_ASSERT_EQUAL(BLEMESH_MSG_DEADLINE_TICK, m.kind);
    uint64_t elapsed = blemesh_now_ms() - t0;
    TEST_ASSERT_TRUE(elapsed + DL_SLACK_MS >= ms);
    TEST_ASSERT_TRUE(elapsed <= ms + DL_SLACK_MS);
    blemesh_deadline_on_tick();
}

static void expect_no_tick(uint32_t ms)
{
    blemesh_msg_t m;
    TEST_ASSERT_EQUAL(pdFALSE, xQueueReceive(g_blemesh_ctx.queue, &m, pdMS_TO_TICKS(ms)));
}

TEST_CASE("deadline: the timer fires for each deadline, earliest first", "[blemesh][deadline]")
{
    dl_setup();
    uint64_t t0 = blemesh_now_ms();
    blemesh_deadline_set(BLEMESH_DL_CFG_RETRY, 0, t0 + 300);
    blemesh_deadline_set(BLEMESH_DL_PENDING, 0, t0 + 100);
    expect_tick_at(t0, 100);
    expect_tick_at(t0, 300);
    expect_no_tick(300);
    dl_teardown();
}

TEST_CASE("deadline: a cancel of the last entry stops the timer", "[blemesh][deadline]")
{
    dl_setup();
    blemesh_deadline_set(BLEMESH_DL_PENDING, 0, blemesh_now_ms() + 100);
    blemesh_deadline_cancel(BLEMESH_DL_PENDING, 0);
    expect_no_tick(300);
    dl_teardown();
}

TEST_CASE("deadline: a later set moves the expiry; the early tick only rearms", "[blemesh][deadline]")
{
    dl_setup();
    uint64_t t0 = blemesh_now_ms();
    blemesh_deadline_set(BLEMESH_DL_PENDING, 0, t0 + 100);
    blemesh_deadline_set(BLEMESH_DL_PENDING, 0, t0 + 300);
    expect_tick_at(t0, 100);
    expect_tick_at(t0, 300);
    expect_no_tick(300);
    dl_teardown();
}

TEST_CASE("deadline: an earlier set rearms the timer", "[blemesh][deadline]")
{
    dl_setup();
    uint64_t t0 = blemesh_now_ms();
    blemesh_deadline_set(BLEMESH_DL_PENDING, 0, t0 + 300);
    blemesh_deadline_set(BLEMESH_DL_PENDING, 0, t0 + 100);
    expect_tick_at(t0, 100);
    expect_no_tick(400);
    dl_teardown();
}

TEST_CASE("deadline: a set after a lost tick arms the overdue entry at once", "[blemesh][deadline]")
{
    dl_setup();
    uint64_t t0 = blemesh_now_ms();
    blemesh_deadline_set(BLEMESH_DL_PENDING, 0, t0 + 50);
    TEST_ASSERT_EQUAL(pdPASS, xTimerStop(g_blemesh_ctx.deadline_timer, pdMS_TO_TICKS(10)));
    expect_no_tick(150);

    uint64_t t1 = blemesh_now_ms();
    blemesh_deadline_set(BLEMESH_DL_CFG_RETRY, 0, t1 + 500);
    expect_tick_at(t1, 0);
    expect_tick_at(t1, 500);
    dl_teardown();
}
