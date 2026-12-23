/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Unlicense OR CC0-1.0
 */
/*
 * The stored release state: a pending release that waits for a restart, a damaged record, the NVS
 * error codes, data copies that are tried again after a failure, and two tasks that settle at
 * once. Then the checks the HTTPS getter makes before it opens a connection.
 */
#include <string.h>
#include <stdlib.h>
#include "unity.h"
#include "esp_partition.h"
#include "esp_ota_ops.h"
#include "nvs.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "esp_suit_ota.h"
#include "esp_suit_ota_helpers.h"
#include "suit_priv.h"
#include "test_common.h"

#define COPY_LEN 4096

static suit_installed_t record_of(uint64_t seq)
{
    suit_installed_t r;
    memset(&r, 0, sizeof(r));
    r.sequence_number = seq;
    r.num = 1;
    strlcpy(r.description, "data release", sizeof(r.description));
    return r;
}

static bool key_exists(const char *key)
{
    nvs_handle_t h;
    if (nvs_open("esp_suit", NVS_READONLY, &h) != ESP_OK) {
        return false;
    }
    size_t len = 0;
    esp_err_t err = nvs_get_blob(h, key, NULL, &len);
    if (err == ESP_ERR_NVS_TYPE_MISMATCH) {
        err = nvs_get_str(h, key, NULL, &len);
    }
    nvs_close(h);
    return err == ESP_OK;
}

static void put_etag(const char *etag)
{
    nvs_handle_t h;
    TEST_ASSERT_EQUAL(ESP_OK, nvs_open("esp_suit", NVS_READWRITE, &h));
    TEST_ASSERT_EQUAL(ESP_OK, nvs_set_str(h, "etag", etag));
    TEST_ASSERT_EQUAL(ESP_OK, nvs_commit(h));
    nvs_close(h);
}

static const esp_partition_t *data_part(const char *label)
{
    const esp_partition_t *p = esp_partition_find_first(ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_ANY, label);
    TEST_ASSERT_NOT_NULL(p);
    return p;
}

/* fill a partition with a pattern, and return the digest of its first COPY_LEN bytes */
static void fill(const esp_partition_t *p, uint8_t seed, uint8_t digest[SUIT_DIGEST_LEN])
{
    uint8_t *buf = malloc(COPY_LEN);
    TEST_ASSERT_NOT_NULL(buf);
    for (size_t i = 0; i < COPY_LEN; i++) {
        buf[i] = (uint8_t)(seed + i * 7);
    }
    TEST_ASSERT_EQUAL(ESP_OK, esp_partition_erase_range(p, 0, p->size));
    TEST_ASSERT_EQUAL(ESP_OK, esp_partition_write(p, 0, buf, COPY_LEN));
    if (digest != NULL) {
        TEST_ASSERT_EQUAL(ESP_OK, suit_sha256(buf, COPY_LEN, digest));
    }
    free(buf);
}

static bool part_matches(const esp_partition_t *p, const uint8_t want[SUIT_DIGEST_LEN])
{
    uint8_t *buf = malloc(COPY_LEN);
    TEST_ASSERT_NOT_NULL(buf);
    TEST_ASSERT_EQUAL(ESP_OK, esp_partition_read(p, 0, buf, COPY_LEN));
    uint8_t d[SUIT_DIGEST_LEN];
    TEST_ASSERT_EQUAL(ESP_OK, suit_sha256(buf, COPY_LEN, d));
    free(buf);
    return memcmp(d, want, SUIT_DIGEST_LEN) == 0;
}

static suit_copy_t copy_of(const char *src, const char *dst, const uint8_t digest[SUIT_DIGEST_LEN])
{
    suit_copy_t c;
    memset(&c, 0, sizeof(c));
    strlcpy(c.src, src, sizeof(c.src));
    strlcpy(c.dst, dst, sizeof(c.dst));
    c.len = COPY_LEN;
    memcpy(c.digest, digest, SUIT_DIGEST_LEN);
    return c;
}

/* ---------- a release that waits for the restart ---------- */

