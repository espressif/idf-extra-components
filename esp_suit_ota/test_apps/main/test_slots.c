/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Unlicense OR CC0-1.0
 */
/* The esp-ota-slots backend on the device's own flash, alone and driven by the update engine. */
#include <string.h>
#include "unity.h"
#include "nvs.h"
#include "esp_ota_slots.h"
#include "esp_suit_ota_slots.h"
#include "esp_partition.h"
#include "esp_crc.h"
#include "test_common.h"
#include "suit_priv.h"

/* the slots record is one NVS blob: namespace "ota_slots", key "rec" */
static void slots_record_erase(void)
{
    nvs_handle_t h;
    if (nvs_open("ota_slots", NVS_READWRITE, &h) == ESP_OK) {
        nvs_erase_all(h);
        nvs_commit(h);
        nvs_close(h);
    }
}

static void slots_record_damage(void)
{
    nvs_handle_t h;
    uint8_t junk[64];
    memset(junk, 0xa5, sizeof(junk));
    TEST_ASSERT_EQUAL(ESP_OK, nvs_open("ota_slots", NVS_READWRITE, &h));
    TEST_ASSERT_EQUAL(ESP_OK, nvs_set_blob(h, "rec", junk, sizeof(junk)));
    TEST_ASSERT_EQUAL(ESP_OK, nvs_commit(h));
    nvs_close(h);
}

/*
 * The record itself is private to esp_ota_slots, so these two treat it as bytes. The layout the
 * offsets below rely on is the head of the record: a four byte magic value, then the one byte
 * layout version. The CRC is the last four bytes and covers everything before it.
 */
#define REC_OFF_MAGIC    0
#define REC_OFF_VERSION  4
#define REC_OFF_STATE    5
#define REC_OFF_ENTRY0_ACTIVE (12 + ESP_OTA_SLOTS_NAME_MAX + 1)   /* after the head and the first name */

/* rewrite the CRC, so the record is damaged only in the field a test changed */
static void slots_record_reseal(uint8_t *buf, size_t len)
{
    uint32_t crc = esp_crc32_le(0, buf, len - 4);
    memcpy(buf + len - 4, &crc, 4);
}

static size_t slots_record_read(uint8_t *buf, size_t cap)
{
    nvs_handle_t h;
    TEST_ASSERT_EQUAL(ESP_OK, nvs_open("ota_slots", NVS_READONLY, &h));
    size_t len = cap;
    esp_err_t err = nvs_get_blob(h, "rec", buf, &len);
    nvs_close(h);
    TEST_ASSERT_EQUAL(ESP_OK, err);
    return len;
}

static void slots_record_write(const uint8_t *buf, size_t len)
{
    nvs_handle_t h;
    TEST_ASSERT_EQUAL(ESP_OK, nvs_open("ota_slots", NVS_READWRITE, &h));
    TEST_ASSERT_EQUAL(ESP_OK, nvs_set_blob(h, "rec", buf, len));
    TEST_ASSERT_EQUAL(ESP_OK, nvs_commit(h));
    nvs_close(h);
}

