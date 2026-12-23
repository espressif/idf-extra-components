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

/* a target the slots backend owns: it picks the partitions, the core writes them */
static esp_err_t resolve_slots(struct esp_suit_ota_ctx *ctx, suit_component_t *c, const char *name)
{
    suit_target_t *tg = &c->target;
    const esp_suit_ota_slots_ops_t *ops = ctx->cfg.slots_ops;
    if (ops == NULL || ops->resolve == NULL || ops->commit == NULL) {
        ESP_LOGE(TAG, "%s: slots '%s' needs a slots backend with resolve and commit in cfg.slots_ops", c->id, name);
        return ESP_ERR_SUIT_OTA_MAP;
    }
    if (name[0] == '\0' || strlen(name) > ESP_SUIT_OTA_SLOT_NAME_MAX) {
        ESP_LOGE(TAG, "%s: a slots name has 1 to %d characters", c->id, ESP_SUIT_OTA_SLOT_NAME_MAX);
        return ESP_ERR_SUIT_OTA_MAP;
    }
    esp_suit_ota_target_t t;
    memset(&t, 0, sizeof(t));
    esp_err_t err = ops->resolve(ops->user, name, &t);
    if (err == ESP_ERR_INVALID_STATE) {
        ESP_LOGE(TAG, "the slots backend is not usable, so '%s' cannot be resolved", name);
        return ESP_ERR_SUIT_OTA_SLOTS;
    }
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "the slots backend knows no target named '%s': %s", name, esp_err_to_name(err));
        return ESP_ERR_SUIT_OTA_MAP;
    }
    if (t.staging == NULL || t.active == NULL) {
        ESP_LOGE(TAG, "the slots backend gave no partitions for '%s'", name);
        return ESP_ERR_SUIT_OTA_MAP;
    }
    if (t.is_app) {
        esp_partition_subtype_t st = t.staging->subtype;
        if (t.staging->type != ESP_PARTITION_TYPE_APP || st < ESP_PARTITION_SUBTYPE_APP_OTA_MIN ||
                st >= ESP_PARTITION_SUBTYPE_APP_OTA_MAX || t.copy_to_active) {
            ESP_LOGE(TAG, "%s: the slots backend gave %s, which is not an OTA app slot", c->id, t.staging->label);
            return ESP_ERR_SUIT_OTA_MAP;
        }
        t.slot_index = (uint8_t)(st - ESP_PARTITION_SUBTYPE_APP_OTA_MIN);
    } else if (t.staging->type != ESP_PARTITION_TYPE_DATA || t.active->type != ESP_PARTITION_TYPE_DATA ||
               (t.copy_to_active && t.staging == t.active)) {
        /* raw bytes and raw copies go to data partitions only: an app is installed through an OTA slot */
        ESP_LOGE(TAG, "%s: the slots backend gave %s and %s for a data target", c->id, t.staging->label, t.active->label);
        return ESP_ERR_SUIT_OTA_MAP;
    }
    tg->staging = t.staging;
    tg->active = t.is_app ? esp_ota_get_running_partition() : t.active;
    tg->is_app = t.is_app;
    tg->slot_index = t.slot_index;
    tg->active_index = t.active_index;
    tg->copy_to_active = t.copy_to_active;
    strlcpy(tg->slots, name, sizeof(tg->slots));
    return ESP_OK;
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
        if ((e->sink != NULL) + (e->target_partition != NULL) + (e->slots != NULL) > 1) {
            ESP_LOGE(TAG, "%s: a map entry sets one of sink, target_partition or slots", c->id);
            return ESP_ERR_SUIT_OTA_MAP;
        }
        if (e->slots != NULL) {
            if (e->live_partition != NULL || e->copy_to_live || e->boot_partition != NULL) {
                ESP_LOGE(TAG, "%s: live_partition, copy_to_live and boot_partition are not for slots", c->id);
                return ESP_ERR_SUIT_OTA_MAP;
            }
            esp_err_t err = resolve_slots(ctx, c, e->slots);
            if (err != ESP_OK) {
                return err;
            }
            if (tg->is_app && tg->verify == ESP_SUIT_VERIFY_DIGEST) {
                tg->verify = ESP_SUIT_VERIFY_APP_IMAGE;
            }
            return ESP_OK;
        }
        if (e->boot_partition != NULL && (e->sink == NULL || e->boot_partition->type != ESP_PARTITION_TYPE_APP ||
                                          e->boot_partition->subtype < ESP_PARTITION_SUBTYPE_APP_OTA_MIN ||
                                          e->boot_partition->subtype >= ESP_PARTITION_SUBTYPE_APP_OTA_MAX)) {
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
                if (st < ESP_PARTITION_SUBTYPE_APP_OTA_MIN || st >= ESP_PARTITION_SUBTYPE_APP_OTA_MAX) {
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
    for (size_t k = 0; k < ctx->num_stuck; k++) {
        /* a live partition the pending release failed to copy into: this release must write it */
        bool covered = false;
        for (size_t i = 0; i < ctx->num_comp && !covered; i++) {
            const suit_target_t *a = &ctx->comp[i].target;
            covered = (a->active != NULL && !a->is_app && strcmp(a->active->label, ctx->stuck_dst[k]) == 0) ||
                      (a->staging != NULL && strcmp(a->staging->label, ctx->stuck_dst[k]) == 0);
        }
        if (!covered) {
            ESP_LOGE(TAG, "the pending release could not write %s, and this release does not update it",
                     ctx->stuck_dst[k]);
            return ESP_ERR_SUIT_OTA_STATE;
        }
    }
    if (apps > 1) {
        /* activate() boots one app: a second one would be staged and never run */
        ESP_LOGE(TAG, "the release has %u app components; one is supported", (unsigned)apps);
        return ESP_ERR_SUIT_OTA_MAP;
    }
    /* before a byte is fetched: a release that moves part of a group the backend declares is refused */
    const esp_suit_ota_slots_ops_t *ops = ctx->cfg.slots_ops;
    const char *names[SUIT_MAX_COMP];
    size_t n = 0;
    for (size_t i = 0; i < ctx->num_comp; i++) {
        if (ctx->comp[i].target.slots[0] != '\0') {
            names[n++] = ctx->comp[i].target.slots;
        }
    }
    if (n > 0 && ops->check_set != NULL) {
        esp_err_t err = ops->check_set(ops->user, names, n);
        if (err == ESP_ERR_INVALID_STATE) {
            ESP_LOGE(TAG, "the slots backend is not usable, so the group check cannot run");
            return ESP_ERR_SUIT_OTA_SLOTS;
        }
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "the release updates part of a slots group: %s", esp_err_to_name(err));
            return ESP_ERR_SUIT_OTA_GROUP;
        }
    }
    return ESP_OK;
}