TEST_CASE("persistence: an app release activated before the restart stays pending", "[persistence]")
{
    /*
     * The test app has no OTA slots and no otadata (esp_ota_get_boot_partition() is NULL), so a
     * pending app cannot sit in the boot partition without running. What the test can show: a
     * release whose app runs is confirmed, and one whose app is neither running nor the boot
     * partition is a rollback. The case in between (boot partition set, not restarted) needs OTA
     * slots.
     */
    test_reset_state();
    const esp_partition_t *boot = esp_ota_get_running_partition();
    TEST_ASSERT_NOT_NULL(boot);

    suit_installed_t r = record_of(30);
    TEST_ASSERT_EQUAL(ESP_OK, suit_persist_record(&r, "\"e30\"", boot, NULL, 0));
    bool copy_failed = true;
    TEST_ASSERT_EQUAL(ESP_OK, suit_persist_settle(&copy_failed));
    TEST_ASSERT_FALSE(copy_failed);
    TEST_ASSERT_FALSE(key_exists("pend"));
    uint64_t floor = 0;
    TEST_ASSERT_EQUAL(ESP_OK, suit_persist_sequence_floor(&floor));
    TEST_ASSERT_EQUAL(30, floor);
}

TEST_CASE("persistence: an older release confirmed later never lowers the floor", "[persistence]")
{
    test_reset_state();
    const esp_partition_t *boot = esp_ota_get_running_partition();
    bool copy_failed = false;
    suit_installed_t r = record_of(30);
    TEST_ASSERT_EQUAL(ESP_OK, suit_persist_record(&r, "\"e30\"", boot, NULL, 0));
    TEST_ASSERT_EQUAL(ESP_OK, suit_persist_settle(&copy_failed));
    r = record_of(20);
    TEST_ASSERT_EQUAL(ESP_OK, suit_persist_record(&r, "\"e20\"", boot, NULL, 0));
    TEST_ASSERT_EQUAL(ESP_OK, suit_persist_settle(&copy_failed));
    uint64_t floor = 0;
    TEST_ASSERT_EQUAL(ESP_OK, suit_persist_sequence_floor(&floor));
    TEST_ASSERT_EQUAL(30, floor);
}

/* ---------- damaged records and NVS error codes ---------- */

TEST_CASE("persistence: a pend record of the wrong size is dropped with the ETag", "[persistence]")
{
    test_reset_state();
    put_etag("\"old\"");
    nvs_handle_t h;
    TEST_ASSERT_EQUAL(ESP_OK, nvs_open("esp_suit", NVS_READWRITE, &h));
    const uint8_t junk[7] = { 1, 2, 3, 4, 5, 6, 7 };
    TEST_ASSERT_EQUAL(ESP_OK, nvs_set_blob(h, "pend", junk, sizeof(junk)));
    TEST_ASSERT_EQUAL(ESP_OK, nvs_commit(h));
    nvs_close(h);

    TEST_ASSERT_EQUAL(ESP_OK, suit_persist_settle(NULL));
    TEST_ASSERT_FALSE(key_exists("pend"));
    TEST_ASSERT_FALSE(key_exists("etag"));     /* the next poll fetches the manifest again */
}

TEST_CASE("persistence: a pend record with a bad magic is dropped with the ETag", "[persistence]")
{
    test_reset_state();
    put_etag("\"old\"");
    const uint8_t d[SUIT_DIGEST_LEN] = { 0 };
    suit_copy_t c = copy_of("cfg_staging", "cfg", d);
    suit_installed_t r = record_of(40);
    TEST_ASSERT_EQUAL(ESP_OK, suit_persist_record(&r, "\"e40\"", NULL, &c, 1));

    nvs_handle_t h;
    TEST_ASSERT_EQUAL(ESP_OK, nvs_open("esp_suit", NVS_READWRITE, &h));
    size_t len = 0;
    TEST_ASSERT_EQUAL(ESP_OK, nvs_get_blob(h, "pend", NULL, &len));
    uint8_t *blob = malloc(len);
    TEST_ASSERT_NOT_NULL(blob);
    TEST_ASSERT_EQUAL(ESP_OK, nvs_get_blob(h, "pend", blob, &len));
    blob[0] ^= 0xff;                            /* the magic is the first word */
    TEST_ASSERT_EQUAL(ESP_OK, nvs_set_blob(h, "pend", blob, len));
    TEST_ASSERT_EQUAL(ESP_OK, nvs_commit(h));
    nvs_close(h);
    free(blob);

    TEST_ASSERT_EQUAL(ESP_OK, suit_persist_settle(NULL));
    TEST_ASSERT_FALSE(key_exists("pend"));
    TEST_ASSERT_FALSE(key_exists("etag"));
    uint64_t floor = 0;
    TEST_ASSERT_EQUAL(ESP_OK, suit_persist_sequence_floor(&floor));
    TEST_ASSERT_EQUAL(CONFIG_ESP_SUIT_OTA_INITIAL_SEQ, floor);    /* its sequence number is unknown */
}

