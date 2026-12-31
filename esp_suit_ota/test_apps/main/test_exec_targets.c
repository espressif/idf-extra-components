/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Unlicense OR CC0-1.0
 */
/*
 * The interpreter and the targets: copy with decryption from a staging component, the checks on
 * cfg.map, a sink that cannot be read back, URI resolution, events, and the handle's life cycle.
 */
#include <stdio.h>
#include <string.h>
#include "unity.h"
#include "esp_event.h"
#include "esp_partition.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "nvs.h"
#include "esp_suit_ota.h"
#include "suit_priv.h"
#include "test_common.h"

/* the payload pattern gen_vectors.py writes for P[i] */
static uint8_t pattern(int i, size_t k)
{
    return (uint8_t)((i * 31 + k * 7 + (k >> 8)) & 0xff);
}

static const size_t s_psize[3] = { 200, 120, 80 };

static void assert_payload(const uint8_t *buf, size_t len, int i)
{
    TEST_ASSERT_EQUAL(s_psize[i], len);
    for (size_t k = 0; k < len; k++) {
        TEST_ASSERT_EQUAL_HEX8(pattern(i, k), buf[k]);
    }
}

/* g_cfg with its map copied, so one test can change an entry */
static esp_suit_ota_map_entry_t s_map[3];
static esp_suit_ota_sink_ops_t s_ops[3];

static esp_suit_ota_config_t cfg_copy(void)
{
    esp_suit_ota_config_t cfg = g_cfg;
    for (size_t i = 0; i < 3; i++) {
        s_map[i] = g_cfg.map[i];
        s_ops[i] = *g_cfg.map[i].sink;
        s_map[i].sink = &s_ops[i];
    }
    cfg.map = s_map;
    return cfg;
}

static esp_err_t run_named(const esp_suit_ota_config_t *cfg, const char *name, esp_suit_ota_handle_t *out)
{
    const suit_cvec_t *v = cvec_find(name);
    return run_campaign_keep(cfg, cvec_data(v), v->len, 64, (v->flags & CVEC_TRANSPORT) != 0, out);
}

static const esp_partition_t *part(const char *label)
{
    const esp_partition_t *p = esp_partition_find_first(ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_ANY, label);
    TEST_ASSERT_NOT_NULL(p);
    TEST_ASSERT_EQUAL(ESP_OK, esp_partition_erase_range(p, 0, p->size));
    return p;
}

/* ---------- copy with decryption ---------- */

TEST_CASE("copy: each payload is decrypted from staging into its own component", "[copy]")
{
    test_reset_state();
    TEST_ASSERT_EQUAL(ESP_SUIT_OTA_READY, run_named(&g_cfg, "good_copy_decrypt_two_components", NULL));
    assert_payload(g_mem[0].buf, g_mem[0].size, 0);
    assert_payload(g_mem[1].buf, g_mem[1].size, 1);
    /* the staging component held each ciphertext in turn: the last one, with its tag */
    TEST_ASSERT_EQUAL(s_psize[1] + 16, g_mem[2].size);
    TEST_ASSERT_EQUAL(2, g_mem[2].closes);
}

TEST_CASE("copy: works at every chunk size and through the transport", "[copy]")
{
    static const size_t chunks[] = { 1, 7, 4096 };
    for (size_t c = 0; c < sizeof(chunks) / sizeof(chunks[0]); c++) {
        test_reset_state();
        const suit_cvec_t *v = cvec_find("good_copy_decrypt_gcm");
        TEST_ASSERT_EQUAL(ESP_SUIT_OTA_READY, run_campaign(&g_cfg, cvec_data(v), v->len, chunks[c], false));
        assert_payload(g_mem[0].buf, g_mem[0].size, 0);
    }
    test_reset_state();
    TEST_ASSERT_EQUAL(ESP_SUIT_OTA_READY, run_named(&g_cfg, "good_copy_decrypt_gcm_by_url", NULL));
    assert_payload(g_mem[0].buf, g_mem[0].size, 0);
}

static const esp_suit_ota_span_t s_cid0[1] = { { (const uint8_t *)"\x00", 1 } };
static const esp_suit_ota_span_t s_cid1[1] = { { (const uint8_t *)"\x01", 1 } };

