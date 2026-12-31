/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Unlicense OR CC0-1.0
 */
/*
 * Unit tests of the CBOR reader, the key unwrap and the signature and decryption setup, for the
 * inputs a signed vector cannot easily carry: huge declared counts, bad configured keys.
 */
#include <string.h>
#include "unity.h"
#include "psa/crypto.h"
#include "esp_suit_ota.h"
#include "suit_priv.h"
#include "test_common.h"

/* run one compliance vector against cfg */
static esp_err_t run_named(const esp_suit_ota_config_t *cfg, const char *name)
{
    const suit_cvec_t *v = cvec_find(name);
    TEST_ASSERT_NOT_NULL(v);
    test_reset_state();
    return run_campaign(cfg, cvec_data(v), v->len, 64, (v->flags & CVEC_TRANSPORT) != 0);
}

/* ---------- suit_cbor_skip ---------- */

static esp_err_t skip_all(const uint8_t *data, size_t len, bool *at_end)
{
    suit_cbor_t c;
    suit_cbor_init(&c, data, len);
    esp_err_t err = suit_cbor_skip(&c);
    *at_end = suit_cbor_at_end(&c);
    return err;
}

TEST_CASE("cbor: skip refuses an array count that would wrap the item counter", "[cbor]")
{
    /* [ [ 2^64-1 items ] ]: 1 pending + (2^64-1) wraps to 0 without the bound */
    static const uint8_t in[] = { 0x82, 0x9b, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff };
    bool end;
    TEST_ASSERT_EQUAL(ESP_ERR_SUIT_OTA_FORMAT, skip_all(in, sizeof(in), &end));
}

TEST_CASE("cbor: skip refuses a map count that would wrap the item counter", "[cbor]")
{
    /* a map of 2^63 pairs: 2 * 2^63 wraps to 0 */
    static const uint8_t in[] = { 0xbb, 0x80, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00 };
    bool end;
    TEST_ASSERT_EQUAL(ESP_ERR_SUIT_OTA_FORMAT, skip_all(in, sizeof(in), &end));
}

TEST_CASE("cbor: skip refuses a count larger than the bytes left", "[cbor]")
{
    static const uint8_t arr[] = { 0x83, 0x01, 0x02 };              /* 3 items, 2 present */
    static const uint8_t map[] = { 0xa2, 0x01, 0x02, 0x03 };        /* 2 pairs, 3 items present */
    bool end;
    TEST_ASSERT_EQUAL(ESP_ERR_SUIT_OTA_FORMAT, skip_all(arr, sizeof(arr), &end));
    TEST_ASSERT_EQUAL(ESP_ERR_SUIT_OTA_FORMAT, skip_all(map, sizeof(map), &end));
}

TEST_CASE("cbor: skip walks a well formed nested item to its end", "[cbor]")
{
    /* [1, [2, h'0304'], {5: 6}, 7(8)] */
    static const uint8_t in[] = { 0x84, 0x01, 0x82, 0x02, 0x42, 0x03, 0x04, 0xa1, 0x05, 0x06, 0xc7, 0x08 };
    bool end = false;
    TEST_ASSERT_EQUAL(ESP_OK, skip_all(in, sizeof(in), &end));
    TEST_ASSERT_TRUE(end);
}

#if CONFIG_ESP_SUIT_OTA_ENCRYPTED_PAYLOAD

/* ---------- AES key unwrap, RFC 3394 ---------- */

/* RFC 3394 section 4.1: 128-bit key data with a 128-bit KEK */
static const uint8_t KW_KEK[16] = {
    0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08, 0x09, 0x0a, 0x0b, 0x0c, 0x0d, 0x0e, 0x0f,
};
static const uint8_t KW_WRAPPED[24] = {
    0x1f, 0xa6, 0x8b, 0x0a, 0x81, 0x12, 0xb4, 0x47, 0xae, 0xf3, 0x4b, 0xd8,
    0xfb, 0x5a, 0x7b, 0x82, 0x9d, 0x3e, 0x86, 0x23, 0x71, 0xd2, 0xcf, 0xe5,
};
static const uint8_t KW_KEY[16] = {
    0x00, 0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77, 0x88, 0x99, 0xaa, 0xbb, 0xcc, 0xdd, 0xee, 0xff,
};

TEST_CASE("key wrap: RFC 3394 4.1 unwraps", "[keywrap]")
{
    uint8_t out[32];
    size_t out_len = sizeof(out);
    TEST_ASSERT_EQUAL(ESP_OK, suit_aes_key_unwrap(KW_KEK, sizeof(KW_KEK), KW_WRAPPED, sizeof(KW_WRAPPED),
                                                  out, &out_len));
    TEST_ASSERT_EQUAL(sizeof(KW_KEY), out_len);
    TEST_ASSERT_EQUAL_HEX8_ARRAY(KW_KEY, out, sizeof(KW_KEY));
}

TEST_CASE("key wrap: a changed byte fails the integrity check and leaves nothing behind", "[keywrap]")
{
    uint8_t in[sizeof(KW_WRAPPED)];
    memcpy(in, KW_WRAPPED, sizeof(in));
    in[sizeof(in) - 1] ^= 0x01;
    uint8_t out[32];
    size_t out_len = sizeof(out);
    TEST_ASSERT_EQUAL(ESP_ERR_SUIT_OTA_DECRYPT, suit_aes_key_unwrap(KW_KEK, sizeof(KW_KEK), in, sizeof(in),
                                                                    out, &out_len));
    static const uint8_t zero[16] = { 0 };
    TEST_ASSERT_EQUAL_HEX8_ARRAY(zero, out, sizeof(zero));
}