TEST_CASE("slots: AB pair flips, survives re-init, confirms and reverts", "[slots]")
{
    slots_record_erase();
    static const esp_ota_slots_decl_t decls[] = {
        { .name = "f1",  .kind = ESP_OTA_SLOTS_AB,   .primary = "f1_0", .secondary = "f1_1", .group = "g" },
        { .name = "cfg", .kind = ESP_OTA_SLOTS_COPY, .primary = "cfg",  .secondary = "cfg_staging", .group = "g" },
    };
    TEST_ASSERT_EQUAL(ESP_OK, esp_ota_slots_init(decls, 2));
    TEST_ASSERT_EQUAL(ESP_OTA_SLOTS_AB, esp_ota_slots_get_kind("f1"));
    TEST_ASSERT_EQUAL(ESP_OTA_SLOTS_COPY, esp_ota_slots_get_kind("cfg"));
    TEST_ASSERT_EQUAL_STRING("f1_0", esp_ota_slots_get_active("f1")->label);
    TEST_ASSERT_EQUAL_STRING("f1_1", esp_ota_slots_get_staging("f1")->label);
    TEST_ASSERT_EQUAL_STRING("cfg_staging", esp_ota_slots_get_staging("cfg")->label);

    const char *only_f1[] = { "f1" };
    uint8_t idx1[] = { 1 };
    TEST_ASSERT_EQUAL(ESP_ERR_OTA_SLOTS_PARTIAL_GROUP, esp_ota_slots_commit_flip(only_f1, idx1, 1, 0xFF, 7));
    const char *both[] = { "f1", "cfg" };
    uint8_t idx[] = { 1, 0 };
    TEST_ASSERT_EQUAL(ESP_OK, esp_ota_slots_commit_flip(both, idx, 2, ESP_OTA_SLOTS_APP_SLOT_NONE, 7));
    TEST_ASSERT_EQUAL_STRING("f1_1", esp_ota_slots_get_active("f1")->label);
    esp_ota_slots_state_t st;
    uint32_t cid;
    TEST_ASSERT_EQUAL(ESP_OK, esp_ota_slots_get_state(&st, &cid, NULL));
    TEST_ASSERT_EQUAL(ESP_OTA_SLOTS_ACTIVATING, st);   /* the activation did not finish yet */
    TEST_ASSERT_EQUAL(7, cid);

    /* power lost inside the activation: the next init() puts the previous slots back */
    TEST_ASSERT_EQUAL(ESP_OK, esp_ota_slots_init(decls, 2));
    TEST_ASSERT_EQUAL_STRING("f1_0", esp_ota_slots_get_active("f1")->label);
    TEST_ASSERT_EQUAL(ESP_OK, esp_ota_slots_get_state(&st, NULL, NULL));
    TEST_ASSERT_EQUAL(ESP_OTA_SLOTS_CONFIRMED, st);

    /* a finished activation survives a re-init (reboot) and waits for a verdict */
    TEST_ASSERT_EQUAL(ESP_OK, esp_ota_slots_commit_flip(both, idx, 2, ESP_OTA_SLOTS_APP_SLOT_NONE, 7));
    TEST_ASSERT_EQUAL(ESP_OK, esp_ota_slots_activation_done());
    TEST_ASSERT_EQUAL(ESP_OK, esp_ota_slots_init(decls, 2));
    TEST_ASSERT_EQUAL_STRING("f1_1", esp_ota_slots_get_active("f1")->label);
    TEST_ASSERT_EQUAL(ESP_OK, esp_ota_slots_get_state(&st, NULL, NULL));
    TEST_ASSERT_EQUAL(ESP_OTA_SLOTS_PENDING, st);
    TEST_ASSERT_EQUAL(ESP_OK, esp_ota_slots_revert());
    TEST_ASSERT_EQUAL_STRING("f1_0", esp_ota_slots_get_active("f1")->label);

    TEST_ASSERT_EQUAL(ESP_OK, esp_ota_slots_commit_flip(both, idx, 2, ESP_OTA_SLOTS_APP_SLOT_NONE, 8));
    TEST_ASSERT_EQUAL(ESP_OK, esp_ota_slots_activation_done());
    TEST_ASSERT_EQUAL(ESP_OK, esp_ota_slots_confirm());
    TEST_ASSERT_EQUAL(ESP_ERR_OTA_SLOTS_STATE, esp_ota_slots_revert());
    TEST_ASSERT_EQUAL(ESP_OK, esp_ota_slots_init(decls, 2));
    TEST_ASSERT_EQUAL_STRING("f1_1", esp_ota_slots_get_active("f1")->label);

    /* a damaged record fails init(), and leaves the component unusable until it is erased */
    slots_record_damage();
    TEST_ASSERT_EQUAL(ESP_ERR_OTA_SLOTS_RECORD_FOREIGN, esp_ota_slots_init(decls, 2));
    TEST_ASSERT_NULL(esp_ota_slots_get_active("f1"));
    TEST_ASSERT_EQUAL(ESP_ERR_OTA_SLOTS_STATE, esp_ota_slots_commit_flip(both, idx, 2, 0xFF, 9));

    /* erasing is the way back, and every pair restarts at index 0 */
    TEST_ASSERT_EQUAL(ESP_OK, esp_ota_slots_erase_record());
    TEST_ASSERT_EQUAL(ESP_OK, esp_ota_slots_init(decls, 2));
    TEST_ASSERT_EQUAL_STRING("f1_0", esp_ota_slots_get_active("f1")->label);
    TEST_ASSERT_EQUAL(ESP_ERR_OTA_SLOTS_STATE, esp_ota_slots_erase_record());
    TEST_ASSERT_EQUAL(ESP_OK, esp_ota_slots_commit_flip(both, idx, 2, 0xFF, 9));
    TEST_ASSERT_EQUAL(ESP_OK, esp_ota_slots_activation_done());

    /* with the record gone it is a first boot, not a damaged one */
    slots_record_erase();
    TEST_ASSERT_EQUAL(ESP_OK, esp_ota_slots_init(decls, 2));
    TEST_ASSERT_EQUAL_STRING("f1_0", esp_ota_slots_get_active("f1")->label);
}

