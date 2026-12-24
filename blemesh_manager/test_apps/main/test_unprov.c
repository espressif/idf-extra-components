/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * Tests for the list of unprovisioned devices in manual approval mode. The beacon path and the
 * manager task handlers are driven directly, so no mesh stack and no peer device are necessary.
 */

#include <string.h>

#include "unity.h"

#include "blemesh_internal.h"

static const uint8_t s_addr[6] = { 0x11, 0x22, 0x33, 0x44, 0x55, 0x66 };

static int     s_found_count;
static int     s_gone_count;
static uint8_t s_last_found[16];
static uint8_t s_last_gone[16];

static void on_found(const blemesh_unprov_device_t *dev)
{
    s_found_count++;
    memcpy(s_last_found, dev->uuid, 16);
}

static void on_gone(const uint8_t uuid[16])
{
    s_gone_count++;
    memcpy(s_last_gone, uuid, 16);
}

static void make_uuid(uint8_t uuid[16], uint8_t seed)
{
    memset(uuid, 0, 16);
    uuid[0] = seed;
    uuid[15] = (uint8_t)~seed;
}

/* Run every queued message through the manager task handler. */
static void pump(void)
{
    blemesh_msg_t m;
    while (xQueueReceive(g_blemesh_ctx.queue, &m, 0) == pdTRUE) {
        blemesh_handle_message(&m);
    }
}

static void beacon(const uint8_t uuid[16], bool expect_provision)
{
    TEST_ASSERT_EQUAL(expect_provision, blemesh_unprov_on_beacon(uuid, s_addr, 0, 0, -40));
}

static void unprov_setup(void)
{
    if (g_blemesh_ctx.queue == NULL) {
        g_blemesh_ctx.queue = xQueueCreate(16, sizeof(blemesh_msg_t));
        TEST_ASSERT_NOT_NULL(g_blemesh_ctx.queue);
    }
    if (g_blemesh_ctx.unprov_timer == NULL) {
        TEST_ASSERT_EQUAL(ESP_OK, blemesh_unprov_init());
    }
    blemesh_unprov_clear();
    pump();
    g_blemesh_ctx.cb.on_unprov_found = on_found;
    g_blemesh_ctx.cb.on_unprov_gone  = on_gone;
    g_blemesh_ctx.manual_approval    = true;
    g_blemesh_ctx.commissioning_open = true;
    s_found_count = 0;
    s_gone_count  = 0;
}

static void unprov_teardown(void)
{
    blemesh_unprov_clear();
    pump();
    memset(&g_blemesh_ctx.cb, 0, sizeof(g_blemesh_ctx.cb));
    g_blemesh_ctx.manual_approval    = false;
    g_blemesh_ctx.commissioning_open = false;
    g_blemesh_ctx.provisioning_busy  = false;
}

static size_t listed(void)
{
    size_t count = 0;
    blemesh_unprov_snapshot(NULL, &count);
    return count;
}

TEST_CASE("unprov: a new beacon lists the device and announces it once", "[blemesh][unprov]")
{
    unprov_setup();
    uint8_t uuid[16];
    make_uuid(uuid, 1);

    beacon(uuid, false);
    beacon(uuid, false);
    pump();
    TEST_ASSERT_EQUAL(1, s_found_count);
    TEST_ASSERT_EQUAL_MEMORY(uuid, s_last_found, 16);
    TEST_ASSERT_EQUAL(1, listed());

    blemesh_unprov_device_t dev;
    size_t count = 1;
    blemesh_unprov_snapshot(&dev, &count);
    TEST_ASSERT_EQUAL(1, count);
    TEST_ASSERT_EQUAL_STRING("01000000-0000-0000-0000-0000000000fe", dev.uuid_str);
    TEST_ASSERT_EQUAL_MEMORY(s_addr, dev.addr, 6);
    TEST_ASSERT_EQUAL(-40, dev.rssi);
    TEST_ASSERT_FALSE(dev.approved);
    unprov_teardown();
}

