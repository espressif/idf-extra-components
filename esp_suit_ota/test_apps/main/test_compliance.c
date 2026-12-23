/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Unlicense OR CC0-1.0
 */
/*
 * draft-ietf-suit-manifest-38 compliance. Every vector in compliance.bin breaks exactly one rule,
 * or none, and names the result the processor must give. gen_vectors.py builds them.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "unity.h"
#include "esp_partition.h"
#include "esp_suit_ota.h"
#include "esp_ota_ops.h"
#include "nvs.h"
#include "suit_priv.h"
#include "test_common.h"

static const char *err_name(esp_err_t e)
{
    const char *n = esp_suit_ota_err_to_name(e);
    return n ? n : esp_err_to_name(e);
}

/* run every table vector at one chunk size; report each mismatch, then fail once */
static void run_table(size_t chunk)
{
    int failures = 0, ran = 0;
    for (size_t i = 0; i < suit_cvecs_count; i++) {
        const suit_cvec_t *v = &suit_cvecs[i];
        if (v->flags & CVEC_MANUAL) {
            continue;
        }
        test_reset_state();
        esp_err_t got = run_cvec(v, chunk);
        ran++;
        if (got != v->expect) {
            printf("MISMATCH %-42s want %s, got %s  [%s]\n", v->name, err_name(v->expect), err_name(got), v->rule);
            failures++;
        }
        /* a manifest that fails authentication writes nothing anywhere (section 4.4, Class A) */
        if (v->expect == ESP_ERR_SUIT_OTA_AUTH && (g_mem[0].size | g_mem[1].size | g_mem[2].size) != 0) {
            printf("WROTE    %-42s bytes reached a sink before the manifest was authenticated\n", v->name);
            failures++;
        }
    }
    printf("%d of %d vectors as expected at chunk size %u\n", ran - failures, ran, (unsigned)chunk);
    TEST_ASSERT_EQUAL_MESSAGE(0, failures, "vectors with an unexpected result, listed above");
}

TEST_CASE("compliance: every vector gives the result the draft requires", "[compliance]")
{
    run_table(64);
}

TEST_CASE("compliance: results do not depend on how the bytes are split", "[compliance]")
{
    run_table(1);
    run_table(7);
    run_table(4096);
}

TEST_CASE("compliance: the payload lands in the sink byte for byte", "[compliance]")
{
    test_reset_state();
    const suit_cvec_t *v = cvec_find("good_three_components");
    TEST_ASSERT_EQUAL(ESP_SUIT_OTA_READY, run_cvec(v, 64));
    static const size_t sizes[3] = { 200, 120, 80 };
    for (int i = 0; i < 3; i++) {
        TEST_ASSERT_EQUAL(sizes[i], g_mem[i].size);
        TEST_ASSERT_EQUAL(1, g_mem[i].closes);
        for (size_t k = 0; k < sizes[i]; k++) {      /* the pattern gen_vectors.py writes */
            uint8_t want = (uint8_t)((i * 31 + k * 7 + (k >> 8)) & 0xff);
            TEST_ASSERT_EQUAL_HEX8(want, g_mem[i].buf[k]);
        }
    }
}

/* ---------- robustness ---------- */

TEST_CASE("robustness: every truncation of a valid envelope is refused", "[robustness]")
{
    static const char *const names[] = { "robust_small", "good_three_components", "good_severed_install" };
    for (size_t n = 0; n < sizeof(names) / sizeof(names[0]); n++) {
        const suit_cvec_t *v = cvec_find(names[n]);
        const uint8_t *data = cvec_data(v);
        for (size_t cut = 0; cut < v->len; cut++) {
            test_reset_state();
            esp_err_t err = run_campaign(&g_cfg, data, cut, 64, false);
            if (err == ESP_SUIT_OTA_READY || err == ESP_OK) {
                printf("%s cut at %u of %u was accepted\n", names[n], (unsigned)cut, (unsigned)v->len);
                TEST_FAIL();
            }
        }
    }
}

/*
 * Every byte of an envelope is covered by the signature, a digest, or the framing, so changing any
 * single byte must stop the campaign.
 */
TEST_CASE("robustness: no single changed byte is accepted", "[robustness]")
{
    const suit_cvec_t *v = cvec_find("robust_small");
    uint8_t *copy = malloc(v->len);
    TEST_ASSERT_NOT_NULL(copy);
    static const uint8_t flips[] = { 0x01, 0x80 };
    for (size_t f = 0; f < sizeof(flips); f++) {
        for (size_t i = 0; i < v->len; i++) {
            memcpy(copy, cvec_data(v), v->len);
            copy[i] ^= flips[f];
            test_reset_state();
            esp_err_t err = run_campaign(&g_cfg, copy, v->len, 64, false);
            if (err == ESP_SUIT_OTA_READY || err == ESP_OK) {
                printf("byte %u ^ 0x%02x was accepted\n", (unsigned)i, flips[f]);
                free(copy);
                TEST_FAIL();
            }
        }
    }
    free(copy);
}

