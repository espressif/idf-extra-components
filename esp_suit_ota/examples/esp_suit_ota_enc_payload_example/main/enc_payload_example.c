/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Unlicense OR CC0-1.0
 */
/*
 * A SUIT encrypted payload, draft-ietf-suit-firmware-encryption.
 *
 * The release wraps a fresh content key for this device (ECDH-ES + AES key wrap) and encrypts the
 * app with AES-128-GCM. esp_suit_ota unwraps the key before the download starts, decrypts the app
 * as it streams in, checks the GCM tag and the signed digest of the plain image, and writes it to
 * the spare OTA slot. The device key is in cfg.decrypt_key here; a product sets cfg.decrypt_agree
 * instead, so the key stays in eFuse or in the Key Manager.
 *
 * The device accepts only the suit-sha256-esp256-ecdh-a128gcm profile, so a release cannot swap
 * the AEAD cipher for one without integrity.
 */
#include "esp_log.h"
#include "esp_event.h"
#include "esp_ota_ops.h"
#include "esp_app_desc.h"
#include "esp_crt_bundle.h"
#include "nvs_flash.h"
#include "protocol_examples_common.h"
#include "esp_partition.h"
#include "esp_suit_ota.h"
#include "esp_suit_ota_helpers.h"
#include "suit_identity.h"

static const char *TAG = "enc_example";

extern const uint8_t anchor_start[] asm("_binary_anchor_p256_bin_start");
/* Example only: a product keeps the decryption key in eFuse or in the Key Manager. */
extern const uint8_t device_key_start[] asm("_binary_device_key_bin_start");

/* ---------- the SUIT configuration ---------- */

static const esp_suit_ota_span_t s_cid_app[] = { ESP_SUIT_OTA_SPAN(CONFIG_IDF_TARGET), ESP_SUIT_OTA_SPAN("app") };
/*
 * esp-suit fetches each encrypted payload into the component "staging" and checks the ciphertext
 * there, then the manifest copies it, decrypting, into the app slot (draft-ietf-suit-firmware-
 * encryption section 4). The staging partition only ever holds ciphertext.
 */
static const esp_suit_ota_span_t s_cid_staging[] = { ESP_SUIT_OTA_SPAN("staging") };
static esp_suit_ota_map_entry_t s_map[] = {
    { .id = { s_cid_app, 2 }, .verify = ESP_SUIT_VERIFY_APP_IMAGE },
    { .id = { s_cid_staging, 1 }, .verify = ESP_SUIT_VERIFY_DIGEST },
};

/* Accept only the suit-sha256-esp256-ecdh-a128gcm profile, so a release cannot downgrade it. */
static const int64_t s_content_algs[] = { ESP_SUIT_OTA_ALG_A128GCM };
static const int64_t s_kex_algs[] = { ESP_SUIT_OTA_ALG_ECDH_ES_A128KW };
static const esp_suit_ota_key_t s_keys[] = { { .point = anchor_start, .point_len = ESP_SUIT_OTA_KEY_POINT_LEN } };

static esp_suit_ota_config_t s_cfg = {
    .keys = s_keys, .num_keys = 1,
    .vendor_ids = &vendor_uuid, .num_vendor_ids = 1,
    .class_ids = &class_uuid, .num_class_ids = 1,
    .map = s_map, .map_len = 2,
    .decrypt_key = device_key_start,
    .content_algs = s_content_algs, .num_content_algs = 1,
    .kex_algs = s_kex_algs, .num_kex_algs = 1,
};

/* ---------- the campaign ---------- */

static esp_err_t run_ota(const char *url)
{
    esp_http_client_config_t http = { .crt_bundle_attach = esp_crt_bundle_attach, .timeout_ms = 10000 };
    esp_suit_ota_https_cfg_t https = { .http_config = &http };
    esp_suit_ota_transport_t t = {
        .https = { .get = esp_suit_ota_https_get, .close = esp_suit_ota_https_close, .cfg = &https },
        .url = url,
    };
    s_map[0].target_partition = esp_ota_get_next_update_partition(NULL);
    s_map[1].target_partition = esp_partition_find_first(ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_ANY, "staging");
    if (s_map[0].target_partition == NULL || s_map[1].target_partition == NULL) {
        ESP_LOGE(TAG, "partitions.csv needs a spare OTA slot and a \"staging\" data partition");
        return ESP_ERR_NOT_FOUND;
    }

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

    const esp_app_desc_t *app = esp_app_get_description();
    ESP_LOGI(TAG, "running app version %s", app->version);
    esp_ota_mark_app_valid_cancel_rollback();   /* this app came up: keep it */

    ESP_ERROR_CHECK(example_connect());
    err = run_ota(CONFIG_EXAMPLE_MANIFEST_URL);
    const char *name = esp_suit_ota_err_to_name(err);
    ESP_LOGI(TAG, "update result: %s", name ? name : esp_err_to_name(err));
}