TEST_CASE("slots: one pair reverts and the others stay live", "[slots]")
{
    slots_record_erase();
    /* no group this time: each pair stands on its own */
    static const esp_ota_slots_decl_t decls[] = {
        { .name = "f1",  .kind = ESP_OTA_SLOTS_AB, .primary = "f1_0", .secondary = "f1_1" },
        { .name = "cfg", .kind = ESP_OTA_SLOTS_AB, .primary = "cfg",  .secondary = "cfg_staging" },
    };
    TEST_ASSERT_EQUAL(ESP_OK, esp_ota_slots_init(decls, 2));
    const char *both[] = { "f1", "cfg" };
    uint8_t idx[] = { 1, 1 };
    TEST_ASSERT_EQUAL(ESP_OK, esp_ota_slots_commit_flip(both, idx, 2, ESP_OTA_SLOTS_APP_SLOT_NONE, 11));
    TEST_ASSERT_EQUAL(ESP_OK, esp_ota_slots_activation_done());
    TEST_ASSERT_EQUAL_STRING("f1_1", esp_ota_slots_get_active("f1")->label);
    TEST_ASSERT_EQUAL_STRING("cfg_staging", esp_ota_slots_get_active("cfg")->label);

    /* only f1 goes back */
    TEST_ASSERT_EQUAL(ESP_OK, esp_ota_slots_revert_group("f1"));
    TEST_ASSERT_EQUAL_STRING("f1_0", esp_ota_slots_get_active("f1")->label);
    TEST_ASSERT_EQUAL_STRING("cfg_staging", esp_ota_slots_get_active("cfg")->label);
    esp_ota_slots_state_t st;
    TEST_ASSERT_EQUAL(ESP_OK, esp_ota_slots_get_state(&st, NULL, NULL));
    TEST_ASSERT_EQUAL(ESP_OTA_SLOTS_CONFIRMED, st);

    /* the kept index is the new starting point, and a reboot changes nothing */
    TEST_ASSERT_EQUAL(ESP_OK, esp_ota_slots_init(decls, 2));
    TEST_ASSERT_EQUAL_STRING("f1_0", esp_ota_slots_get_active("f1")->label);
    TEST_ASSERT_EQUAL_STRING("cfg_staging", esp_ota_slots_get_active("cfg")->label);

    TEST_ASSERT_EQUAL(ESP_ERR_OTA_SLOTS_STATE, esp_ota_slots_revert_group("cfg"));   /* nothing pending */
    TEST_ASSERT_EQUAL(ESP_ERR_OTA_SLOTS_NOT_FOUND, esp_ota_slots_revert_group("nope"));
    slots_record_erase();
}

TEST_CASE("slots: declarations are complete or refused", "[slots]")
{
    /* a single pair may name its partition */
    static const esp_ota_slots_decl_t single[] = {
        { .name = "blob", .kind = ESP_OTA_SLOTS_SINGLE, .primary = "blob" },
    };
    TEST_ASSERT_EQUAL(ESP_OK, esp_ota_slots_init(single, 1));
    TEST_ASSERT_EQUAL(ESP_OTA_SLOTS_SINGLE, esp_ota_slots_get_kind("blob"));
    TEST_ASSERT_EQUAL_STRING("blob", esp_ota_slots_get_staging("blob")->label);
    TEST_ASSERT_EQUAL_STRING("blob", esp_ota_slots_get_active("blob")->label);

    /* a single pair cannot join a group */
    static const esp_ota_slots_decl_t grouped[] = {
        { .name = "blob", .kind = ESP_OTA_SLOTS_SINGLE, .primary = "blob", .group = "g" },
    };
    TEST_ASSERT_EQUAL(ESP_ERR_OTA_SLOTS_NOT_POWERSAFE, esp_ota_slots_init(grouped, 1));

    /* a declaration without a kind is refused */
    static const esp_ota_slots_decl_t no_kind[] = { { .name = "f1", .primary = "f1_0", .secondary = "f1_1" } };
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, esp_ota_slots_init(no_kind, 1));

    /* naming one partition of a pair without the other is refused */
    static const esp_ota_slots_decl_t half[] = { { .name = "f1", .kind = ESP_OTA_SLOTS_AB, .primary = "f1_0" } };
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, esp_ota_slots_init(half, 1));
    static const esp_ota_slots_decl_t half2[] = { { .name = "f1", .kind = ESP_OTA_SLOTS_AB, .secondary = "f1_1" } };
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, esp_ota_slots_init(half2, 1));

    /* a single pair must not name a second partition */
    static const esp_ota_slots_decl_t extra[] = {
        { .name = "blob", .kind = ESP_OTA_SLOTS_SINGLE, .primary = "blob", .secondary = "f1_0" },
    };
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, esp_ota_slots_init(extra, 1));

    /* a label that is not in the partition table */
    static const esp_ota_slots_decl_t missing[] = {
        { .name = "f1", .kind = ESP_OTA_SLOTS_AB, .primary = "f1_0", .secondary = "nope" },
    };
    TEST_ASSERT_EQUAL(ESP_ERR_OTA_SLOTS_NOT_FOUND, esp_ota_slots_init(missing, 1));

    /* the labels are free: any partition can be any slot */
    static const esp_ota_slots_decl_t swapped[] = {
        { .name = "data", .kind = ESP_OTA_SLOTS_AB, .primary = "cfg", .secondary = "blob" },
    };
    TEST_ASSERT_EQUAL(ESP_OK, esp_ota_slots_init(swapped, 1));
    TEST_ASSERT_EQUAL_STRING("cfg", esp_ota_slots_get_active("data")->label);
    TEST_ASSERT_EQUAL_STRING("blob", esp_ota_slots_get_staging("data")->label);
}