/* ---------- rules that need device state ---------- */

/*
 * These write the data partition "blob" in place through a map entry for [host, blob]: unlike a
 * RAM sink, its installed image can be read back and recognized.
 */
static const esp_suit_ota_span_t s_blob_cid[2] = { ESP_SUIT_OTA_SPAN("host"), ESP_SUIT_OTA_SPAN("blob") };
static esp_suit_ota_map_entry_t s_blob_map[1];

static const esp_partition_t *blob_partition(void)
{
    const esp_partition_t *blob = esp_partition_find_first(ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_ANY, "blob");
    TEST_ASSERT_NOT_NULL(blob);
    return blob;
}

static esp_suit_ota_config_t blob_setup(void)
{
    test_reset_state();
    const esp_partition_t *blob = blob_partition();
    TEST_ASSERT_EQUAL(ESP_OK, esp_partition_erase_range(blob, 0, blob->size));
    s_blob_map[0] = (esp_suit_ota_map_entry_t) {
        .id = { s_blob_cid, 2 },
        .verify = ESP_SUIT_VERIFY_DIGEST,
        .target_partition = blob,
    };
    esp_suit_ota_config_t cfg = g_cfg;
    cfg.map = s_blob_map;
    cfg.map_len = 1;
    return cfg;
}

static esp_err_t run_blob(const esp_suit_ota_config_t *cfg, const char *name, esp_suit_ota_handle_t *out)
{
    const suit_cvec_t *v = cvec_find(name);
    return run_campaign_keep(cfg, cvec_data(v), v->len, 64, false, out);
}

static void install_blob(const esp_suit_ota_config_t *cfg, const char *name)
{
    esp_suit_ota_handle_t h;
    TEST_ASSERT_EQUAL(ESP_SUIT_OTA_READY, run_blob(cfg, name, &h));
    bool restart = true;
    TEST_ASSERT_EQUAL(ESP_OK, esp_suit_ota_activate(h, &restart));
    TEST_ASSERT_FALSE(restart);                  /* data only: live at once */
    esp_suit_ota_end(h);
}

TEST_CASE("setup: rollback protection by sequence number", "[setup]")
{
    esp_suit_ota_config_t cfg = blob_setup();
    install_blob(&cfg, "sequence_10");
    esp_suit_ota_info_t info;
    TEST_ASSERT_EQUAL(ESP_OK, esp_suit_ota_get_installed_info(&info));
    TEST_ASSERT_EQUAL(10, info.sequence_number);
    /* section 6.1: a lower sequence number is refused before any command runs */
    TEST_ASSERT_EQUAL(ESP_ERR_SUIT_OTA_SEQUENCE, run_blob(&cfg, "sequence_9", NULL));
    /* the same release, its image already in place */
    TEST_ASSERT_EQUAL(ESP_ERR_SUIT_OTA_UP_TO_DATE, run_blob(&cfg, "sequence_10", NULL));
    /* a newer release is accepted, and its unchanged image is not fetched again */
    esp_suit_ota_handle_t h;
    TEST_ASSERT_EQUAL(ESP_SUIT_OTA_READY, run_blob(&cfg, "sequence_11", &h));
    esp_suit_ota_component_t c;
    TEST_ASSERT_EQUAL(ESP_OK, esp_suit_ota_get_component(h, 0, &c));
    TEST_ASSERT_EQUAL(ESP_SUIT_COMP_ALREADY_INSTALLED, c.state);
    esp_suit_ota_end(h);
}

TEST_CASE("setup: image-match recognizes the installed image at planning time", "[setup]")
{
    esp_suit_ota_config_t cfg = blob_setup();
    install_blob(&cfg, "sequence_10");
    /* the install sequence is image-match alone, with no fetch to fall back on */
    esp_suit_ota_handle_t h;
    TEST_ASSERT_EQUAL(ESP_SUIT_OTA_READY, run_blob(&cfg, "image_match_installed", &h));
    esp_suit_ota_component_t c;
    TEST_ASSERT_EQUAL(ESP_OK, esp_suit_ota_get_component(h, 0, &c));
    TEST_ASSERT_EQUAL(ESP_SUIT_COMP_ALREADY_INSTALLED, c.state);
    esp_suit_ota_end(h);
    /* on an empty partition the same manifest has nothing to match */
    cfg = blob_setup();
    TEST_ASSERT_EQUAL(ESP_ERR_SUIT_OTA_CONDITION, run_blob(&cfg, "image_match_installed", NULL));
}

