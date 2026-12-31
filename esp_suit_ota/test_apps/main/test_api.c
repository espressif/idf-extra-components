/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Unlicense OR CC0-1.0
 */
/* The public API used out of order, or with bad arguments: each call is refused with its own code. */
#include <string.h>
#include "unity.h"
#include "esp_suit_ota.h"
#include "esp_suit_ota_err.h"
#include "test_common.h"

TEST_CASE("api: calls out of order are refused with STATE", "[api]")
{
    test_reset_state();
    esp_suit_ota_handle_t h = NULL;
    TEST_ASSERT_EQUAL(ESP_OK, esp_suit_ota_begin(&g_cfg, NULL, &h));
    esp_suit_ota_info_t info;
    esp_suit_ota_component_t comp;
    TEST_ASSERT_EQUAL(ESP_ERR_SUIT_OTA_STATE, esp_suit_ota_get_info(h, &info));          /* not verified yet */
    TEST_ASSERT_EQUAL(ESP_ERR_SUIT_OTA_STATE, esp_suit_ota_get_component(h, 0, &comp));
    TEST_ASSERT_EQUAL(ESP_ERR_SUIT_OTA_STATE, esp_suit_ota_commit(h));                   /* not ready */
    TEST_ASSERT_EQUAL(ESP_ERR_SUIT_OTA_STATE, esp_suit_ota_activate(h, NULL));           /* not committed */
    TEST_ASSERT_EQUAL(ESP_OK, esp_suit_ota_end(h));

    const suit_cvec_t *v = cvec_find("good_three_components");
    TEST_ASSERT_EQUAL(ESP_SUIT_OTA_READY, run_campaign_keep(&g_cfg, cvec_data(v), v->len, 64, false, &h));
    TEST_ASSERT_EQUAL(ESP_ERR_SUIT_OTA_STATE, esp_suit_ota_commit(h));                   /* committed already */
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, esp_suit_ota_get_component(h, 3, &comp));      /* 3 components */
    TEST_ASSERT_EQUAL(ESP_OK, esp_suit_ota_get_component(h, 2, &comp));
    TEST_ASSERT_EQUAL(ESP_OK, esp_suit_ota_end(h));
}

TEST_CASE("api: an error sticks, and bad arguments are refused", "[api]")
{
    test_reset_state();
    size_t used = 0;
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, esp_suit_ota_feed(NULL, "x", 1, &used));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, esp_suit_ota_end(NULL));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, esp_suit_ota_get_installed_info(NULL));

    esp_suit_ota_handle_t h = NULL;
    TEST_ASSERT_EQUAL(ESP_OK, esp_suit_ota_begin(&g_cfg, NULL, &h));
    static const uint8_t junk[] = { 0xff, 0x00 };                     /* not an envelope */
    esp_err_t first = esp_suit_ota_feed(h, junk, sizeof(junk), &used);
    TEST_ASSERT_EQUAL(ESP_ERR_SUIT_OTA_FORMAT, first);
    const suit_cvec_t *v = cvec_find("good_three_components");
    TEST_ASSERT_EQUAL(first, esp_suit_ota_feed(h, cvec_data(v), v->len, &used));       /* the first error stays */
    TEST_ASSERT_EQUAL(ESP_OK, esp_suit_ota_end(h));
}

TEST_CASE("api: begin refuses an unknown scheme and an over-long URL", "[api]")
{
    test_reset_state();
    esp_suit_ota_transport_t t = { .url = "ftp://test.local/manifest.suit" };
    esp_suit_ota_handle_t h = NULL;
    TEST_ASSERT_EQUAL(ESP_ERR_SUIT_OTA_NO_TRANSPORT, esp_suit_ota_begin(&g_cfg, &t, &h));
    TEST_ASSERT_NULL(h);
    static char url[CONFIG_ESP_SUIT_OTA_URI_MAX + 16];
    memset(url, 'a', sizeof(url) - 1);
    memcpy(url, "https://", 8);
    t.url = url;
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, esp_suit_ota_begin(&g_cfg, &t, &h));
}

TEST_CASE("api: every error code has a name", "[api]")
{
    for (esp_err_t e = ESP_ERR_SUIT_OTA_BASE + 1; e <= ESP_ERR_SUIT_OTA_DECRYPT; e++) {
        const char *n = esp_suit_ota_err_to_name(e);
        if (e == ESP_ERR_SUIT_OTA_BASE + 0x0B) {
            continue;                                                 /* the one unused number */
        }
        TEST_ASSERT_NOT_NULL_MESSAGE(n, "an error code without a name");
        TEST_ASSERT_NOT_NULL(strstr(n, "SUIT_OTA_"));
    }
    TEST_ASSERT_NULL(esp_suit_ota_err_to_name(ESP_OK));
    TEST_ASSERT_NULL(esp_suit_ota_err_to_name(ESP_FAIL));
}
