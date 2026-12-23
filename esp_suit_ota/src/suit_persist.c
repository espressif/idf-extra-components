/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */
/*
 * What the device keeps in NVS, namespace "esp_suit":
 *
 *   seq   u64    the anti-rollback floor: the sequence number of the last confirmed release
 *   inst  blob   the installed record: sequence number, description, component digests
 *   etag  str    the ETag of the installed manifest, sent back as If-None-Match
 *   pend  blob   an activated release that is not recorded yet: it waits for its app to be
 *                confirmed, or for its staged data copies to finish
 *
 * A release with an app, or with staged data to copy, is written to pend at activation, with
 * the copies. It moves to seq, inst and etag only once every copy is in place and, for an app,
 * once the new app runs and is valid, so the old app never runs with the new data. A copy that
 * fails keeps pend, and the next settle tries it again; a copy already in place is skipped. A rollback drops pend, so the rolled-back
 * release is not recorded as installed, its data never goes live, and the next poll fetches its
 * manifest again.
 */
#include <stdlib.h>
#include "suit_priv.h"
#include "nvs.h"
#include "nvs_flash.h"
#include "esp_ota_ops.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

static const char *TAG = SUIT_TAG;

/*
 * One lock for every change to the stored release state. settle() can run from activate(),
 * begin() and get_installed_info() in different tasks; without it two of them could run the same
 * copies at once, or one could forget a release that the other is confirming.
 */
static SemaphoreHandle_t s_lock;
static portMUX_TYPE s_lock_init = portMUX_INITIALIZER_UNLOCKED;

bool suit_persist_lock(void)
{
    if (s_lock == NULL) {
        SemaphoreHandle_t m = xSemaphoreCreateRecursiveMutex();
        if (m == NULL) {
            return false;
        }
        portENTER_CRITICAL(&s_lock_init);
        bool mine = (s_lock == NULL);
        if (mine) {
            s_lock = m;
        }
        portEXIT_CRITICAL(&s_lock_init);
        if (!mine) {
            vSemaphoreDelete(m);                /* another task created it first */
        }
    }
    return xSemaphoreTakeRecursive(s_lock, portMAX_DELAY) == pdTRUE;
}

void suit_persist_unlock(void)
{
    xSemaphoreGiveRecursive(s_lock);
}

#define NS              "esp_suit"
#define KEY_SEQUENCE    "seq"
#define KEY_INSTALLED   "inst"
#define KEY_ETAG        "etag"
#define KEY_PENDING     "pend"
#define INSTALLED_MAGIC 0x49535355u /* 'USSI' */
#define PENDING_MAGIC   0x50535355u /* 'USSP' */
#define PENDING_NO_APP  0u          /* app_address of a data-only release; no app partition sits at 0 */

typedef struct {
    uint32_t magic;
    uint32_t app_address;           /* flash address of the app partition the release boots, or PENDING_NO_APP */
    char etag[ESP_SUIT_OTA_ETAG_MAX];
    suit_installed_t inst;
    uint8_t num_copies;
    uint8_t wait_verdict;           /* data only, with a slots backend: recorded only once it is kept */
    suit_copy_t copies[SUIT_MAX_COMP];
} suit_pending_t;

/*
 * ESP_ERR_NOT_FOUND: the namespace or the key does not exist. ESP_ERR_INVALID_SIZE: the record is
 * there but its size is not this build's (damaged, or written by another layout). Any other code
 * is the NVS error itself, so the log and the caller see why the read failed.
 */