TEST_CASE("slots: a pair that names no partition derives its labels", "[slots]")
{
    slots_record_erase();                             /* an earlier case left f1 flipped */
    /* AB takes name_0 and name_1, COPY takes name and name_staging, SINGLE takes name */
    static const esp_ota_slots_decl_t derived[] = {
        { .name = "f1",   .kind = ESP_OTA_SLOTS_AB },
        { .name = "cfg",  .kind = ESP_OTA_SLOTS_COPY },
        { .name = "blob", .kind = ESP_OTA_SLOTS_SINGLE },
    };
    TEST_ASSERT_EQUAL(ESP_OK, esp_ota_slots_init(derived, 3));
    TEST_ASSERT_EQUAL_STRING("f1_0", esp_ota_slots_get_active("f1")->label);
    TEST_ASSERT_EQUAL_STRING("f1_1", esp_ota_slots_get_staging("f1")->label);
    TEST_ASSERT_EQUAL_STRING("cfg", esp_ota_slots_get_active("cfg")->label);
    TEST_ASSERT_EQUAL_STRING("cfg_staging", esp_ota_slots_get_staging("cfg")->label);
    TEST_ASSERT_EQUAL_STRING("blob", esp_ota_slots_get_active("blob")->label);
    TEST_ASSERT_EQUAL_STRING("blob", esp_ota_slots_get_staging("blob")->label);

    /* a derived label that no partition carries */
    static const esp_ota_slots_decl_t nothing[] = { { .name = "zz", .kind = ESP_OTA_SLOTS_AB } };
    TEST_ASSERT_EQUAL(ESP_ERR_OTA_SLOTS_NOT_FOUND, esp_ota_slots_init(nothing, 1));

    /* a name too long for the derived label, which a named pair would accept */
    static const esp_ota_slots_decl_t too_long[] = { { .name = "configuration", .kind = ESP_OTA_SLOTS_COPY } };
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, esp_ota_slots_init(too_long, 1));
}

/*
 * Every way the record can be unusable has its own code, and each one fails init() instead of
 * falling back to index 0. A guessed index could erase live data, so the component stays
 * uninitialized until the record is erased.
 */
TEST_CASE("slots: a record that cannot be trusted fails init with its own code", "[slots]")
{
    slots_record_erase();
    static const esp_ota_slots_decl_t decls[] = {
        { .name = "f1", .kind = ESP_OTA_SLOTS_AB, .primary = "f1_0", .secondary = "f1_1" },
    };
    /* a first boot has no record, which is not a failure */
    TEST_ASSERT_EQUAL(ESP_OK, esp_ota_slots_init(decls, 1));
    const char *names[] = { "f1" };
    uint8_t idx[] = { 1 };
    TEST_ASSERT_EQUAL(ESP_OK, esp_ota_slots_commit_flip(names, idx, 1, ESP_OTA_SLOTS_APP_SLOT_NONE, 5));
    TEST_ASSERT_EQUAL(ESP_OK, esp_ota_slots_activation_done());
    TEST_ASSERT_EQUAL(ESP_OK, esp_ota_slots_confirm());
    TEST_ASSERT_EQUAL_STRING("f1_1", esp_ota_slots_get_active("f1")->label);

    uint8_t good[256];
    uint8_t bad[256];
    size_t len = slots_record_read(good, sizeof(good));
    TEST_ASSERT_GREATER_THAN(16, len);

    /* a blob of another length was written by something else */
    slots_record_damage();
    TEST_ASSERT_EQUAL(ESP_ERR_OTA_SLOTS_RECORD_FOREIGN, esp_ota_slots_init(decls, 1));
    TEST_ASSERT_NULL(esp_ota_slots_get_active("f1"));                      /* not initialized */
    TEST_ASSERT_EQUAL(ESP_ERR_OTA_SLOTS_STATE, esp_ota_slots_commit_flip(names, idx, 1, 0xFF, 6));

    /* the right length, but not this component's magic value */
    memcpy(bad, good, len);
    bad[REC_OFF_MAGIC] ^= 0xff;
    slots_record_write(bad, len);
    TEST_ASSERT_EQUAL(ESP_ERR_OTA_SLOTS_RECORD_FOREIGN, esp_ota_slots_init(decls, 1));

    /* a record of a layout version this build does not write */
    memcpy(bad, good, len);
    bad[REC_OFF_VERSION] = 0xfe;
    slots_record_write(bad, len);
    TEST_ASSERT_EQUAL(ESP_ERR_OTA_SLOTS_RECORD_VERSION, esp_ota_slots_init(decls, 1));

    /* this component's record, but the CRC no longer matches the body */
    memcpy(bad, good, len);
    bad[len - 1] ^= 0x01;
    slots_record_write(bad, len);
    TEST_ASSERT_EQUAL(ESP_ERR_OTA_SLOTS_RECORD_CORRUPT, esp_ota_slots_init(decls, 1));

    /* a CRC that matches, but a state or an index this build never writes */
    memcpy(bad, good, len);
    bad[REC_OFF_STATE] = 7;
    slots_record_reseal(bad, len);
    slots_record_write(bad, len);
    TEST_ASSERT_EQUAL(ESP_ERR_OTA_SLOTS_RECORD_CORRUPT, esp_ota_slots_init(decls, 1));
    memcpy(bad, good, len);
    bad[REC_OFF_ENTRY0_ACTIVE] = 5;
    slots_record_reseal(bad, len);
    slots_record_write(bad, len);
    TEST_ASSERT_EQUAL(ESP_ERR_OTA_SLOTS_RECORD_CORRUPT, esp_ota_slots_init(decls, 1));
    memcpy(bad, good, len);
    slots_record_reseal(bad, len);
    slots_record_write(bad, len);
    TEST_ASSERT_EQUAL(ESP_OK, esp_ota_slots_init(decls, 1));                /* the offsets are right */
    slots_record_damage();
    TEST_ASSERT_EQUAL(ESP_ERR_OTA_SLOTS_RECORD_FOREIGN, esp_ota_slots_init(decls, 1));

    /* erasing is the way back, and it costs the knowledge of which slot was live */
    TEST_ASSERT_EQUAL(ESP_OK, esp_ota_slots_erase_record());
    TEST_ASSERT_EQUAL(ESP_OK, esp_ota_slots_erase_record());               /* nothing left to erase */
    TEST_ASSERT_EQUAL(ESP_OK, esp_ota_slots_init(decls, 1));
    TEST_ASSERT_EQUAL_STRING("f1_0", esp_ota_slots_get_active("f1")->label);
    TEST_ASSERT_EQUAL(ESP_OK, esp_ota_slots_commit_flip(names, idx, 1, ESP_OTA_SLOTS_APP_SLOT_NONE, 7));

    /* a good record is never thrown away by accident */
    TEST_ASSERT_EQUAL(ESP_ERR_OTA_SLOTS_STATE, esp_ota_slots_erase_record());
}