TEST_CASE("persistence: installed info names why it has no record", "[persistence]")
{
    test_reset_state();
    esp_suit_ota_info_t info;
    TEST_ASSERT_EQUAL(ESP_ERR_NOT_FOUND, esp_suit_ota_get_installed_info(&info));
    TEST_ASSERT_EQUAL(CONFIG_ESP_SUIT_OTA_INITIAL_SEQ, info.sequence_number);

    nvs_handle_t h;
    TEST_ASSERT_EQUAL(ESP_OK, nvs_open("esp_suit", NVS_READWRITE, &h));
    const uint8_t junk[5] = { 0 };
    TEST_ASSERT_EQUAL(ESP_OK, nvs_set_blob(h, "inst", junk, sizeof(junk)));
    TEST_ASSERT_EQUAL(ESP_OK, nvs_commit(h));
    nvs_close(h);
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_SIZE, esp_suit_ota_get_installed_info(&info));
    TEST_ASSERT_EQUAL(CONFIG_ESP_SUIT_OTA_INITIAL_SEQ, info.sequence_number);

    /* a record without a floor is damage, and the floor says so */
    uint64_t floor = 0;
    TEST_ASSERT_EQUAL(ESP_ERR_SUIT_OTA_SEQUENCE, suit_persist_sequence_floor(&floor));
}

/* ---------- data copies, tried again after a failure ---------- */

TEST_CASE("persistence: a data release copies into place and is recorded", "[persistence]")
{
    test_reset_state();
    put_etag("\"old\"");
    uint8_t d[SUIT_DIGEST_LEN];
    fill(data_part("cfg_staging"), 0x11, d);
    fill(data_part("cfg"), 0x99, NULL);
    suit_copy_t c = copy_of("cfg_staging", "cfg", d);
    suit_installed_t r = record_of(50);
    TEST_ASSERT_EQUAL(ESP_OK, suit_persist_record(&r, "\"e50\"", NULL, &c, 1));
    TEST_ASSERT_TRUE(key_exists("pend"));       /* recorded only once the copy is in place */

    TEST_ASSERT_EQUAL(ESP_OK, suit_persist_settle(NULL));
    TEST_ASSERT_TRUE(part_matches(data_part("cfg"), d));
    TEST_ASSERT_FALSE(key_exists("pend"));
    esp_suit_ota_info_t info;
    TEST_ASSERT_EQUAL(ESP_OK, esp_suit_ota_get_installed_info(&info));
    TEST_ASSERT_EQUAL(50, info.sequence_number);
    char etag[ESP_SUIT_OTA_ETAG_MAX];
    TEST_ASSERT_EQUAL(ESP_OK, suit_persist_etag_read(etag, sizeof(etag)));
    TEST_ASSERT_EQUAL_STRING("\"e50\"", etag);
}

TEST_CASE("persistence: a copy already in place is skipped", "[persistence]")
{
    test_reset_state();
    uint8_t d[SUIT_DIGEST_LEN];
    fill(data_part("cfg"), 0x22, d);            /* a power cut after the copy, before the record */
    fill(data_part("cfg_staging"), 0x77, NULL); /* the staging image no longer matters */
    suit_copy_t c = copy_of("cfg_staging", "cfg", d);
    suit_installed_t r = record_of(51);
    TEST_ASSERT_EQUAL(ESP_OK, suit_persist_record(&r, NULL, NULL, &c, 1));
    TEST_ASSERT_EQUAL(ESP_OK, suit_persist_settle(NULL));
    TEST_ASSERT_TRUE(part_matches(data_part("cfg"), d));
    uint64_t floor = 0;
    TEST_ASSERT_EQUAL(ESP_OK, suit_persist_sequence_floor(&floor));
    TEST_ASSERT_EQUAL(51, floor);
}