static esp_err_t read_blob(const char *key, void *out, size_t len)
{
    nvs_handle_t h;
    esp_err_t err = nvs_open(NS, NVS_READONLY, &h);
    if (err == ESP_ERR_NVS_NOT_FOUND) {
        return ESP_ERR_NOT_FOUND;
    }
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "nvs_open(%s) for %s failed: %s", NS, key, esp_err_to_name(err));
        return err;
    }
    size_t got = len;
    err = nvs_get_blob(h, key, out, &got);
    nvs_close(h);
    if (err == ESP_ERR_NVS_NOT_FOUND) {
        return ESP_ERR_NOT_FOUND;
    }
    if (err == ESP_ERR_NVS_INVALID_LENGTH || (err == ESP_OK && got != len)) {
        ESP_LOGE(TAG, "record %s has the wrong size (expected %u bytes)", key, (unsigned)len);
        return ESP_ERR_INVALID_SIZE;
    }
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "nvs_get_blob(%s) failed: %s", key, esp_err_to_name(err));
    }
    return err;
}

static esp_err_t write_blob(nvs_handle_t h, const char *key, const void *data, size_t len)
{
    esp_err_t err = nvs_set_blob(h, key, data, len);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "nvs_set_blob(%s) failed: %s", key, esp_err_to_name(err));
    }
    return err;
}

static esp_err_t erase_key(nvs_handle_t h, const char *key)
{
    esp_err_t err = nvs_erase_key(h, key);
    if (err == ESP_ERR_NVS_NOT_FOUND) {
        return ESP_OK;
    }
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "nvs_erase_key(%s) failed: %s", key, esp_err_to_name(err));
    }
    return err;
}

static esp_err_t commit(nvs_handle_t h)
{
    esp_err_t err = nvs_commit(h);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "nvs_commit failed: %s", esp_err_to_name(err));
    }
    return err;
}

static esp_err_t write_etag(nvs_handle_t h, const char *etag)
{
    if (etag == NULL || etag[0] == '\0') {
        return erase_key(h, KEY_ETAG);
    }
    esp_err_t err = nvs_set_str(h, KEY_ETAG, etag);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "nvs_set_str(%s) failed: %s", KEY_ETAG, esp_err_to_name(err));
    }
    return err;
}

/* ESP_ERR_NOT_FOUND: nothing installed; ESP_ERR_INVALID_SIZE or _STATE: damaged; else the NVS error */
esp_err_t suit_persist_installed_read(suit_installed_t *r)
{
    esp_err_t err = read_blob(KEY_INSTALLED, r, sizeof(*r));
    if (err == ESP_OK && r->magic != INSTALLED_MAGIC) {
        ESP_LOGE(TAG, "record %s is damaged (bad magic)", KEY_INSTALLED);
        err = ESP_ERR_INVALID_STATE;
    }
    if (err != ESP_OK) {
        memset(r, 0, sizeof(*r));
    }
    return err;
}

/*
 * The floor fails closed. A missing namespace, or a namespace with neither a floor nor an installed
 * record, is a device that never installed a release, and the floor is the Kconfig value. An
 * installed record without a floor means the record cannot be trusted (ESP_ERR_SUIT_OTA_SEQUENCE),
 * and an NVS error is returned as itself. Either way no release is accepted until it is fixed.
 */
esp_err_t suit_persist_sequence_floor(uint64_t *out)
{
    *out = CONFIG_ESP_SUIT_OTA_INITIAL_SEQ;
    nvs_handle_t h;
    esp_err_t err = nvs_open(NS, NVS_READONLY, &h);
    if (err == ESP_ERR_NVS_NOT_FOUND) {
        return ESP_OK;                                  /* nothing was ever installed */
    }
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "the anti-rollback floor cannot be read: nvs_open: %s", esp_err_to_name(err));
        return err;
    }
    uint64_t seq = 0;
    err = nvs_get_u64(h, KEY_SEQUENCE, &seq);
    if (err == ESP_ERR_NVS_NOT_FOUND) {
        size_t len = 0;
        esp_err_t inst = nvs_get_blob(h, KEY_INSTALLED, NULL, &len);
        nvs_close(h);
        if (inst == ESP_ERR_NVS_NOT_FOUND) {
            return ESP_OK;                              /* no release was ever confirmed */
        }
        if (inst != ESP_OK) {
            ESP_LOGE(TAG, "the installed record cannot be checked: %s", esp_err_to_name(inst));
            return inst;
        }
        ESP_LOGE(TAG, "an installed record exists but the anti-rollback floor is missing");
        return ESP_ERR_SUIT_OTA_SEQUENCE;
    }
    nvs_close(h);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "the anti-rollback floor cannot be read: %s", esp_err_to_name(err));
        return err;
    }
    if (seq > *out) {
        *out = seq;
    }
    return ESP_OK;
}