TEST_CASE("unprov: only an approved device goes on to provisioning", "[blemesh][unprov]")
{
    unprov_setup();
    uint8_t uuid[16], other[16];
    make_uuid(uuid, 2);
    make_uuid(other, 3);

    TEST_ASSERT_EQUAL(ESP_ERR_NOT_FOUND, blemesh_unprov_approve(uuid));
    beacon(uuid, false);
    TEST_ASSERT_EQUAL(ESP_OK, blemesh_unprov_approve(uuid));
    beacon(uuid, true);
    beacon(other, false);

    blemesh_unprov_device_t devs[2];
    size_t count = 2;
    blemesh_unprov_snapshot(devs, &count);
    TEST_ASSERT_EQUAL(2, count);
    TEST_ASSERT_TRUE(devs[0].approved != devs[1].approved);
    unprov_teardown();
}

TEST_CASE("unprov: a rejected device is hidden and not listed again", "[blemesh][unprov]")
{
    unprov_setup();
    uint8_t uuid[16];
    make_uuid(uuid, 4);

    beacon(uuid, false);
    pump();
    TEST_ASSERT_EQUAL(ESP_OK, blemesh_unprov_reject(uuid));
    pump();
    TEST_ASSERT_EQUAL(1, s_gone_count);
    TEST_ASSERT_EQUAL_MEMORY(uuid, s_last_gone, 16);
    TEST_ASSERT_EQUAL(0, listed());

    beacon(uuid, false);
    pump();
    TEST_ASSERT_EQUAL(1, s_found_count);
    TEST_ASSERT_EQUAL(0, listed());
    TEST_ASSERT_EQUAL(ESP_ERR_NOT_FOUND, blemesh_unprov_approve(uuid));
    TEST_ASSERT_EQUAL(ESP_ERR_NOT_FOUND, blemesh_unprov_reject(uuid));
    unprov_teardown();
}

TEST_CASE("unprov: a reject before the announcement fires no callback", "[blemesh][unprov]")
{
    unprov_setup();
    uint8_t uuid[16];
    make_uuid(uuid, 5);

    beacon(uuid, false);
    TEST_ASSERT_EQUAL(ESP_OK, blemesh_unprov_reject(uuid));
    pump();
    TEST_ASSERT_EQUAL(0, s_found_count);
    TEST_ASSERT_EQUAL(0, s_gone_count);
    unprov_teardown();
}

TEST_CASE("unprov: provisioning complete drops the device", "[blemesh][unprov]")
{
    unprov_setup();
    uint8_t uuid[16];
    make_uuid(uuid, 6);

    beacon(uuid, false);
    pump();
    TEST_ASSERT_EQUAL(ESP_OK, blemesh_unprov_approve(uuid));
    blemesh_unprov_remove(uuid);
    TEST_ASSERT_EQUAL(1, s_gone_count);
    TEST_ASSERT_EQUAL(0, listed());
    unprov_teardown();
}

TEST_CASE("unprov: closing the window drops the list and forgets rejections", "[blemesh][unprov]")
{
    unprov_setup();
    uint8_t a[16], b[16];
    make_uuid(a, 7);
    make_uuid(b, 8);

    beacon(a, false);
    beacon(b, false);
    pump();
    TEST_ASSERT_EQUAL(ESP_OK, blemesh_unprov_reject(b));
    pump();
    TEST_ASSERT_EQUAL(1, s_gone_count);

    blemesh_msg_t m = { .kind = BLEMESH_MSG_COMMISSION_TIMEOUT };
    blemesh_handle_message(&m);
    TEST_ASSERT_EQUAL(2, s_gone_count);
    TEST_ASSERT_EQUAL_MEMORY(a, s_last_gone, 16);
    TEST_ASSERT_EQUAL(0, listed());

    beacon(a, false);
    TEST_ASSERT_EQUAL(0, listed());

    g_blemesh_ctx.commissioning_open = true;
    beacon(b, false);
    pump();
    TEST_ASSERT_EQUAL(3, s_found_count);
    TEST_ASSERT_EQUAL(1, listed());
    unprov_teardown();
}