TEST_CASE("campaign: a map entry writes a data partition in place", "[campaign]")
{
    esp_suit_ota_config_t cfg = blob_setup();
    TEST_ASSERT_EQUAL(ESP_SUIT_OTA_READY, run_blob(&cfg, "partition_pair", NULL));
    uint8_t head[16];
    TEST_ASSERT_EQUAL(ESP_OK, esp_partition_read(blob_partition(), 0, head, sizeof(head)));
    for (size_t k = 0; k < sizeof(head); k++) {
        TEST_ASSERT_EQUAL_HEX8((uint8_t)((4 * 31 + k * 7) & 0xff), head[k]);
    }
    /* the same release again: the image is already there, nothing is fetched */
    esp_suit_ota_handle_t h;
    TEST_ASSERT_EQUAL(ESP_SUIT_OTA_READY, run_blob(&cfg, "partition_pair", &h));
    esp_suit_ota_component_t c;
    TEST_ASSERT_EQUAL(ESP_OK, esp_suit_ota_get_component(h, 0, &c));
    TEST_ASSERT_EQUAL(ESP_SUIT_COMP_ALREADY_INSTALLED, c.state);
    esp_suit_ota_end(h);
}

/* ---------- what the device keeps in NVS ---------- */

static void nvs_drop(const char *key)
{
    nvs_handle_t h;
    TEST_ASSERT_EQUAL(ESP_OK, nvs_open("esp_suit", NVS_READWRITE, &h));
    nvs_erase_key(h, key);
    TEST_ASSERT_EQUAL(ESP_OK, nvs_commit(h));
    nvs_close(h);
}

TEST_CASE("persistence: the floor survives a lost installed record", "[persistence]")
{
    esp_suit_ota_config_t cfg = blob_setup();
    install_blob(&cfg, "sequence_10");
    /* a Kconfig change resizes the record and the old one no longer reads back */
    nvs_drop("inst");
    TEST_ASSERT_EQUAL(ESP_ERR_SUIT_OTA_SEQUENCE, run_blob(&cfg, "sequence_9", NULL));
    TEST_ASSERT_EQUAL(ESP_ERR_SUIT_OTA_UP_TO_DATE, run_blob(&cfg, "sequence_10", NULL));
}

TEST_CASE("persistence: an installed record without a floor fails closed", "[persistence]")
{
    esp_suit_ota_config_t cfg = blob_setup();
    install_blob(&cfg, "sequence_10");
    nvs_drop("seq");
    /* the record says something was installed, so a missing floor is damage, not a first boot */
    TEST_ASSERT_EQUAL(ESP_ERR_SUIT_OTA_SEQUENCE, run_blob(&cfg, "sequence_11", NULL));
    /* a device that never installed anything takes the Kconfig floor */
    test_reset_state();
    TEST_ASSERT_EQUAL(ESP_SUIT_OTA_READY, run_blob(&cfg, "sequence_9", NULL));
}

static suit_installed_t release_record(uint64_t seq)
{
    suit_installed_t r;
    memset(&r, 0, sizeof(r));
    r.sequence_number = seq;
    r.num = 1;
    strlcpy(r.description, "app release", sizeof(r.description));
    return r;
}

static bool etag_is(const char *want)
{
    char got[ESP_SUIT_OTA_ETAG_MAX];
    if (suit_persist_etag_read(got, sizeof(got)) != ESP_OK) {
        return want == NULL;
    }
    return want != NULL && strcmp(got, want) == 0;
}

TEST_CASE("persistence: an app release counts once its app runs", "[persistence]")
{
    test_reset_state();
    suit_installed_t r = release_record(20);
    /* the running partition stands in for the app the release booted into */
    TEST_ASSERT_EQUAL(ESP_OK, suit_persist_record(&r, "\"etag-20\"", esp_ota_get_running_partition(), NULL, 0));
    uint64_t floor = 0;
    TEST_ASSERT_EQUAL(ESP_OK, suit_persist_sequence_floor(&floor));
    TEST_ASSERT_EQUAL(CONFIG_ESP_SUIT_OTA_INITIAL_SEQ, floor);   /* pending: nothing recorded yet */
    TEST_ASSERT_TRUE(etag_is(NULL));
    esp_suit_ota_info_t info;
    TEST_ASSERT_EQUAL(ESP_OK, esp_suit_ota_get_installed_info(&info));   /* settles it */
    TEST_ASSERT_EQUAL(20, info.sequence_number);
    TEST_ASSERT_EQUAL_STRING("app release", info.description);
    TEST_ASSERT_EQUAL(ESP_OK, suit_persist_sequence_floor(&floor));
    TEST_ASSERT_EQUAL(20, floor);
    TEST_ASSERT_TRUE(etag_is("\"etag-20\""));
}