TEST_CASE("slots: a pending flip for an app slot that does not run is undone at init", "[slots]")
{
    /* the bootloader rolled the app back: the data that came with it goes back too */
    test_reset_state();
    slots_record_erase();
    static const esp_ota_slots_decl_t decls[] = {
        { .name = "f1", .kind = ESP_OTA_SLOTS_AB, .primary = "f1_0", .secondary = "f1_1" },
    };
    TEST_ASSERT_EQUAL(ESP_OK, esp_ota_slots_init(decls, 1));
    const char *names[] = { "f1" };
    const uint8_t idx[] = { 1 };
    TEST_ASSERT_EQUAL(ESP_OK, esp_ota_slots_commit_flip(names, idx, 1, 1, 7));   /* the test app runs from factory */
    TEST_ASSERT_EQUAL(ESP_OK, esp_ota_slots_activation_done());
    TEST_ASSERT_EQUAL_STRING("f1_1", esp_ota_slots_get_active("f1")->label);
    TEST_ASSERT_EQUAL(ESP_OK, esp_ota_slots_init(decls, 1));                     /* the next boot */
    TEST_ASSERT_EQUAL_STRING("f1_0", esp_ota_slots_get_active("f1")->label);
    esp_ota_slots_state_t st;
    uint32_t campaign = 1;
    TEST_ASSERT_EQUAL(ESP_OK, esp_ota_slots_get_state(&st, &campaign, NULL));
    TEST_ASSERT_EQUAL(ESP_OTA_SLOTS_CONFIRMED, st);
    TEST_ASSERT_EQUAL(0, campaign);
    /* an app slot outside the OTA range is refused */
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, esp_ota_slots_commit_flip(names, idx, 1, 16, 8));
    slots_record_erase();
}

TEST_CASE("slots: pairs that share a partition are refused", "[slots]")
{
    static const esp_ota_slots_decl_t shared[] = {
        { .name = "f1",  .kind = ESP_OTA_SLOTS_AB,     .primary = "f1_0", .secondary = "f1_1" },
        { .name = "one", .kind = ESP_OTA_SLOTS_SINGLE, .primary = "f1_1" },
    };
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, esp_ota_slots_init(shared, 2));
}

TEST_CASE("slots: no confirm while activating, no new flip while pending", "[slots]")
{
    slots_record_erase();
    static const esp_ota_slots_decl_t decls[] = {
        { .name = "f1", .kind = ESP_OTA_SLOTS_AB, .primary = "f1_0", .secondary = "f1_1" },
    };
    TEST_ASSERT_EQUAL(ESP_OK, esp_ota_slots_init(decls, 1));
    const char *names[] = { "f1" };
    uint8_t idx[] = { 1 };
    /* an app slot that is no OTA slot would be stored, and the next init would refuse the record */
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, esp_ota_slots_commit_flip(names, idx, 1, 16, 1));
    TEST_ASSERT_EQUAL(ESP_OK, esp_ota_slots_commit_flip(names, idx, 1, ESP_OTA_SLOTS_APP_SLOT_NONE, 1));
    TEST_ASSERT_EQUAL(ESP_ERR_OTA_SLOTS_STATE, esp_ota_slots_confirm());       /* unfinished activation */
    TEST_ASSERT_EQUAL(ESP_OK, esp_ota_slots_activation_done());
    uint8_t back[] = { 0 };
    /* a second flip would overwrite the indices the pending release goes back to */
    TEST_ASSERT_EQUAL(ESP_ERR_OTA_SLOTS_STATE, esp_ota_slots_commit_flip(names, back, 1, 0xFF, 2));
    TEST_ASSERT_EQUAL(ESP_OK, esp_ota_slots_confirm());
    TEST_ASSERT_EQUAL(ESP_OK, esp_ota_slots_confirm());                         /* nothing pending: no-op */
    TEST_ASSERT_EQUAL_STRING("f1_1", esp_ota_slots_get_active("f1")->label);
    slots_record_erase();
}

/* ---------- driven by the update engine ---------- */

static const esp_suit_ota_span_t s_blob_cid[2] = { ESP_SUIT_OTA_SPAN("host"), ESP_SUIT_OTA_SPAN("blob") };