TEST_CASE("unprov: closing the window keeps an approved device, which still provisions", "[blemesh][unprov]")
{
    unprov_setup();
    uint8_t a[16], b[16], c[16];
    make_uuid(a, 21);
    make_uuid(b, 22);
    make_uuid(c, 23);

    beacon(a, false);
    beacon(b, false);
    pump();
    TEST_ASSERT_EQUAL(ESP_OK, blemesh_unprov_approve(a));

    blemesh_msg_t m = {
        .kind = BLEMESH_MSG_COMMISSION_ENABLE,
        .u.commission = { .enable = false },
    };
    blemesh_handle_message(&m);
    TEST_ASSERT_FALSE(g_blemesh_ctx.commissioning_open);
    TEST_ASSERT_EQUAL(1, s_gone_count);
    TEST_ASSERT_EQUAL_MEMORY(b, s_last_gone, 16);
    TEST_ASSERT_EQUAL(1, listed());

    beacon(a, true);
    beacon(c, false);
    pump();
    TEST_ASSERT_EQUAL(2, s_found_count);
    TEST_ASSERT_EQUAL(1, listed());

    blemesh_unprov_remove(a);
    TEST_ASSERT_EQUAL(2, s_gone_count);
    TEST_ASSERT_EQUAL(0, listed());
    unprov_teardown();
}

TEST_CASE("unprov: a reject after the window closes cancels an approved device", "[blemesh][unprov]")
{
    unprov_setup();
    uint8_t uuid[16];
    make_uuid(uuid, 24);

    beacon(uuid, false);
    pump();
    TEST_ASSERT_EQUAL(ESP_OK, blemesh_unprov_approve(uuid));
    blemesh_msg_t m = { .kind = BLEMESH_MSG_COMMISSION_TIMEOUT };
    blemesh_handle_message(&m);
    TEST_ASSERT_EQUAL(1, listed());

    TEST_ASSERT_EQUAL(ESP_OK, blemesh_unprov_reject(uuid));
    pump();
    TEST_ASSERT_EQUAL(1, s_gone_count);
    TEST_ASSERT_EQUAL(0, listed());
    beacon(uuid, false);
    TEST_ASSERT_FALSE(g_blemesh_ctx.provisioning_busy);
    TEST_ASSERT_EQUAL(0, listed());
    unprov_teardown();
}

TEST_CASE("unprov: a change to automatic mode drops the list, a late message does not", "[blemesh][unprov]")
{
    unprov_setup();
    uint8_t uuid[16];
    make_uuid(uuid, 9);

    beacon(uuid, false);
    pump();
    blemesh_msg_t m = { .kind = BLEMESH_MSG_APPROVAL_MODE };
    blemesh_handle_message(&m);
    TEST_ASSERT_EQUAL(0, s_gone_count);
    TEST_ASSERT_EQUAL(1, listed());

    g_blemesh_ctx.manual_approval = false;
    blemesh_handle_message(&m);
    TEST_ASSERT_EQUAL(1, s_gone_count);
    TEST_ASSERT_EQUAL(0, listed());
    unprov_teardown();
}

TEST_CASE("unprov: an approved device can be rejected until its provisioning starts", "[blemesh][unprov]")
{
    unprov_setup();
    uint8_t uuid[16];
    make_uuid(uuid, 11);

    beacon(uuid, false);
    pump();
    TEST_ASSERT_EQUAL(ESP_OK, blemesh_unprov_approve(uuid));
    beacon(uuid, true);
    TEST_ASSERT_TRUE(g_blemesh_ctx.provisioning_busy);
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_STATE, blemesh_unprov_reject(uuid));
    pump();
    TEST_ASSERT_EQUAL(0, s_gone_count);
    TEST_ASSERT_EQUAL(1, listed());

    /* The provisioning attempt fails, so the slot is free again. */
    g_blemesh_ctx.provisioning_busy = false;
    TEST_ASSERT_EQUAL(ESP_OK, blemesh_unprov_reject(uuid));
    pump();
    TEST_ASSERT_EQUAL(1, s_gone_count);
    TEST_ASSERT_EQUAL(0, listed());
    beacon(uuid, false);
    TEST_ASSERT_FALSE(g_blemesh_ctx.provisioning_busy);
    unprov_teardown();
}

