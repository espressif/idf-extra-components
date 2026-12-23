/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include <ctype.h>
#include "suit_priv.h"
#include "esp_ota_ops.h"

static const char *TAG = SUIT_TAG;

bool suit_cid_equal(const esp_suit_ota_span_t *a, size_t na, const esp_suit_ota_span_t *b, size_t nb)
{
    if (na != nb) {
        return false;
    }
    for (size_t i = 0; i < na; i++) {
        if (a[i].len != b[i].len || memcmp(a[i].ptr, b[i].ptr, a[i].len) != 0) {
            return false;
        }
    }
    return true;
}

void suit_cid_to_string(const esp_suit_ota_span_t *parts, size_t n, char *out, size_t cap)
{
    size_t pos = 0;
    out[0] = '\0';
    for (size_t i = 0; i < n && pos + 1 < cap; i++) {
        if (i > 0) {
            out[pos++] = '/';
        }
        for (size_t j = 0; j < parts[i].len && pos + 1 < cap; j++) {
            uint8_t ch = parts[i].ptr[j];
            out[pos++] = isprint(ch) ? (char)ch : '.';   /* identifiers are bytes: show only printable ASCII */
        }
    }
    out[pos] = '\0';
}

esp_err_t suit_map_resolve(struct esp_suit_ota_ctx *ctx, size_t index)
{
    suit_component_t *c = &ctx->comp[index];
    suit_target_t *tg = &c->target;
    memset(tg, 0, sizeof(*tg));
    const esp_suit_ota_span_t *parts = ctx->man.cid_parts[index];
    size_t nparts = ctx->man.cid_num_parts[index];

    const esp_suit_ota_map_entry_t *e = NULL;
    for (size_t i = 0; i < ctx->cfg.map_len; i++) {
        const esp_suit_ota_map_entry_t *m = &ctx->cfg.map[i];
        if (suit_cid_equal(m->id.parts, m->id.num_parts, parts, nparts)) {
            e = m;
            break;
        }
    }
    if (e != NULL) {
        tg->entry = e;
        tg->verify = e->verify;
        tg->bulk_erase = e->bulk_erase;
        if (e->sink != NULL && e->target_partition != NULL) {
            ESP_LOGE(TAG, "%s: a map entry sets either sink or target_partition, not both", c->id);
            return ESP_ERR_SUIT_OTA_MAP;
        }
        if (e->boot_partition != NULL && (e->sink == NULL || e->boot_partition->type != ESP_PARTITION_TYPE_APP ||
                                          e->boot_partition->subtype < ESP_PARTITION_SUBTYPE_APP_OTA_MIN ||
                                          e->boot_partition->subtype > ESP_PARTITION_SUBTYPE_APP_OTA_MAX)) {
            ESP_LOGE(TAG, "%s: boot_partition is the app slot a sink installs into", c->id);
            return ESP_ERR_SUIT_OTA_MAP;
        }
        if (e->sink != NULL) {
            if (e->sink->open == NULL || e->sink->write == NULL || e->sink->close == NULL) {
                ESP_LOGE(TAG, "%s: a sink needs open, write and close", c->id);
                return ESP_ERR_SUIT_OTA_MAP;
            }
            if (e->live_partition != NULL || e->copy_to_live) {
                ESP_LOGE(TAG, "%s: live_partition and copy_to_live are for partition targets", c->id);
                return ESP_ERR_SUIT_OTA_MAP;
            }
            tg->sink = e->sink;
            tg->boot_partition = e->boot_partition;
            return ESP_OK;
        }
        if (e->target_partition != NULL) {
            tg->staging = e->target_partition;
            tg->is_app = (e->target_partition->type == ESP_PARTITION_TYPE_APP);
            if (tg->is_app) {
                if (e->live_partition != NULL || e->copy_to_live) {
                    ESP_LOGE(TAG, "%s: live_partition and copy_to_live are for data targets", c->id);
                    return ESP_ERR_SUIT_OTA_MAP;
                }
                esp_partition_subtype_t st = e->target_partition->subtype;
                if (st < ESP_PARTITION_SUBTYPE_APP_OTA_MIN || st > ESP_PARTITION_SUBTYPE_APP_OTA_MAX) {
                    /* factory and test partitions are not OTA slots: never overwrite or boot them here */
                    ESP_LOGE(TAG, "%s: %s is not an OTA app slot", c->id, e->target_partition->label);
                    return ESP_ERR_SUIT_OTA_MAP;
                }
                tg->slot_index = (uint8_t)(st - ESP_PARTITION_SUBTYPE_APP_OTA_MIN);
                tg->active = esp_ota_get_running_partition();
            } else if (e->live_partition != NULL) {
                if (e->live_partition->type != ESP_PARTITION_TYPE_DATA) {
                    /* an app is installed through an OTA slot, never by a raw copy */
                    ESP_LOGE(TAG, "%s: live_partition %s is not a data partition", c->id, e->live_partition->label);
                    return ESP_ERR_SUIT_OTA_MAP;
                }
                if (e->copy_to_live && e->live_partition == e->target_partition) {
                    ESP_LOGE(TAG, "%s: copy_to_live needs two different partitions", c->id);
                    return ESP_ERR_SUIT_OTA_MAP;
                }
                tg->active = e->live_partition;      /* a separate partition holds the installed image */
                tg->copy_to_active = e->copy_to_live;
            } else if (e->copy_to_live) {
                ESP_LOGE(TAG, "%s: copy_to_live needs live_partition", c->id);
                return ESP_ERR_SUIT_OTA_MAP;
            } else {
                tg->active = e->target_partition;    /* written in place: the live image is the staged one */
            }
        } else {
            ESP_LOGE(TAG, "map entry for %s names no target", c->id);
            return ESP_ERR_SUIT_OTA_MAP;
        }
        if (tg->is_app && tg->verify == ESP_SUIT_VERIFY_DIGEST) {
            tg->verify = ESP_SUIT_VERIFY_APP_IMAGE;
        }
        return ESP_OK;
    }

    ESP_LOGE(TAG, "component %s has no entry in cfg.map", c->id);
    return ESP_ERR_SUIT_OTA_MAP;
}