TEST_CASE("copy: a staging partition is decrypted into a data partition and not recorded", "[copy]")
{
    test_reset_state();
    const esp_partition_t *cfg_p = part("cfg");
    const esp_partition_t *stage = part("cfg_staging");
    esp_suit_ota_map_entry_t map[2] = {
        { .id = { s_cid0, 1 }, .verify = ESP_SUIT_VERIFY_DIGEST, .target_partition = cfg_p },
        { .id = { s_cid1, 1 }, .verify = ESP_SUIT_VERIFY_DIGEST, .target_partition = stage },
    };
    esp_suit_ota_config_t cfg = g_cfg;
    cfg.map = map;
    cfg.map_len = 2;
    esp_suit_ota_handle_t h;
    TEST_ASSERT_EQUAL(ESP_SUIT_OTA_READY, run_named(&cfg, "good_copy_decrypt_gcm", &h));
    bool restart = true;
    TEST_ASSERT_EQUAL(ESP_OK, esp_suit_ota_activate(h, &restart));
    TEST_ASSERT_FALSE(restart);
    esp_suit_ota_end(h);

    uint8_t buf[200];
    TEST_ASSERT_EQUAL(ESP_OK, esp_partition_read(cfg_p, 0, buf, sizeof(buf)));
    assert_payload(buf, sizeof(buf), 0);
    esp_suit_ota_info_t info;
    TEST_ASSERT_EQUAL(ESP_OK, esp_suit_ota_get_installed_info(&info));
    TEST_ASSERT_EQUAL(1, info.num_components);       /* the staging component is not part of the release */
}

TEST_CASE("copy: a sink that cannot be read is no copy source", "[copy]")
{
    test_reset_state();
    esp_suit_ota_config_t cfg = cfg_copy();
    s_ops[1].read = NULL;
    TEST_ASSERT_EQUAL(ESP_ERR_SUIT_OTA_UNSUPPORTED, run_named(&cfg, "good_copy_decrypt_gcm", NULL));
}

/* ---------- a sink without read ---------- */

TEST_CASE("sink: without read, image-match uses the digest checked on the way in", "[sink]")
{
    test_reset_state();
    esp_suit_ota_config_t cfg = cfg_copy();
    for (size_t i = 0; i < 3; i++) {
        s_ops[i].read = NULL;
    }
    /* the validate sequence image-matches every component */
    TEST_ASSERT_EQUAL(ESP_SUIT_OTA_READY, run_named(&cfg, "good_three_components", NULL));
    assert_payload(g_mem[0].buf, g_mem[0].size, 0);
}

/* ---------- cfg.map ---------- */

TEST_CASE("map: two components on one target are refused", "[map]")
{
    test_reset_state();
    esp_suit_ota_config_t cfg = cfg_copy();
    s_map[1].sink = &s_ops[0];
    TEST_ASSERT_EQUAL(ESP_ERR_SUIT_OTA_MAP, run_named(&cfg, "good_three_components", NULL));
    TEST_ASSERT_EQUAL(0, g_mem[0].size);                 /* refused before a byte is written */
}

TEST_CASE("map: a live_partition that is not a data partition is refused", "[map]")
{
    test_reset_state();
    esp_suit_ota_config_t cfg = cfg_copy();
    s_map[0].sink = NULL;
    s_map[0].target_partition = part("blob");
    s_map[0].live_partition = esp_partition_find_first(ESP_PARTITION_TYPE_APP, ESP_PARTITION_SUBTYPE_ANY, NULL);
    s_map[0].copy_to_live = true;
    TEST_ASSERT_NOT_NULL(s_map[0].live_partition);
    TEST_ASSERT_EQUAL(ESP_ERR_SUIT_OTA_MAP, run_named(&cfg, "good_three_components", NULL));
}

TEST_CASE("begin: a NULL map with a nonzero length is refused", "[map]")
{
    test_reset_state();
    esp_suit_ota_config_t cfg = cfg_copy();
    cfg.map = NULL;
    esp_suit_ota_handle_t h = NULL;
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, esp_suit_ota_begin(&cfg, NULL, &h));
    TEST_ASSERT_NULL(h);
}

TEST_CASE("begin: a list with a count but no pointer is refused", "[map]")
{
    test_reset_state();
    esp_suit_ota_handle_t h = NULL;
    esp_suit_ota_config_t cfg = cfg_copy();
    static const uint32_t pens[] = { 1 };
    cfg.vendor_pens = pens;                 /* a vendor list is there, so only the broken pair is wrong */
    cfg.num_vendor_pens = 1;
    cfg.vendor_ids = NULL;
    cfg.num_vendor_ids = 1;
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, esp_suit_ota_begin(&cfg, NULL, &h));
    cfg = cfg_copy();
    cfg.content_algs = NULL;
    cfg.num_content_algs = 1;
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, esp_suit_ota_begin(&cfg, NULL, &h));
    cfg = cfg_copy();
    cfg.kex_algs = NULL;
    cfg.num_kex_algs = 1;
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, esp_suit_ota_begin(&cfg, NULL, &h));
    TEST_ASSERT_NULL(h);
}