/* the floor, the record and the ETag, in that order, so a power cut never lowers the floor */
static esp_err_t write_confirmed(nvs_handle_t h, const suit_installed_t *r, const char *etag)
{
    uint64_t floor = 0;
    esp_err_t err = nvs_get_u64(h, KEY_SEQUENCE, &floor);
    if (err == ESP_ERR_NVS_NOT_FOUND || (err == ESP_OK && r->sequence_number > floor)) {
        err = nvs_set_u64(h, KEY_SEQUENCE, r->sequence_number);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "nvs_set_u64(%s) failed: %s", KEY_SEQUENCE, esp_err_to_name(err));
        }
    } else if (err != ESP_OK) {
        ESP_LOGE(TAG, "nvs_get_u64(%s) failed: %s", KEY_SEQUENCE, esp_err_to_name(err));
    }
    if (err == ESP_OK) {
        err = commit(h);
    }
    if (err == ESP_OK) {
        suit_installed_t copy = *r;
        copy.magic = INSTALLED_MAGIC;
        err = write_blob(h, KEY_INSTALLED, &copy, sizeof(copy));
    }
    if (err == ESP_OK) {
        err = write_etag(h, etag);
    }
    if (err == ESP_OK) {
        err = erase_key(h, KEY_PENDING);
    }
    if (err == ESP_OK) {
        err = commit(h);
    }
    return err;
}

static esp_err_t record_locked(const suit_installed_t *r, const char *etag, const esp_partition_t *app,
                               const suit_copy_t *copies, size_t num_copies, bool always_pending)
{
    if (num_copies > SUIT_MAX_COMP || (num_copies > 0 && copies == NULL)) {
        return ESP_ERR_INVALID_ARG;
    }
    nvs_handle_t h;
    esp_err_t err = nvs_open(NS, NVS_READWRITE, &h);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "nvs_open(%s) failed: %s", NS, esp_err_to_name(err));
        return err;
    }
    if (app == NULL && num_copies == 0 && !always_pending) {
        err = write_confirmed(h, r, etag);              /* nothing left to do: live at once */
    } else {
        suit_pending_t *p = calloc(1, sizeof(*p));
        if (p == NULL) {
            nvs_close(h);
            return ESP_ERR_NO_MEM;
        }
        p->magic = PENDING_MAGIC;
        p->app_address = app != NULL ? app->address : PENDING_NO_APP;
        if (etag != NULL) {
            strlcpy(p->etag, etag, sizeof(p->etag));
        }
        p->inst = *r;
        p->inst.magic = INSTALLED_MAGIC;
        p->num_copies = (uint8_t)num_copies;
        p->wait_verdict = (always_pending && app == NULL);
        if (num_copies > 0) {
            memcpy(p->copies, copies, num_copies * sizeof(*copies));
        }
        err = write_blob(h, KEY_PENDING, p, sizeof(*p));
        free(p);
        if (err == ESP_OK) {
            err = commit(h);
        }
    }
    nvs_close(h);
    return err;
}