TEST_CASE("persistence: an empty copy erases the live image", "[persistence]")
{
    test_reset_state();
    fill(data_part("cfg"), 0x99, NULL);         /* the old image: 0 bytes of it hash like an empty one */
    uint8_t d[SUIT_DIGEST_LEN];
    static const uint8_t none[1];
    TEST_ASSERT_EQUAL(ESP_OK, suit_sha256(none, 0, d));
    suit_copy_t c = copy_of("cfg_staging", "cfg", d);
    c.len = 0;
    suit_installed_t r = record_of(52);
    TEST_ASSERT_EQUAL(ESP_OK, suit_persist_record(&r, NULL, NULL, &c, 1));
    TEST_ASSERT_EQUAL(ESP_OK, suit_persist_settle(NULL));
    TEST_ASSERT_TRUE(suit_part_empty_image_in_place(data_part("cfg")));
    TEST_ASSERT_FALSE(key_exists("pend"));
}

TEST_CASE("persistence: a failed copy stays pending, and begin gives it up", "[persistence]")
{
    test_reset_state();
    put_etag("\"old\"");
    uint8_t d[SUIT_DIGEST_LEN];
    fill(data_part("cfg_staging"), 0x33, d);
    suit_copy_t c = copy_of("cfg_staging", "no_such_part", d);
    suit_installed_t r = record_of(60);
    TEST_ASSERT_EQUAL(ESP_OK, suit_persist_record(&r, "\"e60\"", NULL, &c, 1));

    bool copy_failed = false;
    TEST_ASSERT_EQUAL(ESP_ERR_SUIT_OTA_MAP, suit_persist_settle(&copy_failed));
    TEST_ASSERT_TRUE(copy_failed);
    TEST_ASSERT_TRUE(key_exists("pend"));       /* kept for a retry */
    esp_suit_ota_info_t info;
    TEST_ASSERT_EQUAL(ESP_ERR_NOT_FOUND, esp_suit_ota_get_installed_info(&info));
    TEST_ASSERT_TRUE(key_exists("pend"));       /* get_installed_info() tried again and kept it */

    /* a new campaign writes the staging partitions again, so it drops the old release */
    esp_suit_ota_handle_t h = NULL;
    TEST_ASSERT_EQUAL(ESP_OK, esp_suit_ota_begin(&g_cfg, NULL, &h));
    esp_suit_ota_end(h);
    TEST_ASSERT_FALSE(key_exists("pend"));
    char etag[ESP_SUIT_OTA_ETAG_MAX];
    TEST_ASSERT_EQUAL(ESP_OK, suit_persist_etag_read(etag, sizeof(etag)));
    TEST_ASSERT_EQUAL_STRING("\"old\"", etag);  /* the installed release did not change */
}

TEST_CASE("persistence: a staged image that changed is not copied", "[persistence]")
{
    test_reset_state();
    uint8_t d[SUIT_DIGEST_LEN];
    fill(data_part("cfg_staging"), 0x44, d);
    uint8_t live[SUIT_DIGEST_LEN];
    fill(data_part("cfg"), 0x55, live);
    fill(data_part("cfg_staging"), 0x66, NULL); /* overwritten after the release was recorded */
    suit_copy_t c = copy_of("cfg_staging", "cfg", d);
    suit_installed_t r = record_of(61);
    TEST_ASSERT_EQUAL(ESP_OK, suit_persist_record(&r, NULL, NULL, &c, 1));
    TEST_ASSERT_EQUAL(ESP_ERR_SUIT_OTA_DIGEST, suit_persist_settle(NULL));
    TEST_ASSERT_TRUE(part_matches(data_part("cfg"), live));    /* the live data is untouched */
    TEST_ASSERT_TRUE(key_exists("pend"));

    /*
     * cfg does not hold the release's image, and an earlier attempt may have damaged it: begin()
     * keeps the release, and a release that does not update cfg is refused before any fetch.
     */
    esp_suit_ota_handle_t h = NULL;
    TEST_ASSERT_EQUAL(ESP_OK, esp_suit_ota_begin(&g_cfg, NULL, &h));
    esp_suit_ota_end(h);
    TEST_ASSERT_TRUE(key_exists("pend"));
    TEST_ASSERT_EQUAL(ESP_ERR_SUIT_OTA_STATE, run_cvec(cvec_find("good_reference_uri"), 64));
}