static esp_err_t run_slots(const char *slots_name, esp_suit_ota_handle_t *out)
{
    static esp_suit_ota_map_entry_t map[1];
    map[0] = (esp_suit_ota_map_entry_t) {
        .id = { s_blob_cid, 2 }, .verify = ESP_SUIT_VERIFY_DIGEST, .slots = slots_name,
    };
    esp_suit_ota_config_t cfg = g_cfg;
    cfg.map = map;
    cfg.map_len = 1;
    cfg.slots_ops = esp_suit_ota_slots_ops();
    const suit_cvec_t *v = cvec_find("sequence_10");
    return run_campaign_keep(&cfg, cvec_data(v), v->len, 64, (v->flags & CVEC_TRANSPORT) != 0, out);
}

static void erase(const char *label)
{
    const esp_partition_t *p = esp_partition_find_first(ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_ANY, label);
    TEST_ASSERT_NOT_NULL(p);
    TEST_ASSERT_EQUAL(ESP_OK, esp_partition_erase_range(p, 0, p->size));
}

TEST_CASE("slots engine: an AB pair is written to its spare slot and flipped at activation", "[slots]")
{
    test_reset_state();
    slots_record_erase();
    erase("f1_0");
    erase("f1_1");
    static const esp_ota_slots_decl_t decls[] = {
        { .name = "f1", .kind = ESP_OTA_SLOTS_AB, .primary = "f1_0", .secondary = "f1_1" },
    };
    TEST_ASSERT_EQUAL(ESP_OK, esp_ota_slots_init(decls, 1));
    esp_suit_ota_handle_t h;
    TEST_ASSERT_EQUAL(ESP_SUIT_OTA_READY, run_slots("f1", &h));
    TEST_ASSERT_EQUAL_STRING("f1_0", esp_ota_slots_get_active("f1")->label);   /* nothing moves before activate */
    bool restart = true;
    TEST_ASSERT_EQUAL(ESP_OK, esp_suit_ota_activate(h, &restart));
    TEST_ASSERT_FALSE(restart);
    esp_suit_ota_end(h);
    TEST_ASSERT_EQUAL_STRING("f1_1", esp_ota_slots_get_active("f1")->label);
    esp_ota_slots_state_t st;
    uint32_t campaign;
    TEST_ASSERT_EQUAL(ESP_OK, esp_ota_slots_get_state(&st, &campaign, NULL));
    TEST_ASSERT_EQUAL(ESP_OTA_SLOTS_PENDING, st);
    TEST_ASSERT_EQUAL(10, campaign);                     /* the sequence number of the release */

    /* the release waits for a verdict: no new campaign until then */
    TEST_ASSERT_EQUAL(ESP_ERR_SUIT_OTA_STATE, run_slots("f1", NULL));
    esp_suit_ota_info_t info;
    TEST_ASSERT_EQUAL(ESP_ERR_NOT_FOUND, esp_suit_ota_get_installed_info(&info));   /* not before the verdict */
    TEST_ASSERT_EQUAL(ESP_OK, esp_ota_slots_confirm());
    TEST_ASSERT_EQUAL(ESP_OK, esp_suit_ota_get_installed_info(&info));             /* kept: recorded */
    TEST_ASSERT_EQUAL(10, info.sequence_number);
    /* the live slot holds the image now */
    TEST_ASSERT_EQUAL(ESP_ERR_SUIT_OTA_UP_TO_DATE, run_slots("f1", NULL));
    slots_record_erase();
}

TEST_CASE("slots engine: a revert after activation goes back to the previous slot", "[slots]")
{
    test_reset_state();
    slots_record_erase();
    erase("f1_0");
    erase("f1_1");
    static const esp_ota_slots_decl_t decls[] = {
        { .name = "f1", .kind = ESP_OTA_SLOTS_AB, .primary = "f1_0", .secondary = "f1_1" },
    };
    TEST_ASSERT_EQUAL(ESP_OK, esp_ota_slots_init(decls, 1));
    esp_suit_ota_handle_t h;
    TEST_ASSERT_EQUAL(ESP_SUIT_OTA_READY, run_slots("f1", &h));
    TEST_ASSERT_EQUAL(ESP_OK, esp_suit_ota_activate(h, NULL));
    esp_suit_ota_end(h);
    esp_suit_ota_info_t info;
    TEST_ASSERT_EQUAL(ESP_ERR_NOT_FOUND, esp_suit_ota_get_installed_info(&info));   /* waits for the verdict */
    TEST_ASSERT_EQUAL(ESP_OK, esp_ota_slots_revert());
    TEST_ASSERT_EQUAL_STRING("f1_0", esp_ota_slots_get_active("f1")->label);
    uint32_t campaign = 1;
    TEST_ASSERT_EQUAL(ESP_OK, esp_ota_slots_get_state(NULL, &campaign, NULL));
    TEST_ASSERT_EQUAL(0, campaign);                      /* the campaign did not stay */
    /* the next campaign drops the reverted release, so nothing describes data that is not live */
    TEST_ASSERT_EQUAL(ESP_SUIT_OTA_READY, run_slots("f1", &h));
    esp_suit_ota_end(h);
    TEST_ASSERT_EQUAL(ESP_ERR_NOT_FOUND, esp_suit_ota_get_installed_info(&info));
    uint64_t floor = 0;
    TEST_ASSERT_EQUAL(ESP_OK, suit_persist_sequence_floor(&floor));
    TEST_ASSERT_EQUAL(CONFIG_ESP_SUIT_OTA_INITIAL_SEQ, floor);
    slots_record_erase();
}