/* clear_etag: also forget the ETag, so the next poll fetches the manifest instead of a 304 */
static esp_err_t forget_pending(bool clear_etag)
{
    nvs_handle_t h;
    esp_err_t err = nvs_open(NS, NVS_READWRITE, &h);
    if (err == ESP_ERR_NVS_NOT_FOUND) {
        return ESP_OK;
    }
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "nvs_open(%s) failed: %s", NS, esp_err_to_name(err));
        return err;
    }
    err = erase_key(h, KEY_PENDING);
    if (err == ESP_OK && clear_etag) {
        err = erase_key(h, KEY_ETAG);
    }
    if (err == ESP_OK) {
        err = commit(h);
    }
    nvs_close(h);
    return err;
}

esp_err_t suit_persist_record(const suit_installed_t *r, const char *etag, const esp_partition_t *app,
                              const suit_copy_t *copies, size_t num_copies)
{
    if (!suit_persist_lock()) {
        return ESP_ERR_NO_MEM;
    }
    esp_err_t err = record_locked(r, etag, app, copies, num_copies, false);
    suit_persist_unlock();
    return err;
}

esp_err_t suit_persist_record_pending(const suit_installed_t *r, const char *etag, const esp_partition_t *app,
                                      const suit_copy_t *copies, size_t num_copies)
{
    if (!suit_persist_lock()) {
        return ESP_ERR_NO_MEM;
    }
    esp_err_t err = record_locked(r, etag, app, copies, num_copies, true);
    suit_persist_unlock();
    return err;
}

/*
 * An app release activated since this boot. A rollback needs a restart, which clears this, so while
 * it is set a pending app that is neither running nor the boot partition is waiting for the boot
 * switch (a sink's app, which the application selects) or the restart: not rolled back.
 */
static bool s_activated_this_boot;

void suit_persist_mark_activated(void)
{
    s_activated_this_boot = true;
}

esp_err_t suit_persist_drop_pending(void)
{
    if (!suit_persist_lock()) {
        return ESP_ERR_NO_MEM;
    }
    s_activated_this_boot = false;
    esp_err_t err = forget_pending(false);
    suit_persist_unlock();
    return err;
}

static esp_err_t digest_of_partition(const esp_partition_t *part, size_t len, uint8_t out[SUIT_DIGEST_LEN])
{
    uint8_t *buf = malloc(4096);
    if (buf == NULL) {
        return ESP_ERR_NO_MEM;
    }
    suit_hash_t hash = { 0 };
    esp_err_t err = suit_hash_start(&hash);
    for (size_t off = 0; err == ESP_OK && off < len; off += 4096) {
        size_t n = len - off < 4096 ? len - off : 4096;
        err = esp_partition_read(part, off, buf, n);
        if (err == ESP_OK) {
            err = suit_hash_update(&hash, buf, n);
        }
    }
    if (err == ESP_OK) {
        err = suit_hash_finish(&hash, out);
    } else {
        suit_hash_abort(&hash);
    }
    free(buf);
    return err;
}

/*
 * Copy the staged data of a confirmed release into place. A copy whose live partition already
 * holds the image is skipped, so a power cut during this step is repaired on the next settle.
 */