TEST_CASE("map: sink and target_partition together are refused", "[map]")
{
    test_reset_state();
    esp_suit_ota_config_t cfg = cfg_copy();
    s_map[0].target_partition = part("blob");
    TEST_ASSERT_EQUAL(ESP_ERR_SUIT_OTA_MAP, run_named(&cfg, "good_three_components", NULL));
}

TEST_CASE("map: a sink without write or close is refused", "[map]")
{
    test_reset_state();
    esp_suit_ota_config_t cfg = cfg_copy();
    s_ops[2].write = NULL;
    TEST_ASSERT_EQUAL(ESP_ERR_SUIT_OTA_MAP, run_named(&cfg, "good_three_components", NULL));
    cfg = cfg_copy();
    s_ops[2].close = NULL;
    TEST_ASSERT_EQUAL(ESP_ERR_SUIT_OTA_MAP, run_named(&cfg, "good_three_components", NULL));
}

TEST_CASE("map: boot_partition must be an app slot, and only with a sink", "[map]")
{
    test_reset_state();
    esp_suit_ota_config_t cfg = cfg_copy();
    s_map[0].boot_partition = part("blob");
    TEST_ASSERT_EQUAL(ESP_ERR_SUIT_OTA_MAP, run_named(&cfg, "good_three_components", NULL));
    /* an app partition that is not an OTA slot: the factory app */
    cfg = cfg_copy();
    s_map[0].boot_partition = esp_partition_find_first(ESP_PARTITION_TYPE_APP, ESP_PARTITION_SUBTYPE_APP_FACTORY, NULL);
    TEST_ASSERT_NOT_NULL(s_map[0].boot_partition);
    TEST_ASSERT_EQUAL(ESP_ERR_SUIT_OTA_MAP, run_named(&cfg, "good_three_components", NULL));
}

/* ---------- URI resolution, RFC 3986 section 5.4 ---------- */

TEST_CASE("uri: references resolve against the manifest URL as RFC 3986 says", "[uri]")
{
    static const char *const base = "http://a/b/c/d;p?q";
    static const struct {
        const char *ref, *want;
    } cases[] = {
        { "g:h", "g:h" },
        { "g", "http://a/b/c/g" },
        { "./g", "http://a/b/c/g" },
        { "g/", "http://a/b/c/g/" },
        { "/g", "http://a/g" },
        { "//g", "http://g" },
        { "?y", "http://a/b/c/d;p?y" },
        { "g?y", "http://a/b/c/g?y" },
        { "g#s", "http://a/b/c/g#s" },
        { ".", "http://a/b/c/" },
        { "./", "http://a/b/c/" },
        { "..", "http://a/b/" },
        { "../", "http://a/b/" },
        { "../g", "http://a/b/g" },
        { "../..", "http://a/" },
        { "../../g", "http://a/g" },
        { "../../../g", "http://a/g" },
        { "/./g", "http://a/g" },
        { "/../g", "http://a/g" },
        { "g.", "http://a/b/c/g." },
        { "..g", "http://a/b/c/..g" },
        { "./../g", "http://a/b/g" },
        { "g/./h", "http://a/b/c/g/h" },
        { "g/../h", "http://a/b/c/h" },
        { "g?y/./x", "http://a/b/c/g?y/./x" },
        { "", "http://a/b/c/d;p?q" },
        { "#s", "http://a/b/c/d;p?q#s" },
    };
    char out[128];
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        TEST_ASSERT_EQUAL_MESSAGE(ESP_OK, suit_resolve_uri(base, cases[i].ref, out, sizeof(out)), cases[i].ref);
        TEST_ASSERT_EQUAL_STRING_MESSAGE(cases[i].want, out, cases[i].ref);
    }
    /* an authority with no path, and a query on the manifest URL that never carries over */
    TEST_ASSERT_EQUAL(ESP_OK, suit_resolve_uri("https://h", "fw.bin", out, sizeof(out)));
    TEST_ASSERT_EQUAL_STRING("https://h/fw.bin", out);
    TEST_ASSERT_EQUAL(ESP_OK, suit_resolve_uri("https://h/r/m.suit?token=1#x", "fw.bin", out, sizeof(out)));
    TEST_ASSERT_EQUAL_STRING("https://h/r/fw.bin", out);
    TEST_ASSERT_EQUAL(ESP_ERR_SUIT_OTA_SIZE, suit_resolve_uri("https://h/", "fw.bin", out, 12));
}