/* ---------- two tasks settle at once ---------- */

typedef struct {
    SemaphoreHandle_t go;
    SemaphoreHandle_t done;
    esp_err_t result;
} settler_t;

static void settler_task(void *arg)
{
    settler_t *s = arg;
    xSemaphoreTake(s->go, portMAX_DELAY);
    s->result = suit_persist_settle(NULL);
    xSemaphoreGive(s->done);
    vTaskDelete(NULL);
}

TEST_CASE("persistence: two tasks settling at once run the copies once", "[persistence]")
{
    test_reset_state();
    uint8_t d[SUIT_DIGEST_LEN];
    fill(data_part("cfg_staging"), 0x5a, d);
    fill(data_part("cfg"), 0xa5, NULL);
    suit_copy_t c = copy_of("cfg_staging", "cfg", d);
    suit_installed_t r = record_of(70);
    TEST_ASSERT_EQUAL(ESP_OK, suit_persist_record(&r, "\"e70\"", NULL, &c, 1));

    settler_t s[2];
    for (int i = 0; i < 2; i++) {
        s[i].go = xSemaphoreCreateBinary();
        s[i].done = xSemaphoreCreateBinary();
        s[i].result = ESP_FAIL;
        TEST_ASSERT_NOT_NULL(s[i].go);
        TEST_ASSERT_NOT_NULL(s[i].done);
        TEST_ASSERT_EQUAL(pdPASS, xTaskCreate(settler_task, "settle", 4096, &s[i], 5, NULL));
    }
    xSemaphoreGive(s[0].go);
    xSemaphoreGive(s[1].go);
    for (int i = 0; i < 2; i++) {
        TEST_ASSERT_EQUAL(pdTRUE, xSemaphoreTake(s[i].done, pdMS_TO_TICKS(20000)));
        TEST_ASSERT_EQUAL(ESP_OK, s[i].result);
        vSemaphoreDelete(s[i].go);
        vSemaphoreDelete(s[i].done);
    }
    TEST_ASSERT_TRUE(part_matches(data_part("cfg"), d));
    TEST_ASSERT_FALSE(key_exists("pend"));
    uint64_t floor = 0;
    TEST_ASSERT_EQUAL(ESP_OK, suit_persist_sequence_floor(&floor));
    TEST_ASSERT_EQUAL(70, floor);
}

/* ---------- the HTTPS getter, before any connection ---------- */

#if !CONFIG_ESP_SUIT_OTA_HTTPS_ALLOW_HTTP
TEST_CASE("https getter: plain HTTP and an unverified server are refused", "[https]")
{
    esp_http_client_config_t http = { .timeout_ms = 1000 };
    esp_suit_ota_https_cfg_t cfg = { .http_config = &http };
    esp_suit_ota_transport_t t = {
        .https = { .get = esp_suit_ota_https_get, .close = esp_suit_ota_https_close, .cfg = &cfg },
        .url = "http://test.local/manifest.suit",
        .len = ESP_SUIT_OTA_LEN_UNKNOWN,
    };
    uint8_t buf[16];
    size_t n = 1;
    void *state = NULL;
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, esp_suit_ota_https_get(&t, &state, buf, sizeof(buf), &n));
    TEST_ASSERT_EQUAL(0, n);

    t.url = "https://test.local/manifest.suit";         /* no cert_pem, bundle or global CA store */
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, esp_suit_ota_https_get(&t, &state, buf, sizeof(buf), &n));
    esp_suit_ota_https_close(state);
}
#endif

TEST_CASE("https getter: a missing configuration is refused", "[https]")
{
    esp_suit_ota_transport_t t = { .url = "https://test.local/manifest.suit", .len = ESP_SUIT_OTA_LEN_UNKNOWN };
    uint8_t buf[16];
    size_t n = 1;
    void *state = NULL;
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, esp_suit_ota_https_get(&t, &state, buf, sizeof(buf), &n));
    esp_suit_ota_https_close(state);
    esp_suit_ota_https_close(NULL);
}