static esp_err_t run_copies(const suit_pending_t *p)
{
    if (p->num_copies > SUIT_MAX_COMP) {
        return ESP_ERR_INVALID_STATE;
    }
    for (size_t i = 0; i < p->num_copies; i++) {
        const suit_copy_t *c = &p->copies[i];
        const esp_partition_t *src = esp_partition_find_first(ESP_PARTITION_TYPE_ANY, ESP_PARTITION_SUBTYPE_ANY, c->src);
        const esp_partition_t *dst = esp_partition_find_first(ESP_PARTITION_TYPE_ANY, ESP_PARTITION_SUBTYPE_ANY, c->dst);
        if (src == NULL || dst == NULL || src == dst || c->len > src->size || c->len > dst->size) {
            ESP_LOGE(TAG, "pending copy %.16s -> %.16s is not valid", c->src, c->dst);
            return ESP_ERR_SUIT_OTA_MAP;
        }
        uint8_t d[SUIT_DIGEST_LEN];
        esp_err_t err = digest_of_partition(dst, c->len, d);
        if (err == ESP_OK && memcmp(d, c->digest, SUIT_DIGEST_LEN) == 0 &&
                (c->len > 0 || suit_part_empty_image_in_place(dst))) {
            continue;                                    /* already in place */
        }
        err = digest_of_partition(src, c->len, d);
        if (err != ESP_OK || memcmp(d, c->digest, SUIT_DIGEST_LEN) != 0) {
            ESP_LOGE(TAG, "staged image in %s does not match the release", src->label);
            return ESP_ERR_SUIT_OTA_DIGEST;
        }
        ESP_LOGI(TAG, "copying %s to %s", src->label, dst->label);
        err = suit_sink_copy_partition(dst, src, c->len);
        if (err == ESP_OK) {
            err = digest_of_partition(dst, c->len, d);
        }
        if (err != ESP_OK || memcmp(d, c->digest, SUIT_DIGEST_LEN) != 0) {
            ESP_LOGE(TAG, "copy to %s failed verification", dst->label);
            return err != ESP_OK ? err : ESP_ERR_SUIT_OTA_DIGEST;
        }
    }
    return ESP_OK;
}

/* verdict: 0 unknown, 1 kept, -1 reverted; it matters only to a release that waits for one */
static esp_err_t settle_locked(bool *copy_failed, bool data_only, int verdict)
{
    if (copy_failed != NULL) {
        *copy_failed = false;
    }
    suit_pending_t *p = calloc(1, sizeof(*p));
    if (p == NULL) {
        return ESP_ERR_NO_MEM;
    }
    esp_err_t err = read_blob(KEY_PENDING, p, sizeof(*p));
    if (err == ESP_OK && p->magic != PENDING_MAGIC) {
        ESP_LOGE(TAG, "record %s is damaged (bad magic)", KEY_PENDING);
        err = ESP_ERR_INVALID_STATE;
    }
    if (err == ESP_ERR_NOT_FOUND) {
        free(p);
        return ESP_OK;                                   /* nothing is pending */
    }
    if (err == ESP_ERR_INVALID_SIZE || err == ESP_ERR_INVALID_STATE) {
        /*
         * The record is there but cannot be trusted, and waiting does not repair it. Its sequence
         * number is unknown, so the floor stays where it is. Forget the record and the ETag, so the
         * next poll fetches the manifest again and the device checks it from the start.
         */
        free(p);
        ESP_LOGE(TAG, "the pending release record is damaged, so it is dropped");
        return forget_pending(true);
    }
    if (err != ESP_OK) {
        /* the record may be fine but cannot be read now: fail closed, try again later */
        free(p);
        ESP_LOGE(TAG, "the pending release cannot be read: %s", esp_err_to_name(err));
        return err;
    }

    bool no_app = (p->app_address == PENDING_NO_APP);
    if (data_only && !no_app) {
        free(p);
        return ESP_OK;                                   /* a release with an app waits for its verdict */
    }
    if (p->wait_verdict && verdict < 0) {
        /* the application reverted the slots: the data went back, so the release is forgotten */
        free(p);
        err = forget_pending(true);
        if (err == ESP_OK) {
            ESP_LOGW(TAG, "the slots of the pending release were reverted, so it is not recorded");
        }
        return err;
    }
    bool keep;                                           /* the release goes live */
    if (no_app) {
        keep = true;                                     /* data only: no verdict to wait for */
    } else {
        const esp_partition_t *running = esp_ota_get_running_partition();
        esp_ota_img_states_t st = ESP_OTA_IMG_UNDEFINED;
        keep = running != NULL && running->address == p->app_address;
        if (keep) {
            esp_err_t serr = esp_ota_get_state_partition(running, &st);
            if (serr == ESP_OK && st == ESP_OTA_IMG_PENDING_VERIFY) {
                free(p);
                return ESP_OK;                           /* the new app has not decided yet */
            }
            if (serr != ESP_OK && serr != ESP_ERR_NOT_FOUND && serr != ESP_ERR_NOT_SUPPORTED) {
                /* no rollback state (NOT_FOUND, NOT_SUPPORTED) means confirmed; a read error proves nothing */
                ESP_LOGE(TAG, "the state of the new app cannot be read: %s", esp_err_to_name(serr));
                free(p);
                return serr;
            }
        }
        const esp_partition_t *boot = esp_ota_get_boot_partition();
        if (!keep && ((boot != NULL && boot->address == p->app_address) || s_activated_this_boot)) {
            /* activated, but the device has not switched to or restarted into the new app yet */
            free(p);
            return ESP_ERR_SUIT_OTA_STATE;
        }
    }
    if (keep) {
        err = run_copies(p);
        if (err != ESP_OK) {
            /* keep the release pending: the next settle tries the copies again */
            ESP_LOGE(TAG, "release %llu: data copy failed, kept for a retry: %s",
                     (unsigned long long)p->inst.sequence_number, esp_err_to_name(err));
            if (copy_failed != NULL) {
                *copy_failed = true;
            }
            free(p);
            return err;
        }
        if (p->wait_verdict && verdict == 0) {
            free(p);
            return ESP_OK;                               /* copied; recorded once the slots are kept */
        }
        nvs_handle_t h;
        err = nvs_open(NS, NVS_READWRITE, &h);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "nvs_open(%s) failed: %s", NS, esp_err_to_name(err));
        } else {
            /* every copy is in place, and the new app (if any) runs and nothing rolls it back */
            err = write_confirmed(h, &p->inst, p->etag);
            nvs_close(h);
        }
        if (err == ESP_OK) {
            ESP_LOGI(TAG, "release %llu confirmed and recorded", (unsigned long long)p->inst.sequence_number);
        }
    } else {
        /*
         * The device does not run the app the release installed, so the bootloader or the app
         * rolled back. Forget the release, its copies and the ETag, so the next poll fetches the
         * manifest again instead of being told 304. The live data was never touched.
         */
        err = forget_pending(true);
        if (err == ESP_OK) {
            ESP_LOGW(TAG, "release %llu was rolled back, so it is not recorded",
                     (unsigned long long)p->inst.sequence_number);
        }
    }
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "the pending release could not be settled: %s", esp_err_to_name(err));
    }
    free(p);
    return err;
}