TEST_CASE("unprov: a busy slot defers an approved device", "[blemesh][unprov]")
{
    unprov_setup();
    uint8_t uuid[16];
    make_uuid(uuid, 12);

    beacon(uuid, false);
    TEST_ASSERT_EQUAL(ESP_OK, blemesh_unprov_approve(uuid));
    g_blemesh_ctx.provisioning_busy = true;
    beacon(uuid, false);
    TEST_ASSERT_EQUAL(ESP_OK, blemesh_unprov_reject(uuid));
    TEST_ASSERT_TRUE(g_blemesh_ctx.provisioning_busy);
    unprov_teardown();
}

TEST_CASE("unprov: a full list ignores a new device", "[blemesh][unprov]")
{
    unprov_setup();
    uint8_t uuid[16];
    for (int i = 0; i < CONFIG_BLEMESH_MGR_UNPROV_LIST_SIZE; i++) {
        make_uuid(uuid, (uint8_t)(0x40 + i));
        beacon(uuid, false);
        pump();
    }
    make_uuid(uuid, 0x7F);
    beacon(uuid, false);
    pump();
    TEST_ASSERT_EQUAL(CONFIG_BLEMESH_MGR_UNPROV_LIST_SIZE, listed());
    TEST_ASSERT_EQUAL(CONFIG_BLEMESH_MGR_UNPROV_LIST_SIZE, s_found_count);
    TEST_ASSERT_EQUAL(ESP_ERR_NOT_FOUND, blemesh_unprov_approve(uuid));
    unprov_teardown();
}

TEST_CASE("unprov: a tick announces an entry whose post was lost", "[blemesh][unprov]")
{
    unprov_setup();
    uint8_t uuid[16];
    make_uuid(uuid, 10);

    beacon(uuid, false);
    blemesh_msg_t m;
    TEST_ASSERT_EQUAL(pdTRUE, xQueueReceive(g_blemesh_ctx.queue, &m, 0));
    TEST_ASSERT_EQUAL(BLEMESH_MSG_UNPROV_FOUND, m.kind);
    blemesh_unprov_on_tick();
    TEST_ASSERT_EQUAL(1, s_found_count);
    blemesh_unprov_on_tick();
    TEST_ASSERT_EQUAL(1, s_found_count);
    unprov_teardown();
}

TEST_CASE("unprov: a reject frees the entry for a new device", "[blemesh][unprov]")
{
    unprov_setup();
    uint8_t uuid[16], first[16];
    make_uuid(first, 0x40);
    for (int i = 0; i < CONFIG_BLEMESH_MGR_UNPROV_LIST_SIZE; i++) {
        make_uuid(uuid, (uint8_t)(0x40 + i));
        beacon(uuid, false);
    }
    pump();
    TEST_ASSERT_EQUAL(CONFIG_BLEMESH_MGR_UNPROV_LIST_SIZE, listed());

    TEST_ASSERT_EQUAL(ESP_OK, blemesh_unprov_reject(first));
    pump();
    TEST_ASSERT_EQUAL(CONFIG_BLEMESH_MGR_UNPROV_LIST_SIZE - 1, listed());

    make_uuid(uuid, 0x7F);
    beacon(uuid, false);
    beacon(first, false);
    pump();
    TEST_ASSERT_EQUAL(CONFIG_BLEMESH_MGR_UNPROV_LIST_SIZE, listed());
    TEST_ASSERT_EQUAL_MEMORY(uuid, s_last_found, 16);
    TEST_ASSERT_EQUAL(ESP_OK, blemesh_unprov_approve(uuid));
    unprov_teardown();
}

TEST_CASE("unprov: a full reject list forgets the oldest rejection", "[blemesh][unprov]")
{
    unprov_setup();
    uint8_t uuid[16], oldest[16], newest[16];
    make_uuid(oldest, 0x80);
    for (int i = 0; i <= CONFIG_BLEMESH_MGR_UNPROV_REJECT_LIST_SIZE; i++) {
        make_uuid(uuid, (uint8_t)(0x80 + i));
        beacon(uuid, false);
        TEST_ASSERT_EQUAL(ESP_OK, blemesh_unprov_reject(uuid));
        pump();
    }
    memcpy(newest, uuid, 16);
    TEST_ASSERT_EQUAL(0, listed());

    beacon(newest, false);
    TEST_ASSERT_EQUAL(0, listed());
    beacon(oldest, false);
    TEST_ASSERT_EQUAL(1, listed());
    unprov_teardown();
}