static bool same_partition(const esp_partition_t *a, const esp_partition_t *b)
{
    return a != NULL && b != NULL && a->flash_chip == b->flash_chip && a->address < b->address + b->size &&
           b->address < a->address + a->size;
}

esp_err_t suit_map_check_release(struct esp_suit_ota_ctx *ctx)
{
    size_t apps = 0;
    for (size_t i = 0; i < ctx->num_comp; i++) {
        const suit_target_t *a = &ctx->comp[i].target;
        if (a->is_app || a->boot_partition != NULL) {
            apps++;
        }
        for (size_t j = i + 1; j < ctx->num_comp; j++) {
            const suit_target_t *b = &ctx->comp[j].target;
            /* two components writing one place would overwrite each other, whichever came last winning */
            bool clash = (a->sink != NULL && a->sink == b->sink) ||
                         same_partition(a->staging, b->staging) ||
                         (!a->is_app && !b->is_app && same_partition(a->active, b->active)) ||
                         same_partition(a->staging, b->is_app ? NULL : b->active) ||
                         same_partition(b->staging, a->is_app ? NULL : a->active);
            if (clash) {
                ESP_LOGE(TAG, "%s and %s map to the same target", ctx->comp[i].id, ctx->comp[j].id);
                return ESP_ERR_SUIT_OTA_MAP;
            }
        }
    }
    if (apps > 1) {
        /* activate() boots one app: a second one would be staged and never run */
        ESP_LOGE(TAG, "the release has %u app components; one is supported", (unsigned)apps);
        return ESP_ERR_SUIT_OTA_MAP;
    }
    return ESP_OK;
}