esp_err_t suit_persist_settle(bool *copy_failed)
{
    if (copy_failed != NULL) {
        *copy_failed = false;
    }
    if (!suit_persist_lock()) {
        return ESP_ERR_NO_MEM;
    }
    esp_err_t err = settle_locked(copy_failed, false, 0);
    suit_persist_unlock();
    return err;
}

esp_err_t suit_persist_pending_dsts(char dst[SUIT_MAX_COMP][17], size_t *n)
{
    *n = 0;
    suit_pending_t *p = calloc(1, sizeof(*p));
    if (p == NULL) {
        return ESP_ERR_NO_MEM;
    }
    if (!suit_persist_lock()) {
        free(p);
        return ESP_ERR_NO_MEM;
    }
    esp_err_t err = read_blob(KEY_PENDING, p, sizeof(*p));
    suit_persist_unlock();
    if (err == ESP_ERR_NOT_FOUND) {
        err = ESP_OK;
    } else if (err == ESP_OK && (p->magic != PENDING_MAGIC || p->num_copies > SUIT_MAX_COMP)) {
        err = ESP_ERR_INVALID_STATE;
    } else if (err == ESP_OK) {
        for (size_t i = 0; i < p->num_copies && err == ESP_OK; i++) {
            const suit_copy_t *c = &p->copies[i];
            const esp_partition_t *part = esp_partition_find_first(ESP_PARTITION_TYPE_ANY,
                                                                   ESP_PARTITION_SUBTYPE_ANY, c->dst);
            uint8_t d[SUIT_DIGEST_LEN];
            if (part == NULL) {
                continue;                                /* no such partition: nothing live to protect */
            }
            if (c->len <= part->size) {
                err = digest_of_partition(part, c->len, d);
                if (err == ESP_OK && memcmp(d, c->digest, SUIT_DIGEST_LEN) == 0 &&
                        (c->len > 0 || suit_part_empty_image_in_place(part))) {
                    continue;                            /* this copy is in place */
                }
            }
            strlcpy(dst[*n], c->dst, sizeof(dst[*n]));
            (*n)++;
        }
    }
    free(p);
    return err;
}

