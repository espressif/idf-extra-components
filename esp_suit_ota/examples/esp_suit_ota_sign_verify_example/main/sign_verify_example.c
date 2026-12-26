/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Unlicense OR CC0-1.0
 */
/*
 * Two signatures guard every update, made with two keys, checked at two moments.
 *
 * 1. SUIT, in this application, at download time.
 *    The manifest carries a COSE_Sign1 signature (ECDSA P-256). esp_suit_ota checks it against the
 *    trust anchors in cfg.keys before it acts on anything, then checks the vendor and class
 *    identifiers and the sequence number, and compares every payload with its signed digest.
 *    Two anchors are trusted, so the signing key can be rotated over the air: a release signed
 *    with either key is accepted, and a later firmware can drop the old anchor.
 *
 * 2. ESP-IDF Secure Boot V2, in the bootloader and in esp_ota_end(). Optional, and off by default.
 *    Enabling it burns eFuses, which cannot be undone, so the example does not do it (README.md
 *    shows how). With it on, the build signs the app (RSA-3072), esp_ota_end() refuses a new app
 *    whose signature does not match the key digest in eFuse, and the bootloader checks it again at
 *    every boot. That key lives in eFuse and cannot be rotated like the SUIT key.
 *
 * With Secure Boot on, a release must pass both: the build signs the app first, then the SUIT
 * manifest is built over the signed binary. Without it, SUIT alone guards the update.
 */
#include "esp_log.h"
#include "esp_event.h"
#include "esp_ota_ops.h"
#include "esp_app_desc.h"
#include "esp_secure_boot.h"
#include "esp_crt_bundle.h"
#include "nvs_flash.h"
#include "protocol_examples_common.h"
#include "esp_suit_ota.h"
#include "esp_suit_ota_helpers.h"
#include "suit_identity.h"

static const char *TAG = "sign_example";

extern const uint8_t anchor_start[] asm("_binary_anchor_p256_bin_start");
extern const uint8_t anchor_next_start[] asm("_binary_anchor_p256_next_bin_start");

static const esp_suit_ota_key_t s_keys[] = {
    { .point = anchor_start,      .point_len = ESP_SUIT_OTA_KEY_POINT_LEN },   /* signs today */
    { .point = anchor_next_start, .point_len = ESP_SUIT_OTA_KEY_POINT_LEN },   /* takes over after rotation */
};

static const esp_suit_ota_span_t s_cid_app[] = { ESP_SUIT_OTA_SPAN(CONFIG_IDF_TARGET), ESP_SUIT_OTA_SPAN("app") };
static esp_suit_ota_map_entry_t s_map[] = {
    /* esp_ota_end() checks the app image, and its Secure Boot signature when Secure Boot is on */
    { .id = { s_cid_app, 2 }, .verify = ESP_SUIT_VERIFY_APP_IMAGE },
};

static esp_suit_ota_config_t s_cfg = {
    .keys = s_keys, .num_keys = 2,
    .vendor_ids = &vendor_uuid, .num_vendor_ids = 1,
    .class_ids = &class_uuid, .num_class_ids = 1,
    .map = s_map, .map_len = 1,
};

static void on_suit_event(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    if (id == ESP_SUIT_OTA_EVENT_MANIFEST_VERIFIED) {
        esp_suit_ota_event_manifest_t *m = data;
        ESP_LOGI(TAG, "SUIT: COSE signature, vendor, class and sequence %llu verified",
                 (unsigned long long)m->sequence_number);
    } else if (id == ESP_SUIT_OTA_EVENT_COMPONENT_STAGED) {
        ESP_LOGI(TAG, "SUIT digest%s of %s verified", esp_secure_boot_enabled() ? " and Secure Boot signature" : "",
                 ((esp_suit_ota_event_component_t *)data)->id);
    }
}

static esp_err_t run_ota(const char *url)
{
    esp_http_client_config_t http = { .crt_bundle_attach = esp_crt_bundle_attach, .timeout_ms = 10000 };
    esp_suit_ota_https_cfg_t https = { .http_config = &http };
    esp_suit_ota_transport_t t = {
        .https = { .get = esp_suit_ota_https_get, .close = esp_suit_ota_https_close, .cfg = &https },
        .url = url,
    };
    s_map[0].target_partition = esp_ota_get_next_update_partition(NULL);

    esp_suit_ota_handle_t h;
    esp_err_t err = esp_suit_ota_begin(&s_cfg, &t, &h);
    if (err != ESP_OK) {
        return err;
    }
    static uint8_t buf[4096];
    for (;;) {
        size_t n = 0;
        err = esp_suit_ota_transport_get(&t, buf, sizeof(buf), &n);
        if (err != ESP_OK) {
            break;
        }
        size_t off = 0;
        do {                        /* feed() stops at every boundary that moves t to the next resource */
            size_t used = 0;
            err = esp_suit_ota_feed(h, buf + off, n - off, &used);
            off += used;
        } while (err == ESP_OK && off < n);
        if (err != ESP_OK || (n == 0 && t.done)) {
            break;
        }
    }

    bool restart = false;
    if (err == ESP_SUIT_OTA_READY) {
        err = esp_suit_ota_commit(h);
        if (err == ESP_OK) {
            err = esp_suit_ota_activate(h, &restart);
        }
    } else if (err == ESP_OK) {
        err = ESP_ERR_SUIT_OTA_INCOMPLETE;  /* the transport ended before the release was ready */
    }
    esp_suit_ota_end(h);
    if (restart) {
        ESP_LOGI(TAG, "new app installed, restarting");
        esp_restart();
    }
    return err;
}

void app_main(void)
{
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        /* this also erases the SUIT anti-rollback floor: a product keeps it where it is never erased */
        ESP_ERROR_CHECK(nvs_flash_erase());
        err = nvs_flash_init();
    }
    ESP_ERROR_CHECK(err);
    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    ESP_ERROR_CHECK(esp_event_handler_register(ESP_SUIT_OTA_EVENT, ESP_EVENT_ANY_ID, on_suit_event, NULL));

    ESP_LOGI(TAG, "running app version %s, Secure Boot %s", esp_app_get_description()->version,
             esp_secure_boot_enabled() ? "enabled" : "NOT enabled");
    esp_ota_mark_app_valid_cancel_rollback();   /* this app came up: keep it */

    ESP_ERROR_CHECK(example_connect());
    err = run_ota(CONFIG_EXAMPLE_MANIFEST_URL);
    const char *name = esp_suit_ota_err_to_name(err);
    ESP_LOGI(TAG, "update result: %s", name ? name : esp_err_to_name(err));
}