TEST_CASE("persistence: a rolled-back app release is forgotten, ETag included", "[persistence]")
{
    esp_suit_ota_config_t cfg = blob_setup();
    install_blob(&cfg, "sequence_10");
    nvs_handle_t h;
    TEST_ASSERT_EQUAL(ESP_OK, nvs_open("esp_suit", NVS_READWRITE, &h));
    TEST_ASSERT_EQUAL(ESP_OK, nvs_set_str(h, "etag", "\"etag-10\""));
    TEST_ASSERT_EQUAL(ESP_OK, nvs_commit(h));
    nvs_close(h);

    /* the release booted another app partition, but the device runs this one: a rollback */
    esp_partition_t elsewhere = *esp_ota_get_running_partition();
    elsewhere.address += 0x100000;
    suit_installed_t r = release_record(20);
    TEST_ASSERT_EQUAL(ESP_OK, suit_persist_record(&r, "\"etag-20\"", &elsewhere, NULL, 0));
    esp_suit_ota_info_t info;
    TEST_ASSERT_EQUAL(ESP_OK, esp_suit_ota_get_installed_info(&info));
    TEST_ASSERT_EQUAL(10, info.sequence_number);   /* still the release before it */
    TEST_ASSERT_TRUE(etag_is(NULL));               /* the next poll gets the manifest, not a 304 */
    uint64_t floor = 0;
    TEST_ASSERT_EQUAL(ESP_OK, suit_persist_sequence_floor(&floor));
    TEST_ASSERT_EQUAL(10, floor);
    /* and the release is accepted again */
    TEST_ASSERT_EQUAL(ESP_SUIT_OTA_READY, run_blob(&cfg, "sequence_11", NULL));
}

/* ---------- transport ---------- */

TEST_CASE("transport: a getter error ends the campaign instead of counting as data", "[transport]")
{
    const suit_cvec_t *v = cvec_find("good_transport_fetch");
    for (size_t after = 0; after < 200; after += 50) {
        test_reset_state();
        g_test_get_fail_after = (int)after;           /* the payload connection drops here */
        esp_err_t err = run_cvec(v, 64);
        g_test_get_fail_after = -1;
        TEST_ASSERT_EQUAL_MESSAGE(ESP_FAIL, err, "the error the getter returned");
    }
    test_reset_state();
    TEST_ASSERT_EQUAL(ESP_SUIT_OTA_READY, run_cvec(v, 64));
}

/*
 * draft-ietf-suit-firmware-encryption section 11: the recipient checks the algorithms a release
 * names against its own policy and rejects anything else, which stops a downgrade such as an
 * AEAD cipher swapped for one without integrity.
 */
TEST_CASE("encryption: an algorithm outside the device policy is refused", "[encryption]")
{
    test_reset_state();
    const suit_cvec_t *gcm = cvec_find("good_encrypted_gcm");
    const suit_cvec_t *ctr = cvec_find("good_encrypted_ctr");

    /* with no policy, both profiles of this component are accepted */
    TEST_ASSERT_EQUAL(ESP_SUIT_OTA_READY, run_cvec(gcm, 64));
    test_reset_state();
    TEST_ASSERT_EQUAL(ESP_SUIT_OTA_READY, run_cvec(ctr, 64));

    /* pinned to AES-GCM: the AES-CTR release is refused before any key work */
    static const int64_t only_gcm[] = { ESP_SUIT_OTA_ALG_A128GCM };
    esp_suit_ota_config_t cfg = g_cfg;
    cfg.content_algs = only_gcm;
    cfg.num_content_algs = 1;
    test_reset_state();
    TEST_ASSERT_EQUAL(ESP_SUIT_OTA_READY, run_campaign(&cfg, cvec_data(gcm), gcm->len, 64, false));
    test_reset_state();
    TEST_ASSERT_EQUAL(ESP_ERR_SUIT_OTA_UNSUPPORTED,
                      run_campaign(&cfg, cvec_data(ctr), ctr->len, 64, false));

    /* a key exchange algorithm outside the policy is refused too */
    static const int64_t no_kex[] = { ESP_SUIT_OTA_ALG_ECDH_ES_A256KW };
    cfg = g_cfg;
    cfg.kex_algs = no_kex;
    cfg.num_kex_algs = 1;
    test_reset_state();
    TEST_ASSERT_EQUAL(ESP_ERR_SUIT_OTA_UNSUPPORTED,
                      run_campaign(&cfg, cvec_data(gcm), gcm->len, 64, false));
}