esp_err_t suit_persist_settle_data_only(bool *copy_failed)
{
    if (copy_failed != NULL) {
        *copy_failed = false;
    }
    if (!suit_persist_lock()) {
        return ESP_ERR_NO_MEM;
    }
    esp_err_t err = settle_locked(copy_failed, true, 0);
    suit_persist_unlock();
    return err;
}

static const esp_suit_ota_slots_ops_t *volatile s_slots_ops;

void suit_persist_use_slots_ops(const esp_suit_ota_slots_ops_t *ops)
{
    if (ops != NULL) {
        s_slots_ops = ops;
    }
}

const esp_suit_ota_slots_ops_t *suit_persist_slots_ops(void)
{
    return s_slots_ops;
}

esp_err_t suit_persist_settle_slots(const esp_suit_ota_slots_ops_t *ops, bool *copy_failed)
{
    if (copy_failed != NULL) {
        *copy_failed = false;
    }
    suit_pending_t *p = calloc(1, sizeof(*p));
    if (p == NULL) {
        return ESP_ERR_NO_MEM;
    }
    if (!suit_persist_lock()) {
        free(p);
        return ESP_ERR_NO_MEM;
    }
    int verdict = 0;
    esp_err_t err = read_blob(KEY_PENDING, p, sizeof(*p));
    if (err == ESP_OK && p->magic == PENDING_MAGIC && p->wait_verdict) {
        bool kept = true;                                /* a confirmed release, for a backend with no outcome() */
        if (ops->outcome != NULL) {
            err = ops->outcome(ops->user, (uint32_t)p->inst.sequence_number, &kept);
        } else {
            err = ESP_OK;
        }
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "the slots backend gives no verdict: %s", esp_err_to_name(err));
            suit_persist_unlock();
            free(p);
            return ESP_ERR_SUIT_OTA_SLOTS;
        }
        verdict = kept ? 1 : -1;
    }
    free(p);
    err = settle_locked(copy_failed, false, verdict);   /* reads the record again: every other case as before */
    suit_persist_unlock();
    return err;
}

esp_err_t suit_persist_etag_read(char *out, size_t cap)
{
    nvs_handle_t h;
    esp_err_t err = nvs_open(NS, NVS_READONLY, &h);
    if (err == ESP_OK) {
        size_t len = cap;
        err = nvs_get_str(h, KEY_ETAG, out, &len);
        nvs_close(h);
    }
    if (err == ESP_ERR_NVS_NOT_FOUND) {
        return ESP_ERR_NOT_FOUND;
    }
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "the stored ETag cannot be read: %s", esp_err_to_name(err));
    }
    return err;
}

esp_err_t suit_persist_settle_with(const esp_suit_ota_slots_ops_t *ops, bool *copy_failed, bool *waiting)
{
    *waiting = (ops != NULL && ops->is_pending != NULL && ops->is_pending(ops->user));
    if (*waiting) {
        /*
         * No verdict yet: nothing is recorded. A data-only release ran its copies during
         * activate(), so a copy that failed there is tried again now.
         */
        return suit_persist_settle_data_only(copy_failed);
    }
    return ops != NULL ? suit_persist_settle_slots(ops, copy_failed) : suit_persist_settle(copy_failed);
}