TEST_CASE("slots engine: a release that moves part of a group is refused before any write", "[slots]")
{
    test_reset_state();
    slots_record_erase();
    erase("f1_1");
    static const esp_ota_slots_decl_t decls[] = {
        { .name = "f1",  .kind = ESP_OTA_SLOTS_AB,   .primary = "f1_0", .secondary = "f1_1", .group = "g" },
        { .name = "cfg", .kind = ESP_OTA_SLOTS_COPY, .primary = "cfg",  .secondary = "cfg_staging", .group = "g" },
    };
    TEST_ASSERT_EQUAL(ESP_OK, esp_ota_slots_init(decls, 2));
    TEST_ASSERT_EQUAL(ESP_ERR_SUIT_OTA_GROUP, run_slots("f1", NULL));
    const esp_partition_t *spare = esp_partition_find_first(ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_ANY, "f1_1");
    uint32_t word = 0;
    TEST_ASSERT_EQUAL(ESP_OK, esp_partition_read(spare, 0, &word, sizeof(word)));
    TEST_ASSERT_EQUAL_HEX32(0xFFFFFFFF, word);          /* refused before a byte was written */
    slots_record_erase();
}

TEST_CASE("slots engine: a COPY pair is staged, then copied into the live partition", "[slots]")
{
    test_reset_state();
    slots_record_erase();
    erase("cfg");
    erase("cfg_staging");
    static const esp_ota_slots_decl_t decls[] = {
        { .name = "cfg", .kind = ESP_OTA_SLOTS_COPY, .primary = "cfg", .secondary = "cfg_staging" },
    };
    TEST_ASSERT_EQUAL(ESP_OK, esp_ota_slots_init(decls, 1));
    esp_suit_ota_handle_t h;
    TEST_ASSERT_EQUAL(ESP_SUIT_OTA_READY, run_slots("cfg", &h));
    TEST_ASSERT_EQUAL(ESP_OK, esp_suit_ota_activate(h, NULL));    /* data only: copied at activation */
    esp_suit_ota_end(h);
    uint8_t live[16], staged[16];
    TEST_ASSERT_EQUAL(ESP_OK, esp_partition_read(esp_ota_slots_get_active("cfg"), 0, live, sizeof(live)));
    TEST_ASSERT_EQUAL(ESP_OK, esp_partition_read(esp_ota_slots_get_staging("cfg"), 0, staged, sizeof(staged)));
    TEST_ASSERT_EQUAL_MEMORY(staged, live, sizeof(live));
    TEST_ASSERT_EQUAL(ESP_OK, esp_ota_slots_confirm());
    slots_record_erase();
}

static esp_err_t failing_commit(void *user, const esp_suit_ota_flip_t *flips, size_t n, uint8_t app_slot,
                                uint32_t campaign_id)
{
    (void)user;
    (void)flips;
    (void)n;
    (void)app_slot;
    (void)campaign_id;
    return ESP_FAIL;
}

TEST_CASE("slots engine: a failed flip records nothing, and activate runs once", "[slots]")
{
    test_reset_state();
    slots_record_erase();
    static const esp_ota_slots_decl_t decls[] = {
        { .name = "f1", .kind = ESP_OTA_SLOTS_AB, .primary = "f1_0", .secondary = "f1_1" },
    };
    TEST_ASSERT_EQUAL(ESP_OK, esp_ota_slots_init(decls, 1));
    static esp_suit_ota_slots_ops_t ops;
    ops = *esp_suit_ota_slots_ops();
    ops.commit = failing_commit;
    static esp_suit_ota_map_entry_t map[1];
    map[0] = (esp_suit_ota_map_entry_t) {
        .id = { s_blob_cid, 2 }, .verify = ESP_SUIT_VERIFY_DIGEST, .slots = "f1",
    };
    esp_suit_ota_config_t cfg = g_cfg;
    cfg.map = map;
    cfg.map_len = 1;
    cfg.slots_ops = &ops;
    const suit_cvec_t *v = cvec_find("sequence_10");
    esp_suit_ota_handle_t h = NULL;
    TEST_ASSERT_EQUAL(ESP_SUIT_OTA_READY, run_campaign_keep(&cfg, cvec_data(v), v->len, 64, false, &h));
    TEST_ASSERT_EQUAL(ESP_ERR_SUIT_OTA_SLOTS, esp_suit_ota_activate(h, NULL));
    TEST_ASSERT_EQUAL(ESP_ERR_SUIT_OTA_STATE, esp_suit_ota_activate(h, NULL));   /* one attempt per handle */
    esp_suit_ota_end(h);
    esp_suit_ota_info_t info;
    TEST_ASSERT_EQUAL(ESP_ERR_NOT_FOUND, esp_suit_ota_get_installed_info(&info));   /* not recorded */
    TEST_ASSERT_EQUAL_STRING("f1_0", esp_ota_slots_get_active("f1")->label);
    slots_record_erase();
}

static esp_err_t failing_activated(void *user)
{
    (void)user;
    return ESP_FAIL;
}

