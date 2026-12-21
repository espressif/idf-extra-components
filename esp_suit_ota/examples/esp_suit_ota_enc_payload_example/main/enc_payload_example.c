/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Unlicense OR CC0-1.0
 */
/*
 * One signed SUIT release, two ways to keep its app image secret on the wire.
 *
 * 1. SUIT encrypted payload (component "app").
 *    The release wraps a fresh content key for this device (ECDH-ES + AES key wrap) and encrypts
 *    the app with AES-128-GCM. esp_suit_ota decrypts it as it streams in, using the device key in
 *    cfg.decrypt_key, and writes the plain image to the spare OTA slot.
 *
 * 2. Pre-encrypted image (component "app_pre_enc").
 *    The payload is an esp_encrypted_img image (RSA-3072 + AES-GCM). SUIT checks its signed
 *    digest over the encrypted bytes and hands them to a sink in this file, which decrypts them
 *    with esp_encrypted_img and writes the plain image to the spare OTA slot.
 *
 * The device accepts both. The release decides which one it uses by the component it names.
 */
#include <string.h>
#include <stdlib.h>
#include "esp_log.h"
#include "esp_event.h"
#include "esp_ota_ops.h"
#include "esp_app_desc.h"
#include "esp_crt_bundle.h"
#include "nvs_flash.h"
#include "protocol_examples_common.h"
#include "esp_suit_ota.h"
#include "esp_suit_ota_helpers.h"
#include "esp_encrypted_img.h"
#include "suit_identity.h"

static const char *TAG = "enc_example";

extern const uint8_t anchor_start[] asm("_binary_anchor_p256_bin_start");
/* Example only: a product keeps both decryption keys in eFuse, the Key Manager or the DS peripheral. */
extern const uint8_t device_key_start[] asm("_binary_device_key_bin_start");
extern const char rsa_key_start[] asm("_binary_rsa_private_pem_start");
extern const char rsa_key_end[] asm("_binary_rsa_private_pem_end");

/* ---------- way 2: the application decrypts a pre-encrypted image ---------- */

typedef struct {
    esp_decrypt_handle_t dec;
    esp_ota_handle_t ota;
    const esp_partition_t *part;
    bool ready;                     /* a decrypted, verified app waits in part */
} pre_enc_t;

static pre_enc_t s_pre;

static esp_err_t pre_enc_open(void *ctx, size_t total_size)
{
    pre_enc_t *p = ctx;
    esp_decrypt_cfg_t dcfg = { .rsa_priv_key = rsa_key_start, .rsa_priv_key_len = rsa_key_end - rsa_key_start };
    p->dec = esp_encrypted_img_decrypt_start(&dcfg);
    if (p->dec == NULL) {
        return ESP_FAIL;
    }
    p->part = esp_ota_get_next_update_partition(NULL);
    p->ready = false;
    return esp_ota_begin(p->part, OTA_WITH_SEQUENTIAL_WRITES, &p->ota);
}

static esp_err_t pre_enc_write(void *ctx, size_t offset, const void *data, size_t len)
{
    pre_enc_t *p = ctx;
    pre_enc_decrypt_arg_t a = { .data_in = data, .data_in_len = len };
    esp_err_t err = esp_encrypted_img_decrypt_data(p->dec, &a);
    if (err != ESP_OK && err != ESP_ERR_NOT_FINISHED) {
        return err;
    }
    if (a.data_out_len > 0) {
        err = esp_ota_write(p->ota, a.data_out, a.data_out_len);
        free(a.data_out);
        return err;
    }
    return ESP_OK;
}

/* esp_ota_end() verifies the decrypted app image. SUIT already checked the signed digest. */
static esp_err_t pre_enc_close(void *ctx, uint8_t digest_out[ESP_SUIT_OTA_DIGEST_LEN])
{
    pre_enc_t *p = ctx;
    esp_err_t err = esp_encrypted_img_decrypt_end(p->dec);
    if (err != ESP_OK) {
        esp_ota_abort(p->ota);
        return err;
    }
    err = esp_ota_end(p->ota);
    if (err != ESP_OK) {
        return err;
    }
    p->ready = true;
    return ESP_ERR_NOT_SUPPORTED;   /* no digest of our own to compare */
}

static esp_err_t pre_enc_abort(void *ctx)
{
    pre_enc_t *p = ctx;
    esp_encrypted_img_decrypt_abort(p->dec);
    return esp_ota_abort(p->ota);
}

static const esp_suit_ota_sink_ops_t s_pre_enc_sink = {
    .open = pre_enc_open, .write = pre_enc_write, .close = pre_enc_close, .abort = pre_enc_abort, .ctx = &s_pre,
};

/* ---------- the SUIT configuration ---------- */

static const esp_suit_ota_span_t s_cid_app[] = { ESP_SUIT_OTA_SPAN(CONFIG_IDF_TARGET), ESP_SUIT_OTA_SPAN("app") };
static const esp_suit_ota_span_t s_cid_pre[] = { ESP_SUIT_OTA_SPAN(CONFIG_IDF_TARGET), ESP_SUIT_OTA_SPAN("app_pre_enc") };
static esp_suit_ota_map_entry_t s_map[] = {
    { .id = { s_cid_app, 2 }, .verify = ESP_SUIT_VERIFY_APP_IMAGE },    /* way 1: SUIT decrypts */
    { .id = { s_cid_pre, 2 }, .sink = &s_pre_enc_sink },                /* way 2: the sink decrypts */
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

    esp_suit_ota_handle_t h;
    esp_err_t err = esp_suit_ota_begin(&s_cfg, &t, &h);
    if (err != ESP_OK) {
        return err;
    }
    static uint8_t buf[4096];
    for (;;) {
        int n = esp_suit_ota_transport_get(&t, buf, sizeof(buf));
        if (n < 0) {
            err = -n;
            break;
        }
        size_t off = 0, used;
        do {                        /* feed() stops at every boundary that moves t to the next resource */
            err = esp_suit_ota_feed(h, buf + off, n - off, &used);
            off += used;
        } while (err == ESP_OK && off < (size_t)n);
        if (err != ESP_OK || (n == 0 && t.done)) {
            break;
        }
    }

    bool restart = false;
    if (err == ESP_SUIT_OTA_READY) {
        err = esp_suit_ota_commit(h);
    }
    if (err == ESP_OK) {
        err = esp_suit_ota_activate(h, &restart);
    }
    esp_suit_ota_end(h);
    if (err == ESP_OK && s_pre.ready) {
        /* SUIT does not own the sink's partition, so the application selects it */
        err = esp_ota_set_boot_partition(s_pre.part);
        restart = (err == ESP_OK);
    }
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