/* ---------- events and the handle ---------- */

static volatile int s_aborts;
static volatile uint8_t s_abort_component;

static void on_event(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    if (id == ESP_SUIT_OTA_EVENT_ABORTED) {
        s_aborts++;
        s_abort_component = ((const esp_suit_ota_event_abort_t *)data)->component;
    }
}

static void events_start(void)
{
    esp_err_t err = esp_event_loop_create_default();
    TEST_ASSERT_TRUE(err == ESP_OK || err == ESP_ERR_INVALID_STATE);
    TEST_ASSERT_EQUAL(ESP_OK, esp_event_handler_register(ESP_SUIT_OTA_EVENT, ESP_EVENT_ANY_ID, on_event, NULL));
    s_aborts = 0;
    s_abort_component = 0;
}

static void events_stop(void)
{
    vTaskDelay(pdMS_TO_TICKS(50));                     /* let the loop deliver what was posted */
    TEST_ASSERT_EQUAL(ESP_OK, esp_event_handler_unregister(ESP_SUIT_OTA_EVENT, ESP_EVENT_ANY_ID, on_event));
}

TEST_CASE("events: an abort names the component that failed", "[events]")
{
    test_reset_state();
    events_start();
    /* the staged ciphertext does not match its digest */
    TEST_ASSERT_EQUAL(ESP_ERR_SUIT_OTA_DIGEST, run_named(&g_cfg, "copy_staged_ciphertext_changed", NULL));
    events_stop();
    TEST_ASSERT_EQUAL(1, s_aborts);
    TEST_ASSERT_EQUAL(1, s_abort_component);           /* the staging component, where the digest failed */
}

static const esp_suit_ota_span_t s_blob_cid[2] = { ESP_SUIT_OTA_SPAN("host"), ESP_SUIT_OTA_SPAN("blob") };

TEST_CASE("events: up to date is no failure and posts no abort", "[events]")
{
    test_reset_state();
    esp_suit_ota_map_entry_t map[1] = {
        { .id = { s_blob_cid, 2 }, .verify = ESP_SUIT_VERIFY_DIGEST, .target_partition = part("blob") },
    };
    esp_suit_ota_config_t cfg = g_cfg;
    cfg.map = map;
    cfg.map_len = 1;
    esp_suit_ota_handle_t h;
    TEST_ASSERT_EQUAL(ESP_SUIT_OTA_READY, run_named(&cfg, "sequence_10", &h));
    TEST_ASSERT_EQUAL(ESP_OK, esp_suit_ota_activate(h, NULL));
    /* activate runs once: a second call is refused and changes nothing */
    TEST_ASSERT_EQUAL(ESP_ERR_SUIT_OTA_STATE, esp_suit_ota_activate(h, NULL));
    esp_suit_ota_end(h);

    events_start();
    TEST_ASSERT_EQUAL(ESP_ERR_SUIT_OTA_UP_TO_DATE, run_named(&cfg, "sequence_10", NULL));
    events_stop();
    TEST_ASSERT_EQUAL(0, s_aborts);
}

static esp_err_t null_get(esp_suit_ota_transport_t *t, void **state, uint8_t *buf, size_t cap, size_t *out_len)
{
    *out_len = 0;
    return ESP_OK;
}

TEST_CASE("handle: end gives the caller's URL back", "[handle]")
{
    test_reset_state();
    static const char url[] = TEST_MANIFEST_URL;
    esp_suit_ota_transport_t t = { .https = { .get = null_get }, .url = url };
    esp_suit_ota_handle_t h;
    TEST_ASSERT_EQUAL(ESP_OK, esp_suit_ota_begin(&g_cfg, &t, &h));
    const suit_cvec_t *v = cvec_find("good_copy_decrypt_gcm_by_url");
    size_t pos = 0;
    esp_err_t err = ESP_OK;
    while (err == ESP_OK && pos < v->len) {             /* the envelope, until feed points t at the payload */
        size_t used = 0;
        err = esp_suit_ota_feed(h, cvec_data(v) + pos, v->len - pos, &used);
        pos += used;
        if (t.url != url) {
            break;
        }
    }
    if (err == ESP_OK && t.url == url) {
        size_t used;
        err = esp_suit_ota_feed(h, NULL, 0, &used);
    }
    TEST_ASSERT_EQUAL(ESP_OK, err);
    TEST_ASSERT_TRUE(t.url != url);                    /* now the payload's URL, inside the handle */
    TEST_ASSERT_EQUAL(ESP_OK, esp_suit_ota_end(h));
    TEST_ASSERT_TRUE(t.url == url);
}