TEST_CASE("slots engine: a failed activated() undoes the flip and records nothing", "[slots]")
{
    test_reset_state();
    slots_record_erase();
    static const esp_ota_slots_decl_t decls[] = {
        { .name = "f1", .kind = ESP_OTA_SLOTS_AB, .primary = "f1_0", .secondary = "f1_1" },
    };
    TEST_ASSERT_EQUAL(ESP_OK, esp_ota_slots_init(decls, 1));
    static esp_suit_ota_slots_ops_t ops;
    ops = *esp_suit_ota_slots_ops();
    ops.activated = failing_activated;
    static esp_suit_ota_map_entry_t map[1];
    map[0] = (esp_suit_ota_map_entry_t) {
        .id = { s_blob_cid, 2 }, .verify = ESP_SUIT_VERIFY_DIGEST, .slots = "f1",
    };
    esp_suit_ota_config_t cfg = g_cfg;
    cfg.map = map;
    cfg.map_len = 1;
    cfg.slots_ops = &ops;
    const suit_cvec_t *v = cvec_find("sequence_10");
    esp_suit_ota_handle_t h = NULL;
    TEST_ASSERT_EQUAL(ESP_SUIT_OTA_READY, run_campaign_keep(&cfg, cvec_data(v), v->len, 64, false, &h));
    TEST_ASSERT_EQUAL(ESP_ERR_SUIT_OTA_SLOTS, esp_suit_ota_activate(h, NULL));
    esp_suit_ota_end(h);
    TEST_ASSERT_EQUAL_STRING("f1_0", esp_ota_slots_get_active("f1")->label);       /* the flip is undone */
    esp_ota_slots_state_t st;
    TEST_ASSERT_EQUAL(ESP_OK, esp_ota_slots_get_state(&st, NULL, NULL));
    TEST_ASSERT_EQUAL(ESP_OTA_SLOTS_CONFIRMED, st);
    esp_suit_ota_info_t info;
    TEST_ASSERT_EQUAL(ESP_ERR_NOT_FOUND, esp_suit_ota_get_installed_info(&info));   /* not recorded */
    slots_record_erase();
}

TEST_CASE("slots engine: a release with no slots target is recorded at once", "[slots]")
{
    test_reset_state();
    slots_record_erase();
    static const esp_ota_slots_decl_t decls[] = {
        { .name = "f1", .kind = ESP_OTA_SLOTS_AB, .primary = "f1_0", .secondary = "f1_1" },
    };
    TEST_ASSERT_EQUAL(ESP_OK, esp_ota_slots_init(decls, 1));
    static esp_suit_ota_map_entry_t map[1];
    map[0] = (esp_suit_ota_map_entry_t) {
        .id = { s_blob_cid, 2 }, .verify = ESP_SUIT_VERIFY_DIGEST,
        .target_partition = esp_partition_find_first(ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_ANY, "blob"),
    };
    esp_suit_ota_config_t cfg = g_cfg;
    cfg.map = map;
    cfg.map_len = 1;
    cfg.slots_ops = esp_suit_ota_slots_ops();      /* a backend is there, but this release uses no slot */
    const suit_cvec_t *v = cvec_find("sequence_10");
    esp_suit_ota_handle_t h = NULL;
    TEST_ASSERT_EQUAL(ESP_SUIT_OTA_READY, run_campaign_keep(&cfg, cvec_data(v), v->len, 64, false, &h));
    TEST_ASSERT_EQUAL(ESP_OK, esp_suit_ota_activate(h, NULL));
    esp_suit_ota_end(h);
    esp_suit_ota_info_t info;
    TEST_ASSERT_EQUAL(ESP_OK, esp_suit_ota_get_installed_info(&info));
    TEST_ASSERT_EQUAL(10, info.sequence_number);
    slots_record_erase();
}

TEST_CASE("slots engine: no backend, an unknown name or an unusable backend is refused", "[slots]")
{
    test_reset_state();
    slots_record_erase();
    static esp_suit_ota_map_entry_t map[1];
    map[0] = (esp_suit_ota_map_entry_t) {
        .id = { s_blob_cid, 2 }, .verify = ESP_SUIT_VERIFY_DIGEST, .slots = "f1",
    };
    esp_suit_ota_config_t cfg = g_cfg;
    cfg.map = map;
    cfg.map_len = 1;
    const suit_cvec_t *v = cvec_find("sequence_10");
    TEST_ASSERT_EQUAL(ESP_ERR_SUIT_OTA_MAP, run_campaign_keep(&cfg, cvec_data(v), v->len, 64, false, NULL));

    static const esp_ota_slots_decl_t decls[] = {
        { .name = "f1", .kind = ESP_OTA_SLOTS_AB, .primary = "f1_0", .secondary = "f1_1" },
    };
    TEST_ASSERT_EQUAL(ESP_OK, esp_ota_slots_init(decls, 1));
    TEST_ASSERT_EQUAL(ESP_ERR_SUIT_OTA_MAP, run_slots("nope", NULL));

    slots_record_damage();
    TEST_ASSERT_EQUAL(ESP_ERR_OTA_SLOTS_RECORD_FOREIGN, esp_ota_slots_init(decls, 1));
    TEST_ASSERT_EQUAL(ESP_ERR_SUIT_OTA_SLOTS, run_slots("f1", NULL));
    TEST_ASSERT_EQUAL(ESP_OK, esp_ota_slots_erase_record());
}
