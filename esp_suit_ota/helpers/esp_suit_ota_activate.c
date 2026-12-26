/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include <stdlib.h>
#include "suit_priv.h"
#include "esp_ota_ops.h"

static const char *TAG = SUIT_TAG;

/* staged data to copy into place: at once for data only, after the new app is confirmed otherwise */
static size_t pending_copies(struct esp_suit_ota_ctx *ctx, bool has_app, suit_copy_t *out)
{
    size_t n = 0;
    for (size_t i = 0; i < ctx->num_comp; i++) {
        suit_component_t *c = &ctx->comp[i];
        if (c->state != SUIT_COMP_STAGED || !c->target.copy_to_active || c->copy_source) {
            continue;
        }
        suit_copy_t *d = &out[n++];
        strlcpy(d->src, c->target.staging->label, sizeof(d->src));
        strlcpy(d->dst, c->target.active->label, sizeof(d->dst));
        d->len = (uint32_t)c->plain_size;
        memcpy(d->digest, c->digest, SUIT_DIGEST_LEN);
        if (has_app) {
            ESP_LOGI(TAG, "%s: %s goes to %s once the new app is confirmed", c->id, d->src, d->dst);
        }
    }
    return n;
}

static esp_err_t record_release(struct esp_suit_ota_ctx *ctx, const esp_partition_t *app)
{
    suit_installed_t *r = calloc(1, sizeof(*r));
    if (r == NULL) {
        return ESP_ERR_NO_MEM;
    }
    r->sequence_number = ctx->man.sequence_number;
    strlcpy(r->description, ctx->description, sizeof(r->description));
    for (size_t i = 0; i < ctx->num_comp; i++) {
        if (ctx->comp[i].copy_source) {
            continue;                   /* a staging component held ciphertext for a copy: not installed */
        }
        strlcpy(r->comp[r->num].id, ctx->comp[i].id, sizeof(r->comp[r->num].id));
        memcpy(r->comp[r->num].digest, ctx->comp[i].digest, SUIT_DIGEST_LEN);
        r->num++;
    }
    suit_copy_t *copies = calloc(SUIT_MAX_COMP, sizeof(*copies));
    if (copies == NULL) {
        free(r);
        return ESP_ERR_NO_MEM;
    }
    size_t num_copies = pending_copies(ctx, app != NULL, copies);
    esp_err_t err = suit_persist_record(r, ctx->t != NULL ? ctx->t->manifest_etag : NULL, app, copies, num_copies);
    free(copies);
    free(r);
    return err;
}

esp_err_t esp_suit_ota_activate(esp_suit_ota_handle_t h, bool *restart_needed)
{
    if (h == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    if (restart_needed != NULL) {
        *restart_needed = false;
    }
    struct esp_suit_ota_ctx *ctx = h;
    xSemaphoreTakeRecursive(ctx->lock, portMAX_DELAY);
    esp_err_t err = ESP_OK;
    bool recorded = false;
    bool persist_locked = false;
    const esp_partition_t *app_staging = NULL;   /* an app slot the core switches to */
    const esp_partition_t *sink_boot = NULL;     /* an app a sink installed: the application switches */
    if (ctx->st != SUIT_ST_COMMITTED) {
        err = ESP_ERR_SUIT_OTA_STATE;            /* not committed, or activated already */
        goto out;
    }

    for (size_t i = 0; i < ctx->num_comp; i++) {
        suit_component_t *c = &ctx->comp[i];
        if (c->state == SUIT_COMP_STAGED && c->target.is_app) {
            app_staging = c->target.staging;
        } else if (c->state == SUIT_COMP_STAGED && c->target.boot_partition != NULL) {
            sink_boot = c->target.boot_partition;
        }
    }
    const esp_partition_t *app = app_staging != NULL ? app_staging : sink_boot;

    /*
     * The release and its staged copies are recorded as pending first. With an app, it counts as
     * installed only after the new app is confirmed, so a rollback leaves the old record, the old
     * floor, no ETag and untouched live data behind. Data only: the copies run now, and one that
     * fails stays pending, so the next begin() or get_installed_info() tries it again.
     */
    if (!suit_persist_lock()) {
        err = ESP_ERR_NO_MEM;
        goto out;
    }
    persist_locked = true;           /* until the boot partition matches the pending record */
    err = record_release(ctx, app);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "release record not written: %s", esp_err_to_name(err));
        goto out;
    }
    recorded = true;
    if (app != NULL) {
        suit_persist_mark_activated();
    }

    if (app_staging != NULL) {
        err = esp_ota_set_boot_partition(app_staging);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "esp_ota_set_boot_partition failed: %s", esp_err_to_name(err));
            goto out;
        }
    } else if (sink_boot != NULL) {
        /* the sink's app is not the core's to boot: the application sets the boot partition */
        ESP_LOGI(TAG, "the app is in %s: set it as the boot partition, then restart", sink_boot->label);
    } else {
        err = suit_persist_settle(NULL);    /* copy into place and record; kept pending on failure */
        if (err != ESP_OK) {
            goto out;
        }
    }
    suit_persist_unlock();
    persist_locked = false;
    ctx->has_app = (app != NULL);
    ctx->st = SUIT_ST_ACTIVATED;
    esp_suit_ota_event_manifest_t ev = {
        .sequence_number = ctx->man.sequence_number,
        .num_components = (uint8_t)ctx->num_comp,
    };
    strlcpy(ev.description, ctx->description, sizeof(ev.description));
    suit_post_event(ESP_SUIT_OTA_EVENT_ACTIVATED, &ev, sizeof(ev));
    ESP_LOGI(TAG, "release %llu activated%s", (unsigned long long)ctx->man.sequence_number,
             app_staging ? ", restart to run the new app" : "");
    suit_close_getters(ctx->t);
    if (restart_needed != NULL) {
        *restart_needed = (app != NULL);
    }
    xSemaphoreGiveRecursive(ctx->lock);
    return ESP_OK;            /* the handle stays yours: end() releases it */
out:
    if (err != ESP_ERR_SUIT_OTA_STATE) {
        if (recorded && app != NULL) {
            /* the boot partition did not move, so nothing is pending */
            esp_err_t derr = suit_persist_drop_pending();
            if (derr != ESP_OK) {
                ESP_LOGE(TAG, "the pending release could not be dropped: %s", esp_err_to_name(derr));
            }
        }
        suit_post_abort(err, SUIT_ABORT_PHASE_ACTIVATE, SIZE_MAX);
    }
    if (persist_locked) {
        suit_persist_unlock();
    }
    xSemaphoreGiveRecursive(ctx->lock);
    return err;
}