TEST_CASE("key wrap: one 64-bit block of key data is refused (RFC 3394 needs two)", "[keywrap]")
{
    uint8_t out[32];
    size_t out_len = sizeof(out);
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, suit_aes_key_unwrap(KW_KEK, sizeof(KW_KEK), KW_WRAPPED, 16,
                                                               out, &out_len));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, suit_aes_key_unwrap(KW_KEK, sizeof(KW_KEK), KW_WRAPPED, 20,
                                                               out, &out_len));
}

/* ---------- decryption configuration ---------- */

static int s_agree_calls;

/* a stand-in for a hardware key agreement, using the test device scalar */
static esp_err_t test_agree(void *user, const uint8_t peer[ESP_SUIT_OTA_KEY_POINT_LEN],
                            uint8_t out[ESP_SUIT_OTA_SHARED_LEN])
{
    const uint8_t *scalar = user;
    s_agree_calls++;
    psa_key_attributes_t attr = psa_key_attributes_init();
    psa_set_key_usage_flags(&attr, PSA_KEY_USAGE_DERIVE);
    psa_set_key_algorithm(&attr, PSA_ALG_ECDH);
    psa_set_key_type(&attr, PSA_KEY_TYPE_ECC_KEY_PAIR(PSA_ECC_FAMILY_SECP_R1));
    psa_set_key_bits(&attr, 256);
    psa_key_id_t key = 0;
    if (psa_import_key(&attr, scalar, 32, &key) != PSA_SUCCESS) {
        return ESP_FAIL;
    }
    size_t olen = 0;
    psa_status_t st = psa_raw_key_agreement(PSA_ALG_ECDH, key, peer, ESP_SUIT_OTA_KEY_POINT_LEN,
                                            out, ESP_SUIT_OTA_SHARED_LEN, &olen);
    psa_destroy_key(key);
    return st == PSA_SUCCESS ? ESP_OK : ESP_FAIL;
}

TEST_CASE("decrypt: an agreement callback gets the validated point and unwraps", "[decrypt]")
{
    esp_suit_ota_config_t cfg = g_cfg;
    cfg.decrypt_user = (void *)g_cfg.decrypt_key;
    cfg.decrypt_key = NULL;
    cfg.decrypt_agree = test_agree;
    s_agree_calls = 0;
    TEST_ASSERT_EQUAL(ESP_SUIT_OTA_READY, run_named(&cfg, "good_encrypted_gcm"));
    TEST_ASSERT_EQUAL(1, s_agree_calls);
}

TEST_CASE("decrypt: no device key is a configuration error, not another device's release", "[decrypt]")
{
    esp_suit_ota_config_t cfg = g_cfg;
    cfg.decrypt_key = NULL;
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, run_named(&cfg, "good_encrypted_gcm"));
}

TEST_CASE("decrypt: a device key that is not a P-256 scalar is a configuration error", "[decrypt]")
{
    static const uint8_t bad[32] = {
        0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
        0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
    };
    esp_suit_ota_config_t cfg = g_cfg;
    cfg.decrypt_key = bad;          /* above the group order */
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, run_named(&cfg, "good_encrypted_gcm"));
}

#endif /* CONFIG_ESP_SUIT_OTA_ENCRYPTED_PAYLOAD */

/* ---------- trusted keys ---------- */

TEST_CASE("cose: a malformed trusted key is skipped and the next key still verifies", "[cose]")
{
    /* uncompressed form, but (1, 1) is not on P-256 */
    static uint8_t off_curve[ESP_SUIT_OTA_KEY_POINT_LEN];
    memset(off_curve, 0, sizeof(off_curve));
    off_curve[0] = 0x04;
    off_curve[32] = 0x01;
    off_curve[64] = 0x01;
    esp_suit_ota_key_t keys[3];
    memset(keys, 0, sizeof(keys));
    keys[0].point = off_curve;
    keys[0].point_len = sizeof(off_curve);
    keys[1].point = off_curve;
    keys[1].point_len = 33;                                 /* wrong length */
    keys[2] = g_cfg.keys[0];
    esp_suit_ota_config_t cfg = g_cfg;
    cfg.keys = keys;
    cfg.num_keys = 3;
    TEST_ASSERT_EQUAL(ESP_SUIT_OTA_READY, run_named(&cfg, "good_one_component"));
}

TEST_CASE("cose: only malformed trusted keys verify nothing", "[cose]")
{
    static uint8_t off_curve[ESP_SUIT_OTA_KEY_POINT_LEN];
    memset(off_curve, 0, sizeof(off_curve));
    off_curve[0] = 0x04;
    off_curve[32] = 0x01;
    off_curve[64] = 0x01;
    esp_suit_ota_key_t key;
    memset(&key, 0, sizeof(key));
    key.point = off_curve;
    key.point_len = sizeof(off_curve);
    esp_suit_ota_config_t cfg = g_cfg;
    cfg.keys = &key;
    cfg.num_keys = 1;
    TEST_ASSERT_EQUAL(ESP_ERR_SUIT_OTA_AUTH, run_named(&cfg, "good_one_component"));
}
